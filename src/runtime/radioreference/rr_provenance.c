// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Provenance sidecars for generated RadioReference files.
 *
 * One "<csv>.rr" per generated CSV, so a later refresh can re-fetch the same
 * system and rebuild the same file. Written through the atomic replace helper
 * because a refresh always overwrites an existing sidecar, and a plain rename()
 * fails on Windows when the destination exists. Parsed leniently so the format
 * can grow: unknown keys are skipped, only a known key with an unparseable value
 * is an error.
 */

#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/import_name.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define RECORD_BYTES_MAX ((size_t)256U * 1024U) /* of a record: what is longer is something else */

static int
rr_sidecar_path(const char* csv_path, char* out, size_t out_sz) {
    if (!csv_path || csv_path[0] == '\0' || !out || out_sz == 0) {
        return -1;
    }
    int n = DSD_SNPRINTF(out, out_sz, "%s.rr", csv_path);
    return n > 0 && (size_t)n < out_sz ? 0 : -1;
}

/* A record's text as it is made; @c full once something had no room. */
typedef struct {
    char* out;
    size_t size;
    size_t len;
    int full;
} rr_text;

static void
rr_add_char(rr_text* text, char c) {
    if (text->len + 1U < text->size) {
        text->out[text->len++] = c;
    } else {
        text->full = 1;
    }
}

/* Adds "<key> = <value>\n" with control characters folded to spaces, so a
   system name carrying a newline cannot forge a second key line. */
static void
rr_add_text(rr_text* text, const char* key, const char* value) {
    for (const char* p = key; *p != '\0'; p++) {
        rr_add_char(text, *p);
    }
    rr_add_char(text, ' ');
    rr_add_char(text, '=');
    rr_add_char(text, ' ');
    for (const char* p = value; *p != '\0'; p++) {
        const unsigned char c = (unsigned char)*p;
        rr_add_char(text, (c < 0x20 || c == 0x7F) ? ' ' : *p);
    }
    rr_add_char(text, '\n');
}

static void
rr_add_number(rr_text* text, const char* key, long long value) {
    char digits[32];
    DSD_SNPRINTF(digits, sizeof digits, "%lld", value);
    rr_add_text(text, key, digits);
}

/* Today's keys, in the order in which they have always been. @p no_sites leaves "site_ids" out. */
static void
rr_add_provenance(rr_text* text, const dsd_rr_provenance* p, int no_sites) {
    for (const char* c = "# dsd-neo RadioReference provenance. Regenerated on refresh; do not edit.\n"; *c != '\0';
         c++) {
        rr_add_char(text, *c);
    }
    rr_add_text(text, "kind", p->kind);
    rr_add_number(text, "sid", p->sid);
    if (!no_sites) {
        rr_add_text(text, "site_ids", p->site_ids);
    }
    rr_add_number(text, "partial_enc_as_de", p->partial_enc_as_de ? 1 : 0);
    rr_add_text(text, "system_name", p->system_name);
    rr_add_text(text, "site_label", p->site_label);
    rr_add_number(text, "imported_at", p->imported_at != 0 ? p->imported_at : (long long)dsd_realtime_time());

    /* The re-apply recipe, only when there is one. A sidecar with no recipe (an
       older file, or one whose protocol a newer build wrote) omits these keys
       entirely rather than emitting a half-recipe the reader would reject. */
    const char* token = p->recipe.present ? dsd_rr_protocol_token(p->recipe.protocol) : NULL;
    if (token != NULL) {
        rr_add_text(text, "protocol", token);
        rr_add_number(text, "tune_hz", p->recipe.tune_hz);
        rr_add_number(text, "trunking", p->recipe.trunking ? 1 : 0);
        rr_add_number(text, "scan_list", p->recipe.scan_list ? 1 : 0);
        rr_add_number(text, "simulcast", p->recipe.simulcast ? 1 : 0);
        rr_add_number(text, "esk", p->recipe.esk ? 1 : 0);
    }
}

/* Whether @p id is a name that import_change.c takes for a bundle's folder, and every system for a folder. */
static int
record_bundle_fits(const char* id) {
    const size_t len = strlen(id);
    return len > 0U && len < sizeof(((dsd_import_record*)0)->bundle) && dsd_import_id_length(id) == len
           && !dsd_import_name_has_bad_end(id) && !dsd_import_name_is_device(id);
}

static int
record_kind_known(const char* kind) {
    static const char* const k_kinds[] = {"group",   "chan",   "iden",   "src",    "keysDec",
                                          "keysHex", "vertex", "tgkeys", "targets"};
    size_t i = 0;
    while (i < sizeof k_kinds / sizeof k_kinds[0] && strcmp(k_kinds[i], kind) != 0) {
        i++;
    }
    return i < sizeof k_kinds / sizeof k_kinds[0];
}

/* Whether @p recipe, if there is one, would be read again as it is. */
static int
record_recipe_fits(const dsd_rr_recipe* recipe) {
    return !recipe->present || (recipe->tune_hz > 0 && dsd_rr_protocol_token(recipe->protocol) != NULL);
}

/* Whether no number of @p record is below 0. */
static int
record_numbers_fit(const dsd_import_record* record) {
    return record->rr.sid >= 0 && record->rr.imported_at >= 0 && record->policy >= 0
           && (!record->counted || (record->usable >= 0 && record->malformed >= 0));
}

/* Whether @p record can be written without a loss that nobody would see. */
static int
record_can_be_written(const dsd_import_record* record) {
    const dsd_rr_provenance* rr = &record->rr;
    if (!record_kind_known(rr->kind) || !record_numbers_fit(record) || !record_recipe_fits(&rr->recipe)) {
        return 0;
    }
    if (rr->sid > 0) {
        return record->bundle[0] == '\0' && !(record->sites_left_out && strcmp(rr->kind, "chan") == 0);
    }
    return record->bundle[0] == '\0' || record_bundle_fits(record->bundle);
}

int
dsd_import_record_text(const dsd_import_record* record, char* out, size_t out_size) {
    if (out_size == 0U) {
        return -1;
    }
    out[0] = '\0';
    if (!record_can_be_written(record)) {
        return -1;
    }
    dsd_rr_provenance rr = record->rr;
    const int policy = record->policy;
    if (policy >= DSD_RR_TG_KEEP_ENABLED && policy <= DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL) {
        rr.partial_enc_as_de = policy == DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL;
    }
    rr_text text = {out, out_size, 0U, 0};
    rr_add_provenance(&text, &rr, record->sites_left_out);
    if (policy == DSD_RR_TG_KEEP_ENABLED || policy > DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL) {
        rr_add_number(&text, "encryption_policy", policy);
    }
    if (record->name[0] != '\0') {
        rr_add_text(&text, "name", record->name);
    }
    if (record->counted) {
        char rows[32];
        DSD_SNPRINTF(rows, sizeof rows, "%d %d", record->usable, record->malformed);
        rr_add_text(&text, "rows", rows);
    }
    if (record->bundle[0] != '\0') {
        rr_add_text(&text, "bundle", record->bundle);
    }
    out[text.full ? 0U : text.len] = '\0';
    return text.full ? -1 : 0;
}

/* Takes ownership of fp: closes it on every path. */
static int
rr_provenance_emit(FILE* fp, const dsd_rr_provenance* p) {
    char out[DSD_IMPORT_RECORD_TEXT_MAX];
    rr_text text = {out, sizeof out, 0U, 0};
    rr_add_provenance(&text, p, 0);
    if (text.full || fwrite(out, 1U, text.len, fp) != text.len || fflush(fp) != 0) {
        int saved_errno = errno;
        fclose(fp);
        errno = saved_errno;
        return -1;
    }

    int fd = dsd_fileno(fp);
    if (fd >= 0 && dsd_fsync(fd) != 0) {
        int saved_errno = errno;
        fclose(fp);
        errno = saved_errno;
        return -1;
    }

    return fclose(fp) == 0 ? 0 : -1;
}

/* Remove the temp file @p tmp: 0 once nothing is there. A removal can work and be reported as failed (a network
   folder). */
static int
rr_temp_remove(const char* tmp) {
    return (dsd_remove_file(tmp) == 0 || dsd_path_exists_nofollow(tmp) == 0) ? 0 : -1;
}

int
dsd_rr_provenance_stage(const char* csv_path, const dsd_rr_provenance* p, char* tmp, size_t tmp_size) {
    if (!tmp || tmp_size == 0) {
        return -1;
    }
    tmp[0] = '\0';
    if (!p) {
        return -1;
    }

    char rr_path[1024];
    if (rr_sidecar_path(csv_path, rr_path, sizeof rr_path) != 0) {
        return -1;
    }

    /* The helper appends ".tmp.XXXXXX" (11 chars) to rr_path and picks the name
       itself - never construct a temp path here. */
    FILE* fp = dsd_fopen_private_temp_for_replace(rr_path, tmp, tmp_size, "w");
    if (!fp) {
        tmp[0] = '\0'; /* a name it tried and did not get is another file's */
        return -1;
    }

    if (rr_provenance_emit(fp, p) != 0) {
        if (rr_temp_remove(tmp) == 0) {
            tmp[0] = '\0';
        }
        return -1;
    }
    return 0;
}

int
dsd_rr_provenance_write(const char* csv_path, const dsd_rr_provenance* p) {
    char rr_path[1024];
    char tmp[1088];
    if (rr_sidecar_path(csv_path, rr_path, sizeof rr_path) != 0) {
        return -1;
    }

    /* dsd_replace_file_with_temp is rename()+dir fsync on POSIX and
       MoveFileEx(MOVEFILE_REPLACE_EXISTING) on Win32; a bare rename() would fail
       on Windows every time the sidecar already exists. */
    if (dsd_rr_provenance_stage(csv_path, p, tmp, sizeof tmp) == 0 && dsd_replace_file_with_temp(tmp, rr_path) == 0) {
        return 0;
    }
    if (tmp[0] != '\0' && rr_temp_remove(tmp) != 0) {
        LOG_ERROR("RadioReference: the temporary file %s could not be removed\n", tmp);
    }
    return -1;
}

static char*
rr_trim(char* s) {
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
    return s;
}

/* What a record is read into, with what only dsd_import_record_read_stream() asks. */
typedef struct {
    dsd_import_record record;
    size_t limit;  /* so many bytes are too many */
    int has_sites; /* there is a "site_ids" */
    int cut;       /* the line that is being read is not whole */
    int damaged;   /* a key that the readers before it did not know has no value that can be used */
} rr_reading;

/* Copies @p value to @p out[@p size]. One that is too long is cut in front of the first letter that does not fit whole,
   or of what is no UTF-8. */
static void
rr_copy_text(char* out, size_t size, const char* value) {
    const size_t whole = strlen(value);
    const size_t len = whole < size ? whole : dsd_utf8_whole_prefix_len(value, whole, size - 1U);
    DSD_MEMCPY(out, value, len);
    out[len] = '\0';
}

/* The keys whose value is copied verbatim. Split from rr_provenance_assign()
   so that function stays inside tools/lizard.sh --strict's CCN 15; every key
   here is one more branch in whichever function holds it.

   A kind and a list of ids are never cut: what is left would pass for another
   one. They read as none then.

   @return 1 when @p key was one of them, 0 to keep looking. */
static int
rr_provenance_assign_text(rr_reading* in, const char* key, const char* value) {
    dsd_rr_provenance* out = &in->record.rr;
    if (strcmp(key, "kind") == 0) {
        rr_copy_text(out->kind, sizeof out->kind, strlen(value) < sizeof out->kind ? value : "");
        return 1;
    }
    if (strcmp(key, "site_ids") == 0) {
        in->has_sites = 1;
        (void)dsd_import_record_set_sites(&in->record, in->cut ? "" : value);
        in->record.sites_left_out |= in->cut;
        return 1;
    }
    if (strcmp(key, "system_name") == 0) {
        rr_copy_text(out->system_name, sizeof out->system_name, value);
        return 1;
    }
    if (strcmp(key, "site_label") == 0) {
        rr_copy_text(out->site_label, sizeof out->site_label, value);
        return 1;
    }
    return 0;
}

/* The two counts of "rows". Anything else than two numbers is no count, and they are counted when they are shown. */
static void
record_assign_rows(dsd_import_record* record, char* value) {
    char* second = strchr(value, ' ');
    record->counted = 0;
    if (second != NULL) {
        *second++ = '\0';
        record->counted = dsd_parse_int_strict(value, 10, 0, INT_MAX, &record->usable) == 0
                          && dsd_parse_int_strict(second, 10, 0, INT_MAX, &record->malformed) == 0;
    }
}

/* The keys that only dsd_import_record has. A value of one that cannot be used does not stop dsd_rr_provenance_read(),
   which has always passed over them. */
static void
record_assign(rr_reading* in, const char* key, char* value) {
    dsd_import_record* record = &in->record;
    if (strcmp(key, "encryption_policy") == 0) {
        in->damaged |= dsd_parse_int_strict(value, 10, 0, INT_MAX, &record->policy) != 0;
    } else if (strcmp(key, "name") == 0) {
        dsd_import_record_set_name(record, value);
    } else if (strcmp(key, "rows") == 0) {
        record_assign_rows(record, value);
    } else if (strcmp(key, "bundle") == 0) {
        in->damaged |= !record_bundle_fits(value);
        rr_copy_text(record->bundle, sizeof record->bundle, value);
    } else {
        record->unknown++;
    }
}

static int
rr_provenance_assign(rr_reading* in, const char* key, char* value) {
    dsd_rr_provenance* out = &in->record.rr;
    if (rr_provenance_assign_text(in, key, value)) {
        return 0;
    }
    if (strcmp(key, "sid") == 0) {
        return dsd_parse_int_strict(value, 10, 0, INT_MAX, &out->sid);
    }
    if (strcmp(key, "partial_enc_as_de") == 0) {
        return dsd_parse_int_strict(value, 10, 0, 1, &out->partial_enc_as_de);
    }
    if (strcmp(key, "imported_at") == 0) {
        /* dsd_parse_int_strict takes an int*, and `long` is 32-bit under MSVC, so
           neither can fill a long long. There is no long-long strict parser. */
        uint64_t secs = 0;
        if (dsd_parse_uint64_strict(value, 10, (uint64_t)INT64_MAX, &secs) != 0) {
            return -1;
        }
        out->imported_at = (long long)secs;
        return 0;
    }
    if (strcmp(key, "protocol") == 0) {
        /* An unknown token is a system a newer build wrote, not a corrupt file:
           it resolves to UNSUPPORTED, which rr_provenance_finalize_recipe() reads
           as "no usable recipe" rather than an error. */
        out->recipe.protocol = dsd_rr_protocol_from_token(value);
        in->record.unknown += out->recipe.protocol == DSD_RR_PROTO_UNSUPPORTED ? 1 : 0;
        return 0;
    }
    if (strcmp(key, "tune_hz") == 0) {
        /* Parsed at the writer's width, not an int's. rr_provenance_emit() prints
           %lld from a long long, and builds before rr_generate.c capped sites at
           DSD_TRUNK_FREQ_MAX_HZ wrote them up to 6 GHz, so an int-ranged parse
           would make this reader reject a sidecar such a build wrote - and a
           rejected sidecar is not
           "no recipe", it drops the file out of the Imported Systems browser,
           out of the CSV picker and out of refresh entirely. Same uint64 parser
           imported_at uses, for the same "no long-long strict parser" reason.
           0 is tolerated and folds to present == 0; a negative value is
           rejected by the parser itself. */
        uint64_t hz = 0;
        if (dsd_parse_uint64_strict(value, 10, (uint64_t)INT64_MAX, &hz) != 0) {
            return -1;
        }
        out->recipe.tune_hz = (long long)hz;
        return 0;
    }
    if (strcmp(key, "trunking") == 0) {
        return dsd_parse_int_strict(value, 10, 0, 1, &out->recipe.trunking);
    }
    if (strcmp(key, "scan_list") == 0) {
        return dsd_parse_int_strict(value, 10, 0, 1, &out->recipe.scan_list);
    }
    if (strcmp(key, "simulcast") == 0) {
        return dsd_parse_int_strict(value, 10, 0, 1, &out->recipe.simulcast);
    }
    if (strcmp(key, "esk") == 0) {
        return dsd_parse_int_strict(value, 10, 0, 1, &out->recipe.esk);
    }
    record_assign(in, key, value);
    return 0; /* an unknown key too, so the format can grow */
}

static int
rr_provenance_parse_line(rr_reading* in, char* line) {
    char* text = rr_trim(line);
    if (text[0] == '\0' || text[0] == '#') {
        return 0;
    }
    char* eq = strchr(text, '=');
    if (!eq) {
        return 0;
    }
    *eq = '\0';
    const char* key = rr_trim(text);
    char* value = rr_trim(eq + 1);
    if (key[0] == '\0') {
        return 0;
    }
    return rr_provenance_assign(in, key, value);
}

/* Reads a line without its end to @p line, 1; 0 when there is none. One that does not fit, or has a NUL in it, is cut
   and gets a '?' where that is: no number and no name of a bundle has one, so the rest is not missed in silence. */
static int
rr_read_line(FILE* fp, rr_reading* in, char* line, size_t size) {
    size_t len = 0;
    in->cut = 0;
    int c = EOF;
    while (in->limit > 0U && (c = fgetc(fp)) != EOF) {
        in->limit--;
        if (c == '\n') {
            break;
        }
        in->cut |= c == '\0' || len + 1U >= size;
        if (len + 1U < size) {
            line[len++] = (char)(c == '\0' ? '?' : c);
        } else {
            line[len - 1U] = '?';
        }
    }
    line[len] = '\0';
    return len > 0U || c == '\n';
}

static int
rr_provenance_parse(FILE* fp, rr_reading* in) {
    /* COUPLED to dsd_rr_provenance::site_ids, the longest value there is: with the key and the blanks around it a list
       that fits its field fits here too. */
    char line[sizeof(((dsd_rr_provenance*)0)->site_ids) + 32];
    dsd_rr_provenance* out = &in->record.rr;
    /* Absent protocol key must read as "no recipe", not as enum value 0 (P25).
       Set before the loop so a file with no protocol line finalises to
       UNSUPPORTED / present == 0. */
    out->recipe.protocol = DSD_RR_PROTO_UNSUPPORTED;
    while (rr_read_line(fp, in, line, sizeof line)) {
        if (rr_provenance_parse_line(in, line) != 0) {
            return -1;
        }
    }
    if (ferror(fp) || in->limit == 0U) {
        return -1;
    }
    /* present is derived, never stored: a recipe is usable only when its
       protocol resolved and it carries a real tuning frequency. */
    out->recipe.present = (out->recipe.protocol != DSD_RR_PROTO_UNSUPPORTED && out->recipe.tune_hz > 0) ? 1 : 0;
    return 0;
}

int
dsd_rr_provenance_read_stream(FILE* fp, dsd_rr_provenance* out) {
    rr_reading in;
    DSD_MEMSET(&in, 0, sizeof in);
    in.limit = SIZE_MAX;
    if (rr_provenance_parse(fp, &in) != 0) {
        return -1; /* leave *out untouched on failure */
    }
    DSD_MEMCPY(out, &in.record.rr, sizeof *out);
    return 0;
}

int
dsd_import_record_read_stream(FILE* fp, dsd_import_record* out) {
    rr_reading in;
    DSD_MEMSET(&in, 0, sizeof in);
    DSD_MEMSET(out, 0, sizeof *out);
    in.limit = RECORD_BYTES_MAX + 1U;
    if (rr_provenance_parse(fp, &in) != 0 || in.damaged || !record_kind_known(in.record.rr.kind)
        || (in.record.rr.sid > 0 && in.record.bundle[0] != '\0')) {
        return -1;
    }
    dsd_import_record* record = &in.record;
    record->sites_left_out |= !in.has_sites;
    if (record->policy == DSD_RR_TG_POLICY_LEGACY) {
        record->policy = record->rr.partial_enc_as_de ? DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL : DSD_RR_TG_EXCLUDE_FULL;
    } else if (record->policy <= DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL) {
        record->rr.partial_enc_as_de = record->policy == DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL;
    }
    DSD_MEMCPY(out, record, sizeof *out);
    return 0;
}

int
dsd_import_record_set_sites(dsd_import_record* record, const char* site_ids) {
    const int fits = strlen(site_ids) < sizeof record->rr.site_ids;
    rr_copy_text(record->rr.site_ids, sizeof record->rr.site_ids, fits ? site_ids : "");
    record->sites_left_out = !fits;
    return fits || strcmp(record->rr.kind, "chan") != 0 ? 0 : -1;
}

/* A blank, or a control character, which is written as one. */
static int
rr_is_blank(char c) {
    return ((unsigned char)c > 0U && (unsigned char)c <= 0x20U) || c == 0x7F;
}

void
dsd_import_record_set_name(dsd_import_record* record, const char* name) {
    while (rr_is_blank(*name)) {
        name++;
    }
    rr_copy_text(record->name, sizeof record->name, name);
    size_t len = strlen(record->name);
    while (len > 0U && rr_is_blank(record->name[len - 1U])) {
        record->name[--len] = '\0';
    }
}

int
dsd_rr_provenance_read(const char* csv_path, dsd_rr_provenance* out) {
    if (!out) {
        return -1;
    }

    char rr_path[1024];
    if (rr_sidecar_path(csv_path, rr_path, sizeof rr_path) != 0) {
        return -1;
    }

    /* The very name, with nothing filled in: a file that somebody called
       "Metro$X group.csv" must not pass for the import "Metro group.csv". */
    FILE* fp = dsd_fopen_existing_regular_file(rr_path, "rb");
    if (!fp) {
        return -1;
    }

    dsd_rr_provenance parsed;
    int rc = dsd_rr_provenance_read_stream(fp, &parsed);
    if (fclose(fp) != 0) {
        rc = -1;
    }
    if (rc != 0) {
        return -1; /* leave *out untouched on failure */
    }

    DSD_MEMCPY(out, &parsed, sizeof parsed);
    return 0;
}
