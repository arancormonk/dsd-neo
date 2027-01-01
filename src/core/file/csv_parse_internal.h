// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Line and token helpers shared by the core CSV importers.
 *
 * Module-private: dsd_import.c (channel map, group list, key lists, mapping
 * CSVs) and p25_bandplan_csv.c parse with the same trimming, splitting and
 * strict number rules so every file kind rejects the same malformed cells.
 */

#ifndef DSD_NEO_SRC_CORE_FILE_CSV_PARSE_INTERNAL_H_
#define DSD_NEO_SRC_CORE_FILE_CSV_PARSE_INTERNAL_H_

#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/id_pattern.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BSIZE               999
#define CSV_IMPORT_PATH_MAX DSD_PATH_USER_READ_MAX

/* Reads one physical line byte by byte so the content count does not depend on string
 * termination. Returns 1 with the line in buffer (NUL-terminated, at most size-1 content
 * bytes kept), 0 at EOF with nothing read, -1 on a stream error. The LF or CRLF
 * terminator is consumed and not counted. *overlong is set when the line carried more than
 * size-1 content bytes or a NUL byte; every byte of such a line is consumed here, so the
 * next call starts on the next physical line and a continuation can never become a row. */
static inline int
csv_read_line(FILE* fp, char* buffer, size_t size, int* overlong) {
    size_t n = 0;
    int c = EOF;
    int last = EOF;
    int seen_nul = 0;
    int got = 0;
    *overlong = 0;
    while ((c = fgetc(fp)) != EOF) {
        got = 1;
        if (c == '\n') {
            break;
        }
        if (c == '\0') {
            seen_nul = 1;
        }
        if (n + 1 < size) {
            buffer[n] = (char)c;
        }
        if (n <= size) {
            n++;
        }
        last = c;
    }
    if (ferror(fp)) {
        return -1;
    }
    if (!got) {
        return 0;
    }
    if (c == '\n' && last == '\r') {
        n--; /* CRLF: the CR is part of the terminator, not content. */
    }
    buffer[n < size ? n : size - 1] = '\0';
    *overlong = (n > size - 1 || seen_nul) ? 1 : 0;
    return 1;
}

/* Every CSV a session loads is opened here, apart from the trunk-scan target list (trunk_scan.c), and so is on this
 * program's lease before it is read (<dsd-neo/core/managed_share.h>); one that cannot be is refused as unreadable, EBUSY.
 * @p resolved receives the path that is opened, also when nothing is there; "" when none was tried.
 * @p quiet logs nothing on failure: a caller whose missing file is expected (a re-read that finds the file deleted)
 * reports what it needs from errno itself. */
static inline FILE*
csv_open_user_read_file_logged(const char* label, const char* requested, char* resolved, size_t resolved_size,
                               int quiet) {
    if (!label || !requested || requested[0] == '\0' || !resolved || resolved_size == 0) {
        if (!quiet) {
            LOG_ERROR("CSV import path is missing.\n");
        }
        return NULL;
    }

    resolved[0] = '\0';
    FILE* fp = NULL;
    if (dsd_managed_use(requested) >= 0 && dsd_path_expand_user(requested, resolved, resolved_size) == 0) {
        fp = dsd_path_fopen_resolved_read_file(resolved, NULL, 0);
    }
    if (fp == NULL) {
        // Callers tell a missing file from an unreadable one by errno; the log must not change it.
        const int open_errno = errno;
        if (!quiet) {
            LOG_ERROR("Unable to open %s '%s'\n", label, requested);
        }
        errno = open_errno;
        return NULL;
    }
    return fp;
}

static inline FILE*
csv_open_user_read_file(const char* label, const char* requested, char* resolved, size_t resolved_size) {
    return csv_open_user_read_file_logged(label, requested, resolved, resolved_size, 0);
}

static inline void
trim_eol(char* s) {
    if (!s) {
        return;
    }
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
        s[--n] = '\0';
    }
}

static inline int
is_ascii_space(unsigned char c) {
    return (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v');
}

/*
 * A blank line is filler, not a data row. Editors and several exporters leave a
 * trailing empty line; counting it would make the dry-run validators report a
 * clean file as "N rows skipped" (and the group importer warn about it).
 */
static inline int
csv_line_is_blank(const char* s) {
    if (!s) {
        return 1;
    }
    for (const unsigned char* p = (const unsigned char*)s; *p != '\0'; p++) {
        if (!is_ascii_space(*p)) {
            return 0;
        }
    }
    return 1;
}

/* Account for one data line. Blank lines are filler; invalid physical lines count
 * once and never reach a field parser. Validators suppress per-row diagnostics. */
static inline int
csv_data_row_ready(const char* buffer, int invalid, const char* filename, unsigned row, dsd_csv_validation* stats) {
    if (!invalid && csv_line_is_blank(buffer)) {
        return 0;
    }
    if (stats) {
        stats->total++;
        if (invalid) {
            stats->skipped++;
        }
    } else if (invalid) {
        LOG_WARN("CSV file '%s' row %u is overlong or contains NUL; skipped.\n", filename, row);
    }
    return !invalid;
}

static inline char*
trim_ws(char* s) {
    if (s == NULL) {
        return NULL;
    }
    size_t start = 0;
    size_t len = strlen(s);
    while (start < len && is_ascii_space((unsigned char)s[start])) {
        start++;
    }
    while (len > start && is_ascii_space((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    return s + start;
}

static inline int
csv_parse_u32_token(const char* token, uint32_t* out) {
    unsigned long long v = 0;
    char* end = NULL;
    const char* p = token;
    if (!token || !out) {
        return 0;
    }
    while (*p != '\0' && is_ascii_space((unsigned char)*p)) {
        p++;
    }
    if (*p == '\0' || *p == '+' || *p == '-') {
        return 0;
    }
    errno = 0;
    v = strtoull(p, &end, 10);
    if (errno != 0 || end == p || v > UINT32_MAX) {
        return 0;
    }
    while (*end != '\0' && is_ascii_space((unsigned char)*end)) {
        end++;
    }
    if (*end != '\0') {
        return 0;
    }
    *out = (uint32_t)v;
    return 1;
}

/* The ID kinds csv_parse_id_field() reports; equal to dsd_tg_policy_row_kind's values. */
enum { CSV_ID_EXACT = 0, CSV_ID_RANGE = 1, CSV_ID_PATTERN = 2 };

static inline int
csv_parse_single_id(const char* token, uint32_t* out_start, uint32_t* out_end, int* out_kind) {
    if (!token || !out_start || !out_end || !out_kind) {
        return 0;
    }
    if (!csv_parse_u32_token(token, out_start)) {
        return 0;
    }
    *out_end = *out_start;
    *out_kind = CSV_ID_EXACT;
    return 1;
}

static inline int
csv_parse_range_id(char* token, char* dash, uint32_t* out_start, uint32_t* out_end, int* out_kind) {
    uint32_t start = 0;
    uint32_t end = 0;
    if (!token || !dash || !out_start || !out_end || !out_kind) {
        return 0;
    }
    if (strchr(dash + 1, '-') != NULL) {
        return 0;
    }

    *dash = '\0';
    const char* start_token = trim_ws(token);
    const char* end_token = trim_ws(dash + 1);
    if (!start_token || !end_token || start_token[0] == '\0' || end_token[0] == '\0') {
        return 0;
    }
    if (!csv_parse_u32_token(start_token, &start) || !csv_parse_u32_token(end_token, &end)) {
        return 0;
    }
    if (start > end) {
        return 0;
    }
    *out_start = start;
    *out_end = end;
    *out_kind = (start != end) ? CSV_ID_RANGE : CSV_ID_EXACT;
    return 1;
}

/*
 * Parse an id cell: one decimal ID, a start-end range, or a digit pattern (<dsd-neo/core/id_pattern.h>; any cell with
 * x, X or *). A pattern sets *out_kind to CSV_ID_PATTERN, both bounds to 0 and @p out_pattern to its canonical form;
 * with a NULL @p out_pattern the caller takes no patterns and a pattern cell is rejected. Returns 1 when parsed.
 */
static inline int
csv_parse_id_field(char* token, uint32_t* out_start, uint32_t* out_end, int* out_kind, dsd_id_pattern* out_pattern) {
    if (!token || !out_start || !out_end || !out_kind) {
        return 0;
    }
    token = trim_ws(token);
    if (!token || token[0] == '\0') {
        return 0;
    }
    if (dsd_id_pattern_is_candidate(token)) {
        if (!out_pattern || dsd_id_pattern_parse(token, out_pattern) != 0) {
            return 0;
        }
        *out_start = 0;
        *out_end = 0;
        *out_kind = CSV_ID_PATTERN;
        return 1;
    }

    char* dash = strchr(token, '-');
    if (!dash) {
        return csv_parse_single_id(token, out_start, out_end, out_kind);
    }
    return csv_parse_range_id(token, dash, out_start, out_end, out_kind);
}

static inline const char*
skip_ascii_space(const char* token) {
    while (*token != '\0' && is_ascii_space((unsigned char)*token)) {
        token++;
    }
    return token;
}

static inline int
parse_hex_u64_strict(const char* token, unsigned long long* out) {
    if (token == NULL || out == NULL) {
        return 0;
    }

    token = skip_ascii_space(token);
    if (token[0] == '0' && (token[1] == 'x' || token[1] == 'X')) {
        token += 2;
    }

    const unsigned char* p = (const unsigned char*)token;
    const unsigned char* end = p;
    while (*end != '\0' && !is_ascii_space(*end)) {
        end++;
    }
    p = end;
    while (*p != '\0') {
        if (is_ascii_space(*p)) {
            p++;
            continue;
        }
        return 0;
    }

    uint64_t parsed = 0U;
    if (dsd_parse_hex_u64_n(token, (size_t)(end - (const unsigned char*)token), &parsed) != 0) {
        return 0;
    }
    *out = (unsigned long long)parsed;
    return 1;
}

static inline int
parse_dec_u64_strict(const char* token, unsigned long long* out) {
    char* end = NULL;
    unsigned long long v = 0ULL;
    if (token == NULL || out == NULL) {
        return 0;
    }
    while (*token != '\0' && is_ascii_space((unsigned char)*token)) {
        token++;
    }
    if (*token == '\0' || *token == '-' || *token == '+') {
        return 0;
    }
    errno = 0;
    v = strtoull(token, &end, 10);
    if (errno != 0 || end == token) {
        return 0;
    }
    while (*end != '\0' && is_ascii_space((unsigned char)*end)) {
        end++;
    }
    if (*end != '\0') {
        return 0;
    }
    *out = v;
    return 1;
}

static inline int
parse_dec_long_strict(const char* token, long int* out) {
    char* end = NULL;
    long int v = 0;
    if (token == NULL || out == NULL) {
        return 0;
    }
    while (*token != '\0' && is_ascii_space((unsigned char)*token)) {
        token++;
    }
    if (*token == '\0') {
        return 0;
    }
    errno = 0;
    v = strtol(token, &end, 10);
    if (errno != 0 || end == token) {
        return 0;
    }
    while (*end != '\0' && is_ascii_space((unsigned char)*end)) {
        end++;
    }
    if (*end != '\0') {
        return 0;
    }
    *out = v;
    return 1;
}

static inline size_t
csv_split_preserve_empty(char* line, char** fields, size_t max_fields) {
    size_t count = 0;
    char* p = line;
    if (!line || !fields || max_fields == 0) {
        return 0;
    }
    fields[count++] = p;
    while (*p != '\0') {
        if (*p == ',') {
            *p = '\0';
            if (count < max_fields) {
                fields[count++] = p + 1;
            }
        }
        p++;
    }
    return count;
}

static inline int
csv_ascii_casecmp(const char* a, const char* b) {
    if (!a || !b) {
        return (a == b) ? 0 : 1;
    }
    while (*a && *b) {
        unsigned char ca = (unsigned char)dsd_ascii_tolower((unsigned char)*a);
        unsigned char cb = (unsigned char)dsd_ascii_tolower((unsigned char)*b);
        if (ca != cb) {
            return (int)ca - (int)cb;
        }
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

/* What csv_parse_bool_cell() found in a cell. */
enum { CSV_CELL_INVALID = -1, CSV_CELL_MISSING = 0, CSV_CELL_OK = 1 };

/* An on/off policy cell (group list, radio list): true/yes/on/1 or false/no/off/0, case-insensitive and trimmed in
 * place. An empty cell is CSV_CELL_MISSING (the default applies); anything else is CSV_CELL_INVALID. */
static inline int
csv_parse_bool_cell(char* token, int* out) {
    if (!token || !out) {
        return CSV_CELL_INVALID;
    }
    const char* p = trim_ws(token);
    if (!p || p[0] == '\0') {
        return CSV_CELL_MISSING;
    }
    if (csv_ascii_casecmp(p, "true") == 0 || csv_ascii_casecmp(p, "yes") == 0 || csv_ascii_casecmp(p, "on") == 0
        || strcmp(p, "1") == 0) {
        *out = 1;
        return CSV_CELL_OK;
    }
    if (csv_ascii_casecmp(p, "false") == 0 || csv_ascii_casecmp(p, "no") == 0 || csv_ascii_casecmp(p, "off") == 0
        || strcmp(p, "0") == 0) {
        *out = 0;
        return CSV_CELL_OK;
    }
    return CSV_CELL_INVALID;
}

/* Where a policy row came from, for its diagnostics ("<file_kind> file '<filename>' row N ..."), and whether to keep
 * them quiet. */
typedef struct {
    const char* file_kind;
    const char* filename;
    unsigned int row;
    int quiet;
} csv_row_origin;

/* One row's media cells and which of them the row set (has_*). */
typedef struct {
    uint8_t* audio;
    uint8_t* record;
    uint8_t* stream;
    int has_audio;
    int has_record;
    int has_stream;
} csv_media_cells;

/* Whether the row set record or stream on. */
static inline int
csv_media_cells_set_record_or_stream(const csv_media_cells* m) {
    return (m->has_record && *m->record) || (m->has_stream && *m->stream);
}

/* Apply the mode rules to one row's media cells: a blocking mode forces audio, record and stream off, and audio off
 * forces record and stream off. Overriding a cell the row set warns unless the origin is quiet. */
static inline void
csv_enforce_media_cells(const csv_row_origin* origin, int mode_blocking, const csv_media_cells* m) {
    if (!origin || !m || !m->audio || !m->record || !m->stream) {
        return;
    }
    if (mode_blocking) {
        if (!origin->quiet && ((m->has_audio && *m->audio) || csv_media_cells_set_record_or_stream(m))) {
            LOG_WARN("WARNING: %s file '%s' row %u has blocking mode with enabled media flags; forcing media off.\n",
                     origin->file_kind, origin->filename, origin->row);
        }
        *m->audio = 0u;
        *m->record = 0u;
        *m->stream = 0u;
        return;
    }
    if (*m->audio == 0u && csv_media_cells_set_record_or_stream(m)) {
        if (!origin->quiet) {
            LOG_WARN("WARNING: %s file '%s' row %u sets audio off with record/stream on; forcing record/stream off.\n",
                     origin->file_kind, origin->filename, origin->row);
        }
        *m->record = 0u;
        *m->stream = 0u;
    }
}

/*
 * P25 band-plan CSV parse loop, shared by the importer and the dry-run validator
 * (dsd_csv_validate_p25_bandplan_file). Parses `path` into `rows` (capacity
 * DSD_P25_BANDPLAN_MAX_ROWS) and returns the stored row count, or -1 when the file
 * could not be opened. `stats`, when non-NULL, receives total/accepted counts and
 * silences the per-row diagnostics. `filename` receives the resolved path.
 */
struct p25_bandplan_row;
int csv_p25_bandplan_parse_file(const char* path, struct p25_bandplan_row* rows, struct dsd_csv_validation* stats,
                                char* filename, size_t filename_size);

#endif /* DSD_NEO_SRC_CORE_FILE_CSV_PARSE_INTERNAL_H_ */
