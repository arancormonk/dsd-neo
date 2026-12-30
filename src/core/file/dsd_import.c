// SPDX-License-Identifier: ISC
#include <dsd-neo/core/alias_learn.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/dmr_key_map.h>
#include <dsd-neo/core/id_pattern.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/secret_redaction.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../util/key_set_internal.h"
#include "../util/talkgroup_policy_internal.h"
#include "csv_parse_internal.h"
#include "vertex_map_internal.h"

static int
csv_rkey_index(unsigned long long keynumber, unsigned long long offset, size_t* out_index) {
    const size_t capacity = sizeof(((dsd_state*)0)->rkey_array) / sizeof(((dsd_state*)0)->rkey_array[0]);
    const unsigned long long capacity_ull = (unsigned long long)capacity;
    if (out_index == NULL || keynumber >= capacity_ull || offset >= capacity_ull) {
        return 0;
    }
    if (keynumber > capacity_ull - 1ULL - offset) {
        return 0;
    }
    *out_index = (size_t)(keynumber + offset);
    return 1;
}

enum group_parse_value_result {
    GROUP_PARSE_VALUE_MISSING = CSV_CELL_MISSING,
    GROUP_PARSE_VALUE_OK = CSV_CELL_OK,
    GROUP_PARSE_VALUE_INVALID = CSV_CELL_INVALID,
};

static int
group_parse_priority_field(char* token, int* out) {
    const char* p = NULL;
    char* end = NULL;
    long v = 0;
    if (!token || !out) {
        return GROUP_PARSE_VALUE_INVALID;
    }
    p = trim_ws(token);
    if (!p || p[0] == '\0') {
        return GROUP_PARSE_VALUE_MISSING;
    }
    if (*p == '+' || *p == '-') {
        return GROUP_PARSE_VALUE_INVALID;
    }
    errno = 0;
    v = strtol(p, &end, 10);
    if (errno != 0 || end == p) {
        return GROUP_PARSE_VALUE_INVALID;
    }
    while (*end != '\0' && is_ascii_space((unsigned char)*end)) {
        end++;
    }
    if (*end != '\0' || v < 0 || v > 100) {
        return GROUP_PARSE_VALUE_INVALID;
    }
    *out = (int)v;
    return GROUP_PARSE_VALUE_OK;
}

typedef dsd_tg_policy_group_header group_policy_header;

static group_policy_header
group_parse_policy_header(char* header_line) {
    group_policy_header info = {0};
    char* fields[16];
    static const char* expected[] = {"preempt", "audio", "record", "stream", "tags"};
    size_t field_count = csv_split_preserve_empty(header_line, fields, sizeof(fields) / sizeof(fields[0]));
    size_t expected_idx = 0;

    if (field_count < 4) {
        return info;
    }
    if (csv_ascii_casecmp(trim_ws(fields[3]), "priority") != 0) {
        const char* col = trim_ws(fields[3]);
        info.basic_tags = csv_ascii_casecmp(col, "tag") == 0 || csv_ascii_casecmp(col, "tags") == 0
                          || csv_ascii_casecmp(col, "category") == 0;
        return info;
    }
    info.policy_active = 1;
    info.prefix_len = 1;

    for (size_t i = 4; i < field_count && expected_idx < (sizeof(expected) / sizeof(expected[0])); i++) {
        const char* col = trim_ws(fields[i]);
        if (csv_ascii_casecmp(col, expected[expected_idx]) == 0) {
            info.prefix_len++;
            expected_idx++;
            continue;
        }
        info.invalid_order = 1;
        break;
    }

    return info;
}

_Static_assert((int)CSV_ID_EXACT == (int)DSD_TG_POLICY_ROW_EXACT && (int)CSV_ID_RANGE == (int)DSD_TG_POLICY_ROW_RANGE
                   && (int)CSV_ID_PATTERN == (int)DSD_TG_POLICY_ROW_PATTERN,
               "csv_parse_id_field() kinds are group-list row kinds");

static void
group_entry_init(dsd_tg_policy_entry* entry, uint32_t id_start, uint32_t id_end, int kind,
                 const dsd_id_pattern* pattern, const char* mode_field, const char* name_field, unsigned int row_count,
                 int* out_mode_blocking) {
    if (!entry || !out_mode_blocking) {
        return;
    }
    DSD_MEMSET(entry, 0, sizeof(*entry));
    entry->id_start = id_start;
    entry->id_end = id_end;
    entry->kind = (uint8_t)kind;
    if (kind == DSD_TG_POLICY_ROW_PATTERN && pattern) {
        DSD_SNPRINTF(entry->pattern, sizeof(entry->pattern), "%s", pattern->text);
    }
    entry->source = DSD_TG_POLICY_SOURCE_IMPORTED;
    entry->row = row_count;
    DSD_SNPRINTF(entry->mode, sizeof(entry->mode), "%s", mode_field ? mode_field : "");
    DSD_SNPRINTF(entry->name, sizeof(entry->name), "%s", name_field ? name_field : "");
    entry->priority = 0;
    entry->preempt = 0;
    *out_mode_blocking = dsd_tg_policy_mode_blocks(entry->mode);
    entry->audio = *out_mode_blocking ? 0u : 1u;
    entry->record = entry->audio;
    entry->stream = entry->audio;
}

static void
group_apply_optional_bool_field(const csv_row_origin* at, const char* label, char* token, uint8_t* target,
                                int* has_flag) {
    int parsed = 0;
    int br = csv_parse_bool_cell(token, &parsed);
    if (br == GROUP_PARSE_VALUE_OK) {
        *target = parsed ? 1u : 0u;
        if (has_flag) {
            *has_flag = 1;
        }
        return;
    }
    if (br == GROUP_PARSE_VALUE_INVALID && !at->quiet) {
        LOG_WARN("WARNING: Group file '%s' row %u has invalid %s value '%s'; using default.\n", at->filename, at->row,
                 label, token);
    }
}

static void
group_apply_priority_field(const group_policy_header* header, const csv_row_origin* at, size_t field_count,
                           char** fields, dsd_tg_policy_entry* entry) {
    if (!header || !fields || !entry) {
        return;
    }
    if (header->prefix_len >= 1 && field_count > 3) {
        int parsed_priority = 0;
        int pr = group_parse_priority_field(fields[3], &parsed_priority);
        if (pr == GROUP_PARSE_VALUE_OK) {
            entry->priority = parsed_priority;
        } else if (pr == GROUP_PARSE_VALUE_INVALID) {
            if (!at->quiet) {
                LOG_WARN("WARNING: Group file '%s' row %u has invalid priority '%s'; defaulting to 0.\n", at->filename,
                         at->row, fields[3]);
            }
            entry->priority = 0;
        }
    }
}

static void
group_apply_preempt_field(const group_policy_header* header, const csv_row_origin* at, size_t field_count,
                          char** fields, dsd_tg_policy_entry* entry) {
    if (!header || !fields || !entry) {
        return;
    }
    if (header->prefix_len >= 2 && field_count > 4) {
        int parsed = 0;
        int br = csv_parse_bool_cell(fields[4], &parsed);
        if (br == GROUP_PARSE_VALUE_OK) {
            entry->preempt = parsed ? 1u : 0u;
        } else if (br == GROUP_PARSE_VALUE_INVALID) {
            if (!at->quiet) {
                LOG_WARN("WARNING: Group file '%s' row %u has invalid preempt value '%s'; defaulting to false.\n",
                         at->filename, at->row, fields[4]);
            }
            entry->preempt = 0;
        }
    }
}

static void
group_apply_media_fields(const group_policy_header* header, const csv_row_origin* at, size_t field_count, char** fields,
                         dsd_tg_policy_entry* entry, int* has_audio, int* has_record, int* has_stream) {
    if (!header || !fields || !entry || !has_audio || !has_record || !has_stream) {
        return;
    }
    if (header->prefix_len >= 3 && field_count > 5) {
        group_apply_optional_bool_field(at, "audio", fields[5], &entry->audio, has_audio);
    }
    if (header->prefix_len >= 4 && field_count > 6) {
        group_apply_optional_bool_field(at, "record", fields[6], &entry->record, has_record);
    }
    if (header->prefix_len >= 5 && field_count > 7) {
        group_apply_optional_bool_field(at, "stream", fields[7], &entry->stream, has_stream);
    }
}

static void
group_enforce_media_constraints(const csv_row_origin* at, dsd_tg_policy_entry* entry, int mode_blocking, int has_audio,
                                int has_record, int has_stream) {
    if (!entry) {
        return;
    }
    const csv_media_cells media = {&entry->audio, &entry->record, &entry->stream, has_audio, has_record, has_stream};
    csv_enforce_media_cells(at, mode_blocking, &media);
}

static void
group_apply_policy_fields(const group_policy_header* header, const csv_row_origin* at, size_t field_count,
                          char** fields, dsd_tg_policy_entry* entry, int mode_blocking) {
    int has_audio = 0;
    int has_record = 0;
    int has_stream = 0;

    if (!header || !entry || !fields || !header->policy_active) {
        return;
    }

    group_apply_priority_field(header, at, field_count, fields, entry);
    group_apply_preempt_field(header, at, field_count, fields, entry);
    group_apply_media_fields(header, at, field_count, fields, entry, &has_audio, &has_record, &has_stream);
    group_enforce_media_constraints(at, entry, mode_blocking, has_audio, has_record, has_stream);
}

static void
group_apply_tags_field(const group_policy_header* header, size_t field_count, char** fields,
                       dsd_tg_policy_entry* entry) {
    const char* value = NULL;
    if (!header || !fields || !entry) {
        return;
    }
    if (header->policy_active && header->prefix_len >= 6 && field_count > 8) {
        value = trim_ws(fields[8]);
    } else if (!header->policy_active && header->basic_tags && field_count > 3) {
        value = trim_ws(fields[3]);
    }
    if (value) {
        DSD_SNPRINTF(entry->tags, sizeof(entry->tags), "%s", value);
    }
}

/* The first column a group header does not model: past `id,mode,name`, its tags column, or its policy prefix. */
static size_t
group_first_unmodelled_column(const group_policy_header* header) {
    if (header->policy_active) {
        return (size_t)3U + (size_t)header->prefix_len;
    }
    return header->basic_tags ? 4U : 3U;
}

/* A learned alias row dsd-neo wrote with its scope (a `scope=` cell past the modelled columns,
 * <dsd-neo/core/alias_learn.h>) loads as the learned row it was: scoped, and replaceable by a later alias of that
 * scope. Only a learned alias's form takes the cell: an exact row in mode `D`. On a talkgroup or user row (any other
 * mode, the `DE` lockout included) the cell is reported and ignored, so a hand-typed cell never turns a talkgroup row
 * or a lockout into a radio's alias. Without a cell (or on a range or pattern row) the row loads
 * as an imported row, as before. */
/* The cells one group file row is split into, at most. */
enum { GROUP_ROW_FIELDS_MAX = 32 };

static void
group_apply_scope_field(const group_policy_header* header, const csv_row_origin* at, size_t field_count, char** fields,
                        dsd_tg_policy_entry* entry) {
    if (entry->kind != DSD_TG_POLICY_ROW_EXACT) {
        return;
    }
    for (size_t i = group_first_unmodelled_column(header); i < field_count && i < GROUP_ROW_FIELDS_MAX; i++) {
        const char* cell = trim_ws(fields[i]);
        dsd_alias_scope scope;
        const int parsed = dsd_tg_policy_scope_parse(cell, &scope);
        if (parsed == 0) {
            continue;
        }
        const int learned_form = strcmp(entry->mode, "D") == 0;
        if (parsed > 0 && learned_form) {
            entry->scope = scope;
            entry->source = DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS;
        } else if (parsed > 0 && !at->quiet) {
            LOG_WARN("WARNING: Group file '%s' row %u has a scope on a mode %s row, which is not a learned alias; "
                     "loaded without it.\n",
                     at->filename, at->row, entry->mode);
        } else if (parsed < 0 && !at->quiet) {
            LOG_WARN("WARNING: Group file '%s' row %u has invalid scope '%s'; loaded without it.\n", at->filename,
                     at->row, cell);
        }
        return;
    }
}

/* What one pass over a group file found so far. stats (may be NULL) is the dry-run validator's tally. With neither a
 * state nor a store the pass only hashes the rows it would store (hash_only); a quiet pass logs no row diagnostics
 * (the file's rows were reported when it was loaded), nor a file it cannot open (a check before a rewrite finds a
 * deleted file missing, and its caller reports an unreadable one). quiet_open alone keeps only the open quiet, for a
 * caller that reports the failure itself (csvGroupImportPathReported()). */
typedef struct {
    dsd_state* state;
    dsd_tg_policy_store* store;
    dsd_csv_validation* stats;
    dsd_tg_policy_load_report report;
    group_policy_header header;
    uint64_t rows_hash;     /* dsd_tg_policy_rows_hash_fold() over the rows stored so far */
    dsd_file_object_t file; /* which file was read, when managed; zero-filled for none */
    uint8_t managed;        /* a managed file, on the session's lease (dsd_managed_use()) */
    uint8_t hash_only;
    uint8_t as_written; /* the path is opened as it stands, and is on the lease already */
    uint8_t quiet;
    uint8_t quiet_open;
    char filename[CSV_IMPORT_PATH_MAX];
} group_import_pass;

static int
group_commit_entry(group_import_pass* pass, const dsd_tg_policy_entry* entry, unsigned int row_count,
                   size_t* dropped_policy_alloc_rows) {
    int rc = 0;
    if (!pass || !entry || !dropped_policy_alloc_rows) {
        return -1;
    }

    if (pass->store) {
        rc = dsd_tg_policy_store_append(pass->store, entry);
    } else if (!pass->state) {
        rc = pass->hash_only ? 0 : -1;
    } else if (entry->kind == DSD_TG_POLICY_ROW_RANGE) {
        rc = dsd_tg_policy_add_range_entry(pass->state, entry);
    } else if (entry->kind == DSD_TG_POLICY_ROW_PATTERN) {
        rc = dsd_tg_policy_add_pattern_entry(pass->state, entry);
    } else {
        rc = dsd_tg_policy_append_exact(pass->state, entry);
    }
    // A stored row always folds; a hash-only pass refuses here what a store would refuse.
    if (rc == 0) {
        rc = dsd_tg_policy_rows_hash_fold(&pass->rows_hash, entry);
    }
    if (rc == -1) {
        (*dropped_policy_alloc_rows)++;
        return rc;
    }
    if (rc == 1 && !pass->quiet) {
        static const char* const kinds[] = {"exact entry", "range", "pattern"};
        LOG_WARN("WARNING: Group file '%s' row %u has invalid %s and was skipped.\n", pass->filename, row_count,
                 entry->kind < 3u ? kinds[entry->kind] : "entry");
    }
    return rc;
}

/** @brief Parse and commit one group data row. @return 0 when the row loaded. */
static int
group_import_row(group_import_pass* pass, unsigned int row_count, char* buffer, size_t* dropped_policy_alloc_rows) {
    const csv_row_origin at = {"Group", pass->filename, row_count, pass->quiet};
    const group_policy_header* header = &pass->header;
    char* fields[GROUP_ROW_FIELDS_MAX];
    size_t field_count = 0;
    uint32_t id_start = 0;
    uint32_t id_end = 0;
    int kind = 0;
    dsd_id_pattern pattern = {{0}, 0, 0};
    const char* mode_field = NULL;
    const char* name_field = NULL;
    dsd_tg_policy_entry entry;
    int mode_blocking = 0;

    field_count = csv_split_preserve_empty(buffer, fields, sizeof(fields) / sizeof(fields[0]));
    if (field_count < 3) {
        if (!at.quiet) {
            LOG_WARN("WARNING: Group file '%s' row %u missing required fields; skipping.\n", at.filename, at.row);
        }
        return -1;
    }

    // A failed parse may have trimmed the cell in place; report it as written once trimmed.
    if (!csv_parse_id_field(fields[0], &id_start, &id_end, &kind, &pattern)) {
        const char* id_text = trim_ws(fields[0]);
        if (!at.quiet) {
            LOG_WARN("WARNING: Group file '%s' row %u has invalid %s '%s'; skipping.\n", at.filename, at.row,
                     dsd_id_pattern_is_candidate(id_text) ? "pattern" : "id", id_text);
        }
        return -1;
    }

    mode_field = trim_ws(fields[1]);
    name_field = fields[2];
    group_entry_init(&entry, id_start, id_end, kind, &pattern, mode_field, name_field, row_count, &mode_blocking);
    group_apply_policy_fields(header, &at, field_count, fields, &entry, mode_blocking);
    group_apply_tags_field(header, field_count, fields, &entry);
    group_apply_scope_field(header, &at, field_count, fields, &entry);
    return group_commit_entry(pass, &entry, row_count, dropped_policy_alloc_rows);
}

static void
group_import_header(group_import_pass* pass, const char* line) {
    char header_copy[BSIZE];
    DSD_SNPRINTF(header_copy, sizeof(header_copy), "%s", line);
    pass->header = group_parse_policy_header(header_copy);
    if (pass->header.policy_active && pass->header.invalid_order && !pass->quiet) {
        LOG_WARN("WARNING: Group file '%s' header optional policy columns are out of order; ignoring "
                 "mismatched and later "
                 "optional columns.\n",
                 pass->filename);
    }
}

/* One data line: loaded, skipped as malformed, or read but not stored for want of memory. */
static void
group_import_data_line(group_import_pass* pass, unsigned int row_count, char* buffer, int invalid_line) {
    dsd_csv_validation quiet_tally = {0U, 0U, 0U};
    dsd_csv_validation* tally = (pass->quiet && !pass->stats) ? &quiet_tally : pass->stats;
    if (!csv_data_row_ready(buffer, invalid_line, pass->filename, row_count, tally)) {
        if (invalid_line) {
            pass->report.skipped++;
        }
        return;
    }
    size_t dropped = 0;
    if (group_import_row(pass, row_count, buffer, &dropped) == 0) {
        pass->report.accepted++;
        if (pass->stats) {
            pass->stats->accepted++;
        }
    } else if (dropped > 0) {
        pass->report.failed++;
    } else {
        pass->report.skipped++;
    }
}

/* Rows dropped for want of memory are a warning, as they always were: the import keeps
 * what it could load, and the report marks it incomplete. A read error is a failure, since
 * the file was not fully read. */
static int
group_import_finish(FILE* fp, group_import_pass* pass) {
    if (pass->report.failed > 0) {
        LOG_WARN("WARNING: Group file '%s' skipped %u rows due to policy allocation failure.\n", pass->filename,
                 pass->report.failed);
    }
    if (ferror(fp)) {
        pass->report.unreadable = 1;
    }
    fclose(fp);
    return pass->report.unreadable ? -1 : 0;
}

static FILE*
group_import_open(const char* path, group_import_pass* pass) {
    return pass->as_written ? dsd_fopen_existing_regular_file(path, "rb")
                            : csv_open_user_read_file_logged("group file", path, pass->filename, sizeof pass->filename,
                                                             pass->quiet || pass->quiet_open);
}

/* Read @p group_file_path into the pass's state or store; the pass's report says what the read found. */
static int
group_import_read(const char* group_file_path, group_import_pass* pass) {
    char buffer[BSIZE];
    FILE* fp = NULL;
    unsigned int row_count = 0;

    if (!group_file_path || group_file_path[0] == '\0' || (!pass->state && !pass->store && !pass->hash_only)) {
        return -1;
    }

    // Not every open failure sets errno (a path that does not expand), and only ENOENT means the file is missing.
    errno = 0;
    fp = group_import_open(group_file_path, pass);
    if (fp == NULL) {
        pass->report.not_found = errno == ENOENT;
        pass->report.unreadable = !pass->report.not_found;
        pass->managed = pass->report.not_found && !pass->hash_only && dsd_managed_use(group_file_path) > 0;
        return -1;
    }
    pass->managed = !pass->hash_only && dsd_managed_use(group_file_path) > 0;
    if (pass->managed) {
        (void)dsd_stream_object(fp, &pass->file); // unknown, it is no file's: then nothing is written over it
    }

    int invalid_line = 0;
    while (csv_read_line(fp, buffer, sizeof(buffer), &invalid_line) > 0) {
        row_count++;
        trim_eol(buffer);

        if (row_count == 1) {
            if (!invalid_line) {
                group_import_header(pass, buffer);
            }
            continue; //don't want labels
        }
        group_import_data_line(pass, row_count, buffer, invalid_line);
    }

    return group_import_finish(fp, pass);
}

static void
group_import_pass_init(group_import_pass* pass, dsd_state* state, dsd_tg_policy_store* store,
                       dsd_csv_validation* stats) {
    DSD_MEMSET(pass, 0, sizeof *pass);
    pass->state = state;
    pass->store = store;
    pass->stats = stats;
    pass->hash_only = !state && !store;
    pass->quiet = pass->hash_only;
    pass->rows_hash = DSD_TG_POLICY_ROWS_HASH_INIT;
    DSD_SNPRINTF(pass->filename, sizeof pass->filename, "%s", "filename.csv");
}

/* stats may be NULL; when set, counts data rows so a dry run can report them. report (may be NULL) says what the read
 * found, failures included; rows_hash (may be NULL) takes the hash of the rows it stored. */
static int
group_import_path(const char* group_file_path, dsd_state* state, dsd_csv_validation* stats,
                  dsd_tg_policy_load_report* report, uint64_t* rows_hash) {
    group_import_pass pass;
    group_import_pass_init(&pass, state, NULL, stats);
    const int rc = group_import_read(group_file_path, &pass);
    if (report) {
        *report = pass.report;
    }
    if (rows_hash) {
        *rows_hash = pass.rows_hash;
    }
    return rc;
}

static int
group_import_path_stats(const char* path, dsd_state* state, dsd_csv_validation* stats) {
    return state ? group_import_path(path, state, stats, NULL, NULL) : -1;
}

int
dsd_tg_policy_rows_hash_written(const char* path, uint64_t* hash, dsd_tg_policy_load_report* report) {
    group_import_pass pass;
    group_import_pass_init(&pass, NULL, NULL, NULL);
    pass.as_written = 1;
    const int rc = group_import_read(path, &pass);
    *hash = pass.rows_hash;
    if (report) {
        *report = pass.report;
    }
    return rc;
}

int
dsd_tg_policy_rows_hash_file(const char* path, uint64_t* hash, dsd_tg_policy_load_report* report) {
    dsd_tg_policy_load_report counts;
    DSD_MEMSET(&counts, 0, sizeof counts);
    const int rc = hash ? group_import_path(path, NULL, NULL, &counts, hash) : -1;
    if (report) {
        *report = counts;
    }
    return rc;
}

void
dsd_tg_policy_group_header_parse(const char* header_line, dsd_tg_policy_group_header* out) {
    char header_copy[BSIZE];
    if (!out) {
        return;
    }
    // As the importer's read leaves the first line: its terminator trimmed.
    DSD_SNPRINTF(header_copy, sizeof header_copy, "%s", header_line ? header_line : "");
    trim_eol(header_copy);
    *out = group_parse_policy_header(header_copy);
}

int
dsd_tg_policy_rows_hash_line(uint64_t* hash, const dsd_tg_policy_group_header* header, char* line) {
    if (!hash || !header || !line) {
        return 0;
    }
    // Only what a quiet hash-only row reads; the file name is never printed.
    group_import_pass pass;
    pass.state = NULL;
    pass.store = NULL;
    pass.stats = NULL;
    DSD_MEMSET(&pass.report, 0, sizeof pass.report);
    pass.header = *header;
    pass.rows_hash = *hash;
    pass.hash_only = 1;
    pass.quiet = 1;
    pass.filename[0] = '\0';
    const size_t len = strlen(line);
    trim_eol(line);
    group_import_data_line(&pass, 2u, line, len >= BSIZE - 1U);
    *hash = pass.rows_hash;
    return pass.report.accepted > 0u;
}

/* The one line an incomplete load gets (dsd_tg_policy_load_report_incomplete()): why, and that the list is not
 * written back. */
static void
group_log_incomplete(const char* path, const dsd_tg_policy_load_report* report) {
    const char* why = "it could not be read to the end";
    if (report->failed > 0u) {
        why = "some rows could not be stored (out of memory)";
    } else if (!report->unreadable) {
        why = "none of its rows could be used";
    }
    LOG_WARN("WARNING: Group file '%s' loaded incomplete: %s. Talkgroup changes will not be saved to it until it is "
             "reloaded.\n",
             path, why);
}

int
dsd_tg_policy_load_counted(const char* path, dsd_tg_policy_store** out, dsd_tg_policy_load_report* report) {
    dsd_tg_policy_load_report counts;
    DSD_MEMSET(&counts, 0, sizeof counts);
    if (report) {
        *report = counts;
    }
    if (!out) {
        return -1;
    }
    dsd_tg_policy_store* store = dsd_tg_policy_store_create();
    if (!store) {
        return -1;
    }
    group_import_pass pass;
    group_import_pass_init(&pass, NULL, store, NULL);
    const int rc = group_import_read(path, &pass);
    counts = pass.report;
    if (report) {
        *report = counts;
    }
    if (rc != 0) {
        dsd_tg_policy_release(store);
        return -1;
    }
    if (dsd_tg_policy_load_report_incomplete(&counts)) {
        dsd_tg_policy_store_mark_incomplete(store);
    }
    dsd_tg_policy_store_set_baseline(store, path, pass.rows_hash);
    if (pass.managed) {
        dsd_tg_policy_store_guard_file(store, &pass.file);
    }
    *out = store;
    return 0;
}

int
dsd_tg_policy_load(const char* path, dsd_tg_policy_store** out) {
    dsd_tg_policy_load_report counts;
    const int rc = dsd_tg_policy_load_counted(path, out, &counts);
    if (rc == 0 && dsd_tg_policy_load_report_incomplete(&counts)) {
        group_log_incomplete(path, &counts);
    }
    return rc;
}

/* Why a live group import failed: the state could not carry the list (no memory) before anything about the file. */
static dsd_group_import_failure
group_import_failure_of(int rc, int store_failed, const dsd_tg_policy_load_report* counts) {
    if (rc == 0) {
        return DSD_GROUP_IMPORT_OK;
    }
    if (store_failed) {
        return DSD_GROUP_IMPORT_NO_MEMORY;
    }
    return counts->not_found ? DSD_GROUP_IMPORT_NOT_FOUND : DSD_GROUP_IMPORT_UNREADABLE;
}

/* Startup and bootstrap imports add the rows to the live list. Rows read before a read error stay loaded, so an
 * incomplete load marks the list rather than dropping it: it decodes with what loaded, and is not written back. */
int
csvGroupImportPathReported(const char* group_file_path, dsd_state* state, int quiet_open,
                           dsd_group_import_failure* failure) {
    if (failure) {
        *failure = DSD_GROUP_IMPORT_UNREADABLE;
    }
    if (!state) {
        return -1;
    }
    group_import_pass pass;
    group_import_pass_init(&pass, state, NULL, NULL);
    pass.quiet_open = quiet_open ? 1u : 0u;
    int rc = group_import_read(group_file_path, &pass);
    const dsd_tg_policy_load_report counts = pass.report;
    int store_failed = 0;
    if (dsd_tg_policy_load_report_incomplete(&counts)) {
        group_log_incomplete(group_file_path, &counts);
        store_failed = dsd_tg_policy_mark_incomplete(state) != 0;
    }
    // The file's rows as just read: the list's baseline for it (a header-only file too). A file not there yet holds no
    // rows: that is its baseline, so a file that appears later with rows written outside dsd-neo (or by a scan row's
    // list naming it) is not overwritten unchecked; one still missing, or empty, is written as before.
    if (!store_failed && (rc == 0 || counts.not_found)) {
        store_failed = dsd_tg_policy_set_baseline(state, group_file_path, pass.rows_hash) != 0;
        if (pass.managed && !store_failed) {
            dsd_tg_policy_guard_file(state, &pass.file);
        }
    }
    if (store_failed) {
        rc = -1;
    }
    if (failure) {
        *failure = group_import_failure_of(rc, store_failed, &counts);
    }
    return rc;
}

int
csvGroupImportPath(const char* group_file_path, dsd_state* state) {
    return csvGroupImportPathReported(group_file_path, state, 0, NULL);
}

int
csvGroupImport(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    return csvGroupImportPath(opts->group_in_file, state);
}

/*
 * A channel map row is `channel,frequency_hz`, which is the same shape as a
 * decimal key row (`key_id,value`) -- nothing in the file distinguishes them,
 * and the header line is free text by convention, so it cannot either. Picking
 * a key list as a channel map used to load its values as frequencies: the
 * doc's own example row `2,70` became a channel at 70 Hz, which the trunking SM
 * would then try to tune.
 *
 * The low end sits under any HF-capable SoapySDR device; the high end is
 * DSD_TRUNK_FREQ_MAX_HZ, the highest frequency a trunk channel is stored and
 * tuned at on every platform, far above any trunking band. It is not a band
 * plan -- it only rejects numbers that cannot be trunk channel frequencies,
 * including the 0 a blank column parses to. A row past the ceiling is refused
 * here rather than stored, so it can never reach a tuner that would wrap it.
 */
#define CSV_CHAN_FREQ_MIN_HZ 100000L

static int
csv_chan_freq_plausible(long int freq) {
    return freq >= CSV_CHAN_FREQ_MIN_HZ && freq <= DSD_TRUNK_FREQ_MAX_HZ;
}

/* The IDEN before a channel key's '-': at most 3 characters, decimal digits with blanks around them (no sign), 0..15.
   Read in place from @p text's first @p len bytes. Returns 1 and @p out, else 0. */
static int
csv_chan_parse_iden(const char* text, size_t len, unsigned long long* out) {
    if (len >= 4U) {
        return 0;
    }
    size_t i = 0U;
    while (i < len && is_ascii_space((unsigned char)text[i])) {
        i++;
    }
    unsigned long long value = 0ULL;
    size_t digits = 0U;
    while (i < len && text[i] >= '0' && text[i] <= '9') {
        value = (value * 10ULL) + (unsigned long long)(text[i] - '0');
        digits++;
        i++;
    }
    while (i < len && is_ascii_space((unsigned char)text[i])) {
        i++;
    }
    if (digits == 0U || i != len || value > 15ULL) {
        return 0;
    }
    *out = value;
    return 1;
}

/*
 * The key column takes three spellings of one 16-bit key: plain decimal (the
 * historical form), 0x-prefixed hex (what the P25 UI prints, "Active Ch: 2A46"),
 * and <iden>-<chan> -- identifier 0-15, a dash, decimal channel 0-4095 -- the
 * way DSDPlus writes the same channel (2-2630), packed as (iden << 12) | chan.
 * Anything else returns 0 and the caller skips the row, as it always has: the
 * decimal key list that shares this row shape never puts a dash or 0x in its id
 * column, so the content classification above is unchanged.
 */
static int
csv_chan_parse_key(const char* token, long int* out) {
    const char* p = skip_ascii_space(token);
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        unsigned long long hex = 0ULL;
        if (!parse_hex_u64_strict(p, &hex) || hex > 0xFFFFULL) {
            return 0;
        }
        *out = (long int)hex;
        return 1;
    }
    const char* dash = strchr(p, '-');
    if (dash != NULL && dash != p) {
        unsigned long long iden = 0ULL;
        unsigned long long chan = 0ULL;
        if (!csv_chan_parse_iden(p, (size_t)(dash - p), &iden) || !parse_dec_u64_strict(dash + 1, &chan)
            || chan > 0xFFFULL) {
            return 0;
        }
        *out = (long int)((iden << 12) | chan);
        return 1;
    }
    return parse_dec_long_strict(p, out);
}

int
dsd_csv_channel_has_slot(const char* channel) {
    long int parsed = -1;
    return channel && csv_chan_parse_key(channel, &parsed) && parsed >= 0 && parsed < 0xFFFF;
}

static int
csv_chan_import_apply_field(dsd_state* state, int field_count, const char* field, long int* chan_number,
                            int* freq_parsed) {
    if (!state || !field || !chan_number) {
        return 0;
    }
    if (field_count == 0) {
        long int parsed_chan = 0;
        if (csv_chan_parse_key(field, &parsed_chan)) {
            *chan_number = parsed_chan;
        } else {
            *chan_number = -1;
        }
        return 0;
    }
    if (field_count != 1) {
        return 0;
    }

    if (*chan_number < 0 || *chan_number >= 0xFFFF) {
        return 0;
    }

    long int freq = 0;
    const int usable = parse_dec_long_strict(field, &freq) && csv_chan_freq_plausible(freq);
    if (usable) {
        dsd_state_set_trunk_chan_freq(state, (uint32_t)*chan_number, freq);
        if (freq_parsed) {
            *freq_parsed = 1;
        }
    }

    if (state->lcn_freq_count < 0) {
        return 0;
    }
    if (dsd_state_trunk_lcn_reserve(state, (size_t)state->lcn_freq_count + 1) != 0) {
        LOG_ERROR("channel map import out of memory\n");
        return -1;
    }

    // The LCN list is positional -- EDACS reads it in row order -- so a row the
    // map refused still has to take its slot, as a 0 every consumer reads as
    // "unknown". Dropping it would renumber every LCN below it. Slots past the
    // 26 embedded entries land in the heap tail via dsd_state_trunk_lcn_slot().
    (void)dsd_state_trunk_lcn_freq_write(state, state->lcn_freq_count, usable ? freq : 0L);
    dsd_state_trunk_lcn_count_raise(state, state->lcn_freq_count + 1); // keep tally of number of Frequencies imported
    return 0;
}

/*
 * Key list rows (-k, -K) are read by position (issue #1037 B15): an empty cell stays a cell, so a value can never
 * slide into the column before it. Each cell is trimmed and checked whole; a row is staged, and only a row whose every
 * cell holds is written to the keyring. Diagnostics name the row and column, never a value.
 */
enum { KEY_ROW_OK = 0, KEY_ROW_EMPTY, KEY_ROW_MALFORMED, KEY_ROW_NO_SLOT };

typedef struct {
    int problem; /* KEY_ROW_* */
    int column;  /* 1-based column of an empty or malformed cell */
} key_row_check;

static key_row_check
key_row_problem(int problem, int column) {
    key_row_check check = {problem, column};
    return check;
}

/* The cell at @p index of a split row, trimmed in place; "" past the cells the row has. */
static const char*
key_row_cell(char** cells, size_t count, size_t index) {
    return index < count ? trim_ws(cells[index]) : "";
}

static void
key_row_warn(const char* filename, int row, key_row_check check, const char* number_kind) {
    /* The row and column are formatted first, so no numeric conversion shares a log line with a key word. */
    char row_text[24];
    char cell_text[48];
    (void)DSD_SNPRINTF(row_text, sizeof row_text, "row %d", row);
    (void)DSD_SNPRINTF(cell_text, sizeof cell_text, "%s: column %d", row_text, check.column);
    if (check.problem == KEY_ROW_EMPTY) {
        LOG_WARN("Key file '%s' %s is empty; row skipped.\n", filename, cell_text);
    } else if (check.problem == KEY_ROW_MALFORMED) {
        LOG_WARN("Key file '%s' %s is not a %s number; row skipped.\n", filename, cell_text, number_kind);
    } else if (check.problem == KEY_ROW_NO_SLOT) {
        LOG_WARN("Key file '%s' %s: the key ID is out of range; row skipped.\n", filename, row_text);
    }
}

/* A -k row, staged: the key ID and the value (both decimal) in its first two cells; any later cell is a note. */
typedef struct {
    unsigned long long value; /* the value's low 40 bits */
    size_t slot;              /* the key ID, hashed down to 16 bits when it is above 65535 */
    int hashed;
} key_dec_row;

static key_row_check
key_dec_parse_row(char* line, key_dec_row* row) {
    char* cells[3] = {NULL, NULL, NULL};
    const size_t count = csv_split_preserve_empty(line, cells, sizeof cells / sizeof cells[0]);
    const char* id_cell = key_row_cell(cells, count, 0);
    const char* value_cell = key_row_cell(cells, count, 1);
    unsigned long long id = 0;
    if (id_cell[0] == '\0') {
        return key_row_problem(KEY_ROW_EMPTY, 1);
    }
    if (!parse_dec_u64_strict(id_cell, &id)) {
        return key_row_problem(KEY_ROW_MALFORMED, 1);
    }
    if (value_cell[0] == '\0') {
        return key_row_problem(KEY_ROW_EMPTY, 2);
    }
    if (!parse_dec_u64_strict(value_cell, &row->value)) {
        return key_row_problem(KEY_ROW_MALFORMED, 2);
    }
    row->value &= 0xFFFFFFFFFFULL; // doesn't exceed 40-bit value
    row->hashed = id > 0xFFFFULL;
    row->slot = row->hashed ? (size_t)keyring_destination_index((uint32_t)(id & 0xFFFFFFULL)) : (size_t)id;
    return key_row_problem(KEY_ROW_OK, 0);
}

static void
key_dec_commit_row(dsd_state* state, const key_dec_row* row) {
    state->rkey_array[row->slot] = row->value;
    state->rkey_array_loaded[row->slot] = 1U;
}

/* A load writes the keys it reads; a dry run (the validators) counts them into throwaway state. Only a load refuses a
   file whole, whatever statistics its caller asks for. */
typedef enum { KEY_IMPORT_LOAD = 0, KEY_IMPORT_DRY_RUN } key_import_mode;

typedef struct {
    unsigned int rows;     /* data rows: blank lines excluded, overlong or NUL lines included */
    unsigned int accepted; /* rows written */
} key_import_tally;

/* Counts @p buffer as a data row when it is one (see csv_data_row_ready()). */
static void
key_import_count_row(key_import_tally* tally, const char* buffer, int invalid_line) {
    if (invalid_line || !csv_line_is_blank(buffer)) {
        tally->rows++;
    }
}

/* Closes @p fp and judges the file: a read error fails it, and so does a load of a file with data rows none of which
   was accepted (issue #1037 S6). Such a file wrote nothing, so the keys loaded before stay; a header-only file loads
   nothing and succeeds, as before. */
static int
key_import_finish(FILE* fp, key_import_mode mode, const char* filename, const key_import_tally* tally) {
    int rc = ferror(fp) ? -1 : 0;
    fclose(fp);
    if (rc == 0 && mode == KEY_IMPORT_LOAD && tally->rows != 0U && tally->accepted == 0U) {
        LOG_ERROR("Key file '%s' has no usable row; no key was changed.\n", filename);
        rc = -1;
    }
    return rc;
}

/*
 * The channel map's columns past the frequency have always been free-text notes
 * -- two shipped examples put commas in theirs -- so metadata opts in by header
 * name at any field index >= 2. Unknown fields stay notes; the first name wins,
 * and duplicated mode/key headers reject the file.
 */
enum {
    CHAN_NUMBER,
    CHAN_FREQUENCY,
    CHAN_NAME,
    CHAN_MODE,
    CHAN_KEYS_HEX,
    CHAN_KEYS_DEC,
    CHAN_SINGLE_HEX,
    CHAN_SINGLE_DEC,
    CHAN_OPTIONS,
    CHAN_FIELD_COUNT
};

typedef struct {
    int index[CHAN_FIELD_COUNT];
    int count; /**< columns the header names, notes included */
} chan_header_cols;

/* Walk every field, retaining only the named columns, and the field right after the options cell in @p after_options
   (NULL when there is none), which a comma inside the cell would have cut off. No field-count truncation. */
static size_t
chan_select_fields(char* line, const chan_header_cols* cols, char** fields, char** after_options) {
    size_t count = 0;
    char* cell = line;
    for (int i = 0; i < CHAN_FIELD_COUNT; i++) {
        fields[i] = NULL;
    }
    *after_options = NULL;
    while (cell) {
        char* next = strchr(cell, ',');
        if (next) {
            *next++ = '\0';
        }
        for (int i = 0; i < CHAN_FIELD_COUNT; i++) {
            if (cols->index[i] >= 0 && (size_t)cols->index[i] == count) {
                fields[i] = cell;
            }
        }
        if (cols->index[CHAN_OPTIONS] >= 0 && (size_t)cols->index[CHAN_OPTIONS] + 1U == count) {
            *after_options = cell;
        }
        count++;
        cell = next;
    }
    return count;
}

static const char*
chan_key_cell(char** fields, size_t field_count, int idx) {
    if (idx < 0 || (size_t)idx >= field_count || !fields[idx]) {
        return NULL;
    }
    return trim_ws(fields[idx]);
}

static int
chan_key_cell_present(const char* cell) {
    return cell != NULL && cell[0] != '\0';
}

static int
chan_resolve_key_cell(const char* base_path, const char* cell, char* out, size_t out_sz, int row_number) {
    if (!cell || cell[0] == '\0') {
        return 0;
    }
    if (dsd_path_resolve_relative_to_file(base_path, cell, out, out_sz) != 0) {
        char row_text[32] = "?";
        (void)DSD_SNPRINTF(row_text, sizeof(row_text), "%d", row_number);
        LOG_ERROR("channel map file '%s' row %s: key path is too long or invalid\n", base_path, row_text);
        return -1;
    }
    return 0;
}

static int
chan_parse_header(char* header_line, chan_header_cols* out) {
    static const char* const names[CHAN_FIELD_COUNT] = {
        "", "", "name", "mode", "keys_hex_csv", "keys_dec_csv", "single_key_hex", "single_key_dec", "options"};
    for (int i = 0; i < CHAN_FIELD_COUNT; i++) {
        out->index[i] = i < 2 ? i : -1;
    }
    char* cell = header_line;
    int index = 0;
    while (cell) {
        char* next = strchr(cell, ',');
        if (next) {
            *next++ = '\0';
        }
        const char* name = trim_ws(cell);
        if (csv_ascii_casecmp(name, "relevant_CLI_switches") == 0) {
            name = "options";
        }
        for (int i = CHAN_NAME; index >= 2 && i < CHAN_FIELD_COUNT; i++) {
            if (csv_ascii_casecmp(name, names[i]) != 0) {
                continue;
            }
            if (out->index[i] >= 0) {
                if (i == CHAN_NAME) {
                    break;
                }
                LOG_ERROR("channel map header duplicates '%s'\n", names[i]);
                return -1;
            }
            out->index[i] = index;
            break;
        }
        index++;
        cell = next;
    }
    out->count = index;
    return 0;
}

/**
 * @brief Load the key source named by a row into that row's key set.
 *
 * Paths resolve against the map file, so a map and its key files relocate as a
 * unit. Key paths cannot contain commas: the splitter does no quote handling.
 *
 * A row may use the two file columns or the two direct scalar columns, but not
 * both source families. Direct values never appear in a diagnostic.
 *
 * @return 0 when the row named no key source or its keys loaded, -1 on invalid
 *         input, an unusable path, a load failure or allocation failure.
 */
int
dsd_csv_channel_path_columns(char* header, int columns[3]) {
    if (!header || !columns) {
        return -1;
    }
    chan_header_cols parsed;
    if (chan_parse_header(header, &parsed) != 0) {
        return -1;
    }
    columns[0] = parsed.index[CHAN_KEYS_HEX];
    columns[1] = parsed.index[CHAN_KEYS_DEC];
    columns[2] = parsed.index[CHAN_OPTIONS];
    return 0;
}

static int
chan_import_direct_keys(dsd_key_set* ks, const char* single_hex_cell, const char* single_dec_cell,
                        const char* base_path, int row_number) {
    const dsd_key_direct_result direct_rc = dsd_key_set_load_direct(ks, single_hex_cell, single_dec_cell);
    if (direct_rc != DSD_KEY_DIRECT_OK) {
        char row_text[32] = "?";
        const char* field = "single_key_dec/single_key_hex";
        if (direct_rc == DSD_KEY_DIRECT_INVALID_DEC) {
            field = "single_key_dec";
        } else if (direct_rc == DSD_KEY_DIRECT_INVALID_HEX) {
            field = "single_key_hex";
        }
        (void)DSD_SNPRINTF(row_text, sizeof(row_text), "%d", row_number);
        LOG_ERROR("channel map file '%s' row %s: invalid %s value\n", base_path, row_text, field);
        return -1;
    }
    return 0;
}

/* A row's key files, read as a scan load reads them; a preview (@p preview, a validation or an inspection) reads them
   the same way and prints nothing per row (dsd_key_set_load_csv_preview()). */
static int
chan_import_key_files(dsd_key_set* ks, const char* hex_cell, const char* dec_cell, const char* base_path,
                      int row_number, int show_keys, int preview) {
    char hex_path[CSV_IMPORT_PATH_MAX] = "";
    char dec_path[CSV_IMPORT_PATH_MAX] = "";
    if (chan_resolve_key_cell(base_path, hex_cell, hex_path, sizeof(hex_path), row_number) != 0) {
        return -1;
    }
    if (chan_resolve_key_cell(base_path, dec_cell, dec_path, sizeof(dec_path), row_number) != 0) {
        return -1;
    }
    const int have_hex = chan_key_cell_present(hex_cell);
    const int have_dec = chan_key_cell_present(dec_cell);
    const char* hex = have_hex ? hex_path : NULL;
    const char* dec = have_dec ? dec_path : NULL;
    if ((preview ? dsd_key_set_load_csv_preview(ks, hex, dec) : dsd_key_set_load_csv(ks, hex, dec, show_keys)) == 0) {
        return 0;
    }
    char row_text[32] = "?";
    (void)DSD_SNPRINTF(row_text, sizeof(row_text), "%d", row_number);
    LOG_ERROR("channel map file '%s' row %s: failed to load row key file\n", base_path, row_text);
    return -1;
}

static int
chan_import_row_keys(dsd_state* state, char** fields, size_t field_count, const char* base_path, int row_number,
                     int show_keys, int preview, int store, size_t slot) {
    const char* hex_cell = chan_key_cell(fields, field_count, CHAN_KEYS_HEX);
    const char* dec_cell = chan_key_cell(fields, field_count, CHAN_KEYS_DEC);
    const char* single_hex_cell = chan_key_cell(fields, field_count, CHAN_SINGLE_HEX);
    const char* single_dec_cell = chan_key_cell(fields, field_count, CHAN_SINGLE_DEC);
    const int have_files = chan_key_cell_present(hex_cell) || chan_key_cell_present(dec_cell);
    const int have_direct = chan_key_cell_present(single_hex_cell) || chan_key_cell_present(single_dec_cell);
    if (!have_files && !have_direct) {
        return 0;
    }
    if (have_files && have_direct) {
        char row_text[32] = "?";
        (void)DSD_SNPRINTF(row_text, sizeof(row_text), "%d", row_number);
        LOG_ERROR("channel map file '%s' row %s: direct keys cannot be combined with key CSV files\n", base_path,
                  row_text);
        return -1;
    }

    /* A row whose channel number is invalid owns no scan-list slot. Its direct
     * cells still need syntax validation, but a file-only row keeps the legacy
     * behavior of not opening a key path that could never be activated. */
    if (!store && !have_direct) {
        return 0;
    }

    dsd_key_set ks;
    DSD_MEMSET(&ks, 0, sizeof(ks));
    if (have_direct && chan_import_direct_keys(&ks, single_hex_cell, single_dec_cell, base_path, row_number) != 0) {
        return -1;
    }
    if (!store) {
        dsd_key_set_free(&ks);
        return 0;
    }
    if (have_files && chan_import_key_files(&ks, hex_cell, dec_cell, base_path, row_number, show_keys, preview) != 0) {
        return -1;
    }
    if (dsd_state_trunk_lcn_keys_set(state, slot, &ks) != 0) {
        dsd_key_set_free(&ks);
        LOG_ERROR("channel map import out of memory\n");
        return -1;
    }
    return 0;
}

/* A row's options profile and key files, as the scan load reads them; a preview reads them silently. */
static int
chan_load_profile(const dsd_scan_options* parsed, int show_keys, int preview, dsd_scan_row_profile** profile,
                  dsd_key_set* keys) {
    return preview ? dsd_scan_profile_load_preview(parsed, profile, keys)
                   : dsd_scan_profile_load(parsed, show_keys, profile, keys);
}

static int
chan_import_options(dsd_state* state, char** fields, dsd_scan_mode mode, const char* base_path, int row_number,
                    int show_keys, int preview, int store, size_t slot) {
    dsd_scan_options parsed = {0};
    char error[192] = "could not load options or companion file";
    /* A cell wrapped in double quotes may be a spreadsheet's quoting (dsd_scan_options_parse_cell()). */
    const char* cell = trim_ws(fields[CHAN_OPTIONS]);
    const size_t length = strlen(cell);
    const int wrapped = length >= 2 && cell[0] == '"' && cell[length - 1] == '"';
    int rc = dsd_scan_options_parse_cell(fields[CHAN_OPTIONS], wrapped ? cell + 1 : NULL, wrapped ? length - 2 : 0,
                                         (unsigned int)mode, 1, &parsed, error, sizeof(error));
    if (!rc) {
        rc =
            dsd_scan_options_merge_keys(&parsed, chan_key_cell(fields, CHAN_FIELD_COUNT, CHAN_KEYS_HEX),
                                        chan_key_cell(fields, CHAN_FIELD_COUNT, CHAN_KEYS_DEC),
                                        chan_key_cell(fields, CHAN_FIELD_COUNT, CHAN_SINGLE_HEX),
                                        chan_key_cell(fields, CHAN_FIELD_COUNT, CHAN_SINGLE_DEC), error, sizeof(error));
    }
    dsd_scan_row_profile* profile = NULL;
    dsd_key_set keys = {0};
    if (!rc) {
        rc = dsd_scan_options_resolve(&parsed, base_path, error, sizeof(error));
    }
    if (!rc) {
        rc = chan_load_profile(&parsed, show_keys, preview, &profile, &keys);
    }
    if (!rc && store && keys.present) {
        rc = dsd_state_trunk_lcn_keys_set(state, slot, &keys);
    }
    if (!rc && store) {
        rc = dsd_channel_profile_set(state, slot, profile);
        if (!rc) {
            profile = NULL;
        }
    }
    dsd_scan_profile_free(profile);
    dsd_key_set_free(&keys);
    DSD_SECURE_ZERO(&parsed, sizeof(parsed));
    if (rc) {
        LOG_ERROR("channel map file '%s' row %d: %s\n", base_path, row_number, error);
    }
    return rc;
}

/*
 * Parse a row's mode cell. An unknown mode is refused with the accepted spellings; an analog FM alias is
 * echoed with the one spelling that is accepted instead (the cell matched a fixed word, so it is safe to
 * repeat; any other cell is not repeated). A row whose class takes no key columns (an analog row, D-STAR, YSF,
 * TETRA DMO, M17, dPMR: dsd_scan_mode_key_refusal()) has a key column that would load key material for it refused as
 * well, without echoing the cell.
 */
static int
chan_import_row_mode(char** fields, const char* base_path, int row_number, dsd_scan_mode* mode) {
    if (dsd_scan_mode_parse(fields[CHAN_MODE], mode) != 0) {
        const char* hint = dsd_scan_mode_alias_hint(fields[CHAN_MODE]);
        char names[96] = "";
        (void)dsd_scan_mode_names_list(names, sizeof names);
        if (hint) {
            LOG_ERROR("channel map file '%s' row %d: invalid mode '%s' (use %s)\n", base_path, row_number,
                      trim_ws(fields[CHAN_MODE]), hint);
        } else {
            LOG_ERROR("channel map file '%s' row %d: invalid mode; expected %s or an empty cell\n", base_path,
                      row_number, names);
        }
        return -1;
    }
    /* A class that takes no key columns (issue #890 key matrix, dsd_scan_mode_key_capability()): the analog classes,
       D-STAR, YSF and TETRA DMO decrypt nothing, M17 takes the session's keys, dPMR its scrambler key in the options
       cell (-R) alone. */
    const char* why = dsd_scan_mode_key_refusal(*mode);
    if (why == NULL) {
        return 0;
    }
    static const int key_columns[] = {CHAN_KEYS_HEX, CHAN_KEYS_DEC, CHAN_SINGLE_HEX, CHAN_SINGLE_DEC};
    for (size_t i = 0; i < sizeof(key_columns) / sizeof(key_columns[0]); i++) {
        if (chan_key_cell_present(chan_key_cell(fields, CHAN_FIELD_COUNT, key_columns[i]))) {
            char row_text[32] = "?";
            (void)DSD_SNPRINTF(row_text, sizeof(row_text), "%d", row_number);
            if (dsd_scan_mode_is_analog(*mode)) {
                LOG_ERROR("channel map file '%s' row %s: key columns are not supported for mode %s\n", base_path,
                          row_text, dsd_scan_mode_name(*mode));
            } else {
                LOG_ERROR("channel map file '%s' row %s: key columns are not supported for mode %s: %s\n", base_path,
                          row_text, dsd_scan_mode_name(*mode), why);
            }
            return -1;
        }
    }
    return 0;
}

/*
 * A tone list written with commas (issue #527): the splitter ends the options cell at the first one, so the entries
 * after it would be dropped without a word, past the header, or read as the next column's value. The row is refused
 * with the hint instead, before that column's own check (the mode, a key column) can blame something else; neither the
 * cell nor the field is echoed.
 */
static int
chan_import_options_split(char** fields, const chan_header_cols* cols, const char* after_options, const char* base_path,
                          int row_number) {
    const char* options = fields[CHAN_OPTIONS];
    if (!options || !after_options) {
        return 0;
    }
    char error[96] = "";
    const int past_header = cols->index[CHAN_OPTIONS] + 1 >= cols->count;
    if (!dsd_scan_options_tone_list_split(options, after_options, past_header, error, sizeof(error))) {
        return 0;
    }
    LOG_ERROR("channel map file '%s' row %d: %s\n", base_path, row_number, error);
    return -1;
}

/**
 * @brief Parse one channel row into @p state.
 *
 * Empty fields are preserved rather than collapsed, so `1,,851000000` reads as a
 * blank frequency and is skipped instead of promoting column 3 into its place.
 *
 * When the header opts into per-row keys, a row that took a slot stores either
 * its direct scalar values or a key file resolved against the map. Direct cells
 * are still validated on a row that took no slot, while file-only paths on such
 * a row are not opened. Key paths cannot contain commas: the splitter does no
 * quote handling. Invalid direct input or a key-file load failure rejects the
 * whole import.
 *
 * @return 1 when a frequency loaded, -1 on allocation failure or key load failure.
 */
static int
chan_import_row(dsd_state* state, char* buffer, const chan_header_cols* cols, const char* base_path, int row_number,
                int show_keys, int preview, int* out_field_count, long int* out_chan_number) {
    char* fields[CHAN_FIELD_COUNT];
    int freq_parsed = 0;
    long int chan_number = -1;
    const int lcn_before = state->lcn_freq_count;
    char* after_options = NULL;
    const size_t field_count = chan_select_fields(buffer, cols, fields, &after_options);
    dsd_scan_mode mode = DSD_SCAN_MODE_INHERIT;
    if (chan_import_options_split(fields, cols, after_options, base_path, row_number) != 0
        || chan_import_row_mode(fields, base_path, row_number, &mode) != 0) {
        return -1;
    }
    for (int i = 0; i < 2 && fields[i]; i++) {
        if (csv_chan_import_apply_field(state, i, fields[i], &chan_number, &freq_parsed) != 0) {
            return -1;
        }
    }
    const int row_has_slot = state->lcn_freq_count > lcn_before;
    if (row_has_slot) {
        if ((fields[CHAN_NAME] && dsd_state_trunk_lcn_name_set(state, (size_t)lcn_before, fields[CHAN_NAME]) != 0)
            || dsd_channel_mode_set(state, (size_t)lcn_before, mode) != 0) {
            LOG_ERROR("channel map import out of memory\n");
            return -1;
        }
    }
    int keys_rc;
    if (chan_key_cell_present(chan_key_cell(fields, CHAN_FIELD_COUNT, CHAN_OPTIONS))) {
        keys_rc = chan_import_options(state, fields, mode, base_path, row_number, show_keys, preview, row_has_slot,
                                      row_has_slot ? (size_t)lcn_before : 0U);
    } else {
        keys_rc = chan_import_row_keys(state, fields, CHAN_FIELD_COUNT, base_path, row_number, show_keys, preview,
                                       row_has_slot, row_has_slot ? (size_t)lcn_before : 0U);
    }
    if (keys_rc != 0) {
        return -1;
    }
    *out_field_count = (int)field_count;
    *out_chan_number = chan_number;
    return freq_parsed;
}

/*
 * Report one parsed channel row: a dry run only wants the counters, so it never
 * echoes rows through the process-global logger for an import that never happened.
 */
static void
chan_import_row_report(const dsd_state* state, dsd_csv_validation* stats, const char* filename, int row_count,
                       int freq_parsed, int field_count, long int chan_number) {
    if (stats) {
        stats->total++;
        stats->accepted += (freq_parsed ? 1U : 0U);
        return;
    }
    if (!freq_parsed) {
        // Say so rather than echoing the map slot, which still holds
        // whatever was there before this row failed to land.
        LOG_WARN("WARNING: Channel map file '%s' row %d has no usable frequency; skipping.\n", filename, row_count);
        return;
    }
    if (field_count >= 2 && chan_number >= 0 && chan_number < 0xFFFF) {
        LOG_INFO("Channel [%05ld] [%09ld]", chan_number, state->trunk_chan_map[chan_number]);
    }
    LOG_INFO("\n");
}

/* Read a physical row intact. A malformed/oversized row must never become two
 * independent channels or lose a trailing mode/key column. */
static int
chan_read_line(FILE* fp, char** buffer, size_t* capacity) {
    const size_t max_capacity = (size_t)1024 * 1024;
    size_t used = 0;
    int ch;
    while ((ch = fgetc(fp)) != EOF) {
        if (ch == '\0') {
            return -1;
        }
        if (used + 1 >= *capacity) {
            if (*capacity >= max_capacity) {
                return -1;
            }
            const size_t next = *capacity ? *capacity * 2 : 1024U;
            char* grown = (char*)malloc(next);
            if (!grown) {
                return -1;
            }
            if (*buffer) {
                /* Rows may contain direct keys; erase the old storage before
                 * releasing it, just as the final buffer is erased below. */
                DSD_MEMCPY(grown, *buffer, used);
                DSD_SECURE_ZERO(*buffer, *capacity);
                free(*buffer);
            }
            *buffer = grown;
            *capacity = next;
        }
        (*buffer)[used++] = (char)ch;
        if (ch == '\n') {
            break;
        }
    }
    if (ferror(fp)) {
        return -1;
    }
    if (used == 0) {
        return 0;
    }
    (*buffer)[used] = '\0';
    return 1;
}

/* stats may be NULL; when set, counts data rows so a dry run can report them. A dry run (a validation or an inspection)
   is a preview: it reads each row's key files as the load does, refusing the same files, and prints nothing per key
   row. */
static int
chan_import_stats(const char* chan_file_path, dsd_state* state, dsd_csv_validation* stats, int show_keys) {
    const int preview = stats != NULL;
    if (!chan_file_path || chan_file_path[0] == '\0' || !state) {
        return -1;
    }

    char filename[CSV_IMPORT_PATH_MAX] = "filename.csv";

    char* buffer = NULL;
    size_t capacity = 0;
    FILE* fp = csv_open_user_read_file("channel map file", chan_file_path, filename, sizeof filename);
    if (fp == NULL) {
        return -1;
    }
    int row_count = 0;
    chan_header_cols cols;
    DSD_MEMSET(&cols, 0, sizeof(cols));
    int rc = 0;

    int read_result;
    while ((read_result = chan_read_line(fp, &buffer, &capacity)) > 0) {
        int field_count = 0;
        long int chan_number = -1;
        row_count++;
        if (row_count == 1) {
            // Split in place: the header is not needed again, and the next read refills the buffer.
            if (chan_parse_header(buffer, &cols) != 0) {
                rc = -1;
                break;
            }
            continue; //don't want labels
        }
        if (csv_line_is_blank(buffer)) {
            continue;
        }
        const int freq_parsed =
            chan_import_row(state, buffer, &cols, filename, row_count, show_keys, preview, &field_count, &chan_number);
        if (freq_parsed < 0) {
            rc = -1;
            break;
        }
        chan_import_row_report(state, stats, filename, row_count, freq_parsed, field_count, chan_number);
    }
    if (read_result < 0) {
        LOG_ERROR("channel map file '%s': unable to read row %d (I/O, memory, or 1 MiB row limit)\n", filename,
                  row_count + 1);
        rc = -1;
    }
    if (buffer) {
        DSD_SECURE_ZERO(buffer, capacity);
        free(buffer);
    }
    fclose(fp);
    return rc;
}

/* Dry-run entry for the validator: counts rows and never reveals key values. */
static int
chan_validate_run(const char* chan_file_path, dsd_state* state, dsd_csv_validation* stats) {
    return chan_import_stats(chan_file_path, state, stats, 0);
}

void
csvChanWarnUnreachableNames(const dsd_state* rows, const struct dsd_scan_option_baseline* baseline) {
    for (int i = 0; rows && i < rows->lcn_freq_count; i++) {
        const dsd_scan_row_profile* profile = dsd_channel_profile_get(rows, (size_t)i);
        char names[160];
        if (profile && dsd_scan_option_unreachable_names(&profile->values, baseline, names, sizeof names) > 0) {
            const char* label = dsd_state_trunk_lcn_name_get(rows, (size_t)i);
            LOG_WARN("WARNING: Channel map entry %d%s%s%s: service names that never show, because the receive filters "
                     "reject their traffic: %s\n",
                     i + 1, label && label[0] ? " (" : "", label ? label : "", label && label[0] ? ")" : "", names);
        }
    }
}

int
csvChanImport(const dsd_opts* opts, dsd_state* state) //channel map import
{
    if (!opts || !state) {
        return -1;
    }
    return chan_import_stats(opts->chan_in_file, state, NULL, opts->show_keys);
}

/* Where a -K row's value0..value3 go: the key ID's own slot, then ID+0x101, +0x201, +0x301. */
static const unsigned long long k_key_hex_offsets[4] = {0x0ULL, 0x101ULL, 0x201ULL, 0x301ULL};

/* A -K row, staged: the key ID (hex), value0, then value1..value3 if given, all hex; a sixth cell on is a note. The
   given values are contiguous: an empty value cell before a given one (a hole) refuses the row, while unused trailing
   value cells, empty, are fine. */
typedef struct {
    unsigned long long id;
    unsigned long long values[4];
    size_t slots[4];
    size_t count; /* values given, 1..4 */
} key_hex_row;

static key_row_check
key_hex_parse_row(char* line, key_hex_row* row) {
    char* cells[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
    const size_t count = csv_split_preserve_empty(line, cells, sizeof cells / sizeof cells[0]);
    const char* id_cell = key_row_cell(cells, count, 0);
    if (id_cell[0] == '\0') {
        return key_row_problem(KEY_ROW_EMPTY, 1);
    }
    if (!parse_hex_u64_strict(id_cell, &row->id)) {
        return key_row_problem(KEY_ROW_MALFORMED, 1);
    }
    size_t given = 1; // value0 is required, so it counts as given even when empty
    for (size_t i = 2; i <= 4; i++) {
        if (key_row_cell(cells, count, i)[0] != '\0') {
            given = i;
        }
    }
    row->count = 0;
    for (size_t i = 0; i < given; i++) {
        const char* cell = key_row_cell(cells, count, i + 1U);
        if (cell[0] == '\0') {
            return key_row_problem(KEY_ROW_EMPTY, (int)i + 2);
        }
        if (!parse_hex_u64_strict(cell, &row->values[i])) {
            return key_row_problem(KEY_ROW_MALFORMED, (int)i + 2);
        }
        if (!csv_rkey_index(row->id, k_key_hex_offsets[i], &row->slots[i])) {
            return key_row_problem(KEY_ROW_NO_SLOT, 1);
        }
        row->count = i + 1U;
    }
    return key_row_problem(KEY_ROW_OK, 0);
}

static void
key_hex_commit_row(dsd_state* state, const key_hex_row* row) {
    for (size_t i = 0; i < row->count; i++) {
        state->rkey_array[row->slots[i]] = row->values[i];
        state->rkey_array_loaded[row->slots[i]] = 1U;
    }
}

static int
vertex_ks_find_or_add_index(vertex_map_tmp_t* tmp, unsigned long long key, const char* path, int row_count,
                            int* out_idx) {
    if (!tmp || !out_idx) {
        return -1;
    }
    for (int i = 0; i < tmp->count; i++) {
        if (tmp->key[i] == key) {
            *out_idx = i;
            LOG_WARN("WARNING: Vertex KS CSV '%s' line %d: duplicate key, replacing previous mapping.\n", path,
                     row_count);
            return 0;
        }
    }
    if (tmp->count >= DSD_VERTEX_KS_MAP_MAX) {
        LOG_ERROR("Vertex KS CSV '%s' exceeds capacity (%d rows max)\n", path, DSD_VERTEX_KS_MAP_MAX);
        return -1;
    }
    *out_idx = tmp->count++;
    return 0;
}

/* A row's tokens, then its key and keystream into @p tmp. The parsed key and keystream are wiped on every exit. */
static int
vertex_ks_parse_row_into(vertex_map_tmp_t* tmp, const char* path, int row_count, char* line, unsigned long long* key,
                         uint8_t parsed_bits[882]) {
    // By position (B15): an empty cell stays a cell, so 1,,8:AA is an empty keystream cell, not the keystream 8:AA.
    char* cells[3] = {NULL, NULL, NULL};
    if (csv_split_preserve_empty(line, cells, sizeof cells / sizeof cells[0]) < 2U) {
        LOG_ERROR("Vertex KS CSV '%s' line %d: expected key_hex,keystream_spec\n", path, row_count);
        return -1;
    }

    const char* key_tok = trim_ws(cells[0]);
    const char* ks_tok = trim_ws(cells[1]);
    if (key_tok[0] == '\0' || ks_tok[0] == '\0') {
        LOG_ERROR("Vertex KS CSV '%s' line %d: empty key or keystream field\n", path, row_count);
        return -1;
    }

    if (parse_hex_u64_strict(key_tok, key) != 1) {
        LOG_ERROR("Vertex KS CSV '%s' line %d: invalid key (expected hex)\n", path, row_count);
        return -1;
    }

    int parsed_mod = 0;
    int parsed_frame_mode = 0;
    int parsed_frame_off = 0;
    int parsed_frame_step = 0;
    char err[128] = {0};
    if (dmr_parse_static_keystream_spec(ks_tok, parsed_bits, &parsed_mod, &parsed_frame_mode, &parsed_frame_off,
                                        &parsed_frame_step, err, sizeof err)
        != 1) {
        if (err[0] != '\0') {
            LOG_ERROR("Vertex KS CSV '%s' line %d: invalid keystream spec (%s)\n", path, row_count, err);
        } else {
            LOG_ERROR("Vertex KS CSV '%s' line %d: invalid keystream spec\n", path, row_count);
        }
        return -1;
    }

    int idx = -1;
    if (vertex_ks_find_or_add_index(tmp, *key, path, row_count, &idx) != 0) {
        return -1;
    }

    tmp->key[idx] = *key;
    tmp->mod[idx] = parsed_mod;
    tmp->frame_mode[idx] = parsed_frame_mode;
    tmp->frame_off[idx] = parsed_frame_off;
    tmp->frame_step[idx] = parsed_frame_step;
    DSD_MEMSET(tmp->bits[idx], 0, sizeof(tmp->bits[idx]));
    DSD_MEMCPY(tmp->bits[idx], parsed_bits, sizeof(tmp->bits[idx]));
    return 0;
}

static int
vertex_ks_parse_row(const char* path, int row_count, char* line, void* ctx) {
    unsigned long long key = 0ULL;
    uint8_t parsed_bits[882];
    DSD_MEMSET(parsed_bits, 0, sizeof(parsed_bits));
    const int rc = vertex_ks_parse_row_into((vertex_map_tmp_t*)ctx, path, row_count, line, &key, parsed_bits);
    DSD_SECURE_ZERO(&key, sizeof(key));
    DSD_SECURE_ZERO(parsed_bits, sizeof(parsed_bits));
    return rc;
}

static void
vertex_ks_apply_to_state(dsd_state* state, const vertex_map_tmp_t* tmp, const char* path) {
    DSD_MEMSET(state->vertex_ks_key, 0, sizeof(state->vertex_ks_key));
    DSD_MEMSET(state->vertex_ks_bits, 0, sizeof(state->vertex_ks_bits));
    DSD_MEMSET(state->vertex_ks_mod, 0, sizeof(state->vertex_ks_mod));
    DSD_MEMSET(state->vertex_ks_frame_mode, 0, sizeof(state->vertex_ks_frame_mode));
    DSD_MEMSET(state->vertex_ks_frame_off, 0, sizeof(state->vertex_ks_frame_off));
    DSD_MEMSET(state->vertex_ks_frame_step, 0, sizeof(state->vertex_ks_frame_step));
    state->vertex_ks_count = tmp->count;
    DSD_MEMCPY(state->vertex_ks_key, tmp->key, sizeof(state->vertex_ks_key));
    DSD_MEMCPY(state->vertex_ks_bits, tmp->bits, sizeof(state->vertex_ks_bits));
    DSD_MEMCPY(state->vertex_ks_mod, tmp->mod, sizeof(state->vertex_ks_mod));
    DSD_MEMCPY(state->vertex_ks_frame_mode, tmp->frame_mode, sizeof(state->vertex_ks_frame_mode));
    DSD_MEMCPY(state->vertex_ks_frame_off, tmp->frame_off, sizeof(state->vertex_ks_frame_off));
    DSD_MEMCPY(state->vertex_ks_frame_step, tmp->frame_step, sizeof(state->vertex_ks_frame_step));
    state->vertex_ks_active_idx[0] = -1;
    state->vertex_ks_active_idx[1] = -1;
    state->vertex_ks_counter[0] = 0;
    state->vertex_ks_counter[1] = 0;
    state->vertex_ks_warned[0] = 0;
    state->vertex_ks_warned[1] = 0;
    LOG_INFO("NOTICE: Loaded %d Vertex key->keystream mappings from '%s'.\n", tmp->count, path);
}

/*
 * The -k / -K loaders. A written row's key line ("Key [id] loaded: [redacted]", the key itself with --show-keys) is
 * printed as the row is written, unless the caller counts rows (statistics: no key line, only the "Hashed " lead-in of
 * a hashed -k ID) or loads quietly (a live import, issue #1037: nothing per row; its caller prints one summary once the
 * keys are committed). A row refused for its cells is counted as skipped and, on a load, named in the log whether or
 * not statistics are counted, unless the load is silent (a channel map's validation or preview, which reads each row's
 * key files as the scan load does and prints nothing per row); a dry run is quiet.
 */
typedef struct {
    unsigned long long id;          /* -k: the slot; -K: the key ID */
    unsigned long long value;       /* -k: the 40-bit value; -K: value0 */
    unsigned long long segments[3]; /* -K: the key's slots at ID+0x101, +0x201, +0x301, as loaded when it was read */
    unsigned char segment_loaded[3];
    unsigned char hashed; /* -k: the key ID was hashed down to 16 bits */
} key_import_line;

/* -K: the segments a key line lists, as @p state holds them once the row is written (its own and any an earlier row
   loaded). */
static void
key_hex_line_segments(const dsd_state* state, key_import_line* line) {
    for (size_t i = 0U; i < 3U; i++) {
        size_t idx = 0U;
        if (csv_rkey_index(line->id, k_key_hex_offsets[i + 1U], &idx) && state->rkey_array_loaded[idx] != 0U) {
            line->segments[i] = state->rkey_array[idx];
            line->segment_loaded[i] = 1U;
        }
    }
}

/* -K: the segments continue the key's line, as one redacted note, or each segment with --show-keys. */
static void
key_hex_log_segments(const key_import_line* line, int show_keys) {
    char seg[17] = {0};
    const int any_loaded =
        line->segment_loaded[0] != 0U || line->segment_loaded[1] != 0U || line->segment_loaded[2] != 0U;
    if (any_loaded != 0 && show_keys == 0) {
        LOG_INFO_CONT(" [additional key segments loaded: %s]",
                      dsd_secret_format_hex(seg, sizeof seg, show_keys, 0ULL, 16U, 0));
    } else if (any_loaded != 0) {
        for (size_t i = 0U; i < 3U; i++) {
            if (line->segment_loaded[i] != 0U) {
                LOG_INFO_CONT(" [%s]", dsd_secret_format_hex(seg, sizeof seg, show_keys, line->segments[i], 16U, 0));
            }
        }
    }
    DSD_SECURE_ZERO(seg, sizeof(seg));
}

/* A written row's key line. */
static void
key_import_announce(const key_import_line* line, int hex, int show_keys) {
    char key_id_text[32];
    char key_text[17] = {0};
    const char* shown = NULL;
    if (hex) {
        (void)DSD_SNPRINTF(key_id_text, sizeof key_id_text, "%04llX", line->id);
        shown = dsd_secret_format_hex(key_text, sizeof key_text, show_keys, line->value, 16U, 0);
    } else {
        if (line->hashed != 0U) {
            LOG_INFO_PREFIX("Hashed ");
        }
        (void)DSD_SNPRINTF(key_id_text, sizeof key_id_text, "%03llu", line->id);
        shown = dsd_secret_format_decimal(key_text, sizeof key_text, show_keys, line->value, 5U);
    }
    if (show_keys != 0) {
        LOG_INFO("Key [%s] [%s]", key_id_text, shown);
    } else {
        LOG_INFO("Key [%s] loaded: %s", key_id_text, shown);
    }
    DSD_SECURE_ZERO(key_text, sizeof(key_text));
    if (hex) {
        // If longer key is loaded (or clash with the 0x101, 0x201, 0x301 offset), then print the full key listing.
        key_hex_log_segments(line, show_keys);
    }
    LOG_INFO("\n");
}

/* What a load prints per row. */
typedef enum {
    KEY_ROWS_LOGGED = 0, /* a written row's key line (left out when counted) and a refused row's warning */
    KEY_ROWS_QUIET,      /* a live import: nothing for a written row; a refused row is still named */
    KEY_ROWS_SILENT,     /* a channel map's validation or preview: nothing for any row */
} key_import_rows;

typedef struct {
    key_import_mode mode;
    int hex; /* -K, else -k */
    int show_keys;
    dsd_csv_validation* stats; /* NULL, or the counts (a counted row prints no key line) */
    key_import_rows rows;
    const char* filename;
    key_import_tally tally;
} key_import_run;

/* A -k row: parsed, and written to @p state with its key line in @p line when every cell it needs holds. */
static key_row_check
key_import_dec_row(dsd_state* state, char* buffer, key_import_line* line) {
    key_dec_row row;
    DSD_MEMSET(&row, 0, sizeof row);
    const key_row_check check = key_dec_parse_row(buffer, &row);
    if (check.problem == KEY_ROW_OK) {
        key_dec_commit_row(state, &row);
        line->id = (unsigned long long)row.slot;
        line->value = row.value;
        line->hashed = row.hashed != 0 ? 1U : 0U;
    }
    DSD_SECURE_ZERO(&row, sizeof(row));
    return check;
}

/* A -K row, as key_import_dec_row(). */
static key_row_check
key_import_hex_row(dsd_state* state, char* buffer, key_import_line* line) {
    key_hex_row row;
    DSD_MEMSET(&row, 0, sizeof row);
    const key_row_check check = key_hex_parse_row(buffer, &row);
    if (check.problem == KEY_ROW_OK) {
        key_hex_commit_row(state, &row);
        line->id = row.id;
        line->value = row.values[0];
        key_hex_line_segments(state, line);
    }
    DSD_SECURE_ZERO(&row, sizeof(row));
    return check;
}

/* A written row: counted, then, on a load that is not quiet, its key line left out (statistics) or printed. A dry run
   prints nothing. */
static void
key_import_report_row(key_import_run* run, const key_import_line* line) {
    run->tally.accepted++;
    if (run->stats != NULL) {
        run->stats->accepted++;
    }
    if (run->mode != KEY_IMPORT_LOAD || run->rows != KEY_ROWS_LOGGED) {
        return;
    }
    if (run->stats != NULL) {
        if (line->hashed != 0U) {
            LOG_INFO_PREFIX("Hashed "); // as before: a counted row prints no key line, only this lead-in
        }
    } else {
        key_import_announce(line, run->hex, run->show_keys);
    }
}

/* One data row that is neither blank nor an overlong or NUL line. */
static void
key_import_take_row(key_import_run* run, dsd_state* state, char* buffer, int row_number) {
    key_import_line line;
    DSD_MEMSET(&line, 0, sizeof line);
    const key_row_check check =
        run->hex ? key_import_hex_row(state, buffer, &line) : key_import_dec_row(state, buffer, &line);
    if (check.problem == KEY_ROW_OK) {
        key_import_report_row(run, &line);
    } else {
        if (run->stats != NULL) {
            run->stats->skipped++; // csv_data_row_ready() counted the lines it refused, which never get here
        }
        if (run->mode == KEY_IMPORT_LOAD && run->rows != KEY_ROWS_SILENT) {
            key_row_warn(run->filename, row_number, check, run->hex ? "hex" : "decimal");
        }
    }
    DSD_SECURE_ZERO(&line, sizeof(line));
}

/* csv_data_row_ready() for a key file: a load that is not silent names an overlong or NUL line in the log whether or not
   it counts rows (a silent load counts them into a scratch tally when its caller does not, which keeps them out of the
   log). */
static int
key_import_row_ready(const key_import_run* run, const char* buffer, int invalid_line, int row_number) {
    if (invalid_line && run->stats != NULL && run->mode == KEY_IMPORT_LOAD && run->rows != KEY_ROWS_SILENT) {
        (void)csv_data_row_ready(buffer, invalid_line, run->filename, (unsigned)row_number, NULL); // the warning only
    }
    dsd_csv_validation scratch = {0U, 0U, 0U};
    dsd_csv_validation* stats = (run->stats == NULL && run->rows == KEY_ROWS_SILENT) ? &scratch : run->stats;
    return csv_data_row_ready(buffer, invalid_line, run->filename, (unsigned)row_number, stats);
}

/* Reads @p key_file_path as @p settings say. The run it reads with is this frame's own copy, which names the file
   through this frame's buffer. */
static int
key_import_file(const key_import_run* settings, const char* key_file_path, dsd_state* state) {
    if (!key_file_path || key_file_path[0] == '\0' || !state) {
        return -1;
    }

    char filename[CSV_IMPORT_PATH_MAX] = "filename.csv";

    char buffer[BSIZE];
    FILE* fp = csv_open_user_read_file("key file", key_file_path, filename, sizeof filename);
    if (fp == NULL) {
        return -1;
    }
    key_import_run local = *settings;
    key_import_run* run = &local;
    run->filename = filename;
    int row_count = 0;
    int invalid_line = 0;
    while (csv_read_line(fp, buffer, sizeof(buffer), &invalid_line) > 0) {
        row_count++;
        if (row_count == 1) {
            continue; //don't want labels
        }
        key_import_count_row(&run->tally, buffer, invalid_line);
        if (key_import_row_ready(run, buffer, invalid_line, row_count)) {
            key_import_take_row(run, state, buffer, row_count);
        }
    }
    DSD_SECURE_ZERO(buffer, sizeof(buffer));
    return key_import_finish(fp, run->mode, filename, &run->tally);
}

/* @p mode decides the whole-file refusal, not @p stats. */
static int
key_import_path(key_import_mode mode, int hex, int show_keys, const char* path, dsd_state* state,
                dsd_csv_validation* stats, key_import_rows rows) {
    key_import_run run;
    DSD_MEMSET(&run, 0, sizeof run);
    run.mode = mode;
    run.hex = hex != 0;
    run.show_keys = show_keys;
    run.stats = stats;
    run.rows = rows;
    return key_import_file(&run, path, state);
}

int
csvKeyImportDec(const dsd_opts* opts, dsd_state* state) //multi-key support
{
    if (!opts || !state) {
        return -1;
    }
    return key_import_path(KEY_IMPORT_LOAD, 0, opts->show_keys, opts->key_in_file, state, NULL, KEY_ROWS_LOGGED);
}

int
csvKeyImportDecPath(const char* path, int show_keys, dsd_state* state, dsd_csv_validation* stats) {
    return key_import_path(KEY_IMPORT_LOAD, 0, show_keys, path, state, stats, KEY_ROWS_LOGGED);
}

int
csvKeyImportHex(const dsd_opts* opts, dsd_state* state) //key import for hex keys
{
    if (!opts || !state) {
        return -1;
    }
    return key_import_path(KEY_IMPORT_LOAD, 1, opts->show_keys, opts->key_in_file, state, NULL, KEY_ROWS_LOGGED);
}

int
csvKeyImportHexPath(const char* path, int show_keys, dsd_state* state, dsd_csv_validation* stats) {
    return key_import_path(KEY_IMPORT_LOAD, 1, show_keys, path, state, stats, KEY_ROWS_LOGGED);
}

int
csvKeyImportPathQuiet(const char* path, int hex, int silent, dsd_state* state, dsd_csv_validation* stats) {
    return key_import_path(KEY_IMPORT_LOAD, hex, 0, path, state, stats, silent ? KEY_ROWS_SILENT : KEY_ROWS_QUIET);
}

typedef int (*csv_validate_run_fn)(const char* path, dsd_state* state, dsd_csv_validation* out);

/*
 * Dry-run harness: parses through the real import loop, but into throwaway
 * heap state (dsd_state is multi-megabyte, and the group import allocates a
 * TG-policy state extension that must be freed) so no live state is touched.
 */
static int
csv_validate_into_throwaway(const char* path, dsd_csv_validation* out, csv_validate_run_fn run) {
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!path || path[0] == '\0' || !run) {
        return -1;
    }

    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    int rc = -1;
    if (state) {
        rc = run(path, state, out);
        dsd_state_ext_free_all(state);
    }
    dsd_state_trunk_lcn_free(state);
    dsd_key_state_secure_wipe(state);
    free(state);

    if (rc != 0) {
        out->accepted = 0U;
        out->skipped = 0U;
        out->total = 0U;
        return -1;
    }
    out->skipped = out->total - out->accepted;
    return 0;
}

static int
csv_validate_run_key_dec(const char* path, dsd_state* state, dsd_csv_validation* out) {
    return key_import_path(KEY_IMPORT_DRY_RUN, 0, 0, path, state, out, KEY_ROWS_LOGGED);
}

static int
csv_validate_run_key_hex(const char* path, dsd_state* state, dsd_csv_validation* out) {
    return key_import_path(KEY_IMPORT_DRY_RUN, 1, 0, path, state, out, KEY_ROWS_LOGGED);
}

int
dsd_csv_validate_group_file(const char* path, dsd_csv_validation* out) {
    return csv_validate_into_throwaway(path, out, group_import_path_stats);
}

int
dsd_csv_validate_chan_file(const char* path, dsd_csv_validation* out) {
    return csv_validate_into_throwaway(path, out, chan_validate_run);
}

static int
csv_profile_key_source(const dsd_key_set* keys) {
    if (!keys || !keys->present) {
        return 0;
    }
    if (keys->keyloader) {
        return keys->count ? 2 : 3;
    }
    const dsd_key_scalars* key = &keys->scalars;
    return key->basic_key_present || key->scalar_key_present[0] || key->scalar_key_present[1] || key->aes_key_loaded[0]
                   || key->hytera_key_segments
               ? 1
               : 3;
}

static void
csv_describe_channel_profile(const dsd_state* state, int index, const dsd_scan_option_baseline* baseline,
                             dsd_csv_channel_profile* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    out->index = (size_t)index;
    const long int hz = *dsd_state_trunk_lcn_slot_const(state, index);
    out->frequency_hz = hz > 0 ? (uint64_t)hz : 0;
    DSD_SNPRINTF(out->name, sizeof(out->name), "%s", dsd_state_trunk_lcn_name_get(state, (size_t)index));
    DSD_SNPRINTF(out->mode, sizeof(out->mode), "%s", dsd_scan_mode_name(dsd_channel_mode_get(state, (size_t)index)));
    const dsd_key_set* keys = dsd_state_trunk_lcn_keys_get(state, (size_t)index);
    out->key_source = csv_profile_key_source(keys);
    if (keys) {
        DSD_SNPRINTF(out->profile_ref, sizeof(out->profile_ref), "%s", keys->profile_ref);
    }
    const dsd_scan_row_profile* profile = dsd_channel_profile_get(state, (size_t)index);
    out->force = profile && (profile->values.present & DSD_SCAN_OPT_FORCE) ? profile->values.force : -1;
    out->dmr_mapping_count = profile && (profile->values.present & DSD_SCAN_OPT_DMR_MAP) ? profile->dmr_map.count : -1;
    out->squelch_db_set = profile && (profile->values.present & DSD_SCAN_OPT_SQUELCH) ? 1 : 0;
    out->squelch_db = out->squelch_db_set ? profile->values.squelch_db : 0;
    out->squelch_mode =
        out->squelch_db_set ? dsd_squelch_mode_or_level(profile->values.squelch_mode) : DSD_SQUELCH_MODE_LEVEL;
    out->squelch_margin_db = dsd_squelch_mode_is_dynamic(out->squelch_mode) ? profile->values.squelch_margin_db : 0;
    out->bandwidth_hz =
        profile && (profile->values.present & DSD_SCAN_OPT_BANDWIDTH) ? profile->values.channel_bw_hz : -1;
    const dsd_scan_option_values* values = profile ? &profile->values : NULL;
    out->tone_filter = dsd_scan_option_tone_summary(values, out->tone_list, sizeof out->tone_list);
    dsd_scan_option_receive_summary_against(values, baseline, out->receive_summary, sizeof out->receive_summary);
}

int
dsd_csv_inspect_channel_profiles(const char* path, void* context, dsd_csv_channel_profile_cb callback) {
    return dsd_csv_inspect_channel_profiles_against(path, NULL, context, callback);
}

int
dsd_csv_inspect_channel_profiles_against(const char* path, const struct dsd_scan_option_baseline* baseline,
                                         void* context, dsd_csv_channel_profile_cb callback) {
    if (!path || !callback) {
        return -1;
    }
    dsd_state* state = calloc(1, sizeof(*state));
    if (!state) {
        return -1;
    }
    dsd_csv_validation stats = {0};
    const int result = chan_validate_run(path, state, &stats);
    if (result == 0) {
        for (int i = 0; i < state->lcn_freq_count; ++i) {
            dsd_csv_channel_profile row;
            csv_describe_channel_profile(state, i, baseline, &row);
            callback(&row, context);
        }
    }
    dsd_state_ext_free_all(state);
    dsd_state_trunk_lcn_free(state);
    dsd_key_state_secure_wipe(state);
    free(state);
    return result;
}

int
dsd_csv_validate_key_file_dec(const char* path, dsd_csv_validation* out) {
    return csv_validate_into_throwaway(path, out, csv_validate_run_key_dec);
}

int
dsd_csv_validate_key_file_hex(const char* path, dsd_csv_validation* out) {
    return csv_validate_into_throwaway(path, out, csv_validate_run_key_hex);
}

int
dsd_csv_admit_key_file(const char* path, int hex, dsd_csv_validation* out) {
    const int rc = hex ? dsd_csv_validate_key_file_hex(path, out) : dsd_csv_validate_key_file_dec(path, out);
    return rc != 0 || (out->total != 0U && out->accepted == 0U) ? -1 : 0;
}

typedef dsd_dmr_key_map dmr_tg_key_tmp_t;

static int
dmr_tg_key_parse_row(const char* path, int row_count, char* line, void* ctx) {
    dmr_tg_key_tmp_t* tmp = (dmr_tg_key_tmp_t*)ctx;
    // By position (B15): 123,,7B is an empty key ID cell, not the key ID 7B.
    char* cells[3] = {NULL, NULL, NULL};
    if (csv_split_preserve_empty(line, cells, sizeof cells / sizeof cells[0]) < 2U) {
        LOG_ERROR("DMR TG key ID map CSV '%s' line %d: expected tg_dec,keyid_hex\n", path, row_count);
        return -1;
    }

    const char* tg_tok = trim_ws(cells[0]);
    const char* kid_tok = trim_ws(cells[1]);
    if (tg_tok[0] == '\0' || kid_tok[0] == '\0') {
        LOG_ERROR("DMR TG key ID map CSV '%s' line %d: empty talkgroup or key id field\n", path, row_count);
        return -1;
    }

    unsigned long long tg = 0ULL;
    if (!parse_dec_u64_strict(tg_tok, &tg) || tg == 0ULL || tg > 0xFFFFFFULL) {
        LOG_ERROR("DMR TG key ID map CSV '%s' line %d: invalid talkgroup (expected decimal 1..16777215)\n", path,
                  row_count);
        return -1;
    }

    // DMR signals an 8-bit key id, so the mapped replacement is held to the same range.
    unsigned long long kid = 0ULL;
    if (parse_hex_u64_strict(kid_tok, &kid) != 1 || kid > 0xFFULL) {
        LOG_ERROR("DMR TG key ID map CSV '%s' line %d: invalid key id (expected hex 00..FF)\n", path, row_count);
        return -1;
    }

    for (int i = 0; i < tmp->count; i++) {
        if (tmp->tg[i] == (uint32_t)tg) {
            LOG_WARN("WARNING: DMR TG key ID map CSV '%s' line %d: duplicate talkgroup, replacing previous mapping.\n",
                     path, row_count);
            tmp->kid[i] = (uint8_t)kid;
            return 0;
        }
    }
    if (tmp->count >= DSD_DMR_TG_KEY_MAP_MAX) {
        LOG_ERROR("DMR TG key ID map CSV '%s' exceeds capacity (%d rows max)\n", path, DSD_DMR_TG_KEY_MAP_MAX);
        return -1;
    }
    tmp->tg[tmp->count] = (uint32_t)tg;
    tmp->kid[tmp->count] = (uint8_t)kid;
    tmp->count++;
    return 0;
}

static void
dmr_tg_key_apply_to_state(dsd_state* state, const dmr_tg_key_tmp_t* tmp, const char* path) {
    keyring_dmr_tg_map_reset(state);
    state->dmr_tg_key_map_count = tmp->count;
    // tmp is zeroed before parsing, so the full-array copies also clear the unused tail.
    DSD_MEMCPY(state->dmr_tg_key_map_tg, tmp->tg, sizeof(state->dmr_tg_key_map_tg));
    DSD_MEMCPY(state->dmr_tg_key_map_kid, tmp->kid, sizeof(state->dmr_tg_key_map_kid));
    LOG_INFO("NOTICE: Loaded %d DMR talkgroup->key ID mappings from '%s'.\n", tmp->count, path);
}

// Shared skeleton of the mapping-CSV importers (Vertex KS, DMR TG -> key ID): open, skip the
// header row, trim, hand each non-empty line to parse_row, and refuse the whole file on the first
// bad row or on an empty one -- the caller applies only after a clean return, so a malformed file
// never half-mutates live state. `csv_label` names the file kind in diagnostics ("Vertex KS CSV");
// `open_label` is what csv_open_user_read_file() reports when the path cannot be opened.
// Returns 0 with at least one row parsed and `filename` set, -1 otherwise.
static int
csv_mapping_import_rows(const char* csv_label, const char* open_label, const char* path, char* filename,
                        size_t filename_size, int (*parse_row)(const char* path, int row_count, char* line, void* ctx),
                        void* ctx) {
    FILE* fp = csv_open_user_read_file(open_label, path, filename, filename_size);
    if (fp == NULL) {
        return -1;
    }

    char buffer[BSIZE];
    int row_count = 0;
    int rows = 0;
    int rc = 0;

    int invalid_line = 0;
    while (csv_read_line(fp, buffer, sizeof(buffer), &invalid_line) > 0) {
        row_count++;
        if (row_count == 1) {
            continue; //header
        }

        if (invalid_line) {
            LOG_ERROR("%s '%s' row %d is overlong or contains NUL.\n", csv_label, filename, row_count);
            rc = -1;
            break;
        }
        trim_eol(buffer);
        char* line = trim_ws(buffer);
        if (line == NULL || line[0] == '\0') {
            continue;
        }
        if (parse_row(filename, row_count, line, ctx) != 0) {
            rc = -1;
            break;
        }
        rows++;
    }

    DSD_SECURE_ZERO(buffer, sizeof(buffer));
    if (ferror(fp)) {
        rc = -1;
    }
    fclose(fp);

    if (rc == 0 && rows == 0) {
        LOG_ERROR("%s '%s' contains no mappings.\n", csv_label, filename);
        rc = -1;
    }
    return rc;
}

int
dsd_dmr_key_map_load(const char* path, dsd_dmr_key_map* out) {
    if (!path || !*path || !out) {
        return -1;
    }
    dsd_dmr_key_map parsed = {0};
    char filename[CSV_IMPORT_PATH_MAX] = {0};
    const int rc = csv_mapping_import_rows("DMR TG key ID map CSV", "DMR TG key ID mapping file", path, filename,
                                           sizeof(filename), dmr_tg_key_parse_row, &parsed);
    if (rc == 0) {
        *out = parsed;
    }
    return rc;
}

int
csvDmrTgKeyImport(dsd_state* state, const char* path) {
    if (state == NULL || path == NULL || path[0] == '\0') {
        LOG_ERROR("DMR TG key ID map CSV path is missing.\n");
        return -1;
    }

    char filename[CSV_IMPORT_PATH_MAX] = "filename.csv";
    dmr_tg_key_tmp_t tmp;
    DSD_MEMSET(&tmp, 0, sizeof tmp);

    const int rc = csv_mapping_import_rows("DMR TG key ID map CSV", "DMR TG key ID mapping file", path, filename,
                                           sizeof filename, dmr_tg_key_parse_row, &tmp);
    if (rc == 0) {
        dmr_tg_key_apply_to_state(state, &tmp, filename);
    }
    return rc;
}

int
csvVertexKsImport(dsd_state* state, const char* path) {
    if (state == NULL || path == NULL || path[0] == '\0') {
        LOG_ERROR("Vertex KS CSV path is missing.\n");
        return -1;
    }

    vertex_map_tmp_t* tmp = (vertex_map_tmp_t*)calloc(1, sizeof(*tmp));
    if (tmp == NULL) {
        LOG_ERROR("Out of memory while importing Vertex KS map.\n");
        return -1;
    }

    char filename[CSV_IMPORT_PATH_MAX] = "filename.csv";
    const int rc = csv_mapping_import_rows("Vertex KS CSV", "Vertex KS mapping file", path, filename, sizeof filename,
                                           vertex_ks_parse_row, tmp);
    if (rc == 0) {
        vertex_ks_apply_to_state(state, tmp, filename);
    }

    DSD_SECURE_ZERO(tmp, sizeof(*tmp));
    free(tmp);
    return rc;
}

int
dsd_csv_validate_vertex_file(const char* path, dsd_csv_validation* out) {
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!path || !*path) {
        return -1;
    }
    vertex_map_tmp_t* tmp = (vertex_map_tmp_t*)calloc(1, sizeof(*tmp));
    if (!tmp) {
        return -1;
    }
    char filename[CSV_IMPORT_PATH_MAX] = "filename.csv";
    const int rc = csv_mapping_import_rows("Vertex KS CSV", "Vertex KS mapping file", path, filename, sizeof filename,
                                           vertex_ks_parse_row, tmp);
    if (rc == 0) {
        out->accepted = out->total = (unsigned int)tmp->count;
    }
    DSD_SECURE_ZERO(tmp, sizeof(*tmp));
    free(tmp);
    return rc;
}
