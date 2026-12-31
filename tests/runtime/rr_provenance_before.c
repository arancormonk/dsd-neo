// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The writer and the reader of rr_provenance.c as they were before a record had more than thirteen keys, unchanged but
   for their comments, their names, and the sync and the close of the file. Not to be kept up to date: this is what the
   programs do that people have. */

#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/string_utils.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "rr_provenance_before.h"

static void
rr_emit_text(FILE* fp, const char* key, const char* value) {
    DSD_FPRINTF(fp, "%s = ", key);
    for (const unsigned char* p = (const unsigned char*)value; *p != '\0'; p++) {
        fputc((*p < 0x20 || *p == 0x7F) ? ' ' : (int)*p, fp);
    }
    fputc('\n', fp);
}

void
rr_provenance_emit_before(FILE* fp, const dsd_rr_provenance* p) {
    long long stamp = p->imported_at != 0 ? p->imported_at : (long long)dsd_realtime_time();

    DSD_FPRINTF(fp, "# dsd-neo RadioReference provenance. Regenerated on refresh; do not edit.\n");
    rr_emit_text(fp, "kind", p->kind);
    DSD_FPRINTF(fp, "sid = %d\n", p->sid);
    rr_emit_text(fp, "site_ids", p->site_ids);
    DSD_FPRINTF(fp, "partial_enc_as_de = %d\n", p->partial_enc_as_de ? 1 : 0);
    rr_emit_text(fp, "system_name", p->system_name);
    rr_emit_text(fp, "site_label", p->site_label);
    DSD_FPRINTF(fp, "imported_at = %lld\n", stamp);

    if (p->recipe.present) {
        const char* token = dsd_rr_protocol_token(p->recipe.protocol);
        if (token != NULL) {
            rr_emit_text(fp, "protocol", token);
            DSD_FPRINTF(fp, "tune_hz = %lld\n", p->recipe.tune_hz);
            DSD_FPRINTF(fp, "trunking = %d\n", p->recipe.trunking ? 1 : 0);
            DSD_FPRINTF(fp, "scan_list = %d\n", p->recipe.scan_list ? 1 : 0);
            DSD_FPRINTF(fp, "simulcast = %d\n", p->recipe.simulcast ? 1 : 0);
            DSD_FPRINTF(fp, "esk = %d\n", p->recipe.esk ? 1 : 0);
        }
    }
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

static int
rr_provenance_assign_text(dsd_rr_provenance* out, const char* key, const char* value) {
    if (strcmp(key, "kind") == 0) {
        DSD_STRNCPY(out->kind, value, sizeof out->kind - 1);
        return 1;
    }
    if (strcmp(key, "site_ids") == 0) {
        DSD_STRNCPY(out->site_ids, value, sizeof out->site_ids - 1);
        return 1;
    }
    if (strcmp(key, "system_name") == 0) {
        DSD_STRNCPY(out->system_name, value, sizeof out->system_name - 1);
        return 1;
    }
    if (strcmp(key, "site_label") == 0) {
        DSD_STRNCPY(out->site_label, value, sizeof out->site_label - 1);
        return 1;
    }
    return 0;
}

static int
rr_provenance_assign(dsd_rr_provenance* out, const char* key, const char* value) {
    if (rr_provenance_assign_text(out, key, value)) {
        return 0;
    }
    if (strcmp(key, "sid") == 0) {
        return dsd_parse_int_strict(value, 10, 0, INT_MAX, &out->sid);
    }
    if (strcmp(key, "partial_enc_as_de") == 0) {
        return dsd_parse_int_strict(value, 10, 0, 1, &out->partial_enc_as_de);
    }
    if (strcmp(key, "imported_at") == 0) {
        uint64_t secs = 0;
        if (dsd_parse_uint64_strict(value, 10, (uint64_t)INT64_MAX, &secs) != 0) {
            return -1;
        }
        out->imported_at = (long long)secs;
        return 0;
    }
    if (strcmp(key, "protocol") == 0) {
        out->recipe.protocol = dsd_rr_protocol_from_token(value);
        return 0;
    }
    if (strcmp(key, "tune_hz") == 0) {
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
    return 0;
}

static int
rr_provenance_parse_line(dsd_rr_provenance* out, char* line) {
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
    const char* value = rr_trim(eq + 1);
    if (key[0] == '\0') {
        return 0;
    }
    return rr_provenance_assign(out, key, value);
}

int
rr_provenance_parse_before(FILE* fp, dsd_rr_provenance* out) {
    char line[sizeof(((dsd_rr_provenance*)0)->site_ids) + 32];
    out->recipe.protocol = DSD_RR_PROTO_UNSUPPORTED;
    while (fgets(line, (int)sizeof line, fp) != NULL) {
        if (rr_provenance_parse_line(out, line) != 0) {
            return -1;
        }
    }
    if (ferror(fp)) {
        return -1;
    }
    out->recipe.present = (out->recipe.protocol != DSD_RR_PROTO_UNSUPPORTED && out->recipe.tune_hz > 0) ? 1 : 0;
    return 0;
}
