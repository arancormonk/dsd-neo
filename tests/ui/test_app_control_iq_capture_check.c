// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Issue #940: dsd_app_iq_capture_inspect() classifies a capture pair the writer made, or a hand-made one, as the
 * replay reader with its strict checks sees it. */

#include <dsd-neo/app_control/iq_capture_check.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/io/iq_capture.h>
#include <dsd-neo/io/iq_types.h>
#include <dsd-neo/platform/file_compat.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../src/app_control/iq_capture_check_internal.h"
#include "test_support.h"

static int g_failures = 0;

static void
expect(const char* what, int ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

typedef struct {
    char dir[DSD_TEST_PATH_MAX];
    char data[DSD_TEST_PATH_MAX];
    char meta[DSD_TEST_PATH_MAX];
} pair_paths;

static void
pair_init(pair_paths* p) {
    (void)dsd_test_mkdtemp(p->dir, sizeof p->dir, "dsdneo_capture_check");
    (void)dsd_test_path_join(p->data, sizeof p->data, p->dir, "dsdneo_20261220_101500Z.iq");
    (void)dsd_test_path_join(p->meta, sizeof p->meta, p->dir, "dsdneo_20261220_101500Z.iq.json");
}

static void
pair_remove(const pair_paths* p) {
    static const char* const kFiles[] = {"dsdneo_20261220_101500Z.iq", "dsdneo_20261220_101500Z.iq.json", "other.iq",
                                         NULL};
    (void)dsd_test_remove_temp_dir(p->dir, kFiles);
}

static dsd_iq_capture_writer*
open_writer(const pair_paths* p) {
    dsd_iq_capture_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    DSD_SNPRINTF(cfg.data_path, sizeof cfg.data_path, "%s", p->data);
    DSD_SNPRINTF(cfg.metadata_path, sizeof cfg.metadata_path, "%s", p->meta);
    cfg.format = DSD_IQ_FORMAT_CU8;
    DSD_SNPRINTF(cfg.capture_stage, sizeof cfg.capture_stage, "%s", "post_mute_pre_widen");
    cfg.sample_rate_hz = 1536000U;
    cfg.center_frequency_hz = 460125000ULL;
    cfg.capture_center_frequency_hz = 460509000ULL;
    cfg.rtl_dsp_bw_khz = 48;
    cfg.base_decimation = 32U;
    cfg.post_downsample = 1U;
    cfg.demod_rate_hz = 48000U;
    cfg.combine_rotate_enabled = 1;
    cfg.muted_bytes_excluded = 1;
    cfg.queue_block_bytes = 64U;
    cfg.queue_block_count = 4U;
    DSD_SNPRINTF(cfg.source_backend, sizeof cfg.source_backend, "%s", "rtl");
    DSD_SNPRINTF(cfg.source_args, sizeof cfg.source_args, "%s", "index=0");
    dsd_iq_capture_writer* writer = NULL;
    char err[256] = {0};
    if (dsd_iq_capture_open(&cfg, &writer, err, sizeof err) != DSD_IQ_OK) {
        DSD_FPRINTF(stderr, "capture open failed: %s\n", err);
        return NULL;
    }
    return writer;
}

static void
close_writer(dsd_iq_capture_writer* writer) {
    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof stats);
    dsd_iq_capture_close(writer, &stats);
}

/* A capture of @p bytes cu8 bytes, finalized. */
static int
make_complete(const pair_paths* p, size_t bytes) {
    dsd_iq_capture_writer* writer = open_writer(p);
    if (writer == NULL) {
        return -1;
    }
    uint8_t samples[64];
    for (size_t i = 0; i < sizeof samples; i++) {
        samples[i] = (uint8_t)(i * 3U);
    }
    const int rc = dsd_iq_capture_submit(writer, samples, bytes);
    close_writer(writer);
    return rc == DSD_IQ_OK ? 0 : -1;
}

static dsd_app_iq_capture_info
inspect(const pair_paths* p, const char* name) {
    dsd_app_iq_capture_info info;
    /* Filled with junk, so every field the inspection leaves unset shows. */
    DSD_MEMSET(&info, 0xA5, sizeof info);
    expect("inspect answers",
           dsd_app_iq_capture_inspect(p->meta, name, DSD_APP_IQ_CAPTURE_SIDECAR_MAX_BYTES, &info) == 0);
    return info;
}

static int
read_text(const char* path, char* out, size_t out_size) {
    FILE* fp = dsd_fopen_private(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    const size_t n = fread(out, 1U, out_size - 1U, fp);
    (void)fclose(fp);
    out[n] = '\0';
    return 0;
}

static int
write_text(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (fp == NULL) {
        return -1;
    }
    const size_t len = strlen(text);
    const size_t n = fwrite(text, 1U, len, fp);
    return fclose(fp) == 0 && n == len ? 0 : -1;
}

/* @p text with its first @p from replaced by @p to, into @p out. */
static void
replace_first(const char* text, const char* from, const char* to, char* out, size_t out_size) {
    const char* at = strstr(text, from);
    if (at == NULL) {
        DSD_SNPRINTF(out, out_size, "%s", text);
        return;
    }
    DSD_SNPRINTF(out, out_size, "%.*s%s%s", (int)(at - text), text, to, at + strlen(from));
}

static const char kName[] = "dsdneo_20261220_101500Z.iq";

static void
test_complete(void) {
    pair_paths p;
    pair_init(&p);
    expect("a capture is written", make_complete(&p, 64U) == 0);
    const dsd_app_iq_capture_info info = inspect(&p, kName);
    expect("a finalized capture is complete", info.state == DSD_APP_IQ_CAPTURE_COMPLETE);
    expect("its bytes", info.file_bytes == 64U && info.data_bytes == 64U && info.effective_bytes == 64U);
    expect("its rate, sample size and centre",
           info.sample_rate_hz == 1536000U && info.sample_bytes == 2U && info.center_frequency_hz == 460125000ULL);
    expect("its format and backend", strcmp(info.sample_format, "cu8") == 0 && strcmp(info.source_backend, "rtl") == 0);
    expect("its start", strlen(info.started_utc) == 20U && info.started_utc[19] == 'Z');
    expect("it ran to its stream's end", info.end_reason[0] == '\0' && !info.size_limit_reached);
    pair_remove(&p);
}

/* The sidecar the writer opens with says 0 bytes until it is finalized: interrupted, its length read from the file. */
static void
test_unfinalized_is_interrupted(void) {
    pair_paths p;
    pair_init(&p);
    dsd_iq_capture_writer* writer = open_writer(&p);
    expect("a writer opens", writer != NULL);
    if (writer == NULL) {
        pair_remove(&p);
        return;
    }
    const dsd_app_iq_capture_info empty = inspect(&p, kName);
    expect("an open capture is interrupted", empty.state == DSD_APP_IQ_CAPTURE_INTERRUPTED && empty.data_bytes == 0U);
    close_writer(writer);
    pair_remove(&p);
}

/* A data file longer or shorter than the finalized sidecar says: interrupted, never complete. */
static void
test_size_disagreement_is_interrupted(void) {
    pair_paths p;
    pair_init(&p);
    expect("a capture is written", make_complete(&p, 32U) == 0);
    FILE* fp = dsd_fopen_private(p.data, "ab");
    expect("data opened", fp != NULL);
    if (fp != NULL) {
        static const uint8_t more[4] = {1, 2, 3, 4};
        (void)fwrite(more, 1U, sizeof more, fp);
        (void)fclose(fp);
    }
    dsd_app_iq_capture_info info = inspect(&p, kName);
    expect("a longer data file is interrupted",
           info.state == DSD_APP_IQ_CAPTURE_INTERRUPTED && info.data_bytes == 32U && info.file_bytes == 36U);
    expect("shortened", write_text(p.data, "abcd") == 0);
    info = inspect(&p, kName);
    expect("a shorter data file is interrupted",
           info.state == DSD_APP_IQ_CAPTURE_INTERRUPTED && info.effective_bytes == 4U);
    pair_remove(&p);
}

/* A sidecar that names its data file twice, spells the key with an escape, names another file, or holds an escape in
 * the name is malformed before any general reader sees it; so is an unreadable or oversized one. */
static void
test_ambiguous_or_foreign_sidecar_is_malformed(void) {
    pair_paths p;
    pair_init(&p);
    expect("a capture is written", make_complete(&p, 16U) == 0);
    char text[8192];
    char edited[8192];
    expect("sidecar read", read_text(p.meta, text, sizeof text) == 0);
    const char* key = "\"data_file\": \"dsdneo_20261220_101500Z.iq\"";
    expect("the sidecar names its data file", strstr(text, key) != NULL);

    static const struct {
        const char* why;
        const char* to;
    } k_cases[] = {
        {"a second data_file", "\"data_file\": \"dsdneo_20261220_101500Z.iq\", \"data_file\": \"other.iq\""},
        {"an escaped key", "\"data\\u005ffile\": \"dsdneo_20261220_101500Z.iq\""},
        {"another file", "\"data_file\": \"other.iq\""},
        {"an escape in the name", "\"data_file\": \"dsdneo_20261220_101500Z\\u002eiq\""},
    };

    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        replace_first(text, key, k_cases[i].to, edited, sizeof edited);
        expect("edited sidecar written", write_text(p.meta, edited) == 0);
        const dsd_app_iq_capture_info info = inspect(&p, kName);
        if (info.state != DSD_APP_IQ_CAPTURE_MALFORMED) {
            DSD_FPRINTF(stderr, "FAIL: %s is not malformed (state %d)\n", k_cases[i].why, (int)info.state);
            g_failures++;
        }
    }
    expect("restored", write_text(p.meta, text) == 0);
    expect("the restored pair is complete", inspect(&p, kName).state == DSD_APP_IQ_CAPTURE_COMPLETE);
    expect("asked for another name, malformed", inspect(&p, "other.iq").state == DSD_APP_IQ_CAPTURE_MALFORMED);
    dsd_app_iq_capture_info info;
    expect("a bound below the sidecar: unchecked, not damaged",
           dsd_app_iq_capture_inspect(p.meta, kName, 64U, &info) == 0 && info.state == DSD_APP_IQ_CAPTURE_UNCHECKED
               && info.data_bytes == 0U && info.sample_rate_hz == 0U);
    expect("not JSON", write_text(p.meta, "{\"data_file\": \"dsdneo_20261220_101500Z.iq\", ") == 0);
    expect("an unreadable sidecar is malformed", inspect(&p, kName).state == DSD_APP_IQ_CAPTURE_MALFORMED);
    expect("an unterminated string", write_text(p.meta, "{\"data_file\": \"dsdneo_20261220_101500Z.iq") == 0);
    expect("is malformed", inspect(&p, kName).state == DSD_APP_IQ_CAPTURE_MALFORMED);
    pair_remove(&p);
}

/* A data_file text inside another field's string value is no key: a source argument that quotes it stays complete. */
static void
test_quoted_name_in_a_value_is_no_key(void) {
    pair_paths p;
    pair_init(&p);
    expect("a capture is written", make_complete(&p, 16U) == 0);
    char text[8192];
    char edited[8192];
    expect("sidecar read", read_text(p.meta, text, sizeof text) == 0);
    replace_first(text, "\"source_args\": \"index=0\"", "\"source_args\": \"x \\\"data_file\\\": \\\"other.iq\\\"\"",
                  edited, sizeof edited);
    expect("edited sidecar written", write_text(p.meta, edited) == 0);
    expect("still complete", inspect(&p, kName).state == DSD_APP_IQ_CAPTURE_COMPLETE);
    pair_remove(&p);
}

/* A finalized pair whose sizes agree but whose timeline the strict reader refuses (a RETUNE never closed by its RESET,
 * which the permissive metadata read accepts) is malformed, never complete. */
static void
test_strict_refusal_is_malformed(void) {
    pair_paths p;
    pair_init(&p);
    dsd_iq_capture_writer* writer = open_writer(&p);
    expect("a writer opens", writer != NULL);
    if (writer == NULL) {
        pair_remove(&p);
        return;
    }
    static const uint8_t samples[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    expect("samples taken", dsd_iq_capture_submit(writer, samples, sizeof samples) == DSD_IQ_OK);
    dsd_iq_event ev;
    DSD_MEMSET(&ev, 0, sizeof ev);
    ev.kind = DSD_IQ_EVENT_RETUNE;
    ev.center_frequency_hz = 460250000ULL;
    ev.capture_center_frequency_hz = 460634000ULL;
    ev.sample_rate_hz = 1536000U;
    DSD_SNPRINTF(ev.reason, sizeof ev.reason, "%s", "frequency");
    expect("retune recorded", dsd_iq_capture_record_event(writer, &ev) == DSD_IQ_OK);
    expect("more samples", dsd_iq_capture_submit(writer, samples, sizeof samples) == DSD_IQ_OK);
    close_writer(writer);
    const dsd_app_iq_capture_info info = inspect(&p, kName);
    expect("an unmatched retune is malformed", info.state == DSD_APP_IQ_CAPTURE_MALFORMED);
    pair_remove(&p);
}

/* What the writer does when it finalizes, between the bounded check and the replay reader's reads: another file at the
   sidecar's path, here one past the bound. */
typedef struct {
    const char* meta;
    size_t pad;
} replace_ctx;

static void
replace_sidecar(void* opaque) {
    const replace_ctx* ctx = (const replace_ctx*)opaque;
    char text[4096];
    expect("the sidecar is read", read_text(ctx->meta, text, sizeof text) == 0);
    const char* tmp_suffix = ".swap";
    char tmp[DSD_TEST_PATH_MAX + 8];
    DSD_SNPRINTF(tmp, sizeof tmp, "%s%s", ctx->meta, tmp_suffix);
    FILE* fp = dsd_fopen_private(tmp, "wb");
    expect("a replacement opens", fp != NULL);
    if (fp == NULL) {
        return;
    }
    (void)fputs(text, fp);
    for (size_t i = 0; i < ctx->pad; ++i) {
        (void)fputc(' ', fp);
    }
    expect("written", fclose(fp) == 0);
    expect("replaced", dsd_replace_file_with_temp(tmp, ctx->meta) == 0);
}

/* The bound holds for the bytes the replay reader parses: a sidecar replaced after the check is not taken as checked,
   unchecked when the new one is over the bound, interrupted while it is not. */
static void
test_sidecar_replaced_during_the_check(void) {
    pair_paths p;
    pair_init(&p);
    expect("a capture is written", make_complete(&p, 64U) == 0);
    const uint64_t bound = 8192U;
    replace_ctx big = {p.meta, 9000U};
    dsd_app_iq_capture_info info;
    expect("inspected", dsd_app_iq_capture_inspect_between(p.meta, kName, bound, &info, replace_sidecar, &big) == 0);
    expect("over the bound after the check: unchecked", info.state == DSD_APP_IQ_CAPTURE_UNCHECKED);
    expect("a capture is written again", make_complete(&p, 64U) == 0);
    replace_ctx small = {p.meta, 1U};
    expect("inspected", dsd_app_iq_capture_inspect_between(p.meta, kName, bound, &info, replace_sidecar, &small) == 0);
    expect("another file within the bound: interrupted", info.state == DSD_APP_IQ_CAPTURE_INTERRUPTED);
    expect("unchanged, complete", inspect(&p, kName).state == DSD_APP_IQ_CAPTURE_COMPLETE);
    pair_remove(&p);
}

static void
test_arguments(void) {
    dsd_app_iq_capture_info info;
    expect("no sidecar path", dsd_app_iq_capture_inspect(NULL, kName, 1U, &info) == -1);
    expect("an empty name", dsd_app_iq_capture_inspect("x.iq.json", "", 1U, &info) == -1);
    expect("no output", dsd_app_iq_capture_inspect("x.iq.json", kName, 1U, NULL) == -1);
    expect("a missing sidecar is malformed",
           dsd_app_iq_capture_inspect("/nonexistent/x.iq.json", kName, 1024U, &info) == 0
               && info.state == DSD_APP_IQ_CAPTURE_MALFORMED);
}

int
main(void) {
    test_arguments();
    test_complete();
    test_unfinalized_is_interrupted();
    test_size_disagreement_is_interrupted();
    test_ambiguous_or_foreign_sidecar_is_malformed();
    test_quoted_name_in_a_value_is_no_key();
    test_strict_refusal_is_malformed();
    test_sidecar_replaced_during_the_check();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "APP_CONTROL_IQ_CAPTURE_CHECK: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("APP_CONTROL_IQ_CAPTURE_CHECK: OK\n");
    return 0;
}
