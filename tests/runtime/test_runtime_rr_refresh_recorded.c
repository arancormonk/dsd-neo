// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The one refresh rule beside the terminal's and the window's of today (rr_live_refresh_rules.h), on the recorded
 * systems under tests/fixtures/radioreference: each site of a trunked system and several choices of repeaters, both
 * kinds of file and each listening policy. Where a rule of today gives a new text, the new one gives the same bytes,
 * and every one of them loads.
 */

#include "rr_live_refresh_rules.h"
#include "rr_soap.h"
#include "test_support.h"

#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/nxdn/nxdn_lfsr.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/runtime/radioreference_refresh.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DSD_NEO_TEST_RR_FIXTURE_DIR
#error "DSD_NEO_TEST_RR_FIXTURE_DIR must be defined by the build"
#endif

/* dsd-neo_core reaches LFSRN through dsd_mbe.c; the definition lives in the
 * NXDN protocol library, which nothing here needs. */
void
LFSRN(const char* BufferIn, char* BufferOut, dsd_state* state) {
    (void)BufferIn;
    (void)BufferOut;
    (void)state;
}

#define COUNT_OF(a)       (sizeof(a) / sizeof((a)[0]))
#define FIXTURE_CAP_BYTES ((size_t)8U * 1024U * 1024U)

enum { SID = 4711 };

static int g_failures = 0;

static void
expect(const char* what, const char* system, int ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s: %s\n", system, what);
        g_failures++;
    }
}

/* Parse the response <part>_<system>.xml. */
static int
parse_fixture(const char* part, const char* system, rr_shape shape, void* sink) {
    char leaf[64];
    char path[DSD_TEST_PATH_MAX];
    (void)DSD_SNPRINTF(leaf, sizeof leaf, "%s%s%s.xml", part, system[0] != '\0' ? "_" : "", system);
    if (dsd_test_path_join(path, sizeof path, DSD_NEO_TEST_RR_FIXTURE_DIR, leaf) != 0) {
        return -1;
    }
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    char* body = (char*)malloc(FIXTURE_CAP_BYTES);
    if (body == NULL) {
        (void)fclose(fp);
        return -1;
    }
    const size_t len = fread(body, 1U, FIXTURE_CAP_BYTES, fp);
    const int whole = feof(fp) != 0;
    (void)fclose(fp);
    dsd_rr_error err;
    DSD_MEMSET(&err, 0, sizeof err);
    const int rc = whole ? rr_soap_parse(body, len, shape, sink, &err, NULL) : -1;
    free(body);
    return rc;
}

/* Whether the file @p path takes @p text and the importer finds a row in it. */
static int
loads(const char* path, const char* text, size_t len, int is_chan) {
    dsd_csv_validation v;
    DSD_MEMSET(&v, 0, sizeof v);
    FILE* fp = dsd_fopen_private(path, "wb");
    if (fp == NULL) {
        return 0;
    }
    const int written = fwrite(text, 1U, len, fp) == len;
    if (fclose(fp) != 0 || !written) {
        return 0;
    }
    const int rc = is_chan ? dsd_csv_validate_chan_file(path, &v) : dsd_csv_validate_group_file(path, &v);
    return rc == 0 && v.accepted > 0U;
}

typedef struct {
    const char* name;
    const char* path; /* a file to try texts in */
    dsd_rr_system_info info;
    dsd_rr_refresh_system system;
    size_t refreshed; /* files for which all three rules gave a text */
} recorded;

static int
same(const dsd_rr_refresh_result* result, const char* text, size_t len) {
    return result->text != NULL && result->text_len == len && memcmp(result->text, text, len) == 0;
}

/* One file of the system through all three rules. */
static void
compare(recorded* r, const char* kind, const char* site_ids, int policy) {
    dsd_rr_provenance record;
    DSD_MEMSET(&record, 0, sizeof record);
    (void)DSD_SNPRINTF(record.kind, sizeof record.kind, "%s", kind);
    record.sid = SID;
    (void)DSD_SNPRINTF(record.site_ids, sizeof record.site_ids, "%s", site_ids);
    record.partial_enc_as_de = policy == DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL;
    const int is_chan = strcmp(kind, "chan") == 0;

    const dsd_rr_refresh_file file = {&record, policy};
    dsd_rr_refresh_result result;
    DSD_MEMSET(&result, 0, sizeof result);
    expect("the rule answers", r->name, dsd_rr_refresh_build(&r->system, &file, 1U, &result) == 0);

    char* window = NULL;
    size_t window_len = 0;
    const char* window_says = live_window_refresh(&r->system, &record, policy, &window, &window_len);
    expect("a text where the window has one", r->name,
           (window_says == NULL) == (result.outcome == DSD_RR_REFRESH_DONE));
    if (window != NULL) {
        expect("the window's bytes", r->name, same(&result, window, window_len));
    }

    char* terminal = NULL;
    size_t terminal_len = 0;
    const char* terminal_says = live_terminal_refresh(&r->system, &record, &terminal, &terminal_len);
    /* The terminal cannot keep all: what it writes then is another file. */
    if (terminal != NULL && (is_chan || policy != DSD_RR_TG_KEEP_ENABLED)) {
        expect("the terminal's bytes", r->name, same(&result, terminal, terminal_len));
        r->refreshed += (window_says == NULL) ? 1U : 0U;
    }
    expect("a text where the terminal has one", r->name,
           terminal_says != NULL || result.outcome == DSD_RR_REFRESH_DONE);

    if (result.text != NULL) {
        expect("the new text loads", r->name, loads(r->path, result.text, result.text_len, is_chan));
    }
    dsd_rr_refresh_results_free(&result, 1U);
    free(window);
    free(terminal);
}

/* The ids of every @p step-th listed site from @p from on, @p most at the most. */
static void
join_ids(const recorded* r, size_t from, size_t step, size_t most, char* out, size_t out_sz) {
    size_t len = 0;
    size_t n = 0;
    out[0] = '\0';
    for (size_t i = from; i < r->system.site_count && n < most && len < out_sz; i += step) {
        const int written =
            DSD_SNPRINTF(out + len, out_sz - len, "%s%d", n == 0U ? "" : ",", r->system.sites[i].site_db_id);
        len += (written > 0) ? (size_t)written : 0U;
        n++;
    }
}

static void
compare_system(recorded* r) {
    static const int k_policies[] = {DSD_RR_TG_KEEP_ENABLED, DSD_RR_TG_EXCLUDE_FULL,
                                     DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL};
    char ids[sizeof(((dsd_rr_provenance*)0)->site_ids)];
    for (size_t i = 0; i < COUNT_OF(k_policies); i++) {
        join_ids(r, 0U, 1U, 1U, ids, sizeof ids);
        compare(r, "group", ids, k_policies[i]);
        compare(r, "group", "", k_policies[i]);
    }
    for (size_t i = 0; i < r->system.site_count; i++) {
        join_ids(r, i, 1U, 1U, ids, sizeof ids);
        compare(r, "chan", ids, DSD_RR_TG_EXCLUDE_FULL);
    }
    if (r->info.conventional) {
        for (size_t step = 1U; step <= 3U; step++) {
            join_ids(r, step - 1U, step, r->system.site_count, ids, sizeof ids);
            compare(r, "chan", ids, DSD_RR_TG_EXCLUDE_FULL);
        }
    }
}

int
main(void) {
    static const char* const k_systems[] = {"p25", "capplus", "dmr_tier3", "nxdn", "edacs", "dmr_conv", "tetra"};
    char dir[DSD_TEST_PATH_MAX];
    static char path[DSD_TEST_PATH_MAX]; /* static, as what points to it is */
    dsd_rr_support_maps maps;
    DSD_MEMSET(&maps, 0, sizeof maps);
    if (dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_rr_refresh") == NULL) {
        DSD_FPRINTF(stderr, "FAIL: no scratch folder\n");
        return 1;
    }
    if (dsd_test_path_join(path, sizeof path, dir, "try.csv") != 0) {
        DSD_FPRINTF(stderr, "FAIL: the scratch folder's path is too long\n");
        (void)dsd_test_rmdir(dir);
        return 1;
    }
    expect("parsed", "type tables",
           parse_fixture("trs_types", "", RR_SHAPE_SUPPORT_TYPE, &maps.types) == 0
               && parse_fixture("trs_flavors", "", RR_SHAPE_SUPPORT_FLAVOR, &maps.flavors) == 0
               && parse_fixture("trs_voices", "", RR_SHAPE_SUPPORT_VOICE, &maps.voices) == 0);

    for (size_t i = 0; i < COUNT_OF(k_systems); i++) {
        static recorded r;
        dsd_rr_trs_details details;
        dsd_rr_site_list sites;
        dsd_rr_talkgroup_list talkgroups;
        dsd_rr_talkgroup_cat_list categories;
        DSD_MEMSET(&r, 0, sizeof r);
        DSD_MEMSET(&details, 0, sizeof details);
        DSD_MEMSET(&sites, 0, sizeof sites);
        DSD_MEMSET(&talkgroups, 0, sizeof talkgroups);
        DSD_MEMSET(&categories, 0, sizeof categories);
        r.name = k_systems[i];
        r.path = path;
        expect("parsed", r.name,
               parse_fixture("trs_details", r.name, RR_SHAPE_TRS_DETAILS, &details) == 0
                   && parse_fixture("trs_sites", r.name, RR_SHAPE_SITE_LIST, &sites) == 0
                   && parse_fixture("trs_talkgroups", r.name, RR_SHAPE_TALKGROUP_LIST, &talkgroups) == 0);
        if (strcmp(r.name, "p25") == 0 || strcmp(r.name, "tetra") == 0) {
            expect("its categories parsed", r.name,
                   parse_fixture("trs_talkgroup_cats", r.name, RR_SHAPE_TALKGROUP_CAT_LIST, &categories) == 0);
            dsd_rr_talkgroups_apply_categories(&talkgroups, &categories);
        }
        (void)DSD_SNPRINTF(r.info.name, sizeof r.info.name, "%s", details.name);
        r.info.protocol = dsd_rr_protocol_classify_details(&details, &maps);
        r.info.conventional = dsd_rr_protocol_is_conventional(r.info.protocol);
        r.info.trunked = dsd_rr_protocol_is_trunked(r.info.protocol);
        r.system.sid = SID;
        r.system.info = &r.info;
        r.system.sites = sites.items;
        r.system.site_count = sites.count;
        r.system.talkgroups = talkgroups.items;
        r.system.talkgroup_count = talkgroups.count;
        r.system.refreshed_at = 1700000500LL;
        compare_system(&r);
        expect("some files were refreshed by all three", r.name, r.refreshed > 0U);
        dsd_rr_talkgroup_cat_list_free(&categories);
        dsd_rr_talkgroup_list_free(&talkgroups);
        dsd_rr_site_list_free(&sites);
        dsd_rr_trs_details_free(&details);
    }
    dsd_rr_support_maps_free(&maps);
    expect("the tried file goes", "scratch", dsd_remove_file(path) == 0);
    expect("the folder goes", "scratch", dsd_test_rmdir(dir) == 0);
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    return 0;
}
