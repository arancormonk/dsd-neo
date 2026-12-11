// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/io/iq_capture.h>
#include <dsd-neo/io/iq_replay.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/io/iq_types.h"
#include "test_support.h"

#ifndef DSD_NEO_TEST_IQ_FIXTURE_DIR
#error "DSD_NEO_TEST_IQ_FIXTURE_DIR must name tests/fixtures/iq"
#endif

static int
expect_true(const char* label, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        return 1;
    }
    return 0;
}

static int
expect_int(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s: got=%d want=%d\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u32(const char* label, uint32_t got, uint32_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s: got=%u want=%u\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u64(const char* label, uint64_t got, uint64_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s: got=%" PRIu64 " want=%" PRIu64 "\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
path_join(char* out, size_t out_size, const char* a, const char* b) {
    return dsd_test_path_join(out, out_size, a, b);
}

static int
write_bytes_file(const char* path, const uint8_t* bytes, size_t len) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    if (len > 0 && fwrite(bytes, 1, len, fp) != len) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    return 0;
}

static int
write_text_file(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    size_t n = strlen(text);
    if (fwrite(text, 1, n, fp) != n) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    return 0;
}

/* A temp directory a test made and the NULL-terminated list of files the test writes in it. */
typedef struct {
    char dir[DSD_TEST_PATH_MAX];
    const char* const* files;
} temp_dir_entry;

/* Every temp directory made so far, recorded as soon as it exists so that main() removes it whichever way the test
 * that made it returned. */
static temp_dir_entry g_temp_dirs[32];
static size_t g_temp_dir_count = 0;

static int
track_temp_dir(const char* dir, const char* const* files) {
    if (g_temp_dir_count >= sizeof(g_temp_dirs) / sizeof(g_temp_dirs[0])) {
        DSD_FPRINTF(stderr, "FAIL: no room to record temp directory %s\n", dir);
        return -1;
    }
    temp_dir_entry* entry = &g_temp_dirs[g_temp_dir_count];
    DSD_SNPRINTF(entry->dir, sizeof(entry->dir), "%s", dir);
    entry->files = files;
    g_temp_dir_count++;
    return 0;
}

/* Remove every temp directory with the files in it, newest first so that a subdirectory goes before the directory
 * holding it. One that is not empty afterwards fails the test. */
static int
remove_temp_dirs(void) {
    int rc = 0;
    while (g_temp_dir_count > 0U) {
        g_temp_dir_count--;
        const temp_dir_entry* entry = &g_temp_dirs[g_temp_dir_count];
        if (dsd_test_remove_temp_dir(entry->dir, entry->files) != 0) {
            DSD_FPRINTF(stderr, "FAIL: could not remove temp directory %s: %s\n", entry->dir, strerror(errno));
            rc = 1;
        }
    }
    return rc;
}

/* Make a temp directory for a test that writes @p files in it. */
static int
mk_temp_dir(char* out_dir, size_t out_dir_size, const char* const* files) {
    if (!out_dir || out_dir_size == 0) {
        return -1;
    }
    if (!dsd_test_mkdtemp(out_dir, out_dir_size, "dsdneo_iq_test")) {
        return -1;
    }
    if (track_temp_dir(out_dir, files) != 0) {
        (void)dsd_test_rmdir(out_dir);
        return -1;
    }
    return 0;
}

/* Make the subdirectory @p subdir of a temp directory for a test that writes @p files in it. */
static int
mk_temp_subdir(const char* subdir, const char* const* files) {
    if (dsd_mkdir(subdir, 0700) != 0) {
        return -1;
    }
    if (track_temp_dir(subdir, files) != 0) {
        (void)dsd_test_rmdir(subdir);
        return -1;
    }
    return 0;
}

/* A replay open a test expects to be refused hands back no source. Close one a regression opens anyway, so that the
 * data file it holds can still be removed: the native Windows CRT cannot remove an open file. */
static void
close_refused_source(dsd_iq_replay_source** src) {
    dsd_iq_replay_close(*src);
    *src = NULL;
}

static const char*
path_last_sep(const char* path) {
    const char* slash = path ? strrchr(path, '/') : NULL;
    const char* bslash = path ? strrchr(path, '\\') : NULL;
    if (bslash && (!slash || bslash > slash)) {
        return bslash;
    }
    return slash;
}

static int
path_leaf_is(const char* path, const char* leaf) {
    const char* sep = path_last_sep(path);
    const char* got = sep ? sep + 1 : path;
    return got && leaf && strcmp(got, leaf) == 0;
}

static int
path_ends_with_components(const char* path, const char* parent, const char* leaf) {
    const char* sep = path_last_sep(path);
    if (!sep || !path_leaf_is(path, leaf)) {
        return 0;
    }
    size_t parent_len = strlen(parent);
    const char* parent_end = sep;
    while (parent_end > path && dsd_test_is_path_sep(parent_end[-1])) {
        parent_end--;
    }
    if ((size_t)(parent_end - path) < parent_len) {
        return 0;
    }
    const char* parent_start = parent_end - parent_len;
    if (strncmp(parent_start, parent, parent_len) != 0) {
        return 0;
    }
    return parent_start == path || dsd_test_is_path_sep(parent_start[-1]);
}

static int
write_valid_metadata(const char* metadata_path, const char* data_file_json, const char* sample_format,
                     const char* endianness, const char* capture_stage, uint32_t sample_rate_hz,
                     uint32_t base_decimation, uint32_t post_downsample, uint32_t demod_rate_hz, int contains_retunes,
                     uint64_t data_bytes) {
    char json[4096];
    DSD_SNPRINTF(json, sizeof(json),
                 "{\n"
                 "  \"format\": \"dsd-neo-iq\",\n"
                 "  \"version\": 1,\n"
                 "  \"sample_format\": \"%s\",\n"
                 "  \"iq_order\": \"IQ\",\n"
                 "  \"endianness\": \"%s\",\n"
                 "  \"capture_stage\": \"%s\",\n"
                 "  \"sample_rate_hz\": %u,\n"
                 "  \"center_frequency_hz\": 851375000,\n"
                 "  \"capture_center_frequency_hz\": 851759000,\n"
                 "  \"ppm\": 0,\n"
                 "  \"tuner_gain_tenth_db\": 270,\n"
                 "  \"rtl_dsp_bw_khz\": 48,\n"
                 "  \"base_decimation\": %u,\n"
                 "  \"post_downsample\": %u,\n"
                 "  \"demod_rate_hz\": %u,\n"
                 "  \"offset_tuning_enabled\": false,\n"
                 "  \"fs4_shift_enabled\": true,\n"
                 "  \"combine_rotate_enabled\": true,\n"
                 "  \"muted_bytes_excluded\": true,\n"
                 "  \"contains_retunes\": %s,\n"
                 "  \"capture_retune_count\": %u,\n"
                 "  \"source_backend\": \"rtl\",\n"
                 "  \"source_args\": \"dev=0\",\n"
                 "  \"capture_started_utc\": \"2026-04-11T12:34:56Z\",\n"
                 "  \"data_file\": \"%s\",\n"
                 "  \"data_bytes\": %" PRIu64 ",\n"
                 "  \"capture_drops\": 0,\n"
                 "  \"capture_drop_blocks\": 0,\n"
                 "  \"input_ring_drops\": 0,\n"
                 "  \"notes\": \"\"\n"
                 "}\n",
                 sample_format, endianness, capture_stage, sample_rate_hz, base_decimation, post_downsample,
                 demod_rate_hz, contains_retunes ? "true" : "false", contains_retunes ? 1U : 0U, data_file_json,
                 data_bytes);
    return write_text_file(metadata_path, json);
}

static int
write_metadata_with_events_version(const char* metadata_path, const char* data_file_json, const char* events_json,
                                   uint64_t data_bytes, int contains_retunes, uint32_t version) {
    char json[8192];
    DSD_SNPRINTF(json, sizeof(json),
                 "{\n"
                 "  \"format\": \"dsd-neo-iq\",\n"
                 "  \"version\": %u,\n"
                 "  \"sample_format\": \"cu8\",\n"
                 "  \"iq_order\": \"IQ\",\n"
                 "  \"endianness\": \"none\",\n"
                 "  \"capture_stage\": \"post_mute_pre_widen\",\n"
                 "  \"sample_rate_hz\": 1536000,\n"
                 "  \"center_frequency_hz\": 851375000,\n"
                 "  \"capture_center_frequency_hz\": 851759000,\n"
                 "  \"ppm\": 0,\n"
                 "  \"tuner_gain_tenth_db\": 270,\n"
                 "  \"rtl_dsp_bw_khz\": 48,\n"
                 "  \"base_decimation\": 32,\n"
                 "  \"post_downsample\": 1,\n"
                 "  \"demod_rate_hz\": 48000,\n"
                 "  \"offset_tuning_enabled\": false,\n"
                 "  \"fs4_shift_enabled\": true,\n"
                 "  \"combine_rotate_enabled\": true,\n"
                 "  \"muted_bytes_excluded\": true,\n"
                 "  \"contains_retunes\": %s,\n"
                 "  \"capture_retune_count\": %u,\n"
                 "  \"source_backend\": \"rtl\",\n"
                 "  \"source_args\": \"dev=0\",\n"
                 "  \"capture_started_utc\": \"2026-04-11T12:34:56Z\",\n"
                 "  \"data_file\": \"%s\",\n"
                 "  \"data_bytes\": %" PRIu64 ",\n"
                 "  \"capture_drops\": 0,\n"
                 "  \"capture_drop_blocks\": 0,\n"
                 "  \"input_ring_drops\": 0,\n"
                 "  \"notes\": \"\",\n"
                 "  \"events\": %s\n"
                 "}\n",
                 version, contains_retunes ? "true" : "false", contains_retunes ? 1U : 0U, data_file_json, data_bytes,
                 events_json);
    return write_text_file(metadata_path, json);
}

static int
write_v2_metadata_with_events(const char* metadata_path, const char* data_file_json, const char* events_json,
                              uint64_t data_bytes, int contains_retunes) {
    return write_metadata_with_events_version(metadata_path, data_file_json, events_json, data_bytes, contains_retunes,
                                              2U);
}

static int
test_metadata_round_trip_capture_open_close(void) {
    int rc = 0;
    char dir[256];
    static const char* const files[] = {"capture.iq", "capture.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp dir\n");
        return 1;
    }

    char data_path[512];
    char metadata_path[512];
    path_join(data_path, sizeof(data_path), dir, "capture.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "capture.iq.json");

    dsd_iq_capture_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    DSD_SNPRINTF(cfg.data_path, sizeof(cfg.data_path), "%s", data_path);
    DSD_SNPRINTF(cfg.metadata_path, sizeof(cfg.metadata_path), "%s", metadata_path);
    cfg.format = DSD_IQ_FORMAT_CU8;
    DSD_SNPRINTF(cfg.capture_stage, sizeof(cfg.capture_stage), "%s", "post_mute_pre_widen");
    cfg.sample_rate_hz = 1536000;
    cfg.center_frequency_hz = 851375000ULL;
    cfg.capture_center_frequency_hz = 851759000ULL;
    cfg.ppm = 0;
    cfg.tuner_gain_tenth_db = 270;
    cfg.rtl_dsp_bw_khz = 48;
    cfg.base_decimation = 32;
    cfg.post_downsample = 1;
    cfg.demod_rate_hz = 48000;
    cfg.offset_tuning_enabled = 0;
    cfg.fs4_shift_enabled = 1;
    cfg.combine_rotate_enabled = 0;
    cfg.muted_bytes_excluded = 1;
    DSD_SNPRINTF(cfg.source_backend, sizeof(cfg.source_backend), "%s", "rtl");
    DSD_SNPRINTF(cfg.source_args, sizeof(cfg.source_args), "%s", "dev=\\\"0\\\"\\\\tcp");

    dsd_iq_capture_writer* writer = NULL;
    char err[256];
    int open_rc = dsd_iq_capture_open(&cfg, &writer, err, sizeof(err));
    rc |= expect_int("capture open", open_rc, DSD_IQ_OK);
    rc |= expect_true("writer non-null", writer != NULL);
    if (!writer) {
        return rc;
    }

    uint8_t bytes[3] = {0x10, 0x20, 0x30};
    rc |= expect_int("capture submit odd bytes", dsd_iq_capture_submit(writer, bytes, sizeof(bytes)), DSD_IQ_OK);

    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    stats.input_ring_drops = 7;
    dsd_iq_capture_close(writer, &stats);

    dsd_stat_t st;
    rc |= expect_true("data file stat", dsd_stat_path(data_path, &st) == 0);
    if (dsd_stat_path(data_path, &st) == 0) {
        rc |= expect_true("data size aligned", ((uint64_t)st.st_size % 2ULL) == 0ULL);
    }

    dsd_iq_replay_config replay_cfg;
    DSD_MEMSET(&replay_cfg, 0, sizeof(replay_cfg));
    int prc = dsd_iq_replay_read_metadata(metadata_path, &replay_cfg, err, sizeof(err));
    rc |= expect_int("replay read metadata", prc, DSD_IQ_OK);
    if (prc == DSD_IQ_OK) {
        rc |= expect_int("format cu8", (int)replay_cfg.format, (int)DSD_IQ_FORMAT_CU8);
        rc |= expect_u32("sample_rate_hz", replay_cfg.sample_rate_hz, 1536000);
        rc |= expect_u32("base_decimation", replay_cfg.base_decimation, 32);
        rc |= expect_u32("post_downsample", replay_cfg.post_downsample, 1);
        rc |= expect_u32("demod_rate_hz", replay_cfg.demod_rate_hz, 48000);
        rc |= expect_u64("input_ring_drops", replay_cfg.input_ring_drops, 7);
        rc |= expect_u32("metadata_version", replay_cfg.metadata_version, 1);
        rc |= expect_int("contains_retunes", replay_cfg.contains_retunes, 0);
        rc |= expect_u32("capture_retune_count", replay_cfg.capture_retune_count, 0);
        rc |= expect_int("persisted two-pass CU8 transform", replay_cfg.historical_cu8_two_pass, 1);
        rc |= expect_true("resolved data path uses metadata directory", strcmp(replay_cfg.data_path, data_path) == 0);
        rc |= expect_true("capture_drops reflects odd-byte carry drop", replay_cfg.capture_drops >= 1);
    }
    dsd_iq_replay_config_clear(&replay_cfg);

    return rc;
}

/* An RTL-SDR capture's source_args name the dongle by index and by the serial verified on its handle: the longest
   serial an input can name (DSD_RTL_SERIAL_MAX printable characters, JSON's escapes and the field's separators among
   them) beside the widest index, through a real sidecar and the replay reader, and as the info line prints it. */
static int
test_metadata_rtl_serial_source_args_round_trip(void) {
    int rc = 0;
    char dir[256];
    static const char* const files[] = {"rtl.iq", "rtl.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp dir\n");
        return 1;
    }
    char data_path[512];
    char metadata_path[512];
    path_join(data_path, sizeof(data_path), dir, "rtl.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "rtl.iq.json");

    char serial[DSD_RTL_SERIAL_MAX + 1];
    static const char kChars[] = "A\\,#;=/ 0'}{x";
    for (int i = 0; i < DSD_RTL_SERIAL_MAX; i++) {
        serial[i] = kChars[(size_t)i % (sizeof kChars - 1U)];
    }
    serial[DSD_RTL_SERIAL_MAX - 1] = 'Z';
    serial[DSD_RTL_SERIAL_MAX] = '\0';
    char args[256];
    const int n = DSD_SNPRINTF(args, sizeof args, "index=%d,serial=%s", INT_MAX, serial);
    rc |= expect_true("the longest serial fits source_args", n > 0 && (size_t)n < sizeof args);

    dsd_iq_capture_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    DSD_SNPRINTF(cfg.data_path, sizeof(cfg.data_path), "%s", data_path);
    DSD_SNPRINTF(cfg.metadata_path, sizeof(cfg.metadata_path), "%s", metadata_path);
    cfg.format = DSD_IQ_FORMAT_CU8;
    DSD_SNPRINTF(cfg.capture_stage, sizeof(cfg.capture_stage), "%s", "post_mute_pre_widen");
    cfg.sample_rate_hz = 1536000;
    cfg.center_frequency_hz = 851375000ULL;
    cfg.capture_center_frequency_hz = 851375000ULL;
    cfg.rtl_dsp_bw_khz = 48;
    cfg.base_decimation = 32;
    cfg.post_downsample = 1;
    cfg.demod_rate_hz = 48000;
    cfg.muted_bytes_excluded = 1;
    DSD_SNPRINTF(cfg.source_backend, sizeof(cfg.source_backend), "%s", "rtl_usb");
    DSD_SNPRINTF(cfg.source_args, sizeof(cfg.source_args), "%s", args);

    dsd_iq_capture_writer* writer = NULL;
    char err[256];
    rc |= expect_int("rtl capture open", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        return 1;
    }
    uint8_t bytes[4] = {0x10, 0x20, 0x30, 0x40};
    rc |= expect_int("rtl capture submit", dsd_iq_capture_submit(writer, bytes, sizeof(bytes)), DSD_IQ_OK);
    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    dsd_iq_capture_close(writer, &stats);

    dsd_iq_replay_config replay_cfg;
    DSD_MEMSET(&replay_cfg, 0, sizeof(replay_cfg));
    const int prc = dsd_iq_replay_read_metadata(metadata_path, &replay_cfg, err, sizeof(err));
    rc |= expect_int("rtl replay read metadata", prc, DSD_IQ_OK);
    if (prc == DSD_IQ_OK) {
        rc |= expect_true("source_args round trip", strcmp(replay_cfg.source_args, args) == 0);
        FILE* out = tmpfile();
        FILE* warn = tmpfile();
        if (out && warn) {
            rc |= expect_int("rtl info print", dsd_iq_info_print(&replay_cfg, metadata_path, 4, out, warn), DSD_IQ_OK);
            fflush(out);
            fseek(out, 0, SEEK_SET);
            char out_buf[8192];
            const size_t out_n = fread(out_buf, 1, sizeof(out_buf) - 1, out);
            out_buf[out_n] = '\0';
            char line[320];
            DSD_SNPRINTF(line, sizeof line, "Source backend:      rtl_usb (%s)\n", args);
            rc |= expect_true("info prints the dongle", strstr(out_buf, line) != NULL);
        } else {
            rc |= 1;
        }
        if (out) {
            fclose(out);
        }
        if (warn) {
            fclose(warn);
        }
    }
    dsd_iq_replay_config_clear(&replay_cfg);
    return rc;
}

static int
test_metadata_v2_events_round_trip(void) {
    int rc = 0;
    char dir[256];
    static const char* const files[] = {"events.iq", "events.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }

    char data_path[512];
    char metadata_path[512];
    path_join(data_path, sizeof(data_path), dir, "events.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "events.iq.json");

    dsd_iq_capture_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    DSD_SNPRINTF(cfg.data_path, sizeof(cfg.data_path), "%s", data_path);
    DSD_SNPRINTF(cfg.metadata_path, sizeof(cfg.metadata_path), "%s", metadata_path);
    cfg.format = DSD_IQ_FORMAT_CU8;
    DSD_SNPRINTF(cfg.capture_stage, sizeof(cfg.capture_stage), "%s", "post_mute_pre_widen");
    cfg.sample_rate_hz = 1536000;
    cfg.center_frequency_hz = 851375000ULL;
    cfg.capture_center_frequency_hz = 851759000ULL;
    cfg.tuner_gain_tenth_db = 270;
    cfg.rtl_dsp_bw_khz = 48;
    cfg.base_decimation = 32;
    cfg.post_downsample = 1;
    cfg.demod_rate_hz = 48000;
    cfg.fs4_shift_enabled = 1;
    cfg.combine_rotate_enabled = 1;
    cfg.muted_bytes_excluded = 1;
    DSD_SNPRINTF(cfg.source_backend, sizeof(cfg.source_backend), "%s", "rtl");
    DSD_SNPRINTF(cfg.source_args, sizeof(cfg.source_args), "%s", "dev=0");

    dsd_iq_capture_writer* writer = NULL;
    char err[256] = {0};
    rc |= expect_int("event capture open", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        return rc;
    }

    uint8_t first[4] = {1, 2, 3, 4};
    uint8_t second[2] = {5, 6};
    rc |= expect_int("event submit first", dsd_iq_capture_submit(writer, first, sizeof(first)), DSD_IQ_OK);

    dsd_iq_event ev;
    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_RETUNE;
    ev.center_frequency_hz = 851500000ULL;
    ev.capture_center_frequency_hz = 851884000ULL;
    ev.sample_rate_hz = 1536000;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "frequency");
    rc |= expect_int("record retune event", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_OK);

    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_MUTE;
    ev.duration_bytes = 4;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "retune_mute");
    rc |= expect_int("record mute event", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_OK);

    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_RESET;
    ev.center_frequency_hz = 851500000ULL;
    ev.capture_center_frequency_hz = 851884000ULL;
    ev.sample_rate_hz = 1536000;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "frequency");
    rc |= expect_int("record reset event", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_OK);

    rc |= expect_int("event submit second", dsd_iq_capture_submit(writer, second, sizeof(second)), DSD_IQ_OK);

    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    dsd_iq_capture_close(writer, &stats);

    dsd_iq_replay_config replay_cfg;
    DSD_MEMSET(&replay_cfg, 0, sizeof(replay_cfg));
    int prc = dsd_iq_replay_read_metadata(metadata_path, &replay_cfg, err, sizeof(err));
    rc |= expect_int("v2 replay read metadata", prc, DSD_IQ_OK);
    if (prc == DSD_IQ_OK) {
        rc |= expect_u32("v2 metadata_version", replay_cfg.metadata_version, 2);
        rc |= expect_u32("v2 event_count", replay_cfg.event_count, 3);
        rc |= expect_int("v2 contains_retunes", replay_cfg.contains_retunes, 1);
        rc |= expect_u32("v2 capture_retune_count", replay_cfg.capture_retune_count, 1);
        rc |= expect_int("event0 kind", (int)replay_cfg.events[0].kind, (int)DSD_IQ_EVENT_RETUNE);
        rc |= expect_u64("event0 offset", replay_cfg.events[0].byte_offset, 4);
        rc |= expect_u64("event0 center", replay_cfg.events[0].center_frequency_hz, 851500000ULL);
        rc |= expect_int("event1 kind", (int)replay_cfg.events[1].kind, (int)DSD_IQ_EVENT_MUTE);
        rc |= expect_u64("event1 duration", replay_cfg.events[1].duration_bytes, 4);
        rc |= expect_int("event2 kind", (int)replay_cfg.events[2].kind, (int)DSD_IQ_EVENT_RESET);
    }
    dsd_iq_replay_config_clear(&replay_cfg);

    dsd_iq_replay_source* src = NULL;
    DSD_MEMSET(&replay_cfg, 0, sizeof(replay_cfg));
    prc = dsd_iq_replay_open(metadata_path, &replay_cfg, &src, err, sizeof(err));
    rc |= expect_int("v2 replay open", prc, DSD_IQ_OK);
    if (src) {
        dsd_iq_replay_close(src);
    }
    dsd_iq_replay_config_clear(&replay_cfg);
    return rc;
}

static int
test_metadata_reuse_after_explicit_clear(void) {
    int rc = 0;
    char dir[256];
    char err[256] = {0};
    static const char* const files[] = {"events.iq", "events1.iq.json", "events2.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }

    char data_path[512];
    char meta1[512];
    char meta2[512];
    path_join(data_path, sizeof(data_path), dir, "events.iq");
    path_join(meta1, sizeof(meta1), dir, "events1.iq.json");
    path_join(meta2, sizeof(meta2), dir, "events2.iq.json");

    uint8_t bytes[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    rc |= expect_int("write reuse data", write_bytes_file(data_path, bytes, sizeof(bytes)), 0);
    rc |= expect_int("write first reuse metadata",
                     write_v2_metadata_with_events(
                         meta1, "events.iq",
                         "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":2,\"reason\":\"first\"}]", 8, 0),
                     0);
    rc |= expect_int("write second reuse metadata",
                     write_v2_metadata_with_events(
                         meta2, "events.iq",
                         "[{\"kind\":\"MUTE\",\"byte_offset\":4,\"duration_bytes\":4,\"reason\":\"second\"}]", 8, 0),
                     0);
    if (rc != 0) {
        return rc;
    }

    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    int prc = dsd_iq_replay_read_metadata(meta1, &cfg, err, sizeof(err));
    rc |= expect_int("first metadata reuse read", prc, DSD_IQ_OK);
    if (prc == DSD_IQ_OK) {
        rc |= expect_u32("first reuse event_count", cfg.event_count, 1);
        rc |= expect_u64("first reuse duration", cfg.events[0].duration_bytes, 2);
    }

    dsd_iq_replay_config_clear(&cfg);
    prc = dsd_iq_replay_read_metadata(meta2, &cfg, err, sizeof(err));
    rc |= expect_int("second metadata reuse read", prc, DSD_IQ_OK);
    if (prc == DSD_IQ_OK) {
        rc |= expect_u32("second reuse event_count", cfg.event_count, 1);
        rc |= expect_u64("second reuse offset", cfg.events[0].byte_offset, 4);
        rc |= expect_u64("second reuse duration", cfg.events[0].duration_bytes, 4);
    }
    dsd_iq_replay_config_clear(&cfg);

    dsd_iq_replay_source* src = NULL;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_open(meta1, &cfg, &src, err, sizeof(err));
    rc |= expect_int("first open reuse read", prc, DSD_IQ_OK);
    dsd_iq_replay_close(src);
    src = NULL;
    dsd_iq_replay_config_clear(&cfg);
    prc = dsd_iq_replay_open(meta2, &cfg, &src, err, sizeof(err));
    rc |= expect_int("second open reuse read", prc, DSD_IQ_OK);
    if (prc == DSD_IQ_OK) {
        rc |= expect_u32("second open reuse event_count", cfg.event_count, 1);
        rc |= expect_u64("second open reuse duration", cfg.events[0].duration_bytes, 4);
    }
    dsd_iq_replay_close(src);
    dsd_iq_replay_config_clear(&cfg);
    return rc;
}

/* A capture's timeline, its samples and MUTE gaps together, runs at most 30 days: at 1.536 MHz cu8 the 8 data bytes
   (4 samples) and a gap that ends exactly on 30 days replay, as do two gaps, each well inside it, whose sum ends there;
   one sample more, either way, or gaps whose byte count would wrap a 64-bit sum, are refused, so no timeline count,
   decode time or wait can run past what its type holds. The sidecar alone is held to its gaps: the data it declares
   counts only as the file holds it, measured at the open, so a cut capture whose sidecar promised more replays. */
static int
test_replay_timeline_limit(void) {
    int rc = 0;
    char dir[256];
    char err[256] = {0};
    static const char* const files[] = {"span.iq",
                                        "span_ok.iq.json",
                                        "span_long.iq.json",
                                        "span_wrap.iq.json",
                                        "span_two_ok.iq.json",
                                        "span_two_long.iq.json",
                                        "span_cut.iq.json",
                                        NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }
    char data_path[512];
    char metas[6][512];
    static const char* const names[6] = {"span_ok.iq.json",     "span_long.iq.json",     "span_wrap.iq.json",
                                         "span_two_ok.iq.json", "span_two_long.iq.json", "span_cut.iq.json"};
    static const char* const events[6] = {
        "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":7962623999992,\"reason\":\"gap\"}]",
        "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":7962624000000,\"reason\":\"gap\"}]",
        "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":9223372036854775808,\"reason\":\"a\"},"
        "{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":9223372036854775808,\"reason\":\"b\"},"
        "{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":9223372036854775808,\"reason\":\"c\"},"
        "{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":9223372036854775808,\"reason\":\"d\"}]",
        "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":3981312000000,\"reason\":\"a\"},"
        "{\"kind\":\"MUTE\",\"byte_offset\":4,\"duration_bytes\":3981311999992,\"reason\":\"b\"}]",
        "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":3981312000000,\"reason\":\"a\"},"
        "{\"kind\":\"MUTE\",\"byte_offset\":4,\"duration_bytes\":3981311999994,\"reason\":\"b\"}]",
        "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":2,\"reason\":\"gap\"}]",
    };
    /* The cut capture's sidecar declares one sample past 30 days of data; the file holds 4 samples. */
    static const uint64_t declared[6] = {8U, 8U, 8U, 8U, 8U, 7962624000002ULL};
    static const int want_meta[6] = {DSD_IQ_OK, DSD_IQ_OK, DSD_IQ_ERR_INVALID_META, DSD_IQ_OK, DSD_IQ_OK, DSD_IQ_OK};
    static const int want[6] = {DSD_IQ_OK, DSD_IQ_ERR_INVALID_META, DSD_IQ_ERR_INVALID_META,
                                DSD_IQ_OK, DSD_IQ_ERR_INVALID_META, DSD_IQ_OK};
    path_join(data_path, sizeof(data_path), dir, "span.iq");
    uint8_t bytes[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    rc |= expect_int("timeline limit: data", write_bytes_file(data_path, bytes, sizeof(bytes)), 0);
    for (int k = 0; k < 6; k++) {
        path_join(metas[k], sizeof(metas[k]), dir, names[k]);
        rc |= expect_int("timeline limit: metadata",
                         write_v2_metadata_with_events(metas[k], "span.iq", events[k], declared[k], 0), 0);
        dsd_iq_replay_config cfg;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        err[0] = '\0';
        const int prc = dsd_iq_replay_read_metadata(metas[k], &cfg, err, sizeof(err));
        rc |= expect_int(names[k], prc, want_meta[k]);
        if (want_meta[k] != DSD_IQ_OK) {
            rc |= expect_true("timeline limit: the sidecar's refusal says why", strstr(err, "past 30 days") != NULL);
        }
        dsd_iq_replay_config_clear(&cfg);
        dsd_iq_replay_source* src = NULL;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        err[0] = '\0';
        rc |= expect_int(names[k], dsd_iq_replay_open(metas[k], &cfg, &src, err, sizeof(err)), want[k]);
        if (want[k] != DSD_IQ_OK) {
            rc |= expect_true("timeline limit: the open's refusal says why", strstr(err, "past 30 days") != NULL);
        }
        dsd_iq_replay_close(src);
        dsd_iq_replay_config_clear(&cfg);
    }
    return rc;
}

static int
test_metadata_output_is_write_only_on_first_success(void) {
    int rc = 0;
    char dir[256];
    char err[256] = {0};
    static const char* const files[] = {"events.iq", "events.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }

    char data_path[512];
    char meta[512];
    path_join(data_path, sizeof(data_path), dir, "events.iq");
    path_join(meta, sizeof(meta), dir, "events.iq.json");

    uint8_t bytes[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    rc |= expect_int("write write-only data", write_bytes_file(data_path, bytes, sizeof(bytes)), 0);
    rc |= expect_int("write write-only metadata",
                     write_v2_metadata_with_events(
                         meta, "events.iq",
                         "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":2,\"reason\":\"first\"}]", 8, 0),
                     0);
    if (rc != 0) {
        return rc;
    }

    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0xA5, sizeof(cfg));
    int prc = dsd_iq_replay_read_metadata(meta, &cfg, err, sizeof(err));
    rc |= expect_int("metadata read ignores prior output bytes", prc, DSD_IQ_OK);
    if (prc == DSD_IQ_OK) {
        rc |= expect_u32("write-only read event_count", cfg.event_count, 1);
        dsd_iq_replay_config_clear(&cfg);
    }

    dsd_iq_replay_source* src = NULL;
    DSD_MEMSET(&cfg, 0xA5, sizeof(cfg));
    prc = dsd_iq_replay_open(meta, &cfg, &src, err, sizeof(err));
    rc |= expect_int("replay open ignores prior output bytes", prc, DSD_IQ_OK);
    if (src) {
        dsd_iq_replay_close(src);
    }
    if (prc == DSD_IQ_OK) {
        rc |= expect_u32("write-only open event_count", cfg.event_count, 1);
        dsd_iq_replay_config_clear(&cfg);
    }
    return rc;
}

static int
test_missing_field_reports_clear_error(void) {
    int rc = 0;
    char dir[256];
    char err[256];
    static const char* const files[] = {"missing.iq.json", "missing.iq", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }
    char meta[512];
    char data[512];
    path_join(meta, sizeof(meta), dir, "missing.iq.json");
    path_join(data, sizeof(data), dir, "missing.iq");

    uint8_t bytes[2] = {1, 2};
    if (write_bytes_file(data, bytes, sizeof(bytes)) != 0) {
        return 1;
    }

    const char* json_missing = "{\n"
                               "  \"format\": \"dsd-neo-iq\",\n"
                               "  \"version\": 1,\n"
                               "  \"sample_format\": \"cu8\",\n"
                               "  \"iq_order\": \"IQ\",\n"
                               "  \"endianness\": \"none\",\n"
                               "  \"capture_stage\": \"post_mute_pre_widen\",\n"
                               "  \"center_frequency_hz\": 851375000,\n"
                               "  \"capture_center_frequency_hz\": 851759000,\n"
                               "  \"ppm\": 0,\n"
                               "  \"tuner_gain_tenth_db\": 270,\n"
                               "  \"rtl_dsp_bw_khz\": 48,\n"
                               "  \"base_decimation\": 32,\n"
                               "  \"post_downsample\": 1,\n"
                               "  \"demod_rate_hz\": 48000,\n"
                               "  \"offset_tuning_enabled\": false,\n"
                               "  \"fs4_shift_enabled\": true,\n"
                               "  \"combine_rotate_enabled\": true,\n"
                               "  \"muted_bytes_excluded\": true,\n"
                               "  \"contains_retunes\": false,\n"
                               "  \"capture_retune_count\": 0,\n"
                               "  \"source_backend\": \"rtl\",\n"
                               "  \"source_args\": \"dev=0\",\n"
                               "  \"capture_started_utc\": \"2026-04-11T12:34:56Z\",\n"
                               "  \"data_file\": \"missing.iq\",\n"
                               "  \"data_bytes\": 2,\n"
                               "  \"capture_drops\": 0,\n"
                               "  \"capture_drop_blocks\": 0,\n"
                               "  \"input_ring_drops\": 0,\n"
                               "  \"notes\": \"\"\n"
                               "}\n";
    if (write_text_file(meta, json_missing) != 0) {
        return 1;
    }

    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    int prc = dsd_iq_replay_read_metadata(meta, &cfg, err, sizeof(err));
    rc |= expect_int("missing field parse rc", prc, DSD_IQ_ERR_INVALID_META);
    rc |= expect_true("missing field message", strstr(err, "sample_rate_hz") != NULL);
    return rc;
}

static int
test_json_unescape_and_control_rejection(void) {
    int rc = 0;
    char dir[256];
    char err[256];
    static const char* const files[] = {"escaped.iq.json", "bad_control.iq.json", "bad_nul.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }

    /*
     * Use a metadata file beside a nested data file so unescaping and relative
     * path resolution are covered in the same parse. The rejection cases below
     * then prove decoded control bytes cannot reach operational string fields.
     */
    static const char* const sub_files[] = {"test.iq", NULL};
    char subdir[512];
    path_join(subdir, sizeof(subdir), dir, "sub");
    if (mk_temp_subdir(subdir, sub_files) != 0) {
        return 1;
    }

    char meta[512];
    char data[512];
    path_join(meta, sizeof(meta), dir, "escaped.iq.json");
    path_join(data, sizeof(data), subdir, "test.iq");
    uint8_t b[2] = {1, 2};
    if (write_bytes_file(data, b, sizeof(b)) != 0) {
        return 1;
    }

    const char* json_escaped = "{\n"
                               "  \"format\": \"dsd-neo-iq\",\n"
                               "  \"version\": 1,\n"
                               "  \"sample_format\": \"cu8\",\n"
                               "  \"iq_order\": \"IQ\",\n"
                               "  \"endianness\": \"none\",\n"
                               "  \"capture_stage\": \"post_mute_pre_widen\",\n"
                               "  \"sample_rate_hz\": 1536000,\n"
                               "  \"center_frequency_hz\": 851375000,\n"
                               "  \"capture_center_frequency_hz\": 851759000,\n"
                               "  \"ppm\": 0,\n"
                               "  \"tuner_gain_tenth_db\": 270,\n"
                               "  \"rtl_dsp_bw_khz\": 48,\n"
                               "  \"base_decimation\": 32,\n"
                               "  \"post_downsample\": 1,\n"
                               "  \"demod_rate_hz\": 48000,\n"
                               "  \"offset_tuning_enabled\": false,\n"
                               "  \"fs4_shift_enabled\": true,\n"
                               "  \"combine_rotate_enabled\": true,\n"
                               "  \"muted_bytes_excluded\": true,\n"
                               "  \"contains_retunes\": false,\n"
                               "  \"capture_retune_count\": 0,\n"
                               "  \"source_backend\": \"rtl\",\n"
                               "  \"source_args\": \"dev=0\",\n"
                               "  \"capture_started_utc\": \"2026-04-11T12:34:56Z\",\n"
                               "  \"data_file\": \"sub\\/test.iq\",\n"
                               "  \"data_bytes\": 2,\n"
                               "  \"capture_drops\": 0,\n"
                               "  \"capture_drop_blocks\": 0,\n"
                               "  \"input_ring_drops\": 0,\n"
                               "  \"notes\": \"q=\\\" b=\\\\ s=\\/ n=\\n t=\\t u=\\u001f\"\n"
                               "}\n";
    if (write_text_file(meta, json_escaped) != 0) {
        return 1;
    }

    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    int prc = dsd_iq_replay_read_metadata(meta, &cfg, err, sizeof(err));
    rc |= expect_int("escaped metadata parses", prc, DSD_IQ_OK);
    if (prc == DSD_IQ_OK) {
        rc |= expect_true("notes unescaped quote", strstr(cfg.notes, "q=\"") != NULL);
        rc |= expect_true("notes unescaped slash", strstr(cfg.notes, "s=/") != NULL);
        rc |= expect_true("resolved relative data path", path_ends_with_components(cfg.data_path, "sub", "test.iq"));
    }

    char bad1[512];
    path_join(bad1, sizeof(bad1), dir, "bad_control.iq.json");
    const char* bad_control = "{\n"
                              "  \"format\": \"dsd-neo-iq\",\n"
                              "  \"version\": 1,\n"
                              "  \"sample_format\": \"cu8\",\n"
                              "  \"iq_order\": \"IQ\",\n"
                              "  \"endianness\": \"none\",\n"
                              "  \"capture_stage\": \"post_mute_pre_widen\",\n"
                              "  \"sample_rate_hz\": 1536000,\n"
                              "  \"center_frequency_hz\": 851375000,\n"
                              "  \"capture_center_frequency_hz\": 851759000,\n"
                              "  \"ppm\": 0,\n"
                              "  \"tuner_gain_tenth_db\": 270,\n"
                              "  \"rtl_dsp_bw_khz\": 48,\n"
                              "  \"base_decimation\": 32,\n"
                              "  \"post_downsample\": 1,\n"
                              "  \"demod_rate_hz\": 48000,\n"
                              "  \"offset_tuning_enabled\": false,\n"
                              "  \"fs4_shift_enabled\": true,\n"
                              "  \"combine_rotate_enabled\": true,\n"
                              "  \"muted_bytes_excluded\": true,\n"
                              "  \"contains_retunes\": false,\n"
                              "  \"capture_retune_count\": 0,\n"
                              "  \"source_backend\": \"rt\\u0001l\",\n"
                              "  \"source_args\": \"dev=0\",\n"
                              "  \"capture_started_utc\": \"2026-04-11T12:34:56Z\",\n"
                              "  \"data_file\": \"sub/test.iq\",\n"
                              "  \"data_bytes\": 2,\n"
                              "  \"capture_drops\": 0,\n"
                              "  \"capture_drop_blocks\": 0,\n"
                              "  \"input_ring_drops\": 0,\n"
                              "  \"notes\": \"\"\n"
                              "}\n";
    write_text_file(bad1, bad_control);
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_read_metadata(bad1, &cfg, err, sizeof(err));
    rc |= expect_int("operational control-byte reject", prc, DSD_IQ_ERR_INVALID_META);

    // Embedded NULs in paths must be rejected after JSON unescape, not truncated.
    char bad2[512];
    path_join(bad2, sizeof(bad2), dir, "bad_nul.iq.json");
    const char* bad_nul = "{\n"
                          "  \"format\": \"dsd-neo-iq\",\n"
                          "  \"version\": 1,\n"
                          "  \"sample_format\": \"cu8\",\n"
                          "  \"iq_order\": \"IQ\",\n"
                          "  \"endianness\": \"none\",\n"
                          "  \"capture_stage\": \"post_mute_pre_widen\",\n"
                          "  \"sample_rate_hz\": 1536000,\n"
                          "  \"center_frequency_hz\": 851375000,\n"
                          "  \"capture_center_frequency_hz\": 851759000,\n"
                          "  \"ppm\": 0,\n"
                          "  \"tuner_gain_tenth_db\": 270,\n"
                          "  \"rtl_dsp_bw_khz\": 48,\n"
                          "  \"base_decimation\": 32,\n"
                          "  \"post_downsample\": 1,\n"
                          "  \"demod_rate_hz\": 48000,\n"
                          "  \"offset_tuning_enabled\": false,\n"
                          "  \"fs4_shift_enabled\": true,\n"
                          "  \"combine_rotate_enabled\": true,\n"
                          "  \"muted_bytes_excluded\": true,\n"
                          "  \"contains_retunes\": false,\n"
                          "  \"capture_retune_count\": 0,\n"
                          "  \"source_backend\": \"rtl\",\n"
                          "  \"source_args\": \"dev=0\",\n"
                          "  \"capture_started_utc\": \"2026-04-11T12:34:56Z\",\n"
                          "  \"data_file\": \"sub\\u0000/test.iq\",\n"
                          "  \"data_bytes\": 2,\n"
                          "  \"capture_drops\": 0,\n"
                          "  \"capture_drop_blocks\": 0,\n"
                          "  \"input_ring_drops\": 0,\n"
                          "  \"notes\": \"\"\n"
                          "}\n";
    write_text_file(bad2, bad_nul);
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_read_metadata(bad2, &cfg, err, sizeof(err));
    rc |= expect_int("embedded nul reject", prc, DSD_IQ_ERR_INVALID_META);

    return rc;
}

static int
test_invalid_json_shapes_and_number_types(void) {
    int rc = 0;
    char dir[256];
    char err[256];
    static const char* const files[] = {"x.iq", "trunc.iq.json", "nested.iq.json", "float.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }

    /*
     * Metadata rejects syntax errors, nested values where strings are required,
     * and floating-point numbers in integer-only fields. These cases protect the
     * replay loader from silently coercing malformed capture descriptors.
     */
    char data[512];
    path_join(data, sizeof(data), dir, "x.iq");
    uint8_t b[2] = {1, 2};
    write_bytes_file(data, b, sizeof(b));

    char trunc_meta[512];
    path_join(trunc_meta, sizeof(trunc_meta), dir, "trunc.iq.json");
    write_text_file(trunc_meta, "{\"format\":\"dsd-neo-iq\"");
    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    int prc = dsd_iq_replay_read_metadata(trunc_meta, &cfg, err, sizeof(err));
    rc |= expect_int("truncated json reject", prc, DSD_IQ_ERR_INVALID_META);

    char nested_meta[512];
    path_join(nested_meta, sizeof(nested_meta), dir, "nested.iq.json");
    const char* nested_json = "{\n"
                              "  \"format\": \"dsd-neo-iq\",\n"
                              "  \"version\": 1,\n"
                              "  \"sample_format\": \"cu8\",\n"
                              "  \"iq_order\": \"IQ\",\n"
                              "  \"endianness\": \"none\",\n"
                              "  \"capture_stage\": \"post_mute_pre_widen\",\n"
                              "  \"sample_rate_hz\": 1536000,\n"
                              "  \"center_frequency_hz\": 851375000,\n"
                              "  \"capture_center_frequency_hz\": 851759000,\n"
                              "  \"ppm\": 0,\n"
                              "  \"tuner_gain_tenth_db\": 270,\n"
                              "  \"rtl_dsp_bw_khz\": 48,\n"
                              "  \"base_decimation\": 32,\n"
                              "  \"post_downsample\": 1,\n"
                              "  \"demod_rate_hz\": 48000,\n"
                              "  \"offset_tuning_enabled\": false,\n"
                              "  \"fs4_shift_enabled\": true,\n"
                              "  \"combine_rotate_enabled\": true,\n"
                              "  \"muted_bytes_excluded\": true,\n"
                              "  \"contains_retunes\": false,\n"
                              "  \"capture_retune_count\": 0,\n"
                              "  \"source_backend\": {\"nested\": true},\n"
                              "  \"source_args\": \"dev=0\",\n"
                              "  \"capture_started_utc\": \"2026-04-11T12:34:56Z\",\n"
                              "  \"data_file\": \"x.iq\",\n"
                              "  \"data_bytes\": 2,\n"
                              "  \"capture_drops\": 0,\n"
                              "  \"capture_drop_blocks\": 0,\n"
                              "  \"input_ring_drops\": 0,\n"
                              "  \"notes\": \"\"\n"
                              "}\n";
    write_text_file(nested_meta, nested_json);
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_read_metadata(nested_meta, &cfg, err, sizeof(err));
    rc |= expect_int("nested object reject", prc, DSD_IQ_ERR_INVALID_META);

    char float_meta[512];
    path_join(float_meta, sizeof(float_meta), dir, "float.iq.json");
    const char* float_json = "{\n"
                             "  \"format\": \"dsd-neo-iq\",\n"
                             "  \"version\": 1.5,\n"
                             "  \"sample_format\": \"cu8\",\n"
                             "  \"iq_order\": \"IQ\",\n"
                             "  \"endianness\": \"none\",\n"
                             "  \"capture_stage\": \"post_mute_pre_widen\",\n"
                             "  \"sample_rate_hz\": 1536000,\n"
                             "  \"center_frequency_hz\": 851375000,\n"
                             "  \"capture_center_frequency_hz\": 851759000,\n"
                             "  \"ppm\": 0,\n"
                             "  \"tuner_gain_tenth_db\": 270,\n"
                             "  \"rtl_dsp_bw_khz\": 48,\n"
                             "  \"base_decimation\": 32,\n"
                             "  \"post_downsample\": 1,\n"
                             "  \"demod_rate_hz\": 48000,\n"
                             "  \"offset_tuning_enabled\": false,\n"
                             "  \"fs4_shift_enabled\": true,\n"
                             "  \"combine_rotate_enabled\": true,\n"
                             "  \"muted_bytes_excluded\": true,\n"
                             "  \"contains_retunes\": false,\n"
                             "  \"capture_retune_count\": 0,\n"
                             "  \"source_backend\": \"rtl\",\n"
                             "  \"source_args\": \"dev=0\",\n"
                             "  \"capture_started_utc\": \"2026-04-11T12:34:56Z\",\n"
                             "  \"data_file\": \"x.iq\",\n"
                             "  \"data_bytes\": 2,\n"
                             "  \"capture_drops\": 0,\n"
                             "  \"capture_drop_blocks\": 0,\n"
                             "  \"input_ring_drops\": 0,\n"
                             "  \"notes\": \"\"\n"
                             "}\n";
    write_text_file(float_meta, float_json);
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_read_metadata(float_meta, &cfg, err, sizeof(err));
    rc |= expect_int("non-integer field reject", prc, DSD_IQ_ERR_INVALID_META);

    return rc;
}

static int
test_event_timeline_validation(void) {
    int rc = 0;
    char dir[256];
    char err[256];
    static const char* const files[] = {"events_bad.iq",
                                        "unknown_kind.iq.json",
                                        "missing_duration.iq.json",
                                        "negative_duration.iq.json",
                                        "negative_offset.iq.json",
                                        "unsorted_offsets.iq.json",
                                        "offset_past_eof.iq.json",
                                        "events_on_v1.iq.json",
                                        "events_then_bad_field.iq.json",
                                        "retuned_v1.iq.json",
                                        "retuned_mute_only.iq.json",
                                        "retuned_retune_only.iq.json",
                                        "retune_flag_false.iq.json",
                                        "retuned_count_mismatch.iq.json",
                                        NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }

    /*
     * Event metadata is parsed before replay open, so this test separates schema
     * validation from replay compatibility checks. Invalid timelines reject at
     * metadata load time; retune summaries reject later when replay is opened.
     */
    char data[512];
    path_join(data, sizeof(data), dir, "events_bad.iq");
    uint8_t bytes[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    write_bytes_file(data, bytes, sizeof(bytes));

    struct {
        const char* name;
        const char* events_json;
        uint64_t data_bytes;
        int want;
    } cases[] = {
        {"unknown_kind", "[{\"kind\":\"BOGUS\",\"byte_offset\":2,\"reason\":\"x\"}]", 8, DSD_IQ_ERR_INVALID_META},
        {"missing_duration", "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"reason\":\"x\"}]", 8, DSD_IQ_ERR_INVALID_META},
        {"negative_duration", "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":-2,\"reason\":\"x\"}]", 8,
         DSD_IQ_ERR_INVALID_META},
        {"negative_offset", "[{\"kind\":\"MUTE\",\"byte_offset\":-2,\"duration_bytes\":2,\"reason\":\"x\"}]", 8,
         DSD_IQ_ERR_INVALID_META},
        {"unsorted_offsets",
         "[{\"kind\":\"MUTE\",\"byte_offset\":4,\"duration_bytes\":2,\"reason\":\"x\"},"
         "{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":2,\"reason\":\"x\"}]",
         8, DSD_IQ_ERR_INVALID_META},
        {"offset_past_eof", "[{\"kind\":\"MUTE\",\"byte_offset\":10,\"duration_bytes\":2,\"reason\":\"x\"}]", 8,
         DSD_IQ_ERR_INVALID_META},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char meta[512];
        char file_name[64];
        DSD_SNPRINTF(file_name, sizeof(file_name), "%s.iq.json", cases[i].name);
        path_join(meta, sizeof(meta), dir, file_name);
        if (write_v2_metadata_with_events(meta, "events_bad.iq", cases[i].events_json, cases[i].data_bytes, 0) != 0) {
            return 1;
        }
        dsd_iq_replay_config cfg;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        int prc = dsd_iq_replay_read_metadata(meta, &cfg, err, sizeof(err));
        rc |= expect_int(cases[i].name, prc, cases[i].want);
        dsd_iq_replay_config_clear(&cfg);
    }

    // Version 1 files cannot opt into event arrays after a successful parse.
    {
        char meta[512];
        path_join(meta, sizeof(meta), dir, "events_on_v1.iq.json");
        if (write_metadata_with_events_version(
                meta, "events_bad.iq", "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":2,\"reason\":\"x\"}]",
                8, 0, 1U)
            != 0) {
            return 1;
        }
        dsd_iq_replay_config cfg;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        int prc = dsd_iq_replay_read_metadata(meta, &cfg, err, sizeof(err));
        rc |= expect_int("v1 events rejected after parse", prc, DSD_IQ_ERR_UNSUPPORTED_VER);
        dsd_iq_replay_config_clear(&cfg);
    }

    {
        char meta[512];
        char json[8192];
        path_join(meta, sizeof(meta), dir, "events_then_bad_field.iq.json");
        DSD_SNPRINTF(json, sizeof(json),
                     "{\n"
                     "  \"format\": \"dsd-neo-iq\",\n"
                     "  \"version\": 2,\n"
                     "  \"sample_format\": \"cu8\",\n"
                     "  \"iq_order\": \"IQ\",\n"
                     "  \"endianness\": \"none\",\n"
                     "  \"capture_stage\": \"post_mute_pre_widen\",\n"
                     "  \"sample_rate_hz\": 1536000,\n"
                     "  \"center_frequency_hz\": 851375000,\n"
                     "  \"capture_center_frequency_hz\": 851759000,\n"
                     "  \"ppm\": 0,\n"
                     "  \"tuner_gain_tenth_db\": 270,\n"
                     "  \"rtl_dsp_bw_khz\": 48,\n"
                     "  \"base_decimation\": 32,\n"
                     "  \"post_downsample\": 1,\n"
                     "  \"demod_rate_hz\": 48000,\n"
                     "  \"offset_tuning_enabled\": false,\n"
                     "  \"fs4_shift_enabled\": true,\n"
                     "  \"combine_rotate_enabled\": true,\n"
                     "  \"muted_bytes_excluded\": true,\n"
                     "  \"contains_retunes\": false,\n"
                     "  \"capture_retune_count\": 0,\n"
                     "  \"source_backend\": \"rtl\",\n"
                     "  \"source_args\": \"dev=0\",\n"
                     "  \"capture_started_utc\": \"2026-04-11T12:34:56Z\",\n"
                     "  \"data_file\": \"events_bad.iq\",\n"
                     "  \"data_bytes\": 8,\n"
                     "  \"capture_drops\": 0,\n"
                     "  \"capture_drop_blocks\": 0,\n"
                     "  \"input_ring_drops\": 0,\n"
                     "  \"notes\": \"\",\n"
                     "  \"events\": [{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":2,\"reason\":\"x\"}],\n"
                     "  \"sample_rate_hz\": \"bad\"\n"
                     "}\n");
        if (write_text_file(meta, json) != 0) {
            return 1;
        }
        dsd_iq_replay_config cfg;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        int prc = dsd_iq_replay_read_metadata(meta, &cfg, err, sizeof(err));
        rc |= expect_int("events parsed before malformed field", prc, DSD_IQ_ERR_INVALID_META);
        dsd_iq_replay_config_clear(&cfg);
    }

    char retuned_v1[512];
    path_join(retuned_v1, sizeof(retuned_v1), dir, "retuned_v1.iq.json");
    write_valid_metadata(retuned_v1, "events_bad.iq", "cu8", "none", "post_mute_pre_widen", 1536000, 32, 1, 48000, 1,
                         8);
    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    int prc = dsd_iq_replay_read_metadata(retuned_v1, &cfg, err, sizeof(err));
    rc |= expect_int("retuned v1 metadata-only read allowed", prc, DSD_IQ_OK);
    if (prc == DSD_IQ_OK) {
        rc |= expect_int("retuned v1 metadata contains retunes", cfg.contains_retunes, 1);
        rc |= expect_u32("retuned v1 metadata event_count", cfg.event_count, 0);
    }
    dsd_iq_replay_config_clear(&cfg);
    dsd_iq_replay_source* src = NULL;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_open(retuned_v1, &cfg, &src, err, sizeof(err));
    rc |= expect_int("retuned v1 replay open rejected", prc, DSD_IQ_ERR_RETUNE_REJECT);
    rc |= expect_true("retuned v1 rejected source null", src == NULL);
    close_refused_source(&src);
    dsd_iq_replay_config_clear(&cfg);

    // Replay open rejects retune-bearing captures even when metadata reads cleanly.
    char retuned_mute_only[512];
    path_join(retuned_mute_only, sizeof(retuned_mute_only), dir, "retuned_mute_only.iq.json");
    if (write_v2_metadata_with_events(retuned_mute_only, "events_bad.iq",
                                      "[{\"kind\":\"MUTE\",\"byte_offset\":2,\"duration_bytes\":2,\"reason\":\"x\"}]",
                                      8, 1)
        != 0) {
        return 1;
    }
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_read_metadata(retuned_mute_only, &cfg, err, sizeof(err));
    rc |= expect_int("retuned mute-only metadata read allowed", prc, DSD_IQ_OK);
    dsd_iq_replay_config_clear(&cfg);
    src = NULL;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_open(retuned_mute_only, &cfg, &src, err, sizeof(err));
    rc |= expect_int("retuned mute-only replay open rejected", prc, DSD_IQ_ERR_RETUNE_REJECT);
    rc |= expect_true("retuned mute-only rejected source null", src == NULL);
    close_refused_source(&src);
    dsd_iq_replay_config_clear(&cfg);

    char retuned_retune_only[512];
    path_join(retuned_retune_only, sizeof(retuned_retune_only), dir, "retuned_retune_only.iq.json");
    if (write_v2_metadata_with_events(
            retuned_retune_only, "events_bad.iq",
            "[{\"kind\":\"RETUNE\",\"byte_offset\":2,\"center_frequency_hz\":851500000,"
            "\"capture_center_frequency_hz\":851884000,\"sample_rate_hz\":1536000,\"reason\":\"frequency\"}]",
            8, 1)
        != 0) {
        return 1;
    }
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_read_metadata(retuned_retune_only, &cfg, err, sizeof(err));
    rc |= expect_int("retuned retune-only metadata read allowed", prc, DSD_IQ_OK);
    dsd_iq_replay_config_clear(&cfg);
    src = NULL;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_open(retuned_retune_only, &cfg, &src, err, sizeof(err));
    rc |= expect_int("retuned retune-only replay open rejected", prc, DSD_IQ_ERR_RETUNE_REJECT);
    rc |= expect_true("retuned retune-only rejected source null", src == NULL);
    close_refused_source(&src);
    dsd_iq_replay_config_clear(&cfg);

    char retune_flag_false[512];
    path_join(retune_flag_false, sizeof(retune_flag_false), dir, "retune_flag_false.iq.json");
    if (write_v2_metadata_with_events(
            retune_flag_false, "events_bad.iq",
            "[{\"kind\":\"RETUNE\",\"byte_offset\":2,\"center_frequency_hz\":851500000,"
            "\"capture_center_frequency_hz\":851884000,\"sample_rate_hz\":1536000,\"reason\":\"frequency\"}]",
            8, 0)
        != 0) {
        return 1;
    }
    src = NULL;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_open(retune_flag_false, &cfg, &src, err, sizeof(err));
    rc |= expect_int("retune with false summary replay open rejected", prc, DSD_IQ_ERR_RETUNE_REJECT);
    rc |= expect_true("retune with false summary source null", src == NULL);
    close_refused_source(&src);
    dsd_iq_replay_config_clear(&cfg);

    char retuned_count_mismatch[512];
    path_join(retuned_count_mismatch, sizeof(retuned_count_mismatch), dir, "retuned_count_mismatch.iq.json");
    if (write_v2_metadata_with_events(
            retuned_count_mismatch, "events_bad.iq",
            "[{\"kind\":\"RETUNE\",\"byte_offset\":2,\"center_frequency_hz\":851500000,"
            "\"capture_center_frequency_hz\":851884000,\"sample_rate_hz\":1536000,\"reason\":\"frequency\"},"
            "{\"kind\":\"RESET\",\"byte_offset\":2,\"center_frequency_hz\":851500000,"
            "\"capture_center_frequency_hz\":851884000,\"sample_rate_hz\":1536000,\"reason\":\"frequency\"},"
            "{\"kind\":\"RETUNE\",\"byte_offset\":4,\"center_frequency_hz\":851600000,"
            "\"capture_center_frequency_hz\":851984000,\"sample_rate_hz\":1536000,\"reason\":\"frequency\"},"
            "{\"kind\":\"RESET\",\"byte_offset\":4,\"center_frequency_hz\":851600000,"
            "\"capture_center_frequency_hz\":851984000,\"sample_rate_hz\":1536000,\"reason\":\"frequency\"}]",
            8, 1)
        != 0) {
        return 1;
    }
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_open(retuned_count_mismatch, &cfg, &src, err, sizeof(err));
    rc |= expect_int("retuned count mismatch replay open rejected", prc, DSD_IQ_ERR_RETUNE_REJECT);
    rc |= expect_true("retuned count mismatch source null", src == NULL);
    close_refused_source(&src);
    dsd_iq_replay_config_clear(&cfg);
    return rc;
}

static int
test_rate_chain_validation(void) {
    int rc = 0;
    char dir[256];
    char err[256];
    static const char* const files[] = {
        "r.iq", "rate1.iq.json", "rate2.iq.json", "rate3.iq.json", "rate4.iq.json", "rate5.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }

    char data[512];
    path_join(data, sizeof(data), dir, "r.iq");
    uint8_t b[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    write_bytes_file(data, b, sizeof(b));

    char m1[512];
    char m2[512];
    char m3[512];
    char m4[512];
    char m5[512];
    path_join(m1, sizeof(m1), dir, "rate1.iq.json");
    path_join(m2, sizeof(m2), dir, "rate2.iq.json");
    path_join(m3, sizeof(m3), dir, "rate3.iq.json");
    path_join(m4, sizeof(m4), dir, "rate4.iq.json");
    path_join(m5, sizeof(m5), dir, "rate5.iq.json");

    write_valid_metadata(m1, "r.iq", "cu8", "none", "post_mute_pre_widen", 1536000, 3, 1, 512000, 0, 8);
    write_valid_metadata(m2, "r.iq", "cu8", "none", "post_mute_pre_widen", 1536000, 32, 0, 0, 0, 8);
    write_valid_metadata(m3, "r.iq", "cu8", "none", "post_mute_pre_widen", 1536000, 32, 1, 12345, 0, 8);
    /* 2048 needs 11 half-band passes; demod_state only carries history for 10. */
    write_valid_metadata(m4, "r.iq", "cu8", "none", "post_mute_pre_widen", 98304000, 2048, 1, 48000, 0, 8);
    /* The largest decimation the cascade can actually run must still load. */
    write_valid_metadata(m5, "r.iq", "cu8", "none", "post_mute_pre_widen", 49152000, 1024, 1, 48000, 0, 8);

    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    int prc = dsd_iq_replay_read_metadata(m1, &cfg, err, sizeof(err));
    rc |= expect_int("non-power-two base_decimation", prc, DSD_IQ_ERR_RATE_CHAIN);
    prc = dsd_iq_replay_read_metadata(m2, &cfg, err, sizeof(err));
    rc |= expect_int("zero post_downsample", prc, DSD_IQ_ERR_RATE_CHAIN);
    prc = dsd_iq_replay_read_metadata(m3, &cfg, err, sizeof(err));
    rc |= expect_int("demod mismatch", prc, DSD_IQ_ERR_RATE_CHAIN);
    prc = dsd_iq_replay_read_metadata(m4, &cfg, err, sizeof(err));
    rc |= expect_int("oversized base_decimation", prc, DSD_IQ_ERR_RATE_CHAIN);
    prc = dsd_iq_replay_read_metadata(m5, &cfg, err, sizeof(err));
    rc |= expect_int("maximum base_decimation accepted", prc, DSD_IQ_OK);
    return rc;
}

static int
test_relative_data_resolution_info_and_open_validation(void) {
    int rc = 0;
    char dir[256];
    char err[256];
    static const char* const files[] = {NULL}; /* everything this test writes is in the meta subdirectory */
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }

    /*
     * Relative data paths are resolved from the metadata directory, then reused
     * by the info printer and replay opener. Later cases keep the path valid but
     * vary byte counts and retune flags to exercise open-time rejection paths.
     */
    static const char* const meta_files[] = {
        "capture.iq",   "capture.iq.json",   "truncated_events.iq", "truncated_events.iq.json",
        "bad_align.iq", "bad_align.iq.json", "retune.iq.json",      NULL};
    char subdir[512];
    path_join(subdir, sizeof(subdir), dir, "meta");
    if (mk_temp_subdir(subdir, meta_files) != 0) {
        return 1;
    }

    char meta[512];
    char data[512];
    path_join(meta, sizeof(meta), subdir, "capture.iq.json");
    path_join(data, sizeof(data), subdir, "capture.iq");
    uint8_t buf[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    write_bytes_file(data, buf, sizeof(buf));
    write_valid_metadata(meta, "capture.iq", "cu8", "none", "post_mute_pre_widen", 1536000, 32, 1, 48000, 0, 12);

    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    int prc = dsd_iq_replay_read_metadata(meta, &cfg, err, sizeof(err));
    rc |= expect_int("relative data path parse", prc, DSD_IQ_OK);
    if (prc == DSD_IQ_OK) {
        rc |= expect_true("relative data path resolved under metadata dir", strcmp(cfg.data_path, data) == 0);
    }

    FILE* out = tmpfile();
    FILE* warn = tmpfile();
    if (!out || !warn) {
        if (out) {
            fclose(out);
        }
        if (warn) {
            fclose(warn);
        }
        return 1;
    }
    rc |= expect_int("info print", dsd_iq_info_print(&cfg, meta, 10, out, warn), DSD_IQ_OK);
    fflush(out);
    fseek(out, 0, SEEK_SET);
    char out_buf[4096];
    size_t out_n = fread(out_buf, 1, sizeof(out_buf) - 1, out);
    out_buf[out_n] = '\0';
    rc |= expect_true("info has header", strstr(out_buf, "IQ Capture Info:") != NULL);
    rc |= expect_true("info has replay compatibility", strstr(out_buf, "Replay compatible:") != NULL);

    // Warnings are written to the warning stream while the info output remains usable.
    fflush(warn);
    fseek(warn, 0, SEEK_SET);
    char warn_buf[1024];
    size_t warn_n = fread(warn_buf, 1, sizeof(warn_buf) - 1, warn);
    warn_buf[warn_n] = '\0';
    rc |= expect_true("info mismatch warning present", strstr(warn_buf, "metadata data_bytes") != NULL);
    fclose(out);
    fclose(warn);

    char truncated_meta[512];
    char truncated_data[512];
    path_join(truncated_meta, sizeof(truncated_meta), subdir, "truncated_events.iq.json");
    path_join(truncated_data, sizeof(truncated_data), subdir, "truncated_events.iq");
    uint8_t truncated_bytes[4] = {0, 1, 2, 3};
    write_bytes_file(truncated_data, truncated_bytes, sizeof(truncated_bytes));
    if (write_v2_metadata_with_events(truncated_meta, "truncated_events.iq",
                                      "[{\"kind\":\"MUTE\",\"byte_offset\":6,\"duration_bytes\":2,\"reason\":\"x\"}]",
                                      10, 0)
        != 0) {
        return 1;
    }
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_read_metadata(truncated_meta, &cfg, err, sizeof(err));
    rc |= expect_int("truncated event metadata read", prc, DSD_IQ_OK);
    out = tmpfile();
    warn = tmpfile();
    if (!out || !warn) {
        if (out) {
            fclose(out);
        }
        if (warn) {
            fclose(warn);
        }
        dsd_iq_replay_config_clear(&cfg);
        return 1;
    }
    rc |= expect_int("truncated event info print", dsd_iq_info_print(&cfg, truncated_meta, 4, out, warn), DSD_IQ_OK);
    fflush(out);
    fseek(out, 0, SEEK_SET);
    out_n = fread(out_buf, 1, sizeof(out_buf) - 1, out);
    out_buf[out_n] = '\0';
    rc |= expect_true("truncated event info not replay compatible", strstr(out_buf, "Replay compatible:   no") != NULL);
    fclose(out);
    fclose(warn);
    dsd_iq_replay_config_clear(&cfg);

    char bad_meta[512];
    char bad_data[512];
    path_join(bad_meta, sizeof(bad_meta), subdir, "bad_align.iq.json");
    path_join(bad_data, sizeof(bad_data), subdir, "bad_align.iq");
    uint8_t one[1] = {7};
    write_bytes_file(bad_data, one, sizeof(one));
    write_valid_metadata(bad_meta, "bad_align.iq", "cu8", "none", "post_mute_pre_widen", 1536000, 32, 1, 48000, 0, 1);
    dsd_iq_replay_source* src = NULL;
    prc = dsd_iq_replay_open(bad_meta, &cfg, &src, err, sizeof(err));
    rc |= expect_int("open rejects zero effective bytes", prc, DSD_IQ_ERR_ALIGNMENT);
    rc |= expect_true("source not created on failure", src == NULL);
    close_refused_source(&src);
    dsd_iq_replay_config_clear(&cfg);

    char retune_meta[512];
    path_join(retune_meta, sizeof(retune_meta), subdir, "retune.iq.json");
    write_valid_metadata(retune_meta, "capture.iq", "cu8", "none", "post_mute_pre_widen", 1536000, 32, 1, 48000, 1, 10);
    prc = dsd_iq_replay_open(retune_meta, &cfg, &src, err, sizeof(err));
    rc |= expect_int("open rejects contains_retunes", prc, DSD_IQ_ERR_RETUNE_REJECT);
    close_refused_source(&src);
    dsd_iq_replay_config_clear(&cfg);

    return rc;
}

static int
test_replay_read_partial_eof_and_rewind(void) {
    int rc = 0;
    char dir[256];
    char err[256];
    static const char* const files[] = {"read.iq.json", "read.iq", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }

    char meta[512];
    char data[512];
    path_join(meta, sizeof(meta), dir, "read.iq.json");
    path_join(data, sizeof(data), dir, "read.iq");
    uint8_t payload[6] = {10, 11, 12, 13, 14, 15};
    if (write_bytes_file(data, payload, sizeof(payload)) != 0) {
        return 1;
    }
    if (write_valid_metadata(meta, "read.iq", "cu8", "none", "post_mute_pre_widen", 1536000, 32, 1, 48000, 0,
                             sizeof(payload))
        != 0) {
        return 1;
    }

    dsd_iq_replay_config cfg;
    dsd_iq_replay_source* src = NULL;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    int prc = dsd_iq_replay_open(meta, &cfg, &src, err, sizeof(err));
    rc |= expect_int("replay read open", prc, DSD_IQ_OK);
    rc |= expect_true("replay read source", src != NULL);
    if (prc != DSD_IQ_OK || src == NULL) {
        dsd_iq_replay_config_clear(&cfg);
        return rc;
    }

    uint8_t buf[8];
    size_t got = 99U;
    DSD_MEMSET(buf, 0xA5, sizeof(buf));
    rc |= expect_int("replay read first chunk", dsd_iq_replay_read(src, buf, 4U, &got), DSD_IQ_OK);
    rc |= expect_u64("replay read first size", got, 4U);
    rc |= expect_true("replay read first bytes", memcmp(buf, payload, 4U) == 0);

    DSD_MEMSET(buf, 0xA5, sizeof(buf));
    got = 99U;
    rc |= expect_int("replay read short final chunk", dsd_iq_replay_read(src, buf, 4U, &got), DSD_IQ_OK);
    rc |= expect_u64("replay read final size", got, 2U);
    rc |= expect_true("replay read final bytes", memcmp(buf, payload + 4U, 2U) == 0);
    rc |= expect_int("replay read final tail untouched", buf[2], 0xA5);

    DSD_MEMSET(buf, 0x5A, sizeof(buf));
    got = 99U;
    rc |= expect_int("replay read eof", dsd_iq_replay_read(src, buf, sizeof(buf), &got), DSD_IQ_OK);
    rc |= expect_u64("replay read eof size", got, 0U);
    rc |= expect_int("replay read eof untouched", buf[0], 0x5A);
    got = 99U;
    rc |= expect_int("replay read repeated eof", dsd_iq_replay_read(src, buf, sizeof(buf), &got), DSD_IQ_OK);
    rc |= expect_u64("replay read repeated eof size", got, 0U);

    rc |= expect_int("replay rewind", dsd_iq_replay_rewind(src), DSD_IQ_OK);
    DSD_MEMSET(buf, 0, sizeof(buf));
    got = 0U;
    rc |= expect_int("replay read after rewind", dsd_iq_replay_read(src, buf, sizeof(buf), &got), DSD_IQ_OK);
    rc |= expect_u64("replay read after rewind size", got, sizeof(payload));
    rc |= expect_true("replay read after rewind bytes", memcmp(buf, payload, sizeof(payload)) == 0);

    got = 99U;
    rc |= expect_int("replay read zero max", dsd_iq_replay_read(src, buf, 0U, &got), DSD_IQ_OK);
    rc |= expect_u64("replay read zero max size", got, 0U);
    rc |=
        expect_int("replay read null source", dsd_iq_replay_read(NULL, buf, sizeof(buf), &got), DSD_IQ_ERR_INVALID_ARG);
    rc |= expect_int("replay rewind null", dsd_iq_replay_rewind(NULL), DSD_IQ_ERR_INVALID_ARG);

    dsd_iq_replay_close(src);
    dsd_iq_replay_config_clear(&cfg);
    return rc;
}

enum { kReplayReadChunk = 65536 }; /* this test's reads */

/* Issue #572: the replay source knows from its open how many bytes the capture holds. A data file cut short after the
 * open (truncated while it replays) runs out before them, and the read that finds nothing more is an I/O error, not
 * the capture's end: the bytes still there are read first, then reads fail. A sidecar whose data_bytes is 0 (an
 * interrupted capture, replayed as the file was at its open) reads to that end with no error. */
static int
test_replay_read_of_a_data_file_cut_short(void) {
    static const char* const files[] = {"cut.iq", "cut.iq.json", "whole.iq", "whole.iq.json", NULL};
    static uint8_t payload[3 * kReplayReadChunk];
    static uint8_t buf[kReplayReadChunk];
    int rc = 0;
    char dir[256];
    char err[256];
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }
    for (size_t i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)((i * 31U) & 0xFFU);
    }

    char meta[512];
    char data[512];
    path_join(meta, sizeof(meta), dir, "cut.iq.json");
    path_join(data, sizeof(data), dir, "cut.iq");
    if (write_bytes_file(data, payload, sizeof(payload)) != 0
        || write_valid_metadata(meta, "cut.iq", "cu8", "none", "post_mute_pre_widen", 1536000, 32, 1, 48000, 0,
                                sizeof(payload))
               != 0) {
        return 1;
    }
    dsd_iq_replay_config cfg;
    dsd_iq_replay_source* src = NULL;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    int prc = dsd_iq_replay_open(meta, &cfg, &src, err, sizeof(err));
    rc |= expect_int("cut data file: open", prc, DSD_IQ_OK);
    if (prc != DSD_IQ_OK || !src) {
        dsd_iq_replay_config_clear(&cfg);
        return 1;
    }
    size_t got = 99U;
    rc |= expect_int("cut data file: first chunk", dsd_iq_replay_read(src, buf, sizeof(buf), &got), DSD_IQ_OK);
    rc |= expect_u64("cut data file: first chunk size", got, kReplayReadChunk);
    rc |= expect_true("cut data file: first chunk bytes", memcmp(buf, payload, kReplayReadChunk) == 0);

    /* Cut the file 1000 bytes into the second chunk, under the open source. */
    rc |= expect_int("cut data file: cut", write_bytes_file(data, payload, kReplayReadChunk + 1000U), 0);
    got = 99U;
    rc |= expect_int("cut data file: the bytes left", dsd_iq_replay_read(src, buf, sizeof(buf), &got), DSD_IQ_OK);
    rc |= expect_u64("cut data file: the bytes left, size", got, 1000U);
    rc |= expect_true("cut data file: the bytes left, bytes", memcmp(buf, payload + kReplayReadChunk, 1000U) == 0);
    got = 99U;
    rc |= expect_int("cut data file: the read past the cut fails", dsd_iq_replay_read(src, buf, sizeof(buf), &got),
                     DSD_IQ_ERR_IO);
    rc |= expect_u64("cut data file: the failed read's size", got, 0U);
    got = 99U;
    rc |= expect_int("cut data file: the next read fails too", dsd_iq_replay_read(src, buf, sizeof(buf), &got),
                     DSD_IQ_ERR_IO);
    dsd_iq_replay_close(src);
    src = NULL;
    dsd_iq_replay_config_clear(&cfg);

    /* data_bytes 0: the file's size at the open, rounded down to a whole sample, is the capture. */
    path_join(meta, sizeof(meta), dir, "whole.iq.json");
    path_join(data, sizeof(data), dir, "whole.iq");
    if (write_bytes_file(data, payload, kReplayReadChunk + 1001U) != 0
        || write_valid_metadata(meta, "whole.iq", "cu8", "none", "post_mute_pre_widen", 1536000, 32, 1, 48000, 0, 0U)
               != 0) {
        return 1;
    }
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    prc = dsd_iq_replay_open(meta, &cfg, &src, err, sizeof(err));
    rc |= expect_int("data_bytes 0: open", prc, DSD_IQ_OK);
    if (prc != DSD_IQ_OK || !src) {
        dsd_iq_replay_config_clear(&cfg);
        return 1;
    }
    got = 99U;
    rc |= expect_int("data_bytes 0: first chunk", dsd_iq_replay_read(src, buf, sizeof(buf), &got), DSD_IQ_OK);
    rc |= expect_u64("data_bytes 0: first chunk size", got, kReplayReadChunk);
    got = 99U;
    rc |= expect_int("data_bytes 0: the rest", dsd_iq_replay_read(src, buf, sizeof(buf), &got), DSD_IQ_OK);
    rc |= expect_u64("data_bytes 0: the rest, whole samples", got, 1000U);
    got = 99U;
    rc |= expect_int("data_bytes 0: the end", dsd_iq_replay_read(src, buf, sizeof(buf), &got), DSD_IQ_OK);
    rc |= expect_u64("data_bytes 0: the end's size", got, 0U);
    dsd_iq_replay_close(src);
    dsd_iq_replay_config_clear(&cfg);
    return rc;
}

/* One sidecar of test_replay_open_refuses_formats_it_cannot_convert(). */
typedef struct {
    const char* metadata_file;
    const char* sample_format;
    const char* endianness;
    const char* capture_stage;
    int want_rc;
    const char* named[2]; /* what a refusal's error names */
} replay_format_case;

/* Issue #572: replay converts cu8 at either capture stage, cf32 only as the driver delivered it, before the input
 * ring, and cs16 only at the cu8 stage (replay_convert_block_to_f32() in rtl_device.cpp). The open refuses any other
 * format and stage, naming them, where it used to open a capture whose every chunk the reader then dropped. --iq-info
 * still describes such a capture, and reports it as not replay compatible. */
/* Issue #741: the replay reader's chunks are one live transfer (dsd_iq_replay_chunk_bytes()), smaller than a stdio
 * buffer at a low capture rate, and musl reads ahead of every request. Reads smaller than any stdio buffer, with the
 * file cut inside what one would hold ahead, still get only the bytes the file has left: the source reads unbuffered. */
static int
test_replay_small_reads_of_a_data_file_cut_short(void) {
    static const char* const files[] = {"small.iq", "small.iq.json", NULL};
    static uint8_t payload[3 * kReplayReadChunk];
    uint8_t buf[1000];
    int rc = 0;
    char dir[256];
    char err[256];
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }
    for (size_t i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)((i * 31U) & 0xFFU);
    }

    char meta[512];
    char data[512];
    path_join(meta, sizeof(meta), dir, "small.iq.json");
    path_join(data, sizeof(data), dir, "small.iq");
    if (write_bytes_file(data, payload, sizeof(payload)) != 0
        || write_valid_metadata(meta, "small.iq", "cu8", "none", "post_mute_pre_widen", 1536000, 32, 1, 48000, 0,
                                sizeof(payload))
               != 0) {
        return 1;
    }
    dsd_iq_replay_config cfg;
    dsd_iq_replay_source* src = NULL;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    int prc = dsd_iq_replay_open(meta, &cfg, &src, err, sizeof(err));
    rc |= expect_int("small reads: open", prc, DSD_IQ_OK);
    if (prc != DSD_IQ_OK || !src) {
        dsd_iq_replay_config_clear(&cfg);
        return 1;
    }
    size_t got = 99U;
    rc |= expect_int("small reads: first read", dsd_iq_replay_read(src, buf, sizeof(buf), &got), DSD_IQ_OK);
    rc |= expect_u64("small reads: first read size", got, sizeof(buf));
    rc |= expect_true("small reads: first read bytes", memcmp(buf, payload, sizeof(buf)) == 0);

    /* Cut the file 500 bytes into the second read, under the open source. */
    rc |= expect_int("small reads: cut", write_bytes_file(data, payload, sizeof(buf) + 500U), 0);
    got = 99U;
    rc |= expect_int("small reads: the bytes left", dsd_iq_replay_read(src, buf, sizeof(buf), &got), DSD_IQ_OK);
    rc |= expect_u64("small reads: the bytes left, size", got, 500U);
    rc |= expect_true("small reads: the bytes left, bytes", memcmp(buf, payload + sizeof(buf), 500U) == 0);
    got = 99U;
    rc |=
        expect_int("small reads: the next read fails", dsd_iq_replay_read(src, buf, sizeof(buf), &got), DSD_IQ_ERR_IO);
    rc |= expect_u64("small reads: the failed read's size", got, 0U);
    dsd_iq_replay_close(src);
    dsd_iq_replay_config_clear(&cfg);
    return rc;
}

static int
test_replay_open_refuses_formats_it_cannot_convert(void) {
    static const char* const files[] = {"capture.iq",
                                        "cs16.iq.json",
                                        "cs16_cf32_stage.iq.json",
                                        "cf32_cu8_stage.iq.json",
                                        "cf32.iq.json",
                                        "cu8_cf32_stage.iq.json",
                                        NULL};
    static const replay_format_case cases[] = {
        {"cs16.iq.json", "cs16", "little", "post_mute_pre_widen", DSD_IQ_OK, {NULL, NULL}},
        {"cs16_cf32_stage.iq.json",
         "cs16",
         "little",
         "post_driver_cf32_pre_ring",
         DSD_IQ_ERR_UNSUPPORTED_FMT,
         {"cs16", "post_driver_cf32_pre_ring"}},
        {"cf32_cu8_stage.iq.json",
         "cf32",
         "little",
         "post_mute_pre_widen",
         DSD_IQ_ERR_UNSUPPORTED_FMT,
         {"cf32", "post_mute_pre_widen"}},
        {"cf32.iq.json", "cf32", "little", "post_driver_cf32_pre_ring", DSD_IQ_OK, {NULL, NULL}},
        {"cu8_cf32_stage.iq.json", "cu8", "none", "post_driver_cf32_pre_ring", DSD_IQ_OK, {NULL, NULL}},
    };
    int rc = 0;
    char dir[256];
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }
    char data[512];
    path_join(data, sizeof(data), dir, "capture.iq");
    uint8_t payload[64];
    for (size_t i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(96U + i);
    }
    if (write_bytes_file(data, payload, sizeof(payload)) != 0) {
        return 1;
    }

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const replay_format_case* tc = &cases[c];
        char meta[512];
        char label[160];
        char err[256] = {0};
        path_join(meta, sizeof(meta), dir, tc->metadata_file);
        if (write_valid_metadata(meta, "capture.iq", tc->sample_format, tc->endianness, tc->capture_stage, 1536000, 32,
                                 1, 48000, 0, sizeof(payload))
            != 0) {
            return 1;
        }
        dsd_iq_replay_config cfg;
        dsd_iq_replay_source* src = NULL;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        DSD_SNPRINTF(label, sizeof(label), "replay open of %s at %s", tc->sample_format, tc->capture_stage);
        rc |= expect_int(label, dsd_iq_replay_open(meta, &cfg, &src, err, sizeof(err)), tc->want_rc);
        if (tc->want_rc != DSD_IQ_OK) {
            DSD_SNPRINTF(label, sizeof(label), "refused replay open of %s at %s: no source", tc->sample_format,
                         tc->capture_stage);
            rc |= expect_true(label, src == NULL);
            for (size_t n = 0; n < 2U && tc->named[n]; n++) {
                DSD_SNPRINTF(label, sizeof(label), "refused replay open of %s at %s: the error names %s",
                             tc->sample_format, tc->capture_stage, tc->named[n]);
                if (expect_true(label, strstr(err, tc->named[n]) != NULL) != 0) {
                    DSD_FPRINTF(stderr, "  error: %s\n", err);
                    rc = 1;
                }
            }
            close_refused_source(&src);
        }
        dsd_iq_replay_close(src);
        dsd_iq_replay_config_clear(&cfg);

        /* --iq-info parses every one of them, and says whether replay accepts it. */
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        DSD_SNPRINTF(label, sizeof(label), "metadata read of %s at %s", tc->sample_format, tc->capture_stage);
        rc |= expect_int(label, dsd_iq_replay_read_metadata(meta, &cfg, err, sizeof(err)), DSD_IQ_OK);
        FILE* out = tmpfile();
        FILE* warn = tmpfile();
        if (!out || !warn) {
            if (out) {
                fclose(out);
            }
            if (warn) {
                fclose(warn);
            }
            dsd_iq_replay_config_clear(&cfg);
            return 1;
        }
        DSD_SNPRINTF(label, sizeof(label), "info print of %s at %s", tc->sample_format, tc->capture_stage);
        rc |= expect_int(label, dsd_iq_info_print(&cfg, meta, sizeof(payload), out, warn), DSD_IQ_OK);
        char out_buf[4096];
        char warn_buf[1024];
        fflush(out);
        fseek(out, 0, SEEK_SET);
        size_t n = fread(out_buf, 1, sizeof(out_buf) - 1, out);
        out_buf[n] = '\0';
        fflush(warn);
        fseek(warn, 0, SEEK_SET);
        n = fread(warn_buf, 1, sizeof(warn_buf) - 1, warn);
        warn_buf[n] = '\0';
        fclose(out);
        fclose(warn);
        const char* want_compat = tc->want_rc == DSD_IQ_OK ? "Replay compatible:   yes" : "Replay compatible:   no";
        DSD_SNPRINTF(label, sizeof(label), "info of %s at %s: %s", tc->sample_format, tc->capture_stage, want_compat);
        rc |= expect_true(label, strstr(out_buf, want_compat) != NULL);
        if (tc->want_rc != DSD_IQ_OK) {
            DSD_SNPRINTF(label, sizeof(label), "info of %s at %s: the warning names %s", tc->sample_format,
                         tc->capture_stage, tc->named[0]);
            rc |= expect_true(label, strstr(warn_buf, "replay compatibility check failed") != NULL
                                         && strstr(warn_buf, tc->named[0]) != NULL);
        }
        dsd_iq_replay_config_clear(&cfg);
    }
    return rc;
}

typedef struct {
    const char* name;
    double duration_s;
} committed_analog_fixture;

/* The analog fixtures from issue #518 reach the decoder only through this parser, both in the DECODE_IQ_ANALOG_*
 * cases and in replay_ab.sh runs, so every sidecar tools/build_iq_fixtures.py writes for them must open for
 * replay, describe the 48 kHz cu8 layout the builder produces, and cover exactly the bytes on disk. */
static int
check_committed_analog_fixture(const committed_analog_fixture* fixture) {
    char meta[1024];
    char leaf[128];
    char err[256];
    int rc = 0;
    DSD_SNPRINTF(leaf, sizeof(leaf), "%s.iq.json", fixture->name);
    if (path_join(meta, sizeof(meta), DSD_NEO_TEST_IQ_FIXTURE_DIR, leaf) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture path too long\n", fixture->name);
        return 1;
    }

    dsd_iq_replay_config cfg;
    dsd_iq_replay_source* src = NULL;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    int prc = dsd_iq_replay_open(meta, &cfg, &src, err, sizeof(err));
    if (prc != DSD_IQ_OK || src == NULL) {
        DSD_FPRINTF(stderr, "FAIL: %s: replay open rc=%d err=%s\n", fixture->name, prc, err);
        dsd_iq_replay_config_clear(&cfg);
        return 1;
    }
    rc |= expect_int("analog fixture format", (int)cfg.format, DSD_IQ_FORMAT_CU8);
    rc |= expect_u32("analog fixture sample rate", cfg.sample_rate_hz, 48000U);
    rc |= expect_u32("analog fixture demod rate", cfg.demod_rate_hz, 48000U);
    rc |= expect_int("analog fixture dsp bandwidth", cfg.rtl_dsp_bw_khz, 48);
    rc |= expect_int("analog fixture has no retunes", cfg.contains_retunes, 0);
    rc |= expect_true("analog fixture holds whole I/Q pairs", cfg.data_bytes > 0U && (cfg.data_bytes % 2U) == 0U);

    FILE* fp = dsd_fopen_existing_regular_file(cfg.data_path, "rb");
    rc |= expect_true("analog fixture data file opens", fp != NULL);
    if (fp != NULL) {
        uint64_t on_disk = 0U;
        uint8_t chunk[4096];
        size_t n = 0U;
        while ((n = fread(chunk, 1U, sizeof(chunk), fp)) > 0U) {
            on_disk += (uint64_t)n;
        }
        (void)fclose(fp);
        rc |= expect_u64("analog fixture data_bytes matches file", cfg.data_bytes, on_disk);
    }

    double seconds = dsd_iq_replay_estimate_duration_seconds(cfg.data_bytes, cfg.format, cfg.sample_rate_hz);
    double delta = seconds - fixture->duration_s;
    if (delta < -0.01 || delta > 0.01) {
        DSD_FPRINTF(stderr, "FAIL: %s: duration %.4f s, expected %.4f s\n", fixture->name, seconds,
                    fixture->duration_s);
        rc = 1;
    }

    uint8_t first[2] = {0, 0};
    size_t got = 0U;
    rc |= expect_int("analog fixture first read", dsd_iq_replay_read(src, first, sizeof(first), &got), DSD_IQ_OK);
    rc |= expect_u64("analog fixture first read size", got, sizeof(first));
    dsd_iq_replay_close(src);
    dsd_iq_replay_config_clear(&cfg);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: committed analog fixture %s\n", fixture->name);
    }
    return rc;
}

static int
test_committed_analog_fixture_sidecars_open(void) {
    static const committed_analog_fixture fixtures[] = {
        {"am_airband_real", 8.0},    {"nfm_ctcss_real", 6.0}, {"nfm_squelch_real_a", 4.0},
        {"nfm_squelch_real_b", 4.0}, {"nfm_tone_synth", 1.5}, {"nfm_adjacent_synth", 1.5},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) {
        rc |= check_committed_analog_fixture(&fixtures[i]);
    }
    return rc;
}

static int
expect_utc(const char* text, int want_rc, int64_t want_s) {
    int64_t got_s = -12345;
    const int rc = dsd_iq_replay_parse_utc_seconds(text, &got_s);
    char label[160];
    DSD_SNPRINTF(label, sizeof(label), "capture_started_utc \"%s\" parse result", text ? text : "(null)");
    int fail = expect_int(label, rc, want_rc);
    DSD_SNPRINTF(label, sizeof(label), "capture_started_utc \"%s\" seconds", text ? text : "(null)");
    fail |= expect_u64(label, (uint64_t)got_s, (uint64_t)(want_rc == DSD_IQ_OK ? want_s : -12345));
    return fail;
}

/* Issue #572: an I/Q replay decodes on its capture's clock from the sidecar's capture_started_utc, in the one form the
   capture writer stamps. Anything else is refused rather than guessed at. */
static int
test_capture_started_utc_parses_the_writer_form_only(void) {
    int rc = 0;
    rc |= expect_utc("1970-01-01T00:00:00Z", DSD_IQ_OK, 0);
    rc |= expect_utc("1999-12-31T23:59:59Z", DSD_IQ_OK, 946684799);
    rc |= expect_utc("2000-01-01T00:00:00Z", DSD_IQ_OK, 946684800);
    rc |= expect_utc("2024-02-29T23:59:59Z", DSD_IQ_OK, 1709251199);
    rc |= expect_utc("2026-07-30T00:00:00Z", DSD_IQ_OK, 1785369600);
    rc |= expect_utc("2026-09-01T06:51:37Z", DSD_IQ_OK, 1788245497);
    rc |= expect_utc("2100-03-01T00:00:00Z", DSD_IQ_OK, 4107542400);
    rc |= expect_utc("9999-12-31T23:59:59Z", DSD_IQ_OK, 253402300799);
    static const char* const kRefused[] = {
        "",
        "2026-09-01",
        "2026-09-01T06:51:37",
        "2026-09-01T06:51:37+00:00",
        "2026-09-01T06:51:37.5Z",
        "2026-09-01 06:51:37Z",
        "2026-9-01T06:51:37Z0",
        "2026-13-01T06:51:37Z",
        "2026-00-01T06:51:37Z",
        "2026-09-00T06:51:37Z",
        "2026-09-31T06:51:37Z",
        "2023-02-29T00:00:00Z",
        "2100-02-29T00:00:00Z",
        "2026-09-01T24:00:00Z",
        "2026-09-01T06:60:37Z",
        "2026-09-01T06:51:60Z",
        "2026-09-01T06:5a:37Z",
        "+026-09-01T06:51:37Z",
    };
    for (size_t i = 0; i < sizeof(kRefused) / sizeof(kRefused[0]); i++) {
        rc |= expect_utc(kRefused[i], DSD_IQ_ERR_INVALID_META, 0);
    }
    int64_t out = 7;
    rc |= expect_int("NULL text", dsd_iq_replay_parse_utc_seconds(NULL, &out), DSD_IQ_ERR_INVALID_ARG);
    rc |= expect_int("NULL out", dsd_iq_replay_parse_utc_seconds("2026-09-01T06:51:37Z", NULL), DSD_IQ_ERR_INVALID_ARG);
    rc |= expect_u64("NULL text leaves out alone", (uint64_t)out, 7U);
    return rc;
}

/* Every committed fixture's sidecar carries a capture_started_utc the replay can run its decode clock on. */
static int
test_committed_fixture_capture_times_parse(void) {
    static const char* const kFixtures[] = {
        "am_adjacent_synth",
        "am_airband_real",
        "am_tone_synth",
        "dmr_t3_cc",
        "dmr_t3_ras_cc",
        "dmr_voice",
        "dpmr",
        "dpmr_synth",
        "dstar",
        "edacs",
        "m17",
        "nfm_adjacent_synth",
        "nfm_ctcss_real",
        "nfm_ctcss_synth_1000",
        "nfm_ctcss_synth_1506",
        "nfm_ctcss_synth_670",
        "nfm_ctcss_synth_drop",
        "nfm_dcs_synth_023i",
        "nfm_dcs_synth_023n",
        "nfm_dcs_synth_drop",
        "nfm_dcs_synth_noisy",
        "nfm_notone_synth",
        "nfm_squelch_real_a",
        "nfm_squelch_real_b",
        "nfm_tone_synth",
        "noise_floor",
        "nxdn48",
        "nxdn48_after_retune",
        "nxdn48_attenuated",
        "nxdn96",
        "p25p1_c4fm_cc",
        "p25p1_c4fm_vc",
        "p25p1_cqpsk_cc",
        "p25p1_cqpsk_cc_simulcast",
        "p25p1_cqpsk_vc",
        "p25p2_cc",
        "provoice",
        "rf_clip",
        "ysf",
        "ysf_gap",
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof(kFixtures) / sizeof(kFixtures[0]); i++) {
        char leaf[96];
        char meta[DSD_TEST_PATH_MAX];
        DSD_SNPRINTF(leaf, sizeof(leaf), "%s.iq.json", kFixtures[i]);
        if (path_join(meta, sizeof(meta), DSD_NEO_TEST_IQ_FIXTURE_DIR, leaf) != 0) {
            return 1;
        }
        dsd_iq_replay_config cfg;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        char err[256] = {0};
        if (dsd_iq_replay_read_metadata(meta, &cfg, err, sizeof(err)) != DSD_IQ_OK) {
            DSD_FPRINTF(stderr, "FAIL: fixture %s: %s\n", kFixtures[i], err);
            rc = 1;
            continue;
        }
        int64_t seconds = 0;
        if (dsd_iq_replay_parse_utc_seconds(cfg.capture_started_utc, &seconds) != DSD_IQ_OK) {
            DSD_FPRINTF(stderr, "FAIL: fixture %s: capture_started_utc \"%s\" does not parse\n", kFixtures[i],
                        cfg.capture_started_utc);
            rc = 1;
        }
        dsd_iq_replay_config_clear(&cfg);
    }
    return rc;
}

/* Issue #626: the replay reader's chunk, the replay's demod block, is at most one live RTL transfer (8192 complex
 * samples) and no longer than one lasts at 1.536 Msps (16/3 ms), in the format's bytes; a capture with no rate or a
 * format with no sample size has none. Literal values, so the rule is not checked against itself. */
static int
test_replay_chunk_is_one_live_transfer(void) {
    static const struct {
        dsd_iq_sample_format format;
        uint32_t rate_hz;
        uint64_t bytes;
    } k_cases[] = {
        {DSD_IQ_FORMAT_CU8, 48000U, 512U},      /* every committed fixture: 256 samples, 5.33 ms */
        {DSD_IQ_FORMAT_CU8, 44100U, 470U},      /* 235.2 samples, rounded down */
        {DSD_IQ_FORMAT_CU8, 960000U, 10240U},   /* 5120 samples, 5.33 ms; a live transfer there lasts 8.53 ms */
        {DSD_IQ_FORMAT_CU8, 1024000U, 10922U},  /* 5461.3 samples, rounded down */
        {DSD_IQ_FORMAT_CU8, 1536000U, 16384U},  /* exactly a live transfer */
        {DSD_IQ_FORMAT_CU8, 2400000U, 16384U},  /* a live transfer: 8192 samples, 3.41 ms */
        {DSD_IQ_FORMAT_CU8, 1U, 2U},            /* at least one sample */
        {DSD_IQ_FORMAT_CF32, 48000U, 2048U},    /* 256 samples of 8 bytes */
        {DSD_IQ_FORMAT_CF32, 1536000U, 65536U}, /* 8192 samples */
        {DSD_IQ_FORMAT_CF32, 6000000U, 65536U}, /* 8192 samples, 1.37 ms */
        {DSD_IQ_FORMAT_CU8, 0U, 0U},            /* no rate */
        {DSD_IQ_FORMAT_CF32, 0U, 0U},           /* no rate */
        {DSD_IQ_FORMAT_UNKNOWN, 48000U, 0U},    /* no sample size */
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        char label[96];
        DSD_SNPRINTF(label, sizeof(label), "replay chunk bytes (format %d, %u Hz)", (int)k_cases[i].format,
                     (unsigned)k_cases[i].rate_hz);
        rc |= expect_u64(label, (uint64_t)dsd_iq_replay_chunk_bytes(k_cases[i].format, k_cases[i].rate_hz),
                         k_cases[i].bytes);
    }
    return rc;
}

/* A cf32 sidecar for @p data_file at @p sample_rate_hz / @p base for a @p bw_khz DSP bandwidth, with @p extra (whole
   lines, each ending ",\n") after demod_rate_hz: the place the capture writer puts the rate chain's scalars. */
static int
write_chain_metadata(const char* metadata_path, const char* data_file, uint32_t sample_rate_hz, uint32_t base,
                     int bw_khz, const char* extra) {
    char json[4096];
    DSD_SNPRINTF(json, sizeof(json),
                 "{\n"
                 "  \"format\": \"dsd-neo-iq\",\n"
                 "  \"version\": 1,\n"
                 "  \"sample_format\": \"cf32\",\n"
                 "  \"iq_order\": \"IQ\",\n"
                 "  \"endianness\": \"little\",\n"
                 "  \"capture_stage\": \"post_driver_cf32_pre_ring\",\n"
                 "  \"sample_rate_hz\": %u,\n"
                 "  \"center_frequency_hz\": 851375000,\n"
                 "  \"capture_center_frequency_hz\": 851375000,\n"
                 "  \"ppm\": 0,\n"
                 "  \"tuner_gain_tenth_db\": 0,\n"
                 "  \"tuner_gain_known\": false,\n"
                 "  \"rtl_dsp_bw_khz\": %d,\n"
                 "  \"base_decimation\": %u,\n"
                 "  \"post_downsample\": 1,\n"
                 "  \"demod_rate_hz\": %u,\n"
                 "%s"
                 "  \"offset_tuning_enabled\": false,\n"
                 "  \"fs4_shift_enabled\": false,\n"
                 "  \"combine_rotate_enabled\": true,\n"
                 "  \"muted_bytes_excluded\": true,\n"
                 "  \"contains_retunes\": false,\n"
                 "  \"capture_retune_count\": 0,\n"
                 "  \"source_backend\": \"airspy\",\n"
                 "  \"source_args\": \"serial=1\",\n"
                 "  \"capture_started_utc\": \"2026-04-11T12:34:56Z\",\n"
                 "  \"data_file\": \"%s\",\n"
                 "  \"data_bytes\": 16,\n"
                 "  \"capture_drops\": 0,\n"
                 "  \"capture_drop_blocks\": 0,\n"
                 "  \"input_ring_drops\": 0,\n"
                 "  \"notes\": \"\"\n"
                 "}\n",
                 (unsigned)sample_rate_hz, bw_khz, (unsigned)base, (unsigned)(sample_rate_hz / base), extra, data_file);
    return write_text_file(metadata_path, json);
}

typedef struct {
    const char* name;
    const char* extra;
    const char* want_err; /* a refusal names this */
    uint32_t sample_rate_hz;
    uint32_t base;
    int bw_khz;
    int want_rc;
} chain_meta_case;

/* The live rate chain's scalars as read (issue #806): strict, each optional, the step's four together, and checked
   against the capture's rates before anything plans from them. */
static int
test_rate_chain_fields(void) {
    static const chain_meta_case k_cases[] = {
        {"the Airspy step",
         "  \"nominal_rate_hz\": 2500000,\n  \"capture_rate_device_forced\": true,\n  \"dsp_rate_hz\": 48000,\n"
         "  \"iq_step_l\": 384,\n  \"iq_step_m\": 625,\n  \"iq_step_approx_ppm\": 0.000000,\n",
         NULL, 2500000U, 32U, 48, DSD_IQ_OK},
        {"a nominal rate alone", "  \"nominal_rate_hz\": 1536000,\n", NULL, 1535999U, 32U, 48, DSD_IQ_OK},
        {"a forced flag alone", "  \"capture_rate_device_forced\": false,\n", NULL, 1536000U, 32U, 48, DSD_IQ_OK},
        {"the approximated step",
         "  \"nominal_rate_hz\": 2000001,\n  \"capture_rate_device_forced\": true,\n  \"dsp_rate_hz\": 48000,\n"
         "  \"iq_step_l\": 96,\n  \"iq_step_m\": 125,\n  \"iq_step_approx_ppm\": 0.5,\n",
         NULL, 2000001U, 32U, 48, DSD_IQ_OK},
        {"a nominal rate out of tolerance", "  \"nominal_rate_hz\": 1536000,\n", "within 100 ppm", 1536200U, 32U, 48,
         DSD_IQ_ERR_RATE_CHAIN},
        {"a step ratio the rates do not give",
         "  \"dsp_rate_hz\": 48000,\n  \"iq_step_l\": 64,\n  \"iq_step_m\": 125,\n  \"iq_step_approx_ppm\": 0,\n",
         "384/625", 2500000U, 32U, 48, DSD_IQ_ERR_RATE_CHAIN},
        {"a DSP rate off the unstepped chain",
         "  \"dsp_rate_hz\": 24000,\n  \"iq_step_l\": 0,\n  \"iq_step_m\": 0,\n  \"iq_step_approx_ppm\": 0,\n",
         "dsp_rate_hz (24000)", 1536000U, 32U, 48, DSD_IQ_ERR_RATE_CHAIN},
        {"a step field alone", "  \"dsp_rate_hz\": 48000,\n", "iq_step_l", 2500000U, 32U, 48, DSD_IQ_ERR_RATE_CHAIN},
        {"a nominal rate as a string", "  \"nominal_rate_hz\": \"1536000\",\n", "nominal_rate_hz", 1536000U, 32U, 48,
         DSD_IQ_ERR_INVALID_META},
        {"a forced flag as a number", "  \"capture_rate_device_forced\": 1,\n", "capture_rate_device_forced", 1536000U,
         32U, 48, DSD_IQ_ERR_INVALID_META},
        {"a negative step term",
         "  \"dsp_rate_hz\": 48000,\n  \"iq_step_l\": -384,\n  \"iq_step_m\": 625,\n  \"iq_step_approx_ppm\": 0,\n",
         "iq_step_l", 2500000U, 32U, 48, DSD_IQ_ERR_INVALID_META},
        {"an approximation as a string",
         "  \"dsp_rate_hz\": 48000,\n  \"iq_step_l\": 384,\n  \"iq_step_m\": 625,\n  \"iq_step_approx_ppm\": \"0\",\n",
         "iq_step_approx_ppm", 2500000U, 32U, 48, DSD_IQ_ERR_INVALID_META},
        {"an end reason as a number", "  \"capture_end_reason\": 3,\n", "capture_end_reason", 1536000U, 32U, 48,
         DSD_IQ_ERR_INVALID_META},
    };
    int rc = 0;
    char dir[256];
    static const char* const files[] = {"c.iq", "c.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }
    char data[512];
    char meta[512];
    path_join(data, sizeof(data), dir, "c.iq");
    path_join(meta, sizeof(meta), dir, "c.iq.json");
    const uint8_t bytes[16] = {0};
    write_bytes_file(data, bytes, sizeof(bytes));
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        const chain_meta_case* c = &k_cases[i];
        char label[160];
        char err[256] = {0};
        write_chain_metadata(meta, "c.iq", c->sample_rate_hz, c->base, c->bw_khz, c->extra);
        dsd_iq_replay_config cfg;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        DSD_SNPRINTF(label, sizeof(label), "rate chain: %s", c->name);
        rc |= expect_int(label, dsd_iq_replay_read_metadata(meta, &cfg, err, sizeof(err)), c->want_rc);
        if (c->want_err) {
            DSD_SNPRINTF(label, sizeof(label), "rate chain: %s names '%s' (%s)", c->name, c->want_err, err);
            rc |= expect_true(label, strstr(err, c->want_err) != NULL);
        } else {
            dsd_iq_replay_config_clear(&cfg);
        }
    }
    return rc;
}

/* --iq-info prints the rate chain a replay runs (issue #806): the nominal rate, the passes to the half-band output as
   an exact fraction, the step and the DSP rate after it, the forced flag and where it came from, and why a capture
   ended early. */
static int
test_iq_info_rate_chain(void) {
    int rc = 0;
    char dir[256];
    static const char* const files[] = {"i.iq", "i.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }
    char data[512];
    char meta[512];
    path_join(data, sizeof(data), dir, "i.iq");
    path_join(meta, sizeof(meta), dir, "i.iq.json");
    const uint8_t bytes[16] = {0};
    write_bytes_file(data, bytes, sizeof(bytes));

    static const struct {
        const char* name;
        uint32_t sample_rate_hz;
        uint32_t base;
        int bw_khz;
        const char* extra;
        const char* want[4];
    } k_cases[] = {
        {"a recorded step",
         2500000U,
         64U,
         24,
         "  \"nominal_rate_hz\": 2500000,\n  \"capture_rate_device_forced\": true,\n  \"dsp_rate_hz\": 24000,\n"
         "  \"iq_step_l\": 384,\n  \"iq_step_m\": 625,\n  \"iq_step_approx_ppm\": 0.000000,\n"
         "  \"capture_end_reason\": \"rate_changed\",\n",
         {"Nominal rate:        2500000 Hz (recorded)",
          "Replay rate chain:   kept: 6 half-band passes to 39062.5 Hz (78125/2^1), then the I/Q rate step 384/625 to "
          "24000 Hz",
          "Device-forced rate:  yes (recorded)", "Capture end:         rate_changed (the device rate changed"}},
        {"a capture from before the scalars",
         1536000U,
         32U,
         48,
         "",
         {"Nominal rate:        1536000 Hz (derived from the sample rate and the DSP bandwidth)",
          "Replay rate chain:   kept: 5 half-band passes to 48000 Hz, no I/Q rate step",
          "DSP rate:            48000 Hz\n", "Device-forced rate:  no (derived)"}},
    };

    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        write_chain_metadata(meta, "i.iq", k_cases[i].sample_rate_hz, k_cases[i].base, k_cases[i].bw_khz,
                             k_cases[i].extra);
        dsd_iq_replay_config cfg;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        char err[256] = {0};
        char label[160];
        DSD_SNPRINTF(label, sizeof(label), "info: %s parses", k_cases[i].name);
        rc |= expect_int(label, dsd_iq_replay_read_metadata(meta, &cfg, err, sizeof(err)), DSD_IQ_OK);
        FILE* out = tmpfile();
        if (!out) {
            dsd_iq_replay_config_clear(&cfg);
            return 1;
        }
        rc |= expect_int(label, dsd_iq_info_print(&cfg, meta, 16, out, NULL), DSD_IQ_OK);
        fflush(out);
        fseek(out, 0, SEEK_SET);
        char buf[4096];
        const size_t n = fread(buf, 1, sizeof(buf) - 1U, out);
        buf[n] = '\0';
        fclose(out);
        for (size_t w = 0; w < 4U; w++) {
            DSD_SNPRINTF(label, sizeof(label), "info: %s prints '%.60s'", k_cases[i].name, k_cases[i].want[w]);
            rc |= expect_true(label, strstr(buf, k_cases[i].want[w]) != NULL);
        }
        rc |= expect_true("info: an unsealed capture names no end",
                          k_cases[i].extra[0] != '\0' || strstr(buf, "Capture end:") == NULL);
        DSD_SNPRINTF(label, sizeof(label), "info: %s reads its end reason", k_cases[i].name);
        rc |=
            expect_true(label, (strcmp(cfg.capture_end_reason, "rate_changed") == 0) == (k_cases[i].extra[0] != '\0'));
        dsd_iq_replay_config_clear(&cfg);
    }
    return rc;
}

/* Capture @p metadata_path (and its data file) with the tuner gain fields @p auto_gain, @p unknown and @p tenths, as
   the stream's capture fills them. */
static int
write_gain_capture(const char* data_path, const char* metadata_path, int auto_gain, int unknown, int tenths) {
    dsd_iq_capture_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    DSD_SNPRINTF(cfg.data_path, sizeof(cfg.data_path), "%s", data_path);
    DSD_SNPRINTF(cfg.metadata_path, sizeof(cfg.metadata_path), "%s", metadata_path);
    cfg.format = DSD_IQ_FORMAT_CU8;
    DSD_SNPRINTF(cfg.capture_stage, sizeof(cfg.capture_stage), "%s", "post_mute_pre_widen");
    cfg.sample_rate_hz = 1536000;
    cfg.center_frequency_hz = 851375000ULL;
    cfg.capture_center_frequency_hz = 851759000ULL;
    cfg.tuner_gain_tenth_db = tenths;
    cfg.tuner_gain_unknown = unknown;
    cfg.tuner_gain_auto = auto_gain;
    cfg.rtl_dsp_bw_khz = 48;
    cfg.base_decimation = 32;
    cfg.post_downsample = 1;
    cfg.demod_rate_hz = 48000;
    cfg.fs4_shift_enabled = 1;
    cfg.combine_rotate_enabled = 1;
    cfg.muted_bytes_excluded = 1;
    DSD_SNPRINTF(cfg.source_backend, sizeof(cfg.source_backend), "%s", "rtl_tcp");
    DSD_SNPRINTF(cfg.source_args, sizeof(cfg.source_args), "%s", "127.0.0.1:1234");
    dsd_iq_capture_writer* writer = NULL;
    char err[256] = {0};
    if (dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)) != DSD_IQ_OK || !writer) {
        DSD_FPRINTF(stderr, "FAIL: gain capture open: %s\n", err);
        return 1;
    }
    const uint8_t bytes[4] = {127, 128, 129, 126};
    int rc = expect_int("gain capture submit", dsd_iq_capture_submit(writer, bytes, sizeof(bytes)), DSD_IQ_OK);
    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    dsd_iq_capture_close(writer, &stats);
    return rc;
}

/* The sidecar @p path as text, NUL-terminated in @p out. */
static int
read_text(const char* path, char* out, size_t out_size) {
    FILE* fp = dsd_fopen_private(path, "rb");
    if (!fp) {
        return -1;
    }
    const size_t n = fread(out, 1, out_size - 1U, fp);
    fclose(fp);
    out[n] = '\0';
    return 0;
}

/* @p text with the first @p line in it taken out, written to @p path. */
static int
write_text_without(const char* path, const char* text, const char* line) {
    char edited[8192];
    const char* at = strstr(text, line);
    if (!at) {
        return -1;
    }
    const size_t head = (size_t)(at - text);
    if (head >= sizeof(edited)) {
        return -1;
    }
    DSD_MEMCPY(edited, text, head);
    DSD_SNPRINTF(edited + head, sizeof(edited) - head, "%s", at + strlen(line));
    return write_text_file(path, edited);
}

static int
expect_gain_fields(const char* label, const dsd_iq_replay_config* cfg, int want_auto, int want_unknown,
                   int want_tenths) {
    char what[160];
    int rc = 0;
    DSD_SNPRINTF(what, sizeof(what), "%s: tuner_gain_auto", label);
    rc |= expect_int(what, cfg->tuner_gain_auto, want_auto);
    DSD_SNPRINTF(what, sizeof(what), "%s: tuner_gain_unknown", label);
    rc |= expect_int(what, cfg->tuner_gain_unknown, want_unknown);
    DSD_SNPRINTF(what, sizeof(what), "%s: tuner_gain_tenth_db", label);
    rc |= expect_int(what, cfg->tuner_gain_tenth_db, want_tenths);
    return rc;
}

/* B8: a capture under the tuner's automatic gain records it ("tuner_gain_auto": true, no gain reading) and reads back
   automatic; a manual capture keeps its exact gain, an unknown one none. */
static int
test_metadata_auto_roundtrip(void) {
    static const struct {
        const char* name;
        const char* want_line;
        int auto_gain;
        int unknown;
        int tenths;
        int want_auto;
        int want_unknown;
        int want_tenths;
    } k_cases[] = {
        {"automatic", "  \"tuner_gain_auto\": true,\n", 1, 1, 0, 1, 1, 0},
        /* The writer holds the file's invariant: automatic is no gain reading, whatever the other fields say. */
        {"automatic over a stale gain", "  \"tuner_gain_auto\": true,\n", 1, 0, 297, 1, 1, 0},
        {"manual", "  \"tuner_gain_auto\": false,\n", 0, 0, 297, 0, 0, 297},
        {"manual below 0 dB", "  \"tuner_gain_auto\": false,\n", 0, 0, -10, 0, 0, -10},
        {"unknown", "  \"tuner_gain_auto\": false,\n", 0, 1, 0, 0, 1, 0},
    };

    int rc = 0;
    char dir[256];
    static const char* const files[] = {"gain.iq", "gain.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }
    char data_path[512];
    char metadata_path[512];
    path_join(data_path, sizeof(data_path), dir, "gain.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "gain.iq.json");
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        char label[128];
        DSD_SNPRINTF(label, sizeof(label), "gain round trip (%s)", k_cases[i].name);
        rc |= write_gain_capture(data_path, metadata_path, k_cases[i].auto_gain, k_cases[i].unknown, k_cases[i].tenths);
        char text[8192];
        rc |= expect_int(label, read_text(metadata_path, text, sizeof(text)), 0);
        rc |= expect_true(label, strstr(text, k_cases[i].want_line) != NULL);
        dsd_iq_replay_config cfg;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        char err[256] = {0};
        rc |= expect_int(label, dsd_iq_replay_read_metadata(metadata_path, &cfg, err, sizeof(err)), DSD_IQ_OK);
        rc |= expect_gain_fields(label, &cfg, k_cases[i].want_auto, k_cases[i].want_unknown, k_cases[i].want_tenths);
        rc |= expect_int(label, cfg.tuner_gain_mode_known, 1);
        dsd_iq_replay_config_clear(&cfg);
    }
    return rc;
}

/* An older reader skips "tuner_gain_auto" as it skips any scalar it does not know (metadata_parse_field_value() in
   src/io/iq/iq_replay.c), so it reads a new automatic capture by the remaining fields: unknown gain, never a manual 0
   dB. The same file without the key is what it reads. */
static int
test_metadata_old_reader_view_of_auto(void) {
    int rc = 0;
    char dir[256];
    static const char* const files[] = {"auto.iq", "auto.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }
    char data_path[512];
    char metadata_path[512];
    path_join(data_path, sizeof(data_path), dir, "auto.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "auto.iq.json");
    rc |= write_gain_capture(data_path, metadata_path, 1, 1, 0);
    char text[8192];
    rc |= expect_int("old reader view: sidecar", read_text(metadata_path, text, sizeof(text)), 0);
    rc |= expect_true("old reader view: gain not known", strstr(text, "  \"tuner_gain_known\": false,\n") != NULL);
    rc |= expect_true("old reader view: no gain value", strstr(text, "  \"tuner_gain_tenth_db\": 0,\n") != NULL);
    rc |= expect_int("old reader view: key removed",
                     write_text_without(metadata_path, text, "  \"tuner_gain_auto\": true,\n"), 0);
    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    char err[256] = {0};
    rc |= expect_int("old reader view: parses", dsd_iq_replay_read_metadata(metadata_path, &cfg, err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_gain_fields("old reader view", &cfg, 0, 1, 0);
    rc |= expect_int("old reader view: mode not stated", cfg.tuner_gain_mode_known, 0);
    dsd_iq_replay_config_clear(&cfg);
    return rc;
}

/* Metadata without "tuner_gain_auto" reads as it always did: manual by its recorded gain (a legacy automatic capture
   cannot be recognised), unknown where it says so. A key that is not a bool is refused, as "tuner_gain_known" is. */
static int
test_metadata_legacy_without_auto_key(void) {
    int rc = 0;
    char dir[256];
    static const char* const files[] = {"legacy.iq", "legacy.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }
    char data_path[512];
    char metadata_path[512];
    path_join(data_path, sizeof(data_path), dir, "legacy.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "legacy.iq.json");
    const uint8_t bytes[4] = {0};
    rc |= write_bytes_file(data_path, bytes, sizeof(bytes));
    rc |= write_valid_metadata(metadata_path, "legacy.iq", "cu8", "none", "post_mute_pre_widen", 1536000U, 32U, 1U,
                               48000U, 0, 4U);
    char text[8192];
    rc |= expect_int("legacy: sidecar", read_text(metadata_path, text, sizeof(text)), 0);
    rc |= expect_true("legacy: no auto key", strstr(text, "tuner_gain_auto") == NULL);
    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    char err[256] = {0};
    rc |= expect_int("legacy: parses", dsd_iq_replay_read_metadata(metadata_path, &cfg, err, sizeof(err)), DSD_IQ_OK);
    rc |= expect_gain_fields("legacy", &cfg, 0, 0, 270);
    rc |= expect_int("legacy: mode not stated", cfg.tuner_gain_mode_known, 0);
    dsd_iq_replay_config_clear(&cfg);

    /* A legacy rtl_tcp capture under automatic gain recorded its getter's 0 as a known gain: still that. */
    rc |= write_gain_capture(data_path, metadata_path, 0, 0, 0);
    rc |= expect_int("legacy tcp: sidecar", read_text(metadata_path, text, sizeof(text)), 0);
    rc |= expect_int("legacy tcp: key removed",
                     write_text_without(metadata_path, text, "  \"tuner_gain_auto\": false,\n"), 0);
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    rc |=
        expect_int("legacy tcp: parses", dsd_iq_replay_read_metadata(metadata_path, &cfg, err, sizeof(err)), DSD_IQ_OK);
    rc |= expect_gain_fields("legacy tcp", &cfg, 0, 0, 0);
    rc |= expect_int("legacy tcp: mode not stated", cfg.tuner_gain_mode_known, 0);
    rc |= expect_int("legacy tcp: keeps the configured gain", dsd_iq_replay_configured_gain_db(&cfg, 23), 23);
    dsd_iq_replay_config_clear(&cfg);

    /* Not a bool: refused, naming the key. */
    rc |= write_gain_capture(data_path, metadata_path, 1, 1, 0);
    rc |= expect_int("auto as a number: sidecar", read_text(metadata_path, text, sizeof(text)), 0);
    char* key = strstr(text, "\"tuner_gain_auto\": true");
    rc |= expect_true("auto as a number: key found", key != NULL);
    if (key) {
        DSD_MEMCPY(key + strlen("\"tuner_gain_auto\": "), "1   ", 4U);
        rc |= expect_int("auto as a number: written", write_text_file(metadata_path, text), 0);
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        err[0] = '\0';
        rc |= expect_int("auto as a number: refused",
                         dsd_iq_replay_read_metadata(metadata_path, &cfg, err, sizeof(err)), DSD_IQ_ERR_INVALID_META);
        rc |= expect_true("auto as a number: names the key", strstr(err, "tuner_gain_auto") != NULL);
    }
    return rc;
}

/* B7: the whole-dB gain a replay configures. Automatic is 0; a manual gain is its nearest whole dB held to 1..49, so
   0.9 dB is 1 dB (truncated, it was 0: automatic). A gain at or below 0 dB is 1 dB where the metadata states its mode,
   and keeps the configured gain in legacy metadata, where it may be an rtl_tcp automatic capture's 0. No reading keeps
   the gain configured. */
static int
test_configured_gain_helper(void) {
    static const struct {
        int mode_known;
        int auto_gain;
        int unknown;
        int tenths;
        int current;
        int want;
    } k_cases[] = {
        /* Metadata that states its mode. */
        {1, 1, 1, 0, 30, 0},
        {1, 1, 1, 297, 30, 0},
        {1, 0, 0, 9, 30, 1},
        {1, 0, 0, 297, 0, 30},
        {1, 0, 0, 496, 0, 49},
        {1, 0, 0, 0, 12, 1},
        {1, 0, 0, -10, 0, 1},
        {1, 0, 0, -99, 0, 1},
        {1, 0, 0, 4, 0, 1},
        {1, 0, 0, 5, 0, 1},
        {1, 0, 0, 14, 0, 1},
        {1, 0, 0, 15, 0, 2},
        {1, 0, 0, 484, 0, 48},
        {1, 0, 0, 485, 0, 49},
        {1, 0, 0, 495, 0, 49},
        {1, 0, 0, 2147483647, 0, 49},
        {1, 0, 0, -2147483647 - 1, 0, 1},
        {1, 0, 1, 0, 17, 17},
        /* Legacy metadata: no mode key. */
        {0, 0, 0, 0, 12, 12},
        {0, 0, 0, 0, 0, 0},
        {0, 0, 0, -10, 12, 12},
        {0, 0, 0, -99, 0, 0},
        {0, 0, 0, -2147483647 - 1, 7, 7},
        {0, 0, 0, 9, 0, 1},
        {0, 0, 0, 297, 0, 30},
        {0, 0, 0, 2147483647, 0, 49},
        {0, 0, 1, 297, 17, 17},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        dsd_iq_replay_config cfg;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        cfg.tuner_gain_mode_known = k_cases[i].mode_known;
        cfg.tuner_gain_auto = k_cases[i].auto_gain;
        cfg.tuner_gain_unknown = k_cases[i].unknown;
        cfg.tuner_gain_tenth_db = k_cases[i].tenths;
        char label[160];
        DSD_SNPRINTF(
            label, sizeof(label), "configured gain (mode known %d, auto %d, unknown %d, %d tenths, current %d)",
            k_cases[i].mode_known, k_cases[i].auto_gain, k_cases[i].unknown, k_cases[i].tenths, k_cases[i].current);
        rc |= expect_int(label, dsd_iq_replay_configured_gain_db(&cfg, k_cases[i].current), k_cases[i].want);
    }
    rc |= expect_int("configured gain: no config keeps the current", dsd_iq_replay_configured_gain_db(NULL, 23), 23);
    return rc;
}

/* --iq-info names the gain mode a capture recorded: automatic, a manual gain, or unknown. */
static int
test_iq_info_prints_gain_mode(void) {
    static const struct {
        int auto_gain;
        int unknown;
        int tenths;
        const char* want;
    } k_cases[] = {
        {1, 1, 0, "  Tuner gain:          automatic\n"},
        {0, 0, 297, "  Tuner gain:          29.7 dB\n"},
        {0, 1, 0, "  Tuner gain:          unknown\n"},
    };

    int rc = 0;
    char dir[256];
    static const char* const files[] = {"info.iq", "info.iq.json", NULL};
    if (mk_temp_dir(dir, sizeof(dir), files) != 0) {
        return 1;
    }
    char data_path[512];
    char metadata_path[512];
    path_join(data_path, sizeof(data_path), dir, "info.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "info.iq.json");
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        rc |= write_gain_capture(data_path, metadata_path, k_cases[i].auto_gain, k_cases[i].unknown, k_cases[i].tenths);
        dsd_iq_replay_config cfg;
        DSD_MEMSET(&cfg, 0, sizeof(cfg));
        char err[256] = {0};
        rc |= expect_int("info gain: parses", dsd_iq_replay_read_metadata(metadata_path, &cfg, err, sizeof(err)),
                         DSD_IQ_OK);
        FILE* out = tmpfile();
        if (!out) {
            dsd_iq_replay_config_clear(&cfg);
            return 1;
        }
        rc |= expect_int("info gain: prints", dsd_iq_info_print(&cfg, metadata_path, 4, out, NULL), DSD_IQ_OK);
        fflush(out);
        fseek(out, 0, SEEK_SET);
        char buf[4096];
        const size_t n = fread(buf, 1, sizeof(buf) - 1U, out);
        buf[n] = '\0';
        fclose(out);
        char label[128];
        DSD_SNPRINTF(label, sizeof(label), "info gain prints '%s'", k_cases[i].want);
        rc |= expect_true(label, strstr(buf, k_cases[i].want) != NULL);
        dsd_iq_replay_config_clear(&cfg);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_capture_started_utc_parses_the_writer_form_only();
    rc |= test_committed_fixture_capture_times_parse();
    rc |= test_committed_analog_fixture_sidecars_open();
    rc |= test_metadata_round_trip_capture_open_close();
    rc |= test_metadata_rtl_serial_source_args_round_trip();
    rc |= test_metadata_v2_events_round_trip();
    rc |= test_metadata_reuse_after_explicit_clear();
    rc |= test_metadata_output_is_write_only_on_first_success();
    rc |= test_missing_field_reports_clear_error();
    rc |= test_json_unescape_and_control_rejection();
    rc |= test_invalid_json_shapes_and_number_types();
    rc |= test_event_timeline_validation();
    rc |= test_rate_chain_validation();
    rc |= test_rate_chain_fields();
    rc |= test_iq_info_rate_chain();
    rc |= test_relative_data_resolution_info_and_open_validation();
    rc |= test_replay_read_partial_eof_and_rewind();
    rc |= test_replay_read_of_a_data_file_cut_short();
    rc |= test_replay_timeline_limit();
    rc |= test_replay_small_reads_of_a_data_file_cut_short();
    rc |= test_replay_open_refuses_formats_it_cannot_convert();
    rc |= test_replay_chunk_is_one_live_transfer();
    rc |= test_metadata_auto_roundtrip();
    rc |= test_metadata_old_reader_view_of_auto();
    rc |= test_metadata_legacy_without_auto_key();
    rc |= test_configured_gain_helper();
    rc |= test_iq_info_prints_gain_mode();
    rc |= remove_temp_dirs();
    return rc ? 1 : 0;
}
