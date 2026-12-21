// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Issue #940: a capture list's classification of one dsd-neo I/Q capture pair, through the replay reader. */

#include <dsd-neo/app_control/iq_capture_check.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/io/iq_replay.h>
#include <dsd-neo/io/iq_types.h>
#include <dsd-neo/platform/file_compat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "iq_capture_check_internal.h"

/* What the sidecar's own text says of its data file: how many object keys name it, and whether the one value is a
   string with no escape equal to the expected name. A key written with an escape (which may spell the name) or a string
   that never closes breaks the scan: the writer writes neither. */
typedef struct {
    int keys;
    int value_matches;
    int broken;
} data_file_scan;

/* The end (one past the closing quote) of the JSON string that opens at text[at], or 0 when it never closes;
   @p escaped is set when it holds a backslash. */
static size_t
json_string_end(const char* text, size_t len, size_t at, int* escaped) {
    *escaped = 0;
    for (size_t i = at + 1U; i < len; i++) {
        if (text[i] == '\\') {
            *escaped = 1;
            i++;
            continue;
        }
        if (text[i] == '"') {
            return i + 1U;
        }
    }
    return 0U;
}

static size_t
skip_space(const char* text, size_t len, size_t at) {
    while (at < len && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n' || text[at] == '\r')) {
        at++;
    }
    return at;
}

/* The key from @p start to @p end (its quotes included) is data_file. */
static int
key_names_data_file(const char* text, size_t start, size_t end) {
    static const char kName[] = "\"data_file\"";
    return end - start == sizeof(kName) - 1U && memcmp(text + start, kName, sizeof(kName) - 1U) == 0;
}

/* After a data_file key's ':' at @p at: whether its value is the string @p want, written with no escape. */
static int
value_is(const char* text, size_t len, size_t at, const char* want) {
    at = skip_space(text, len, at);
    if (at >= len || text[at] != '"') {
        return 0;
    }
    int escaped = 0;
    const size_t end = json_string_end(text, len, at, &escaped);
    const size_t want_len = strlen(want);
    return end != 0U && !escaped && end - at - 2U == want_len && memcmp(text + at + 1U, want, want_len) == 0;
}

static data_file_scan
scan_data_file(const char* text, size_t len, const char* want) {
    data_file_scan scan = {0, 0, 0};
    size_t i = 0U;
    while (i < len) {
        if (text[i] != '"') {
            i++;
            continue;
        }
        int escaped = 0;
        const size_t end = json_string_end(text, len, i, &escaped);
        if (end == 0U) {
            scan.broken = 1;
            return scan;
        }
        const size_t after = skip_space(text, len, end);
        if (after < len && text[after] == ':') {
            if (escaped) {
                scan.broken = 1;
                return scan;
            }
            if (key_names_data_file(text, i, end)) {
                scan.keys++;
                scan.value_matches = value_is(text, len, after + 1U, want);
            }
        }
        i = end;
    }
    return scan;
}

/* The sidecar's text, NUL-terminated, when it is a regular file of at most @p max_bytes; NULL otherwise, with
   @p too_large set when it is a regular file over the bound. @p st is the file as it was read. */
static char*
read_bounded(const char* path, uint64_t max_bytes, size_t* out_len, int* too_large, dsd_stat_t* st) {
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return NULL;
    }
    if (dsd_fstat(dsd_fileno(fp), st) != 0) {
        (void)fclose(fp);
        return NULL; // an I/O failure: not known to be large
    }
    if (st->st_size < 0 || (uint64_t)st->st_size > max_bytes) {
        *too_large = st->st_size >= 0;
        (void)fclose(fp);
        return NULL;
    }
    const size_t size = (size_t)st->st_size;
    char* text = (char*)malloc(size + 1U);
    if (text == NULL) {
        (void)fclose(fp);
        return NULL;
    }
    const size_t got = fread(text, 1U, size, fp);
    (void)fclose(fp);
    if (got != size) {
        free(text);
        return NULL;
    }
    text[size] = '\0';
    *out_len = size;
    return text;
}

/* Whether the sidecar's text names @p data_name as its one data file; @p too_large is set for a sidecar over
   @p max_bytes, which is not read, and @p st to the file as it was read. */
static int
sidecar_names_only(const char* sidecar_path, const char* data_name, uint64_t max_bytes, int* too_large,
                   dsd_stat_t* st) {
    size_t len = 0U;
    char* text = read_bounded(sidecar_path, max_bytes, &len, too_large, st);
    if (text == NULL) {
        return 0;
    }
    const data_file_scan scan = scan_data_file(text, len, data_name);
    free(text);
    return !scan.broken && scan.keys == 1 && scan.value_matches;
}

/* Whether @p path's last component is @p name. */
static int
path_ends_with_name(const char* path, const char* name) {
    const char* slash = strrchr(path, '/');
    const char* bslash = strrchr(path, '\\');
    const char* base = slash;
    if (bslash != NULL && (base == NULL || bslash > base)) {
        base = bslash;
    }
    return strcmp(base != NULL ? base + 1 : path, name) == 0;
}

static void
fill_from_config(const dsd_iq_replay_config* cfg, dsd_app_iq_capture_info* out) {
    out->data_bytes = cfg->data_bytes;
    out->sample_rate_hz = cfg->sample_rate_hz;
    out->sample_bytes = (uint32_t)dsd_iq_sample_format_alignment_bytes(cfg->format);
    out->center_frequency_hz = cfg->center_frequency_hz;
    out->size_limit_reached = cfg->size_limit_reached ? 1 : 0;
    out->capture_drops = cfg->capture_drops;
    out->input_ring_drops = cfg->input_ring_drops;
    const char* format = dsd_iq_sample_format_name(cfg->format);
    DSD_SNPRINTF(out->sample_format, sizeof out->sample_format, "%s", format != NULL ? format : "");
    DSD_SNPRINTF(out->started_utc, sizeof out->started_utc, "%s", cfg->capture_started_utc);
    DSD_SNPRINTF(out->end_reason, sizeof out->end_reason, "%s", cfg->capture_end_reason);
    DSD_SNPRINTF(out->source_backend, sizeof out->source_backend, "%s", cfg->source_backend);
}

/* Whether the sidecar at @p path is no longer the file @p checked describes (another file, size or modification time,
   or gone); @p too_large is set when the file there now is over @p max_bytes. */
static int
sidecar_changed(const char* path, const dsd_stat_t* checked, uint64_t max_bytes, int* too_large) {
    dsd_stat_t now;
    if (dsd_stat_path(path, &now) != 0) {
        return 1;
    }
    *too_large = now.st_size >= 0 && (uint64_t)now.st_size > max_bytes;
    return now.st_size != checked->st_size || now.st_mtime != checked->st_mtime || now.st_ino != checked->st_ino
           || now.st_dev != checked->st_dev;
}

/* The data file's size, or -1 when it is no regular file. */
static int64_t
data_file_size(const char* path) {
    dsd_stat_t st;
    if (dsd_stat_path(path, &st) != 0 || !dsd_stat_is_regular(&st) || st.st_size < 0) {
        return -1;
    }
    return (int64_t)st.st_size;
}

/* A finalized capture whose sizes agree is complete when the full open, strict events and all, takes it. */
static dsd_app_iq_capture_state
strict_state(const char* sidecar_path) {
    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    dsd_iq_replay_source* src = NULL;
    char err[256] = {0};
    const int rc = dsd_iq_replay_open(sidecar_path, &cfg, &src, err, sizeof err);
    if (src != NULL) {
        dsd_iq_replay_close(src);
    }
    const int sidecar = cfg.container == DSD_IQ_REPLAY_CONTAINER_SIDECAR;
    if (rc == DSD_IQ_OK) {
        dsd_iq_replay_config_clear(&cfg);
    }
    return rc == DSD_IQ_OK && sidecar ? DSD_APP_IQ_CAPTURE_COMPLETE : DSD_APP_IQ_CAPTURE_MALFORMED;
}

/* The state of a pair whose sidecar the permissive reader took as @p cfg, with a data file of @p file_bytes. */
static dsd_app_iq_capture_state
classify(const char* sidecar_path, const dsd_iq_replay_config* cfg, uint64_t file_bytes, uint64_t* effective) {
    uint64_t measured = 0U;
    int mismatch = 0;
    if (dsd_iq_replay_compute_effective_bytes(cfg->data_bytes, file_bytes, cfg->format, &measured, &mismatch)
        != DSD_IQ_OK) {
        return DSD_APP_IQ_CAPTURE_MALFORMED;
    }
    *effective = measured;
    if (cfg->data_bytes == 0U || mismatch || measured != cfg->data_bytes) {
        return DSD_APP_IQ_CAPTURE_INTERRUPTED;
    }
    return strict_state(sidecar_path);
}

int
dsd_app_iq_capture_inspect(const char* sidecar_path, const char* data_name, uint64_t max_sidecar_bytes,
                           dsd_app_iq_capture_info* out) {
    return dsd_app_iq_capture_inspect_between(sidecar_path, data_name, max_sidecar_bytes, out, NULL, NULL);
}

int
dsd_app_iq_capture_inspect_between(const char* sidecar_path, const char* data_name, uint64_t max_sidecar_bytes,
                                   dsd_app_iq_capture_info* out, dsd_app_iq_capture_between_fn between, void* ctx) {
    if (sidecar_path == NULL || sidecar_path[0] == '\0' || data_name == NULL || data_name[0] == '\0' || out == NULL) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof *out);
    out->state = DSD_APP_IQ_CAPTURE_MALFORMED;
    int too_large = 0;
    dsd_stat_t checked;
    DSD_MEMSET(&checked, 0, sizeof checked);
    if (!sidecar_names_only(sidecar_path, data_name, max_sidecar_bytes, &too_large, &checked)) {
        if (too_large) {
            out->state = DSD_APP_IQ_CAPTURE_UNCHECKED;
        }
        return 0;
    }
    if (between != NULL) {
        between(ctx);
    }
    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    char err[256] = {0};
    if (dsd_iq_replay_read_metadata(sidecar_path, &cfg, err, sizeof err) != DSD_IQ_OK) {
        return 0;
    }
    const int64_t size = data_file_size(cfg.data_path);
    if (cfg.container == DSD_IQ_REPLAY_CONTAINER_SIDECAR && path_ends_with_name(cfg.data_path, data_name)
        && size >= 0) {
        fill_from_config(&cfg, out);
        out->file_bytes = (uint64_t)size;
        out->state = classify(sidecar_path, &cfg, out->file_bytes, &out->effective_bytes);
    }
    dsd_iq_replay_config_clear(&cfg);
    // The replay reader opens the path again: the bound and the name check hold for what it parsed only when the file
    // is still the one checked (the writer replaces its sidecar when it finalizes).
    const int changed = sidecar_changed(sidecar_path, &checked, max_sidecar_bytes, &too_large);
    if (changed) {
        out->state = too_large ? DSD_APP_IQ_CAPTURE_UNCHECKED : DSD_APP_IQ_CAPTURE_INTERRUPTED;
    }
    return 0;
}
