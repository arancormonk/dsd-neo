// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/protocol/nxdn/nxdn_lfsr.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/scan_options.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../test_support/test_support.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/platform.h"
#include "vertex_map_internal.h"

#if !DSD_PLATFORM_WIN_NATIVE
#include <unistd.h>
#endif

void
LFSRN(const char* BufferIn, char* BufferOut, dsd_state* state) {
    (void)BufferIn;
    (void)BufferOut;
    (void)state;
}

/* ---- The wipe recorder (DSD_NEO_TEST_WIPE_RECORDER in safe_api.h): this executable compiles dsd_import.c itself
 * with it, so the importer's wipes report their call sites here (issue #1037). ---- */

typedef struct {
    char site[96]; /* "function:expression" */
    size_t size;
    size_t extent;
    int had_data;
    int zeroed;
} wipe_obs;

enum { WIPE_OBS_MAX = 256 };

static wipe_obs g_obs[WIPE_OBS_MAX];
static int g_obs_count;
static int g_obs_overflow;

void*
dsd_test_wipe_record(const char* func, const char* expr, void* dst, size_t dst_size, size_t count) {
    unsigned char* bytes = (unsigned char*)dst;
    int had_data = 0;
    if (bytes != NULL && count <= dst_size) {
        for (size_t i = 0; i < count; i++) {
            had_data |= bytes[i] != 0U;
        }
    }
    void* result = dsd_safe_secure_zero_impl(dst, dst_size, count);
    int zeroed = result != NULL;
    for (size_t i = 0; zeroed && i < count; i++) {
        zeroed = bytes[i] == 0U;
    }
    if (g_obs_count >= WIPE_OBS_MAX) {
        g_obs_overflow = 1;
        return result;
    }
    wipe_obs* obs = &g_obs[g_obs_count++];
    (void)DSD_SNPRINTF(obs->site, sizeof obs->site, "%s:%s", func, expr);
    obs->size = count;
    obs->extent = dst_size;
    obs->had_data = had_data;
    obs->zeroed = zeroed;
    return result;
}

static void
begin_wipe_path(void) {
    g_obs_count = 0;
    g_obs_overflow = 0;
}

static int
wipe_site_in(const char* site, const char* const* want, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (strcmp(site, want[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The path's wipes are exactly @p want (as a set), each one zeroed the whole object it named. */
static int
check_wipes(const char* path, const char* const* want, size_t n) {
    int rc = 0;
    if (g_obs_overflow) {
        DSD_FPRINTF(stderr, "FAIL %s: too many wipes recorded\n", path);
        return 1;
    }
    for (size_t i = 0; i < n; i++) {
        int seen = 0;
        for (int j = 0; j < g_obs_count; j++) {
            seen |= strcmp(g_obs[j].site, want[i]) == 0;
        }
        if (!seen) {
            DSD_FPRINTF(stderr, "FAIL %s: %s not wiped\n", path, want[i]);
            rc = 1;
        }
    }
    for (int j = 0; j < g_obs_count; j++) {
        const wipe_obs* obs = &g_obs[j];
        if (!wipe_site_in(obs->site, want, n)) {
            DSD_FPRINTF(stderr, "FAIL %s: unexpected wipe %s\n", path, obs->site);
            rc = 1;
        }
        if (!obs->zeroed) {
            DSD_FPRINTF(stderr, "FAIL %s: %s not zero after its wipe\n", path, obs->site);
            rc = 1;
        }
        if (obs->extent != (size_t)-1 && obs->size != obs->extent) {
            DSD_FPRINTF(stderr, "FAIL %s: %s wiped %zu of %zu bytes\n", path, obs->site, obs->size, obs->extent);
            rc = 1;
        }
    }
    return rc;
}

/* The path left material in @p site, and its wipe cleared it. */
static int
check_had_data(const char* path, const char* site) {
    for (int j = 0; j < g_obs_count; j++) {
        if (strcmp(g_obs[j].site, site) == 0 && g_obs[j].had_data) {
            return 0;
        }
    }
    DSD_FPRINTF(stderr, "FAIL %s: %s held no material when wiped\n", path, site);
    return 1;
}

/* The path wiped @p site once for each of its @p rows, and every wipe cleared material: a row whose wipe is left out
   (a multi-segment -K row beside a scalar one) shows, where check_had_data() would take the other row's wipe. */
static int
check_row_wipes(const char* path, const char* site, int rows) {
    int wiped = 0;
    int held = 0;
    for (int j = 0; j < g_obs_count; j++) {
        if (strcmp(g_obs[j].site, site) == 0) {
            wiped++;
            held += g_obs[j].had_data != 0;
        }
    }
    if (wiped != rows || held != rows) {
        DSD_FPRINTF(stderr, "FAIL %s: %s wiped %d times, %d holding material; want %d rows\n", path, site, wiped, held,
                    rows);
        return 1;
    }
    return 0;
}

/* Every wipe of @p site in the path cleared exactly @p want bytes, and there was one: the size the code asked for,
   checked even where the compiler cannot tell the object's extent (the heap Vertex map). */
static int
check_wipe_size(const char* path, const char* site, size_t want) {
    int seen = 0;
    int rc = 0;
    for (int j = 0; j < g_obs_count; j++) {
        if (strcmp(g_obs[j].site, site) != 0) {
            continue;
        }
        seen = 1;
        if (g_obs[j].size != want) {
            DSD_FPRINTF(stderr, "FAIL %s: %s wiped %zu bytes, want %zu\n", path, site, g_obs[j].size, want);
            rc = 1;
        }
    }
    if (!seen) {
        DSD_FPRINTF(stderr, "FAIL %s: %s not wiped\n", path, site);
        rc = 1;
    }
    return rc;
}

#define WANT(...) (const char* const[]){__VA_ARGS__}, sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)

static int
pick_missing_dir(char* out, size_t out_sz) {
    if (!out || out_sz == 0) {
        return -1;
    }
    for (int i = 0; i < 1000; ++i) {
        (void)DSD_SNPRINTF(out, out_sz, "dsd-neo-test-missing-dir-%d", i);
        dsd_stat_t st;
        if (dsd_stat_path(out, &st) != 0) {
            return 0;
        }
    }
    return -1;
}

static void
free_test_state(dsd_state* state) {
    if (state) {
        dsd_state_ext_free_all(state);
        dsd_state_trunk_lcn_free(state);
    }
    free(state);
}

/* Checks that run while a test's fixture exists count failures rather than assert, so the test still removes the
 * fixture before a failure ends it. Returns 1 when @p ok is false. */
static int
fixture_check(int ok, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        return 1;
    }
    return 0;
}

/* Removes a fixture file the test created; returns 1 (a failed check) when it stays. */
static int
remove_fixture(const char* path) {
    if (remove(path) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not remove %s: %s\n", path, strerror(errno));
        return 1;
    }
    return 0;
}

/* Removes an empty fixture directory with dsd_test_rmdir(), since remove() does not remove a directory on native
 * Windows; returns 1 (a failed check) when it stays. */
static int
remove_fixture_dir(const char* dir) {
    if (dsd_test_rmdir(dir) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not remove directory %s: %s\n", dir, strerror(errno));
        return 1;
    }
    return 0;
}

static int
test_group_import_missing_file(void) {
    // dsd_state is a multi-megabyte struct; avoid Windows' default ~1MB stack.
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    char dir[128];
    if (pick_missing_dir(dir, sizeof dir) != 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    {
        dsd_tg_policy_entry row;
        if (dsd_tg_policy_make_exact_entry(123U, "A", "UNCHANGED", DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0
            || dsd_tg_policy_append_exact(state, &row) != 0) {
            free(opts);
            free_test_state(state);
            return 1;
        }
    }
    (void)DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s/%s", dir, "missing.csv");
    int rc = csvGroupImport(opts, state);
    if (rc == 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    {
        dsd_tg_policy_lookup lookup;
        if (dsd_tg_policy_lookup_id(state, 123U, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_EXACT
            || strcmp(lookup.entry.name, "UNCHANGED") != 0) {
            free(opts);
            free_test_state(state);
            return 1;
        }
    }

    free(opts);
    free_test_state(state);
    return 0;
}

static int
test_channel_import_missing_file(void) {
    // dsd_state is a multi-megabyte struct; avoid Windows' default ~1MB stack.
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    char dir[128];
    if (pick_missing_dir(dir, sizeof dir) != 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    state->lcn_freq_count = 456;
    (void)DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s/%s", dir, "missing.csv");
    int rc = csvChanImport(opts, state);
    if (rc == 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    if (state->lcn_freq_count != 456) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    free(opts);
    free_test_state(state);
    return 0;
}

static int
test_channel_import_rejects_directory(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    char dir[] = "dsd-neo-test-csv-dir-XXXXXX";
    if (dsd_mkdtemp(dir) == NULL) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    state->lcn_freq_count = 456;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", dir);
    int rc = csvChanImport(opts, state);
    int failed = (rc == 0 || state->lcn_freq_count != 456);

    failed |= remove_fixture_dir(dir);
    free(opts);
    free_test_state(state);
    return failed;
}

static int
test_decimal_key_import_and_group_hash(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    char tmpl[] = "dsd-neo-test-key-dec-XXXXXX";
    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    FILE* fp = dsd_fopen_private(tmpl, "w");
    if (!fp) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }
    DSD_FPRINTF(fp, "key id or tg id (dec),key number or value (dec)\n");
    DSD_FPRINTF(fp, "2,70\n");
    DSD_FPRINTF(fp, "672560,254\n");
    fclose(fp);

    DSD_SNPRINTF(opts->key_in_file, sizeof opts->key_in_file, "%s", tmpl);
    int failed = 0;
    if (csvKeyImportDec(opts, state) != 0) {
        DSD_FPRINTF(stderr, "decimal key import returned error\n");
        failed = 1;
    }
    if (state->rkey_array[2] != 70ULL || state->rkey_array_loaded[2] != 1U) {
        DSD_FPRINTF(stderr, "decimal key import mismatch for key 2\n");
        failed = 1;
    }
    if (state->rkey_array[0x56F2] != 254ULL || state->rkey_array_loaded[0x56F2] != 1U) {
        DSD_FPRINTF(stderr, "decimal key import mismatch for hashed key 0x56F2\n");
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

/* The log records of the hashed key ID test below, one string each. */
static char g_key_log_records[8][96];
static int g_key_log_record_count;
static int g_key_log_recording;

static void
record_key_log(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    if (g_key_log_recording && g_key_log_record_count < 8) {
        DSD_SNPRINTF(g_key_log_records[g_key_log_record_count], sizeof g_key_log_records[0], "%s", text);
        g_key_log_record_count++;
    }
}

/* #1037 control: a decimal key ID above 65535 is hashed, and "Hashed " leads the key line of an ordinary import (one
   stderr line, separate log records). A validation run (the key-set loader's statistics path) prints no key line, and
   the next output continues "Hashed " as before. A dry run prints nothing. With and without --show-keys. */
static int
test_hashed_key_id_lead_in_keeps_its_bytes(void) {
    static const char* const kKeyLine[2] = {"Key [51407] loaded: [redacted]", "Key [51407] [00254]"};
    int failed = 0;
    char tmpl[] = "dsd-neo-test-key-hash-XXXXXX";
    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        return 1;
    }
    (void)dsd_close(fd);
    FILE* fp = dsd_fopen_private(tmpl, "w");
    if (!fp) {
        (void)remove(tmpl);
        return 1;
    }
    DSD_FPRINTF(fp, "key id or tg id (dec),key number or value (dec)\n");
    DSD_FPRINTF(fp, "65536,254\n");
    fclose(fp);
    dsd_neo_log_set_tap(record_key_log, NULL);

    for (int show_keys = 0; show_keys < 2; show_keys++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (!opts || !state) {
            free(opts);
            free_test_state(state);
            (void)remove(tmpl);
            return 1;
        }
        opts->show_keys = show_keys;
        DSD_SNPRINTF(opts->key_in_file, sizeof opts->key_in_file, "%s", tmpl);

        char want[128];
        char err[256];
        dsd_test_capture_stderr cap;
        g_key_log_record_count = 0;
        g_key_log_recording = 1;
        failed |= dsd_test_capture_stderr_begin(&cap, "keyhash") != 0;
        failed |= csvKeyImportDec(opts, state) != 0;
        (void)dsd_test_capture_stderr_end(&cap);
        g_key_log_recording = 0;
        failed |= dsd_test_capture_stderr_read(&cap, err, sizeof err) != 0;
        DSD_SNPRINTF(want, sizeof want, "Hashed %s\n", kKeyLine[show_keys]);
        if (strcmp(err, want) != 0) {
            DSD_FPRINTF(stderr, "hashed key import (show_keys %d): got \"%s\" want \"%s\"\n", show_keys, err, want);
            failed = 1;
        }
        if (g_key_log_record_count != 3 || strcmp(g_key_log_records[0], "Hashed ") != 0
            || strcmp(g_key_log_records[1], kKeyLine[show_keys]) != 0 || strcmp(g_key_log_records[2], "\n") != 0) {
            DSD_FPRINTF(stderr, "hashed key import (show_keys %d): %d log records\n", show_keys,
                        g_key_log_record_count);
            failed = 1;
        }

        dsd_csv_validation stats;
        DSD_MEMSET(&stats, 0, sizeof stats);
        g_key_log_record_count = 0;
        g_key_log_recording = 1;
        failed |= dsd_test_capture_stderr_begin(&cap, "keyhashstats") != 0;
        failed |= csvKeyImportDecPath(tmpl, show_keys, state, &stats) != 0;
        LOG_INFO("next\n");
        (void)dsd_test_capture_stderr_end(&cap);
        g_key_log_recording = 0;
        failed |= dsd_test_capture_stderr_read(&cap, err, sizeof err) != 0;
        if (strcmp(err, "Hashed next\n") != 0) {
            DSD_FPRINTF(stderr, "hashed key validation (show_keys %d): got \"%s\"\n", show_keys, err);
            failed = 1;
        }
        if (g_key_log_record_count != 2 || strcmp(g_key_log_records[0], "Hashed ") != 0
            || strcmp(g_key_log_records[1], "next\n") != 0 || stats.accepted != 1) {
            DSD_FPRINTF(stderr, "hashed key validation (show_keys %d): %d log records, %d accepted\n", show_keys,
                        g_key_log_record_count, (int)stats.accepted);
            failed = 1;
        }

        /* A dry run (the admission check frontends run, and the validator) prints nothing for the hashed row. */
        for (int admit = 0; admit < 2; admit++) {
            DSD_MEMSET(&stats, 0, sizeof stats);
            g_key_log_record_count = 0;
            g_key_log_recording = 1;
            failed |= dsd_test_capture_stderr_begin(&cap, "keyhashdry") != 0;
            failed |=
                (admit ? dsd_csv_admit_key_file(tmpl, 0, &stats) : dsd_csv_validate_key_file_dec(tmpl, &stats)) != 0;
            LOG_INFO("next\n");
            (void)dsd_test_capture_stderr_end(&cap);
            g_key_log_recording = 0;
            failed |= dsd_test_capture_stderr_read(&cap, err, sizeof err) != 0;
            if (strcmp(err, "next\n") != 0 || g_key_log_record_count != 1 || stats.accepted != 1) {
                DSD_FPRINTF(stderr, "hashed key dry run (admit %d, show_keys %d): got \"%s\", %d log records\n", admit,
                            show_keys, err, g_key_log_record_count);
                failed = 1;
            }
        }
        free(opts);
        free_test_state(state);
    }
    (void)remove(tmpl);
    return failed;
}

/* #1037: the hex import's extra key segments continue the key's own line, with --show-keys off (one redacted note)
   and on (each segment): the whole import prints exactly these bytes. */
static int
test_hex_key_segments_continue_the_key_line(void) {
    static const char* const kWant[2] = {
        "Key [C197] loaded: [redacted] [additional key segments loaded: [redacted]]\n",
        "Key [C197] [A753BC945DE5E0F1] [0000000000000000] [D9DF2FAC6278FA93] [0000000000000000]\n"};
    int failed = 0;
    char tmpl[] = "dsd-neo-test-key-hexseg-XXXXXX";
    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        return 1;
    }
    (void)dsd_close(fd);
    FILE* fp = dsd_fopen_private(tmpl, "w");
    if (!fp) {
        (void)remove(tmpl);
        return 1;
    }
    DSD_FPRINTF(fp, "key id(hex),key value (hex)\n");
    DSD_FPRINTF(fp, "C197,A753BC945DE5E0F1,0,D9DF2FAC6278FA93,0\n");
    fclose(fp);
    for (int show_keys = 0; show_keys < 2; show_keys++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (!opts || !state) {
            free(opts);
            free_test_state(state);
            (void)remove(tmpl);
            return 1;
        }
        opts->show_keys = show_keys;
        DSD_SNPRINTF(opts->key_in_file, sizeof opts->key_in_file, "%s", tmpl);
        char err[512];
        dsd_test_capture_stderr cap;
        failed |= dsd_test_capture_stderr_begin(&cap, "keyhexseg") != 0;
        failed |= csvKeyImportHex(opts, state) != 0;
        (void)dsd_test_capture_stderr_end(&cap);
        failed |= dsd_test_capture_stderr_read(&cap, err, sizeof err) != 0;
        if (strcmp(err, kWant[show_keys]) != 0) {
            DSD_FPRINTF(stderr, "hex key segments (show_keys %d): got \"%s\" want \"%s\"\n", show_keys, err,
                        kWant[show_keys]);
            failed = 1;
        }
        free(opts);
        free_test_state(state);
    }
    (void)remove(tmpl);
    return failed;
}

static int
test_hex_key_import_preserves_zero_segments_for_keyring(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    char tmpl[] = "dsd-neo-test-key-hex-XXXXXX";
    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    FILE* fp = dsd_fopen_private(tmpl, "w");
    if (!fp) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }
    DSD_FPRINTF(fp, "key id(hex),key value (hex)\n");
    DSD_FPRINTF(fp, "C197,A753BC945DE5E0F1,0,D9DF2FAC6278FA93,0\n");
    fclose(fp);

    DSD_SNPRINTF(opts->key_in_file, sizeof opts->key_in_file, "%s", tmpl);
    int failed = 0;
    if (csvKeyImportHex(opts, state) != 0) {
        DSD_FPRINTF(stderr, "hex key import returned error\n");
        failed = 1;
    }

    const int key_id = 0xC197;
    if (state->rkey_array[key_id] != 0xA753BC945DE5E0F1ULL || state->rkey_array_loaded[key_id] != 1U) {
        DSD_FPRINTF(stderr, "hex key import mismatch for base segment\n");
        failed = 1;
    }
    if (state->rkey_array[key_id + 0x101] != 0ULL || state->rkey_array_loaded[key_id + 0x101] != 1U) {
        DSD_FPRINTF(stderr, "hex key import mismatch for zero second segment\n");
        failed = 1;
    }
    if (state->rkey_array[key_id + 0x201] != 0xD9DF2FAC6278FA93ULL || state->rkey_array_loaded[key_id + 0x201] != 1U) {
        DSD_FPRINTF(stderr, "hex key import mismatch for third segment\n");
        failed = 1;
    }
    if (state->rkey_array[key_id + 0x301] != 0ULL || state->rkey_array_loaded[key_id + 0x301] != 1U) {
        DSD_FPRINTF(stderr, "hex key import mismatch for zero fourth segment\n");
        failed = 1;
    }

    state->currentslot = 0;
    state->payload_keyid = key_id;
    keyring_activate_slot(opts, state, state->currentslot);
    if (state->R != 0xA753BC945DE5E0F1ULL || state->A1[0] != 0xA753BC945DE5E0F1ULL || state->A2[0] != 0ULL
        || state->A3[0] != 0xD9DF2FAC6278FA93ULL || state->A4[0] != 0ULL || state->aes_key_segments[0] != 4U
        || state->aes_key_loaded[0] != 1) {
        DSD_FPRINTF(stderr, "keyring mismatch for imported hex key\n");
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

#if !DSD_PLATFORM_WIN_NATIVE
static int
test_channel_import_rejects_final_symlink(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    const char* target = "dsd-neo-test-csv-symlink-target.csv";
    const char* link_name = "dsd-neo-test-csv-symlink-link.csv";
    (void)remove(link_name);
    (void)remove(target);

    FILE* fp = dsd_fopen_private(target, "w");
    if (!fp) {
        (void)remove(target);
        free(opts);
        free_test_state(state);
        return 1;
    }
    DSD_FPRINTF(fp, "channel,freq\n1,851000000\n");
    fclose(fp);

    if (symlink(target, link_name) != 0) {
        (void)remove(target);
        free(opts);
        free_test_state(state);
        return 1;
    }

    state->lcn_freq_count = 456;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", link_name);
    int rc = csvChanImport(opts, state);
    int failed = (rc == 0 || state->lcn_freq_count != 456);

    (void)remove(link_name);
    (void)remove(target);
    free(opts);
    free_test_state(state);
    return failed;
}
#endif

static int
test_group_import_large_exact_file(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    char tmpl[] = "dsd-neo-test-group-overflow-XXXXXX";
    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    FILE* fp = dsd_fopen_private(tmpl, "w");
    if (!fp) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }

    DSD_FPRINTF(fp, "group,mode,name\n");
    const size_t rows = 1048;
    for (size_t i = 0; i < rows; i++) {
        DSD_FPRINTF(fp, "%zu,D,Alias %zu\n", i + 1, i + 1);
    }
    fclose(fp);

    (void)DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", tmpl);
    int rc = csvGroupImport(opts, state);

    int failed = 0;
    dsd_tg_policy_lookup lookup;
    if (rc != 0) {
        failed = 1;
    }
    if (dsd_tg_policy_lookup_id(state, 1U, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_EXACT
        || strcmp(lookup.entry.name, "Alias 1") != 0) {
        failed = 1;
    }
    if (dsd_tg_policy_lookup_id(state, (uint32_t)rows, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_EXACT
        || strcmp(lookup.entry.name, "Alias 1048") != 0) {
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

static int
test_group_import_large_file_policy(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_tg_policy_lookup lookup;
    dsd_tg_policy_decision decision;
    char tmpl[] = "dsd-neo-test-group-large-XXXXXX";
    int fd = -1;
    const size_t rows = 6864;
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    {
        FILE* fp = dsd_fopen_private(tmpl, "w");
        if (!fp) {
            (void)remove(tmpl);
            free(opts);
            free_test_state(state);
            return 1;
        }
        DSD_FPRINTF(fp, "id,mode,name\n");
        for (size_t i = 1; i <= rows; i++) {
            if (i == 6500) {
                DSD_FPRINTF(fp, "%zu,A,Late Allow\n", i);
            } else if (i == rows) {
                DSD_FPRINTF(fp, "%zu,B,This Alias Name Is Definitely Longer Than Forty Nine Characters For Safety\n",
                            i);
            } else {
                DSD_FPRINTF(fp, "%zu,A,Alias %zu\n", i, i);
            }
        }
        fclose(fp);
    }

    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_private_calls = 1;
    opts->trunk_tune_data_calls = 1;
    opts->trunk_tune_enc_calls = 1;
    opts->trunk_use_allow_list = 1;
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", tmpl);

    if (csvGroupImport(opts, state) != 0) {
        failed = 1;
    }
    if (dsd_tg_policy_lookup_id(state, 6500U, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_EXACT
        || strcmp(lookup.entry.name, "Late Allow") != 0) {
        failed = 1;
    }
    if (dsd_tg_policy_evaluate_group_call(opts, state, 6500U, 1U, 0, 0, &decision) != 0
        || decision.match != DSD_TG_POLICY_MATCH_EXACT || decision.tune_allowed != 1) {
        failed = 1;
    }
    if (dsd_tg_policy_evaluate_group_call(opts, state, 7000U, 1U, 0, 0, &decision) != 0 || decision.tune_allowed != 0
        || (decision.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) == 0) {
        failed = 1;
    }
    if (dsd_tg_policy_lookup_id(state, (uint32_t)rows, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_EXACT
        || lookup.entry.name[sizeof(lookup.entry.name) - 1] != '\0'
        || strlen(lookup.entry.name) != sizeof(lookup.entry.name) - 1) {
        failed = 1;
    }
    if (dsd_tg_policy_evaluate_group_call(opts, state, (uint32_t)rows, 1U, 0, 0, &decision) != 0
        || decision.tune_allowed != 0 || (decision.block_reasons & DSD_TG_POLICY_BLOCK_MODE) == 0) {
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

static int
write_text_file(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        return -1;
    }
    if (fputs(text, fp) < 0) {
        fclose(fp);
        return -1;
    }
    return fclose(fp) == 0 ? 0 : -1;
}

/* Issue #637: a channel map row whose service name its own filters, or the configured ones it inherits, reject warns
 * once the map has loaded, naming the entry and the identifier; the map loads and the name is kept. */
static int
test_channel_import_warns_unreachable_names(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-channel-names-XXXXXX";
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    const int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);
    if (write_text_file(tmpl, "channel,frequency,name,mode,options\n"
                              "1,464125000,Own,dmr,--dcc-block 7 --dcc-name 7=Hospital\n"
                              "2,464150000,Inherits,dmr,--dcc-name 14=Municipality\n"
                              "3,464175000,Open,dmr,--dcc-name 2=Mall\n")
            != 0
        || dsd_receive_edit_parse(&opts->receive, DSD_RECEIVE_DCC, 1, "2", "", "", NULL, 0) != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }
    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", tmpl);
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "chanmapnames") != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }
    const int rc = csvChanImport(opts, state);
    dsd_scan_option_baseline configured;
    dsd_scan_option_baseline_configured(opts, state, &configured);
    csvChanWarnUnreachableNames(state, &configured);
    (void)dsd_test_capture_stderr_end(&cap);
    char buf[4096];
    failed |= dsd_test_capture_stderr_read(&cap, buf, sizeof buf) != 0;
    failed |= rc != 0 || state->lcn_freq_count != 3;
    failed |= !strstr(buf, "Channel map entry 1 (Own): service names that never show, because the receive filters "
                           "reject their traffic: DCC 7");
    failed |= !strstr(buf, "Channel map entry 2 (Inherits): service names that never show") || !strstr(buf, "DCC 14");
    failed |= strstr(buf, "(Open)") != NULL;
    if (failed) {
        DSD_FPRINTF(stderr, "channel map unreachable-name warnings (rc=%d):\n%s\n", rc, buf);
    }
    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

static int
test_channel_import_rejects_malformed_rows_without_reusing_previous_channel(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-channel-malformed-XXXXXX";
    int fd = -1;

    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    if (write_text_file(tmpl, "channel,freq\n"
                              "12,851000000\n"
                              "bad,852000000\n"
                              "13,badfreq\n"
                              "14,853000000\n"
                              "65535,854000000\n")
        != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }

    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", tmpl);
    if (csvChanImport(opts, state) != 0) {
        failed = 1;
    }
    if (state->trunk_chan_map[12] != 851000000L) {
        failed = 1;
    }
    if (state->trunk_chan_map[13] != 0L) {
        failed = 1;
    }
    if (state->trunk_chan_map[14] != 853000000L) {
        failed = 1;
    }
    if (state->trunk_chan_map_used_count != 2U || state->trunk_chan_map_used[0] != 12U
        || state->trunk_chan_map_used[1] != 14U) {
        failed = 1;
    }
    if (state->lcn_freq_count != 3 || state->trunk_lcn_freq[0] != 851000000L || state->trunk_lcn_freq[1] != 0L
        || state->trunk_lcn_freq[2] != 853000000L) {
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

/* The trunk ceiling is the largest value a 32-bit long holds, so a channel map means the same on Windows as anywhere
 * else, and it fits the uint32_t tuner path. */
_Static_assert(DSD_TRUNK_FREQ_MAX_HZ == 2147483647L, "the trunk ceiling is the 32-bit long maximum on every platform");

/* A channel-map row past 2147483647 Hz (DSD_TRUNK_FREQ_MAX_HZ) is refused on every platform: it is not stored in
 * trunk_chan_map, and its LCN slot holds 0 so the rows after it keep their LCN numbers. The ceiling itself is kept.
 * Where long is 64-bit such rows used to be stored up to 6 GHz, and a tune past 4294967295 Hz then wrapped in the
 * uint32_t tuner path. */
static int
test_channel_import_refuses_rows_past_the_trunk_ceiling(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-channel-ceiling-XXXXXX";

    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    const int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    if (write_text_file(tmpl, "channel,freq\n"
                              "1,2147483647\n"
                              "2,2147483648\n"
                              "3,5000000000\n"
                              "4,851000000\n")
        != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }

    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", tmpl);
    failed |= fixture_check(csvChanImport(opts, state) == 0, "ceiling channel import succeeds");
    failed |= fixture_check(state->trunk_chan_map[1] == 2147483647L, "the ceiling row is stored");
    failed |= fixture_check(state->trunk_chan_map[2] == 0L, "one past the ceiling is not stored");
    failed |= fixture_check(state->trunk_chan_map[3] == 0L, "a 5 GHz row is not stored");
    failed |= fixture_check(state->trunk_chan_map[4] == 851000000L, "the row after them is stored");
    failed |= fixture_check(state->trunk_chan_map_used_count == 2U && state->trunk_chan_map_used[0] == 1U
                                && state->trunk_chan_map_used[1] == 4U,
                            "only the in-range rows are mapped");
    failed |= fixture_check(state->lcn_freq_count == 4 && state->trunk_lcn_freq[0] == 2147483647L
                                && state->trunk_lcn_freq[1] == 0L && state->trunk_lcn_freq[2] == 0L
                                && state->trunk_lcn_freq[3] == 851000000L,
                            "refused rows hold 0 in their LCN slots");

    failed |= remove_fixture(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

static int
test_channel_import_extends_past_26_entries(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-channel-large-XXXXXX";
    int fd = -1;

    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    // 40 data rows: every row takes its positional LCN slot, so slots run
    // past the 26 embedded trunk_lcn_freq entries into the heap tail. Channel
    // 2 carries a garbage frequency to prove the 0-placeholder pattern
    // (existing test) survives on both sides of the 26-entry boundary.
    char body[2048];
    body[0] = '\0';
    (void)DSD_SNPRINTF(body + strlen(body), sizeof(body) - strlen(body), "channel,frequency\n");
    for (int i = 1; i <= 40; i++) {
        if (i == 2) {
            (void)DSD_SNPRINTF(body + strlen(body), sizeof(body) - strlen(body), "%d,notafrequency\n", i);
        } else {
            (void)DSD_SNPRINTF(body + strlen(body), sizeof(body) - strlen(body), "%d,%ld\n", i,
                               851000000L + (long)(i - 1) * 12500L);
        }
    }
    if (write_text_file(tmpl, body) != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }

    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", tmpl);
    if (csvChanImport(opts, state) != 0) {
        DSD_FPRINTF(stderr, "40-row channel import returned error\n");
        failed = 1;
    }
    if (state->lcn_freq_count != 40 || state->trunk_lcn_freq_ext == NULL || state->trunk_lcn_freq_ext_capacity < 14U) {
        DSD_FPRINTF(stderr, "channel import tail state wrong count=%d ext=%p cap=%zu\n", state->lcn_freq_count,
                    (void*)state->trunk_lcn_freq_ext, state->trunk_lcn_freq_ext_capacity);
        failed = 1;
    }
    if (state->trunk_lcn_freq[0] != 851000000L || state->trunk_lcn_freq[1] != 0L
        || state->trunk_lcn_freq[2] != 851025000L) {
        DSD_FPRINTF(stderr, "embedded LCN slot pattern broken\n");
        failed = 1;
    }
    if (*dsd_state_trunk_lcn_slot(state, 26) != 851325000L || *dsd_state_trunk_lcn_slot(state, 39) != 851487500L) {
        DSD_FPRINTF(stderr, "ext LCN tail rows 27/40 mismatch\n");
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

/* Names are stored by LCN row index, not by channel number: a row that took no
 * scan-list slot stores nothing, and a 0-placeholder row keeps its name, so the
 * name index and the slot index stay equal by construction. */
static int
test_channel_import_name_column_stores_names_by_row_index(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-channel-names-XXXXXX";
    char long_name[71];
    char body[4096];
    int fd = -1;

    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    DSD_MEMSET(long_name, 'N', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';

    body[0] = '\0';
    (void)DSD_SNPRINTF(body + strlen(body), sizeof(body) - strlen(body),
                       "channel,frequency,name\n"
                       "1,851000000,  Dispatch  \n"
                       "2,notafrequency,Placeholder\n"
                       "bad,852000000,NoSlot\n"
                       "3,852000000,\n");
    for (int i = 4; i <= 40; i++) {
        if (i == 40) {
            (void)DSD_SNPRINTF(body + strlen(body), sizeof(body) - strlen(body), "%d,%ld,%s\n", i,
                               851000000L + (long)(i - 1) * 12500L, long_name);
        } else {
            (void)DSD_SNPRINTF(body + strlen(body), sizeof(body) - strlen(body), "%d,%ld,Row%d\n", i,
                               851000000L + (long)(i - 1) * 12500L, i);
        }
    }
    if (write_text_file(tmpl, body) != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }

    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", tmpl);
    if (csvChanImport(opts, state) != 0) {
        DSD_FPRINTF(stderr, "named channel import returned error\n");
        failed = 1;
    }
    if (state->lcn_freq_count != 40) {
        DSD_FPRINTF(stderr, "named import slot count wrong: %d\n", state->lcn_freq_count);
        failed = 1;
    }
    if (strcmp(dsd_state_trunk_lcn_name_get(state, 0), "Dispatch") != 0) {
        DSD_FPRINTF(stderr, "row 1 name not trimmed: '%s'\n", dsd_state_trunk_lcn_name_get(state, 0));
        failed = 1;
    }
    // The unparseable frequency still takes its positional slot, so its name rides along.
    if (strcmp(dsd_state_trunk_lcn_name_get(state, 1), "Placeholder") != 0) {
        DSD_FPRINTF(stderr, "0-placeholder row lost its name: '%s'\n", dsd_state_trunk_lcn_name_get(state, 1));
        failed = 1;
    }
    // 'bad,852000000,NoSlot' took no slot, so index 2 belongs to the row after it.
    if (dsd_state_trunk_lcn_name_get(state, 2)[0] != '\0') {
        DSD_FPRINTF(stderr, "empty name column stored something: '%s'\n", dsd_state_trunk_lcn_name_get(state, 2));
        failed = 1;
    }
    if (strcmp(dsd_state_trunk_lcn_name_get(state, 3), "Row4") != 0
        || strcmp(dsd_state_trunk_lcn_name_get(state, 26), "Row27") != 0) {
        DSD_FPRINTF(stderr, "row-index names wrong: [3]='%s' [26]='%s'\n", dsd_state_trunk_lcn_name_get(state, 3),
                    dsd_state_trunk_lcn_name_get(state, 26));
        failed = 1;
    }
    if (strlen(dsd_state_trunk_lcn_name_get(state, 39)) != (size_t)(DSD_CHANNEL_LABEL_SIZE - 1)) {
        DSD_FPRINTF(stderr, "long name not truncated: len=%zu\n", strlen(dsd_state_trunk_lcn_name_get(state, 39)));
        failed = 1;
    }
    if (dsd_state_trunk_lcn_name_get(state, 40)[0] != '\0') {
        DSD_FPRINTF(stderr, "name past the last row is not empty\n");
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

/* Names reach a terminal and a fixed-size buffer: a control byte becomes a space
 * and is then trimmed like any other padding, and the byte cap never cuts a
 * UTF-8 sequence in half. */
static int
test_channel_import_name_column_sanitizes_names(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-channel-sanitize-XXXXXX";
    // 61 ASCII bytes then a 3-byte euro sign: the 63-byte cap lands inside it.
    char utf8_name[65];
    char body[512];
    int fd = -1;

    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    DSD_MEMSET(utf8_name, 'A', 61);
    DSD_MEMCPY(utf8_name + 61, "\xE2\x82\xAC", 3);
    utf8_name[64] = '\0';

    body[0] = '\0';
    (void)DSD_SNPRINTF(body, sizeof(body),
                       "channel,frequency,name\n"
                       "1,851000000,\x01"
                       "Dispatch\n"
                       "2,851012500,Ops\tTwo\n"
                       "3,851025000,%s\n",
                       utf8_name);
    if (write_text_file(tmpl, body) != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }

    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", tmpl);
    if (csvChanImport(opts, state) != 0) {
        DSD_FPRINTF(stderr, "sanitising channel import returned error\n");
        failed = 1;
    }
    // A leading control byte becomes a space, and the trim that follows removes it.
    if (strcmp(dsd_state_trunk_lcn_name_get(state, 0), "Dispatch") != 0) {
        DSD_FPRINTF(stderr, "leading control byte left in place: '%s'\n", dsd_state_trunk_lcn_name_get(state, 0));
        failed = 1;
    }
    if (strcmp(dsd_state_trunk_lcn_name_get(state, 1), "Ops Two") != 0) {
        DSD_FPRINTF(stderr, "interior tab not replaced: '%s'\n", dsd_state_trunk_lcn_name_get(state, 1));
        failed = 1;
    }
    {
        const char* stored = dsd_state_trunk_lcn_name_get(state, 2);
        const size_t stored_len = strlen(stored);
        if (stored_len != 61 || strspn(stored, "A") != stored_len) {
            DSD_FPRINTF(stderr, "utf-8 name not cut at a character boundary: len=%zu '%s'\n", stored_len, stored);
            failed = 1;
        }
        // Belt and braces: whatever the length, the last byte must start a character.
        if (stored_len == 0 || ((unsigned char)stored[stored_len - 1] & 0xC0U) == 0x80U) {
            DSD_FPRINTF(stderr, "stored name ends on a UTF-8 continuation byte\n");
            failed = 1;
        }
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

/* The channel map's extra columns have always been free-text notes -- two shipped
 * examples put commas in theirs -- so only a header that names column 3 `name`
 * turns it into a label. */
static int
test_channel_import_name_column_requires_header_opt_in(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-channel-optin-XXXXXX";
    int fd = -1;

    static const struct {
        const char* text;
        int expect_stored;
    } cases[] = {
        // Column 3 is a note unless the header says otherwise.
        {"channel,frequency,note\n1,851000000,Dispatch\n", 0},
        // The opt-in ignores case and surrounding spaces.
        {"Channel, Freq, Name \n1,851000000,Dispatch\n", 1},
        {"CHANNEL,FREQ,NAME\n1,851000000,Dispatch\n", 1},
        // Opted in, but the rows carry no third column.
        {"channel,frequency,name\n1,851000000\n", 0},
        // Opted in, but every name is blank.
        {"channel,frequency,name\n1,851000000,\n", 0},
    };

    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);
    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", tmpl);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        dsd_state_trunk_lcn_free(state);
        DSD_MEMSET(state, 0, sizeof(*state));
        if (write_text_file(tmpl, cases[i].text) != 0) {
            failed = 1;
            break;
        }
        if (csvChanImport(opts, state) != 0) {
            DSD_FPRINTF(stderr, "opt-in case %zu import returned error\n", i);
            failed = 1;
            continue;
        }
        // Whether the column is a label or a note, the map and the scan list load the same.
        if (state->lcn_freq_count != 1 || state->trunk_lcn_freq[0] != 851000000L
            || state->trunk_chan_map[1] != 851000000L) {
            DSD_FPRINTF(stderr, "opt-in case %zu changed the map/LCN load\n", i);
            failed = 1;
        }
        if (cases[i].expect_stored) {
            if (strcmp(dsd_state_trunk_lcn_name_get(state, 0), "Dispatch") != 0) {
                DSD_FPRINTF(stderr, "opt-in case %zu did not store the name: '%s'\n", i,
                            dsd_state_trunk_lcn_name_get(state, 0));
                failed = 1;
            }
        } else if (state->trunk_lcn_name != NULL) {
            // A file that never names a row must not pay for the store at all.
            DSD_FPRINTF(stderr, "opt-in case %zu allocated a name store\n", i);
            failed = 1;
        }
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

static int
test_group_import_policy_and_basic_headers(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_tg_policy_lookup lookup;
    char tmpl[] = "dsd-neo-test-group-policy-XXXXXX";
    int fd = -1;
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    static const struct {
        const char* header;
        const char* expected_tags;
    } basic_cases[] = {
        {"DEC,Mode,Name,Tag", "Fire"},
        {"id,mode,name, tags ", "Fire"},
        {"DEC,Mode,Name,Category,(generated from RadioReference)", "Fire"},
        {"id,mode,name,metadata", ""},
    };

    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", tmpl);
    for (size_t i = 0; i < sizeof(basic_cases) / sizeof(basic_cases[0]); i++) {
        char text[256];
        dsd_state_ext_free_all(state);
        DSD_MEMSET(state, 0, sizeof(*state));
        DSD_SNPRINTF(text, sizeof(text), "%s\n100,B,LOCK, Fire ,true,on,on,on\n101,A,ALLOW\n", basic_cases[i].header);
        if (write_text_file(tmpl, text) != 0) {
            failed = 1;
            break;
        }
        if (csvGroupImport(opts, state) != 0) {
            failed = 1;
        }
        if (dsd_tg_policy_lookup_id(state, 100, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_EXACT
            || lookup.entry.priority != 0 || lookup.entry.preempt != 0 || lookup.entry.audio != 0
            || strcmp(lookup.entry.tags, basic_cases[i].expected_tags) != 0) {
            DSD_FPRINTF(stderr, "basic group header case %zu lost tags or changed policy\n", i);
            failed = 1;
        }
        if (dsd_tg_policy_lookup_id(state, 101, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_EXACT
            || lookup.entry.priority != 0 || lookup.entry.preempt != 0 || lookup.entry.audio != 1
            || lookup.entry.tags[0] != '\0') {
            failed = 1;
        }
    }

    dsd_state_ext_free_all(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    if (write_text_file(tmpl, "id,mode,name,priority,preempt,audio,record,stream,tags\n"
                              "200,A,Fire,90,true,on,on,on,fire\n"
                              "201,A,Ops,,true,,,off,ops\n"
                              "202,B,Block,10,false,on,on,on,x\n"
                              "203,A,AudioOff,0,false,off,on,on,x\n"
                              "0,A,Zero,1,false,on,on,on,z\n"
                              "305,B,Exact,0,false,off,off,off,e\n"
                              "300-399,A,Range,70,true,on,on,on,r\n")
        != 0) {
        failed = 1;
    } else {
        if (csvGroupImport(opts, state) != 0) {
            failed = 1;
        }
        if (dsd_tg_policy_lookup_id(state, 200, &lookup) != 0 || lookup.entry.priority != 90
            || lookup.entry.preempt != 1 || lookup.entry.audio != 1 || lookup.entry.record != 1
            || lookup.entry.stream != 1 || strcmp(lookup.entry.tags, "fire") != 0) {
            failed = 1;
        }
        if (dsd_tg_policy_lookup_id(state, 201, &lookup) != 0 || lookup.entry.priority != 0 || lookup.entry.preempt != 1
            || lookup.entry.audio != 1 || lookup.entry.record != 1 || lookup.entry.stream != 0) {
            failed = 1;
        }
        if (dsd_tg_policy_lookup_id(state, 202, &lookup) != 0 || lookup.entry.audio != 0 || lookup.entry.record != 0
            || lookup.entry.stream != 0) {
            failed = 1;
        }
        if (dsd_tg_policy_lookup_id(state, 203, &lookup) != 0 || lookup.entry.audio != 0 || lookup.entry.record != 0
            || lookup.entry.stream != 0) {
            failed = 1;
        }
        if (dsd_tg_policy_lookup_id(state, 0, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_EXACT) {
            failed = 1;
        }
        if (dsd_tg_policy_lookup_id(state, 305, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_EXACT
            || strcmp(lookup.entry.name, "Exact") != 0) {
            failed = 1;
        }
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

static int
test_group_import_invalid_ids_and_required_fields(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_tg_policy_lookup lookup;
    char tmpl[] = "dsd-neo-test-group-invalid-XXXXXX";
    int fd = -1;
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    if (write_text_file(tmpl, "id,mode,name,priority,preempt,audio,record,stream,tags\n"
                              ",A,NoId\n"
                              "1201,A\n"
                              "\n"
                              "-1,A,Neg\n"
                              "+1,A,Plus\n"
                              "123abc,A,Partial\n"
                              "1300-,A,OpenEnd\n"
                              "-1399,A,OpenStart\n"
                              "1400-1300,A,Reversed\n"
                              "4294967296,A,TooBig\n"
                              "1-4294967296,A,TooBigRange\n"
                              "400,A,Valid\n")
        != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", tmpl);
    if (csvGroupImport(opts, state) != 0) {
        failed = 1;
    }
    if (dsd_tg_policy_lookup_id(state, 400U, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_EXACT
        || strcmp(lookup.entry.name, "Valid") != 0) {
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

static int
group_pattern_is(const dsd_state* state, uint32_t id, const char* pattern, const char* name) {
    dsd_tg_policy_lookup lookup;
    return dsd_tg_policy_lookup_group(state, id, &lookup) == 0 && lookup.match == DSD_TG_POLICY_MATCH_PATTERN
           && lookup.entry.kind == DSD_TG_POLICY_ROW_PATTERN && strcmp(lookup.entry.pattern, pattern) == 0
           && strcmp(lookup.entry.name, name) == 0;
}

/* Digit-pattern rows load with their canonical text; a bad pattern is skipped with a warning naming it. */
static int
test_group_import_patterns(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-group-patterns-XXXXXX";
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);
    if (write_text_file(tmpl, "id,mode,name\n"
                              "1XXX,A,Thousands\n"
                              "12**,B,Twelve\n"
                              " *05 ,A,Ends05\n"
                              "05x,A,LeadingZero\n"
                              "1x-2x,A,PatternRange\n"
                              "4294967296*,A,TooBig\n"
                              "*,A,All\n"
                              "300,A,Exact\n")
        != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", tmpl);
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "grouppatterns") != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }
    const int rc = csvGroupImport(opts, state);
    (void)dsd_test_capture_stderr_end(&cap);
    char log[4096];
    failed |= fixture_check(dsd_test_capture_stderr_read(&cap, log, sizeof log) == 0, "read pattern import log");
    failed |= fixture_check(rc == 0, "import pattern list");
    failed |= fixture_check(dsd_tg_policy_entry_count(state) == 5 && dsd_tg_policy_pattern_count(state) == 4,
                            "pattern rows accepted, bad ones skipped");
    failed |= fixture_check(strstr(log, "invalid pattern '05x'") != NULL, "warning names the bad pattern");
    failed |= fixture_check(strstr(log, "invalid pattern '1x-2x'") != NULL, "warning names the pattern range");
    failed |= fixture_check(group_pattern_is(state, 1500, "1xxx", "Thousands"), "1xxx canonical");
    failed |= fixture_check(group_pattern_is(state, 125, "12*", "Twelve"), "12* collapsed and more specific than *");
    failed |= fixture_check(group_pattern_is(state, 1206, "12*", "Twelve"), "more literals beat 1xxx");
    failed |= fixture_check(group_pattern_is(state, 905, "*05", "Ends05"), "trimmed *05");
    failed |= fixture_check(group_pattern_is(state, 77, "*", "All"), "catch-all");
    dsd_tg_policy_lookup lookup;
    failed |=
        fixture_check(dsd_tg_policy_lookup_group(state, 300, &lookup) == 0 && lookup.match == DSD_TG_POLICY_MATCH_EXACT,
                      "exact row still exact");
    if (failed) {
        DSD_FPRINTF(stderr, "group pattern import log:\n%s\n", log);
    }
    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

static int
test_group_import_range_after_many_exact_rows(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_tg_policy_lookup lookup;
    char tmpl[] = "dsd-neo-test-group-range-after-cap-XXXXXX";
    int fd = -1;
    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    {
        FILE* fp = dsd_fopen_private(tmpl, "w");
        const size_t exact_rows = 1031;
        if (!fp) {
            (void)remove(tmpl);
            free(opts);
            free_test_state(state);
            return 1;
        }
        DSD_FPRINTF(fp, "id,mode,name,priority,preempt,audio,record,stream,tags\n");
        for (size_t i = 0; i < exact_rows; i++) {
            DSD_FPRINTF(fp, "%zu,D,Alias %zu,0,false,on,on,on,x\n", i + 1, i + 1);
        }
        DSD_FPRINTF(fp, "5000-5005,A,Range,70,true,on,on,on,r\n");
        fclose(fp);
    }

    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", tmpl);
    if (csvGroupImport(opts, state) != 0) {
        failed = 1;
    }
    if (dsd_tg_policy_lookup_id(state, 1031, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_EXACT) {
        failed = 1;
    }
    if (dsd_tg_policy_lookup_id(state, 5003, &lookup) != 0 || lookup.match != DSD_TG_POLICY_MATCH_RANGE) {
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

static unsigned
bits_to_u8(const char* bits, int start) {
    unsigned v = 0U;
    for (int i = 0; i < 8; i++) {
        v = (v << 1) | (unsigned)(bits[start + i] & 1);
    }
    return v;
}

static int
frame_all_zero(const char bits[49]) {
    for (int i = 0; i < 49; i++) {
        if ((bits[i] & 1) != 0) {
            return 0;
        }
    }
    return 1;
}

static int
test_vertex_import_missing_file(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }

    char dir[128];
    if (pick_missing_dir(dir, sizeof dir) != 0) {
        free_test_state(state);
        return 1;
    }

    state->vertex_ks_count = 7;
    int rc = csvVertexKsImport(state, dir);
    if (rc == 0) {
        free_test_state(state);
        return 1;
    }
    if (state->vertex_ks_count != 7) {
        free_test_state(state);
        return 1;
    }

    free_test_state(state);
    return 0;
}

static int
test_vertex_import_and_apply(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }

    /*
     * Build a minimal Vertex keystream CSV on disk.
     * The rows exercise frame-stepped, repeating, and zero-key mappings.
     * Applying the rows below verifies import state and frame output together.
     */
    char tmpl[] = "dsd-neo-test-vertex-ks-XXXXXX";
    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    FILE* fp = dsd_fopen_private(tmpl, "w");
    if (!fp) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }
    DSD_FPRINTF(fp, "key_hex,keystream_spec\n");
    DSD_FPRINTF(fp, "1234567891,8:F0:2:3\n");
    DSD_FPRINTF(fp, "ABCDEF,8:0F\n");
    DSD_FPRINTF(fp, "0,8:AA\n");
    fclose(fp);

    int rc = csvVertexKsImport(state, tmpl);
    if (rc != 0 || state->vertex_ks_count != 3) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }
    if (state->vertex_ks_key[0] != 0x1234567891ULL || state->vertex_ks_mod[0] != 8
        || state->vertex_ks_frame_mode[0] != 1 || state->vertex_ks_frame_off[0] != 2
        || state->vertex_ks_frame_step[0] != 3) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }

    char frame0[49];
    char frame1[49];
    char frame_slot1[49];
    char frame_skip[49];
    char frame2[49];
    char frame_zero_key[49];
    DSD_MEMSET(frame0, 0, sizeof(frame0));
    DSD_MEMSET(frame1, 0, sizeof(frame1));
    DSD_MEMSET(frame_slot1, 0, sizeof(frame_slot1));
    DSD_MEMSET(frame_skip, 0, sizeof(frame_skip));
    DSD_MEMSET(frame2, 0, sizeof(frame2));
    DSD_MEMSET(frame_zero_key, 0, sizeof(frame_zero_key));
    frame0[24] = 1;
    frame1[24] = 1;
    frame_slot1[24] = 1;
    frame2[24] = 1;
    frame_zero_key[24] = 1;

    // Repeated application advances only the configured frame-stepped mapping.
    if (vertex_key_map_apply_frame49(state, 0, 0x1234567891ULL, frame0) != 1) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }
    if (vertex_key_map_apply_frame49(state, 0, 0x1234567891ULL, frame1) != 1) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }
    if (vertex_key_map_apply_frame49(state, 1, 0x1234567891ULL, frame_slot1) != 1) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }
    if (bits_to_u8(frame0, 0) != 0xC3U || bits_to_u8(frame1, 0) != 0x1EU || bits_to_u8(frame_slot1, 0) != 0xC3U) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }
    if (vertex_key_map_apply_frame49(state, 0, 0x1234567891ULL, frame_skip) != 1) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }
    if (frame_all_zero(frame_skip) != 1 || state->vertex_ks_counter[0] != 3) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }

    if (vertex_key_map_apply_frame49(state, 0, 0xABCDEFULL, frame2) != 1) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }
    if (bits_to_u8(frame2, 0) != 0x0FU) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }

    if (vertex_key_map_apply_frame49(state, 0, 0ULL, frame_zero_key) != 1) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }
    if (bits_to_u8(frame_zero_key, 0) != 0xAAU) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }

    char unknown[49];
    DSD_MEMSET(unknown, 0, sizeof(unknown));
    // Unknown keys must leave the destination frame untouched.
    if (vertex_key_map_apply_frame49(state, 0, 0x999999ULL, unknown) != 0) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }
    if (bits_to_u8(unknown, 0) != 0x00U) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }

    (void)remove(tmpl);
    free_test_state(state);
    return 0;
}

/* A Vertex file of header plus @p rows into a state holding one mapping: returns the import's result, and 1 in
   @p kept when the earlier mapping is still the whole map. */
static int
vertex_import_over_seed(const char* rows, int* kept) {
    char path[512];
    int fd = dsd_test_mkstemp(path, sizeof path, "dsd-neo-test-vertex-seed");
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (fd < 0 || state == NULL) {
        free_test_state(state);
        *kept = 0;
        return 99;
    }
    (void)dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "w");
    if (fp == NULL) {
        (void)remove(path);
        free_test_state(state);
        *kept = 0;
        return 99;
    }
    DSD_FPRINTF(fp, "key_hex,keystream_spec\n%s", rows);
    fclose(fp);
    state->vertex_ks_count = 1;
    state->vertex_ks_key[0] = 0x77ULL;
    state->vertex_ks_mod[0] = 8;
    const int rc = csvVertexKsImport(state, path);
    *kept = state->vertex_ks_count == 1 && state->vertex_ks_key[0] == 0x77ULL && state->vertex_ks_mod[0] == 8;
    (void)remove(path);
    free_test_state(state);
    return rc;
}

/* B13: the keystream cell is read by the -S grammar, so a ':' field that is there but empty refuses the row and the
   file, and the earlier map stays. Before, 8::AA:3 loaded as 8:AA:3. A trimmed cell is read whole. */
static int
test_vertex_import_refuses_empty_spec_fields(void) {
    static const char* const rows[] = {
        "1,8::AA:3\n", "1,:8:AA\n", "1,8:AA:\n", "1,8:AA::3\n", "1,49:123456789ABC80::3\n", "2,8:AA\n1,8:AA:3: \n"};
    int failed = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        int kept = 0;
        const int rc = vertex_import_over_seed(rows[i], &kept);
        if (rc != -1 || !kept) {
            DSD_FPRINTF(stderr, "FAIL: vertex empty spec field row %zu: rc %d, map kept %d\n", i, rc, kept);
            failed = 1;
        }
    }
    int kept = 1;
    if (vertex_import_over_seed("1, 8:AA:3 \n", &kept) != 0 || kept) {
        DSD_FPRINTF(stderr, "FAIL: vertex trimmed spec cell does not load\n");
        failed = 1;
    }
    return failed;
}

static int
write_tg_key_csv(char* tmpl, size_t tmpl_size, const char* rows) {
    int fd = dsd_test_mkstemp(tmpl, tmpl_size, "dsd-neo-test-tg-key");
    if (fd < 0) {
        return -1;
    }
    (void)dsd_close(fd);
    FILE* fp = dsd_fopen_private(tmpl, "w");
    if (!fp) {
        (void)remove(tmpl);
        return -1;
    }
    DSD_FPRINTF(fp, "tg (dec),keyid (hex)\n");
    DSD_FPRINTF(fp, "%s", rows);
    fclose(fp);
    return 0;
}

static int
test_dmr_tg_key_import_and_lookup(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }

    // The duplicate TG row must replace the earlier mapping, not add a row.
    char tmpl[DSD_TEST_PATH_MAX];
    if (write_tg_key_csv(tmpl, sizeof tmpl, "123,7B\n4567,03\n123,1F\n") != 0) {
        free_test_state(state);
        return 1;
    }

    int failed = 0;
    uint8_t kid = 0;
    if (csvDmrTgKeyImport(state, tmpl) != 0 || state->dmr_tg_key_map_count != 2) {
        failed = 1;
    }
    if (keyring_dmr_tg_map_kid(state, 123U, &kid) != 1 || kid != 0x1F) {
        failed = 1;
    }
    if (keyring_dmr_tg_map_kid(state, 4567U, &kid) != 1 || kid != 0x03) {
        failed = 1;
    }
    if (keyring_dmr_tg_map_kid(state, 999U, &kid) != 0) {
        failed = 1;
    }

    (void)remove(tmpl);
    free_test_state(state);
    return failed;
}

static int
test_dmr_tg_key_import_rejects_bad_rows(void) {
    // Each malformed file must fail the import and leave the map untouched.
    static const char* bad_rows[] = {
        "123,100\n",     // key id above the DMR 8-bit range
        "0,7B\n",        // talkgroup zero
        "16777216,7B\n", // talkgroup above 24 bits
        "abc,7B\n",      // non-numeric talkgroup
        "123\n",         // missing key id column
        "",              // header only, no mappings
    };

    for (size_t i = 0; i < sizeof(bad_rows) / sizeof(bad_rows[0]); i++) {
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (!state) {
            return 1;
        }
        char tmpl[DSD_TEST_PATH_MAX];
        if (write_tg_key_csv(tmpl, sizeof tmpl, bad_rows[i]) != 0) {
            free_test_state(state);
            return 1;
        }
        // Seed a mapping first, or "leaves the map untouched" is unfalsifiable: a fresh state
        // already has count 0, so a rejecting import that wiped the live map would still pass.
        state->dmr_tg_key_map_tg[0] = 999U;
        state->dmr_tg_key_map_kid[0] = 0x11;
        state->dmr_tg_key_map_count = 1;
        int failed = 0;
        if (csvDmrTgKeyImport(state, tmpl) == 0 || state->dmr_tg_key_map_count != 1
            || state->dmr_tg_key_map_tg[0] != 999U || state->dmr_tg_key_map_kid[0] != 0x11) {
            DSD_FPRINTF(stderr, "tg-key bad row case %zu not rejected\n", i);
            failed = 1;
        }
        (void)remove(tmpl);
        free_test_state(state);
        if (failed) {
            return 1;
        }
    }
    return 0;
}

static int
test_dmr_tg_key_import_missing_file(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }

    char dir[128];
    if (pick_missing_dir(dir, sizeof dir) != 0) {
        free_test_state(state);
        return 1;
    }

    state->dmr_tg_key_map_count = 5;
    int failed = 0;
    if (csvDmrTgKeyImport(state, dir) == 0 || state->dmr_tg_key_map_count != 5) {
        failed = 1;
    }

    free_test_state(state);
    return failed;
}

/* Per-row key columns opt in by header name, in either order, with or without
 * `name`: a non-blank cell loads into the row's slot-indexed key set, a blank
 * cell stores nothing, and a row that took no slot stores nothing. The live
 * keyring is untouched; the sets install on the `-Y` hop. */
/* A key cell resolves against the map file's directory, not the working directory:
 * the map sits in its own directory and names its key file through a subdirectory. */
static int
test_channel_import_row_key_relative_subdir(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_state* scratch = (dsd_state*)calloc(1, sizeof(*scratch));
    char dir_tmpl[] = "dsd-neo-test-rowkey-dir-XXXXXX";
    char sub_dir[256];
    char key_path[256];
    char map_path[256];
    int fd = -1;

    if (!opts || !state || !scratch) {
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    /* mkstemp reserves a unique name; reuse it for the directory. */
    fd = dsd_mkstemp(dir_tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(dir_tmpl);
    (void)DSD_SNPRINTF(sub_dir, sizeof(sub_dir), "%s/sub", dir_tmpl);
    (void)DSD_SNPRINTF(key_path, sizeof(key_path), "%s/keys.csv", sub_dir);
    (void)DSD_SNPRINTF(map_path, sizeof(map_path), "%s/map.csv", dir_tmpl);
    if (dsd_mkdir(dir_tmpl, 0700) != 0 || dsd_mkdir(sub_dir, 0700) != 0
        || write_text_file(key_path, "key id(hex),key value (hex)\n0010,AAAAAAAAAAAAAAAA\n") != 0
        || write_text_file(map_path, "channel,frequency_hz,keys_hex_csv\n"
                                     "1,851000000,sub/keys.csv\n")
               != 0) {
        (void)remove(key_path);
        (void)remove(map_path);
        (void)dsd_test_rmdir(sub_dir);
        (void)dsd_test_rmdir(dir_tmpl);
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }

    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", map_path);
    if (csvChanImport(opts, state) != 0) {
        DSD_FPRINTF(stderr, "relative-subdir row-key import returned error\n");
        failed = 1;
    }
    const dsd_key_set* row0 = dsd_state_trunk_lcn_keys_get(state, 0);
    if (!row0 || row0->present == 0) {
        DSD_FPRINTF(stderr, "relative-subdir row stored no key set\n");
        failed = 1;
    } else {
        dsd_key_set_install(scratch, row0);
        if (scratch->rkey_array[0x10] != 0xAAAAAAAAAAAAAAAAULL || scratch->rkey_array_loaded[0x10] != 1U) {
            DSD_FPRINTF(stderr, "relative-subdir row missed its key entry\n");
            failed = 1;
        }
    }

    (void)remove(key_path);
    (void)remove(map_path);
    failed |= remove_fixture_dir(sub_dir);
    failed |= remove_fixture_dir(dir_tmpl);
    free(opts);
    free_test_state(state);
    free_test_state(scratch);
    return failed;
}

/* Load the channel map at @p map_path, whose one row's key list gives key 0x10. */
static int
import_map_with_row_key(const char* map_path) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_state* scratch = (dsd_state*)calloc(1, sizeof(*scratch));
    int failed = 1;
    if (opts && state && scratch) {
        DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", map_path);
        failed = csvChanImport(opts, state) != 0;
        const dsd_key_set* row0 = dsd_state_trunk_lcn_keys_get(state, 0);
        if (row0) {
            dsd_key_set_install(scratch, row0);
        }
        failed |= scratch->rkey_array[0x10] != 0xAAAAAAAAAAAAAAAAULL || scratch->rkey_array_loaded[0x10] != 1U;
    }
    free(opts);
    free_test_state(state);
    free_test_state(scratch);
    return failed;
}

/* A restored channel map names its key list from its own folder ("../../<id>/<id>/1.csv"), so the text the list is
 * opened by is longer than either file's own path. Past 259 characters Windows opens it only in extended-length form,
 * with the ".." resolved first. */
static int
test_channel_import_row_key_long_path(void) {
    static const char* const parts[] = {
        "restore-staging-0123456789abcdef0123456789abcdef0123456789abcdef",
        "files",
        "imports",
        "bundles",
        "11111111-2222-3333-4444-555555555555",
        "66666666-7777-8888-9999-aaaaaaaaaaaa",
    };
    static const char* const key_cell =
        "../../bbbbbbbb-cccc-dddd-eeee-ffffffffffff/12345678-1234-1234-1234-123456789012/1.csv";

    enum { FIXED = (int)(sizeof parts / sizeof parts[0]), FOLDERS = FIXED + 2 };

    char root[DSD_TEST_PATH_MAX];
    char folders[FOLDERS][DSD_TEST_PATH_MAX];
    char map_path[DSD_TEST_PATH_MAX];
    char key_path[DSD_TEST_PATH_MAX];
    char body[256];
    /* By a relative name, which is ASCII: Windows gives the temp folder's in the ANSI code page, and a path in that keeps
       the old limit. */
    DSD_SNPRINTF(root, sizeof(root), "%s", "dsd-neo-test-long-key-XXXXXX");
    if (!dsd_mkdtemp(root)) {
        return 1;
    }
    for (int i = 0; i < FIXED; i++) {
        DSD_SNPRINTF(folders[i], sizeof(folders[i]), "%s/%s", i == 0 ? root : folders[i - 1], parts[i]);
    }
    DSD_SNPRINTF(folders[FIXED], sizeof(folders[FIXED]), "%s/bbbbbbbb-cccc-dddd-eeee-ffffffffffff", folders[3]);
    DSD_SNPRINTF(folders[FIXED + 1], sizeof(folders[FIXED + 1]), "%s/12345678-1234-1234-1234-123456789012",
                 folders[FIXED]);
    DSD_SNPRINTF(map_path, sizeof(map_path), "%s/0.csv", folders[FIXED - 1]);
    DSD_SNPRINTF(key_path, sizeof(key_path), "%s/1.csv", folders[FIXED + 1]);
    DSD_SNPRINTF(body, sizeof(body), "channel,frequency_hz,keys_hex_csv\n1,851000000,%s\n", key_cell);

    int made = 0;
    while (made < FOLDERS && dsd_mkdir(folders[made], 0700) == 0) {
        made++;
    }
    int failed = made == FOLDERS ? 0 : 1;
    failed |= write_text_file(key_path, "key id(hex),key value (hex)\n0010,AAAAAAAAAAAAAAAA\n") != 0;
    failed |= write_text_file(map_path, body) != 0;
    if (failed || strlen(folders[FIXED - 1]) + 1U + strlen(key_cell) < 260U) {
        DSD_FPRINTF(stderr, "long key path: the files were not made, or their text is short\n");
        failed = 1;
    }

    if (import_map_with_row_key(map_path) != 0) {
        DSD_FPRINTF(stderr, "long key path: the channel map did not load with its row's key\n");
        failed = 1;
    }

    (void)dsd_remove_file(key_path);
    (void)dsd_remove_file(map_path);
    while (made > 0) {
        failed |= remove_fixture_dir(folders[--made]);
    }
    failed |= remove_fixture_dir(root);
    return failed;
}

static int
test_channel_import_row_key_columns(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_state* scratch = (dsd_state*)calloc(1, sizeof(*scratch));
    char hex_tmpl[] = "dsd-neo-test-rowkey-hex-XXXXXX";
    char dec_tmpl[] = "dsd-neo-test-rowkey-dec-XXXXXX";
    char map_tmpl[] = "dsd-neo-test-rowkey-map-XXXXXX";
    char body[4096];
    int fd = -1;

    if (!opts || !state || !scratch) {
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    fd = dsd_mkstemp(hex_tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    (void)dsd_close(fd);
    fd = dsd_mkstemp(dec_tmpl);
    if (fd < 0) {
        (void)remove(hex_tmpl);
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    (void)dsd_close(fd);
    fd = dsd_mkstemp(map_tmpl);
    if (fd < 0) {
        (void)remove(hex_tmpl);
        (void)remove(dec_tmpl);
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    (void)dsd_close(fd);
    if (write_text_file(hex_tmpl,
                        "key id(hex),key value (hex)\n0010,AAAAAAAAAAAAAAAA,0,CCCCCCCCCCCCCCCC,DDDDDDDDDDDDDDDD\n")
            != 0
        || write_text_file(dec_tmpl, "key id or tg id (dec),key number or value (dec)\n20,12345\n") != 0) {
        (void)remove(hex_tmpl);
        (void)remove(dec_tmpl);
        (void)remove(map_tmpl);
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }

    body[0] = '\0';
    (void)DSD_SNPRINTF(body + strlen(body), sizeof(body) - strlen(body),
                       "channel,frequency_hz,name,keys_hex_csv,keys_dec_csv\n"
                       "1,851000000,Dispatch,%s,%s\n"
                       "2,851012500,Ops,,\n"
                       "bad,851025000,NoSlot,%s,%s\n"
                       "3,851025000,Fire,,%s\n",
                       hex_tmpl, dec_tmpl, hex_tmpl, dec_tmpl, dec_tmpl);
    if (write_text_file(map_tmpl, body) != 0) {
        (void)remove(hex_tmpl);
        (void)remove(dec_tmpl);
        (void)remove(map_tmpl);
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", map_tmpl);
    if (csvChanImport(opts, state) != 0) {
        DSD_FPRINTF(stderr, "row-key channel import returned error\n");
        failed = 1;
    }
    if (state->lcn_freq_count != 3) {
        DSD_FPRINTF(stderr, "row-key slot count wrong: %d\n", state->lcn_freq_count);
        failed = 1;
    }
    if (!dsd_state_trunk_lcn_keys_present(state)) {
        DSD_FPRINTF(stderr, "row-key store reports empty after a keyed import\n");
        failed = 1;
    }
    {
        const dsd_key_set* row0 = dsd_state_trunk_lcn_keys_get(state, 0);
        if (!row0 || row0->present == 0) {
            DSD_FPRINTF(stderr, "row 1 stored no key set\n");
            failed = 1;
        } else {
            dsd_key_set_install(scratch, row0);
            if (scratch->rkey_array[0x10] != 0xAAAAAAAAAAAAAAAAULL || scratch->rkey_array_loaded[0x10] != 1U) {
                DSD_FPRINTF(stderr, "row 1 missed the hex base segment\n");
                failed = 1;
            }
            if (scratch->rkey_array[0x10 + 0x101] != 0ULL || scratch->rkey_array_loaded[0x10 + 0x101] != 1U) {
                DSD_FPRINTF(stderr, "row 1 missed the hex zero segment\n");
                failed = 1;
            }
            if (scratch->rkey_array[20] != 12345ULL || scratch->rkey_array_loaded[20] != 1U) {
                DSD_FPRINTF(stderr, "row 1 missed the dec entry\n");
                failed = 1;
            }
            if (scratch->keyloader != 1) {
                DSD_FPRINTF(stderr, "row 1 did not arm keyloader\n");
                failed = 1;
            }
        }
    }
    if (dsd_state_trunk_lcn_keys_get(state, 1) != NULL) {
        DSD_FPRINTF(stderr, "blank key cells stored a set on row 2\n");
        failed = 1;
    }
    // 'bad,...' took no slot, so index 1 belongs to row 2 and index 2 to row 3.
    {
        const dsd_key_set* row3 = dsd_state_trunk_lcn_keys_get(state, 2);
        if (!row3 || row3->present == 0) {
            DSD_FPRINTF(stderr, "row 3 stored no key set\n");
            failed = 1;
        } else {
            DSD_MEMSET(scratch->rkey_array, 0, sizeof(scratch->rkey_array));
            DSD_MEMSET(scratch->rkey_array_loaded, 0, sizeof(scratch->rkey_array_loaded));
            dsd_key_set_install(scratch, row3);
            if (scratch->rkey_array[20] != 12345ULL) {
                DSD_FPRINTF(stderr, "row 3 missed the dec-only entry\n");
                failed = 1;
            }
            if (scratch->rkey_array[0x10] != 0ULL) {
                DSD_FPRINTF(stderr, "dec-only row 3 carries hex material\n");
                failed = 1;
            }
        }
    }
    if (state->rkey_array[0x10] != 0ULL || state->rkey_array[20] != 0ULL) {
        DSD_FPRINTF(stderr, "row-key import leaked into the live keyring\n");
        failed = 1;
    }
    if (strcmp(dsd_state_trunk_lcn_name_get(state, 0), "Dispatch") != 0) {
        DSD_FPRINTF(stderr, "name column broke beside key columns: '%s'\n", dsd_state_trunk_lcn_name_get(state, 0));
        failed = 1;
    }

    // Reversed column order without `name` opts in the same way.
    dsd_state_ext_free_all(state);
    dsd_state_trunk_lcn_free(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    body[0] = '\0';
    (void)DSD_SNPRINTF(body + strlen(body), sizeof(body) - strlen(body),
                       "channel,frequency_hz,keys_dec_csv,keys_hex_csv\n"
                       "1,851000000,%s,%s\n",
                       dec_tmpl, hex_tmpl);
    if (write_text_file(map_tmpl, body) != 0) {
        (void)remove(hex_tmpl);
        (void)remove(dec_tmpl);
        (void)remove(map_tmpl);
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    if (csvChanImport(opts, state) != 0 || dsd_state_trunk_lcn_keys_get(state, 0) == NULL) {
        DSD_FPRINTF(stderr, "reversed key columns did not opt in\n");
        failed = 1;
    }

    // An unloadable key path fails the whole import, like a bad `-K`.
    dsd_state_ext_free_all(state);
    dsd_state_trunk_lcn_free(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    body[0] = '\0';
    (void)DSD_SNPRINTF(body + strlen(body), sizeof(body) - strlen(body),
                       "channel,frequency_hz,keys_hex_csv\n"
                       "1,851000000,dsd-neo-test-missing-dir/missing.csv\n");
    if (write_text_file(map_tmpl, body) != 0) {
        (void)remove(hex_tmpl);
        (void)remove(dec_tmpl);
        (void)remove(map_tmpl);
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    if (csvChanImport(opts, state) == 0) {
        DSD_FPRINTF(stderr, "row-key import accepted an unloadable path\n");
        failed = 1;
    }

    // A duplicated key header rejects the file.
    dsd_state_ext_free_all(state);
    dsd_state_trunk_lcn_free(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    if (write_text_file(map_tmpl, "channel,frequency_hz,keys_hex_csv,keys_dec_csv,keys_hex_csv\n"
                                  "1,851000000,,,\n")
        != 0) {
        (void)remove(hex_tmpl);
        (void)remove(dec_tmpl);
        (void)remove(map_tmpl);
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    if (csvChanImport(opts, state) == 0) {
        DSD_FPRINTF(stderr, "row-key import accepted a duplicated key header\n");
        failed = 1;
    }

    (void)remove(hex_tmpl);
    (void)remove(dec_tmpl);
    (void)remove(map_tmpl);
    free(opts);
    free_test_state(state);
    free_test_state(scratch);
    return failed;
}

static int
test_channel_import_direct_key_columns(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_state* scratch = (dsd_state*)calloc(1, sizeof(*scratch));
    char map_tmpl[] = "dsd-neo-test-direct-rowkey-map-XXXXXX";
    if (!opts || !state || !scratch) {
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    int fd = dsd_mkstemp(map_tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    (void)dsd_close(fd);

    static const char valid_map[] = "channel,frequency_hz,name,SINGLE_KEY_HEX,single_key_DEC\n"
                                    "1,851000000,Dispatch,00112233445566778899AABBCCDDEEFF,7\n"
                                    "2,851012500,Ops,,\n"
                                    "bad,851025000,NoSlot,0123456789,99\n"
                                    "3,851025000,Clear,,0\n";
    if (write_text_file(map_tmpl, valid_map) != 0) {
        (void)remove(map_tmpl);
        free(opts);
        free_test_state(state);
        free_test_state(scratch);
        return 1;
    }
    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", map_tmpl);
    state->K = 88ULL;
    state->aes_key[0] = 0xAAU;
    if (csvChanImport(opts, state) != 0 || state->lcn_freq_count != 3) {
        DSD_FPRINTF(stderr, "direct row-key channel import failed\n");
        failed = 1;
    }
    const dsd_key_set* row0 = dsd_state_trunk_lcn_keys_get(state, 0U);
    if (row0 == NULL || row0->keyloader != 0 || row0->scalars.K != 7ULL || row0->scalars.K1 != 0x0011223344556677ULL
        || row0->scalars.K2 != 0x8899AABBCCDDEEFFULL || row0->scalars.aes_key[15] != 0xFFU) {
        DSD_FPRINTF(stderr, "direct row-key values did not land in slot 0\n");
        failed = 1;
    } else {
        dsd_key_set_install(scratch, row0);
        if (scratch->K != 7ULL || scratch->K1 != 0x0011223344556677ULL || scratch->keyloader != 0
            || scratch->aes_key[15] != 0xFFU) {
            DSD_FPRINTF(stderr, "direct row-key set did not install\n");
            failed = 1;
        }
    }
    if (dsd_state_trunk_lcn_keys_get(state, 1U) != NULL) {
        DSD_FPRINTF(stderr, "blank direct cells stored a key set\n");
        failed = 1;
    }
    const dsd_key_set* row2 = dsd_state_trunk_lcn_keys_get(state, 2U);
    if (row2 == NULL || row2->present != 1U || row2->scalars.K != 0ULL) {
        DSD_FPRINTF(stderr, "explicit zero direct key did not override globals\n");
        failed = 1;
    }
    if (state->K != 88ULL || state->aes_key[0] != 0xAAU) {
        DSD_FPRINTF(stderr, "direct row-key import leaked into live key state\n");
        failed = 1;
    }

    dsd_state_trunk_lcn_free(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    if (write_text_file(map_tmpl, "channel,frequency_hz,keys_hex_csv,single_key_dec\n"
                                  "1,851000000,keys.csv,1\n")
            != 0
        || csvChanImport(opts, state) == 0) {
        DSD_FPRINTF(stderr, "direct/file row-key conflict was accepted\n");
        failed = 1;
    }

    dsd_state_trunk_lcn_free(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    if (write_text_file(map_tmpl, "channel,frequency_hz,single_key_hex,single_key_hex\n"
                                  "1,851000000,0123456789,0123456789\n")
            != 0
        || csvChanImport(opts, state) == 0) {
        DSD_FPRINTF(stderr, "duplicate direct row-key header was accepted\n");
        failed = 1;
    }

    dsd_state_trunk_lcn_free(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    if (write_text_file(map_tmpl, "channel,frequency_hz,single_key_dec\n"
                                  "1,851000000,256\n")
            != 0
        || csvChanImport(opts, state) == 0) {
        DSD_FPRINTF(stderr, "invalid direct decimal row key was accepted\n");
        failed = 1;
    }

    dsd_state_trunk_lcn_free(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    if (write_text_file(map_tmpl, "channel,frequency_hz,single_key_hex\n"
                                  "1,851000000,not-a-key\n")
            != 0
        || csvChanImport(opts, state) == 0) {
        DSD_FPRINTF(stderr, "invalid direct hexadecimal row key was accepted\n");
        failed = 1;
    }

    (void)remove(map_tmpl);
    free(opts);
    free_test_state(state);
    free_test_state(scratch);
    return failed;
}

static int
test_channel_import_accepts_hex_and_iden_chan_keys(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-channel-keys-XXXXXX";
    int fd = -1;

    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }

    fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    // 0x2A46 == 10822 == iden 2, chan 0xA46 (2630); 3-100 == 0x3064 == 12388; 0X0A == 10.
    // The rejected spellings must take no slot at all (chan -1), unlike a bad frequency.
    if (write_text_file(tmpl, "channel,freq\n"
                              "0x2A46,851000000\n"
                              "3-100,852000000\n"
                              "16-0,853000000\n"
                              "0-4096,854000000\n"
                              "2-,855000000\n"
                              "-5,856000000\n"
                              "15-4095,857000000\n"
                              "0X0A,858000000\n"
                              "2-2630,859000000\n")
        != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }

    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", tmpl);
    if (csvChanImport(opts, state) != 0) {
        DSD_FPRINTF(stderr, "chan key spellings: import failed\n");
        failed = 1;
    }
    // The last row re-keys 10822 (2-2630 is the same key as 0x2A46), so it wins.
    if (state->trunk_chan_map[10822] != 859000000L) {
        DSD_FPRINTF(stderr, "chan key spellings: 0x2A46/2-2630 -> %ld\n", state->trunk_chan_map[10822]);
        failed = 1;
    }
    if (state->trunk_chan_map[12388] != 852000000L) {
        DSD_FPRINTF(stderr, "chan key spellings: 3-100 -> %ld\n", state->trunk_chan_map[12388]);
        failed = 1;
    }
    if (state->trunk_chan_map[10] != 858000000L) {
        DSD_FPRINTF(stderr, "chan key spellings: 0X0A -> %ld\n", state->trunk_chan_map[10]);
        failed = 1;
    }
    if (state->trunk_chan_map_used_count != 3U) {
        DSD_FPRINTF(stderr, "chan key spellings: used_count=%u want 3\n", state->trunk_chan_map_used_count);
        failed = 1;
    }
    // Four accepted rows (two of them the same key) take four positional LCN slots; the rejected
    // spellings and the sentinel 15-4095 take none.
    if (state->lcn_freq_count != 4) {
        DSD_FPRINTF(stderr, "chan key spellings: lcn_freq_count=%d want 4\n", state->lcn_freq_count);
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

/* A key-0 row (a DMR Tier III control channel seed, as RadioReference generates it) takes its slot at the front of the
   list and also writes channel map row 0, so a hand-written P25 row "0,<Hz>" keeps mapping channel 0x0000. */
static int
test_channel_import_key_zero_writes_map_row_zero(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-channel-key-zero-XXXXXX";

    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    const int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);
    if (write_text_file(tmpl, "ChannelNumber(dec),frequency(Hz)\n"
                              "0,451112500,default cc\n"
                              "0,451212500,default cc\n"
                              "5,451012500\n")
        != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }

    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", tmpl);
    if (csvChanImport(opts, state) != 0) {
        DSD_FPRINTF(stderr, "key zero: import failed\n");
        failed = 1;
    }
    if (state->trunk_chan_map[0] != 451212500L) {
        DSD_FPRINTF(stderr, "key zero: channel map row 0 is %ld\n", state->trunk_chan_map[0]);
        failed = 1;
    }
    if (state->trunk_chan_map[5] != 451012500L || state->trunk_chan_map_used_count != 1U) {
        DSD_FPRINTF(stderr, "key zero: row 5 %ld used_count=%u\n", state->trunk_chan_map[5],
                    state->trunk_chan_map_used_count);
        failed = 1;
    }
    if (state->lcn_freq_count != 3 || *dsd_state_trunk_lcn_slot_const(state, 0) != 451112500L
        || *dsd_state_trunk_lcn_slot_const(state, 1) != 451212500L
        || *dsd_state_trunk_lcn_slot_const(state, 2) != 451012500L) {
        DSD_FPRINTF(stderr, "key zero: positional list count=%d\n", state->lcn_freq_count);
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

static int
bandplan_row_matches(const p25_bandplan_row_t* row, int iden, int is_tdma, long base_5hz, int spac_125hz, int type,
                     int trans_off, int bw_vu, unsigned long long wacn, unsigned long long sysid) {
    return row->iden == iden && row->is_tdma == is_tdma && row->entry.base_freq == base_5hz
           && row->entry.chan_spac == spac_125hz && row->entry.chan_type == type && row->entry.trans_off == trans_off
           && row->entry.bw_vu == bw_vu && row->entry.wacn == wacn && row->entry.sysid == sysid && row->entry.trust == 1
           && row->entry.populated == 1 && row->entry.rfss == 0 && row->entry.site == 0;
}

static int
test_p25_bandplan_import_rows_units_and_seed(void) {
    int failed = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-p25-bandplan-XXXXXX";
    int fd = -1;

    if (!opts || !state) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free(opts);
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);

    if (write_text_file(tmpl, "iden,base_hz,spacing_hz,type,tx_offset_hz,bandwidth_hz,wacn,sysid\n"
                              "0,851006250,6250,1,-45000000,12500,,\n"
                              "2,762006250,6250,3,-30000000,,BEE00,3A1\n"
                              "1,851006251,6250,1,,,,\n"
                              "3,851006250,6300,,,,,\n"
                              "4,851006250,6250,1,,7000,,\n"
                              "5,851006250,6250,1,,,BEE00,\n"
                              "16,851006250,6250,,,,,\n"
                              "6,851006250,6250,1,-45000001,,,\n"
                              "\n"
                              "7,851006250,6250\n"
                              "8,851006250,6250,1,-30000000,,,\n")
        != 0) {
        (void)remove(tmpl);
        free(opts);
        free_test_state(state);
        return 1;
    }

    DSD_SNPRINTF(opts->p25_bandplan_in_file, sizeof(opts->p25_bandplan_in_file), "%s", tmpl);
    if (csvP25BandplanImport(opts, state) != 0) {
        DSD_FPRINTF(stderr, "bandplan import: failed\n");
        failed = 1;
    }
    if (state->p25_bandplan_row_count != 4) {
        DSD_FPRINTF(stderr, "bandplan import: row_count=%d want 4\n", state->p25_bandplan_row_count);
        failed = 1;
    } else {
        // 851006250 Hz / 5 = 170201250; 6250 Hz / 125 = 50; VU row: offset in spacing units
        // (-45 MHz / 6250 = -7200); 12500 Hz -> bw_vu 5.
        if (!bandplan_row_matches(&state->p25_bandplan_rows[0], 0, 0, 170201250L, 50, 1, -7200, 5, 0ULL, 0ULL)) {
            DSD_FPRINTF(stderr, "bandplan import: row 0 wrong\n");
            failed = 1;
        }
        // TDMA row: type 3 routes to the TDMA table and, like a VU row, its offset is in spacing
        // units (-30 MHz / 6250 = -4800) -- IDEN_UP_TDMA carries the 13-bit VU offset field.
        if (!bandplan_row_matches(&state->p25_bandplan_rows[1], 2, 1, 152401250L, 50, 3, -4800, 0, 0xBEE00ULL,
                                  0x3A1ULL)) {
            DSD_FPRINTF(stderr, "bandplan import: row 1 wrong\n");
            failed = 1;
        }
        if (!bandplan_row_matches(&state->p25_bandplan_rows[2], 7, 0, 170201250L, 50, 1, 0, 0, 0ULL, 0ULL)) {
            DSD_FPRINTF(stderr, "bandplan import: row 2 wrong\n");
            failed = 1;
        }
        // Standard FDMA row: offset in 250 kHz units (-30 MHz -> -120).
        if (!bandplan_row_matches(&state->p25_bandplan_rows[3], 8, 0, 170201250L, 50, 1, -120, 0, 0ULL, 0ULL)) {
            DSD_FPRINTF(stderr, "bandplan import: row 3 wrong\n");
            failed = 1;
        }
    }

    // Import seeds the live tables: global rows land now, the system row waits for its WACN/SYS.
    if (!state->p25_iden_fdma[0].populated || state->p25_iden_fdma[0].base_freq != 170201250L
        || state->p25_iden_fdma[0].trust != 1 || state->p25_chan_tdma_explicit[0] != 1) {
        DSD_FPRINTF(stderr, "bandplan import: fdma[0] not seeded\n");
        failed = 1;
    }
    if (!state->p25_iden_fdma[7].populated || state->p25_chan_tdma_explicit[7] != 1
        || !state->p25_iden_fdma[8].populated) {
        DSD_FPRINTF(stderr, "bandplan import: fdma[7] not seeded\n");
        failed = 1;
    }
    if (state->p25_iden_tdma[2].populated || state->p25_chan_tdma_explicit[2] != 0) {
        DSD_FPRINTF(stderr, "bandplan import: system row seeded before identity known\n");
        failed = 1;
    }
    state->p2_wacn = 0xBEE00ULL;
    state->p2_sysid = 0x3A1ULL;
    if (dsd_state_p25_bandplan_seed(state) != 1) {
        DSD_FPRINTF(stderr, "bandplan import: seed after identity should add exactly one slot\n");
        failed = 1;
    }
    if (!state->p25_iden_tdma[2].populated || state->p25_iden_tdma[2].chan_type != 3
        || state->p25_chan_tdma_explicit[2] != 2) {
        DSD_FPRINTF(stderr, "bandplan import: tdma[2] not seeded after identity\n");
        failed = 1;
    }

    // A second import replaces the stored plan wholesale.
    if (write_text_file(tmpl, "iden,base_hz,spacing_hz,type,tx_offset_hz,bandwidth_hz\n"
                              "9,851006250,6250,1,0,0\n")
        != 0) {
        failed = 1;
    } else if (csvP25BandplanImport(opts, state) != 0 || state->p25_bandplan_row_count != 1
               || state->p25_bandplan_rows[0].iden != 9) {
        DSD_FPRINTF(stderr, "bandplan import: re-import did not replace the plan\n");
        failed = 1;
    }

    (void)remove(tmpl);
    free(opts);
    free_test_state(state);
    return failed;
}

static int
test_p25_bandplan_import_rejects_empty_and_missing(void) {
    int failed = 0;
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    char tmpl[] = "dsd-neo-test-p25-bandplan-empty-XXXXXX";
    if (!state) {
        return 1;
    }
    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free_test_state(state);
        return 1;
    }
    (void)dsd_close(fd);
    state->p25_bandplan_row_count = 2;
    state->p25_bandplan_rows[0].iden = 4;
    if (write_text_file(tmpl, "iden,base_hz,spacing_hz\n"
                              "16,851006250,6250\n")
        != 0) {
        (void)remove(tmpl);
        free_test_state(state);
        return 1;
    }
    if (csvP25BandplanImportPath(tmpl, state) == 0) {
        DSD_FPRINTF(stderr, "bandplan import: accepted a file with no usable rows\n");
        failed = 1;
    }
    if (state->p25_bandplan_row_count != 2 || state->p25_bandplan_rows[0].iden != 4) {
        DSD_FPRINTF(stderr, "bandplan import: failed import touched the stored plan\n");
        failed = 1;
    }
    if (csvP25BandplanImportPath("dsd-neo-test-missing-dir/none.csv", state) == 0) {
        DSD_FPRINTF(stderr, "bandplan import: accepted a missing file\n");
        failed = 1;
    }
    (void)remove(tmpl);
    free_test_state(state);
    return failed;
}

static int
test_p25_bandplan_export_round_trip(void) {
    int failed = 0;
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_state* back = (dsd_state*)calloc(1, sizeof(*back));
    char tmpl[] = "dsd-neo-test-p25-bandplan-export-XXXXXX";
    if (!state || !back) {
        free_test_state(state);
        free_test_state(back);
        return 1;
    }
    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        free_test_state(state);
        free_test_state(back);
        return 1;
    }
    (void)dsd_close(fd);

    // One VU FDMA entry and one TDMA entry (both carry the offset in spacing units),
    // both learned on WACN BEE00 / SYS 3A1; an unready entry (no spacing) must not export.
    p25_iden_entry_t* f0 = &state->p25_iden_fdma[0];
    f0->base_freq = 170201250L;
    f0->chan_spac = 50;
    f0->chan_type = 1;
    f0->trans_off = -7200;
    f0->bw_vu = 5;
    f0->flags = P25_IDEN_F_OFF_SPACING;
    f0->trust = 2;
    f0->populated = 1;
    f0->wacn = 0xBEE00ULL;
    f0->sysid = 0x3A1ULL;
    f0->rfss = 1;
    f0->site = 7;
    p25_iden_entry_t* t2 = &state->p25_iden_tdma[2];
    t2->base_freq = 152401250L;
    t2->chan_spac = 50;
    t2->chan_type = 3;
    t2->trans_off = -4800;
    t2->flags = P25_IDEN_F_OFF_SPACING;
    t2->trust = 2;
    t2->populated = 1;
    t2->wacn = 0xBEE00ULL;
    t2->sysid = 0x3A1ULL;
    state->p25_iden_fdma[5].populated = 1;
    state->p25_iden_fdma[5].base_freq = 170201250L;

    p25_bandplan_row_t rows[DSD_P25_BANDPLAN_MAX_ROWS];
    int count = dsd_p25_bandplan_append_tables(rows, 0, DSD_P25_BANDPLAN_MAX_ROWS, state->p25_iden_fdma,
                                               state->p25_iden_tdma, NULL);
    if (count != 2) {
        DSD_FPRINTF(stderr, "bandplan export: collected %d rows want 2\n", count);
        failed = 1;
    }
    // Appending the same tables again must not duplicate rows with the same iden/table/system.
    count = dsd_p25_bandplan_append_tables(rows, count, DSD_P25_BANDPLAN_MAX_ROWS, state->p25_iden_fdma,
                                           state->p25_iden_tdma, NULL);
    if (count != 2) {
        DSD_FPRINTF(stderr, "bandplan export: duplicate append gave %d rows want 2\n", count);
        failed = 1;
    }
    if (csvP25BandplanExportRows(tmpl, rows, count) != 0) {
        DSD_FPRINTF(stderr, "bandplan export: write failed\n");
        failed = 1;
    }
    if (csvP25BandplanImportPath(tmpl, back) != 0 || back->p25_bandplan_row_count != 2) {
        DSD_FPRINTF(stderr, "bandplan export: re-import failed (count=%d)\n", back->p25_bandplan_row_count);
        failed = 1;
    } else {
        if (!bandplan_row_matches(&back->p25_bandplan_rows[1], 0, 0, 170201250L, 50, 1, -7200, 5, 0xBEE00ULL,
                                  0x3A1ULL)) {
            DSD_FPRINTF(stderr, "bandplan export: fdma row did not round-trip\n");
            failed = 1;
        }
        if (!bandplan_row_matches(&back->p25_bandplan_rows[0], 2, 1, 152401250L, 50, 3, -4800, 0, 0xBEE00ULL,
                                  0x3A1ULL)) {
            DSD_FPRINTF(stderr, "bandplan export: tdma row did not round-trip\n");
            failed = 1;
        }
    }
    if (csvP25BandplanExportRows(tmpl, rows, 0) == 0) {
        DSD_FPRINTF(stderr, "bandplan export: wrote a file with no rows\n");
        failed = 1;
    }

    (void)remove(tmpl);
    free_test_state(state);
    free_test_state(back);
    return failed;
}

static int
test_bandplan_offset_roundtrip_case(long offset_hz, int untyped) {
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "p25offset");
    assert(fd >= 0);
    (void)dsd_close(fd);
    dsd_state* state = (dsd_state*)calloc(1, sizeof *state);
    assert(state);
    p25_bandplan_row_t row = {0};
    row.iden = 4;
    row.entry.populated = 1;
    row.entry.base_freq = 769006250 / 5;
    row.entry.chan_spac = 100;
    row.entry.chan_type = 1;
    row.entry.flags = P25_IDEN_F_OFF_SPACING | (untyped ? P25_IDEN_F_UNTYPED : 0);
    row.entry.trans_off = (int)(offset_hz / 12500);
    int rc = fixture_check(csvP25BandplanExportRows(path, &row, 1) == 0, "T14 export offset");
    FILE* fp = dsd_fopen_private(path, "r");
    assert(fp);
    char text[512] = {0};
    const size_t text_len = fread(text, 1, sizeof text - 1, fp);
    fclose(fp);
    rc |= fixture_check(text_len > 0U, "T14 export read");
    char want[128];
    DSD_SNPRINTF(want, sizeof want, "4,769006250,12500,%s,%ld,0,,", untyped ? "" : "1", offset_hz);
    rc |= fixture_check(strstr(text, want) != NULL, "T14 exported Hz and empty type");
    rc |= fixture_check(csvP25BandplanImportPath(path, state) == 0, "T14 reimport offset");
    const p25_iden_entry_t* e = &state->p25_iden_fdma[4];
    const long unit = (e->flags & P25_IDEN_F_OFF_SPACING) ? 12500 : 250000;
    rc |= fixture_check(e->populated && e->trans_off * unit == offset_hz, "T14 roundtrip Hz");
    rc |= fixture_check(!!(e->flags & P25_IDEN_F_UNTYPED) == untyped, "T14 roundtrip untyped");
    free_test_state(state);
    (void)remove(path);
    return rc;
}

static int
test_bandplan_offset_boundaries(void) {
    const long offsets[] = {1000000, 75000000, 255L * 250000, 8191L * 12500};
    int rc = 0;
    for (unsigned i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
        for (int sign = -1; sign <= 1; sign += 2) {
            rc |= test_bandplan_offset_roundtrip_case(offsets[i] * sign, i == 0);
        }
    }
    return rc;
}

static int
test_bandplan_usable_import_and_suppression(void) {
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "p25usable");
    assert(fd >= 0);
    (void)dsd_close(fd);
    dsd_state* state = (dsd_state*)calloc(1, sizeof *state);
    assert(state);
    const char* content = "iden,base_hz,spacing_hz,type,tx_offset_hz\n"
                          "0,0,12500,1,0\n"
                          "1,769006250,0,1,0\n"
                          "2,2147483650,12500,1,0\n"
                          "3,21474836475,12500,1,0\n"
                          "4,2147483645,12500,1,0\n"
                          "5,769006250,12500,1,102400000\n"
                          "6,769006250,12500,1,-102400000\n"
                          "7,769006250,12500,1,123\n";
    assert(write_text_file(path, content) == 0);
    int rc = fixture_check(csvP25BandplanImportPath(path, state) == 0, "T14 usable CSV imports");
    rc |= fixture_check(state->p25_bandplan_row_count == 1 && state->p25_bandplan_rows[0].iden == 4,
                        "T14 only maximum usable base accepted");
    DSD_MEMSET(state, 0, sizeof *state);
    state->p25_iden_tdma[4].populated = 1;
    state->p25_iden_tdma[4].base_freq = 769006250 / 5;
    state->p25_iden_tdma[4].chan_spac = 100;
    state->p25_iden_tdma[4].chan_type = 3;
    state->p25_chan_tdma_explicit[4] = 2;
    state->trunk_chan_map[0x4119] = 12345;
    assert(write_text_file(path, "iden,base_hz,spacing_hz,type\n4,769006250,12500,\n") == 0);
    rc |= fixture_check(csvP25BandplanImportPath(path, state) == 0, "T11 r5 import untyped row");
    rc |= fixture_check(!state->p25_iden_fdma[4].populated && state->p25_chan_tdma_explicit[4] == 2,
                        "T11 r5 OTA TDMA suppresses imported fallback");
    rc |= fixture_check(state->trunk_chan_map[0x4119] == 12345, "T11 r5 suppressed import keeps map");
    free_test_state(state);
    (void)remove(path);
    return rc;
}

/* Writes the first source-alias file: rows the import takes, rows it skips, a 1005-byte row it skips as overlong, and a
 * row after that. Returns 0, or -1 when a write failed. */
static int
write_source_alias_rows(const char* path) {
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        return -1;
    }
    int ok =
        fputs(
            "1234,Header consumed\n\n 1 , One \n2,Two,tags\n3,Three,tags,ignored\n10-20,Range\nbad,No\n20-10,No\n4, \n",
            fp)
        >= 0;
    for (int i = 0; ok && i < 1005; ++i) {
        ok = fputc('x', fp) != EOF;
    }
    ok = ok && fputs("\n5,After long\n", fp) >= 0;
    return fclose(fp) == 0 && ok ? 0 : -1;
}

/* The source-alias checks, which rewrite @p path as they go. Returns 1 when a check failed or a file could not be
 * written; the caller removes @p path, which a failed write can leave missing. */
static int
check_source_csv(const char* path, dsd_opts* opts, dsd_state* state) {
    if (write_source_alias_rows(path) != 0) {
        DSD_FPRINTF(stderr, "FAIL: source aliases: could not write %s\n", path);
        return 1;
    }
    char name[50] = {0};
    int failed = fixture_check(csvSrcImportPath(path, state) == 0, "source aliases: import");
    failed |= fixture_check(dsd_source_alias_count(state) == 5, "source aliases: 5 aliases");
    failed |= fixture_check(dsd_source_alias_lookup(state, 1, name, sizeof(name)) && strcmp(name, "One") == 0,
                            "source aliases: 1 is One");
    failed |= fixture_check(dsd_source_alias_lookup(state, 15, name, sizeof(name)) && strcmp(name, "Range") == 0,
                            "source aliases: 15 is in the Range row");
    failed |= fixture_check(dsd_source_alias_lookup(state, 5, name, sizeof(name)) && strcmp(name, "After long") == 0,
                            "source aliases: the row after the overlong one imports");
    failed |= fixture_check(!dsd_source_alias_lookup(state, 1234, name, sizeof(name)),
                            "source aliases: the header row is not an alias");
    failed |= fixture_check(remove(path) == 0, "source aliases: remove the file before the missing-file import");
    failed |= fixture_check(csvSrcImportPath(path, state) == -1, "source aliases: a missing file is refused");
    failed |= fixture_check(dsd_source_alias_count(state) == 5 && dsd_source_alias_lookup(state, 1, name, sizeof(name)),
                            "source aliases: a missing file keeps the loaded aliases");
    if (write_text_file(path, "id,name\n99,Replacement\n") != 0) {
        DSD_FPRINTF(stderr, "FAIL: source aliases: could not rewrite %s\n", path);
        return 1;
    }
    failed |= fixture_check(csvSrcImportPath(path, state) == 0 && dsd_source_alias_count(state) == 1,
                            "source aliases: a new file replaces the aliases");
    failed |= fixture_check(!dsd_source_alias_lookup(state, 1, name, sizeof(name)),
                            "source aliases: the replaced alias is gone");
    failed |= fixture_check(dsd_source_alias_lookup(state, 99, name, sizeof(name)),
                            "source aliases: the new alias is loaded");
    if (write_text_file(path, "id,name\n") != 0) {
        DSD_FPRINTF(stderr, "FAIL: source aliases: could not rewrite %s\n", path);
        return 1;
    }
    DSD_SNPRINTF(opts->src_in_file, sizeof(opts->src_in_file), "%s", path);
    failed |= fixture_check(csvSrcImport(opts, state) == 0 && dsd_source_alias_loaded(state)
                                && dsd_source_alias_count(state) == 0,
                            "source aliases: a header-only file loads an empty table");
    return failed;
}

/* The source-alias file sits in the working directory, so a failed check must not end the test before it is removed. */
static int
test_source_csv(void) {
    const char* path = "source-import.csv";
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    int failed = 1;
    if (opts && state) {
        failed = check_source_csv(path, opts, state);
        /* A passing run leaves the file in place, so failing to remove it fails the test; a failed write can leave
         * nothing to remove. */
        if (remove(path) != 0 && failed == 0) {
            DSD_FPRINTF(stderr, "FAIL: could not remove %s: %s\n", path, strerror(errno));
            failed = 1;
        }
    } else {
        DSD_FPRINTF(stderr, "FAIL: source aliases: out of memory\n");
    }
    free(opts);
    free_test_state(state);
    return failed;
}

/* Invalid physical lines must not import their valid prefix or continuation. */
typedef struct {
    const char* header;
    const char* first;
    const char* injected;
    const char* next;
    int (*validate)(const char*, dsd_csv_validation*);
} physical_lines_case;

static const physical_lines_case physical_lines_cases[] = {
    {"id,mode,name", "1,A,First", "2,A,Injected", "3,A,Next", dsd_csv_validate_group_file},
    {"id,key", "1,123", "2,456", "3,789", dsd_csv_validate_key_file_dec},
    {"id,key", "1,123", "2,456", "3,789", dsd_csv_validate_key_file_hex},
    {"iden,base_hz,spacing_hz,type,tx_offset_hz,bandwidth_hz,wacn,sysid", "1,851000000,12500,1,0,0,,",
     "2,852000000,12500,1,0,0,,", "3,853000000,12500,1,0,0,,", dsd_csv_validate_p25_bandplan_file},
};

/* Writes one case's file: the header line (unless @p header makes the header itself the invalid line), then a line
 * that starts with the header or first row and is cut by a NUL byte or padded to 998 bytes, then the injected and next
 * rows. Returns 0, or -1 when a write failed. */
static int
write_physical_lines_fixture(const char* path, const physical_lines_case* c, int header, int nul) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    int ok = header || DSD_FPRINTF(fp, "%s\n", c->header) > 0;
    const char* prefix = header ? c->header : c->first;
    ok = ok && DSD_FPRINTF(fp, "%s,", prefix) > 0;
    if (nul) {
        ok = ok && fputc('\0', fp) != EOF;
    } else {
        for (size_t n = strlen(prefix) + 1; ok && n < 998; ++n) {
            ok = fputc('x', fp) != EOF;
        }
    }
    ok = ok && DSD_FPRINTF(fp, "%s\r\n%s\r\n", c->injected, c->next) > 0;
    return fclose(fp) == 0 && ok ? 0 : -1;
}

/* Validates and imports one case's file; returns 1 when a check failed. */
static int
check_physical_lines_case(size_t kind, const char* path, int header) {
    dsd_csv_validation counts = {0};
    int failed = fixture_check(physical_lines_cases[kind].validate(path, &counts) == 0, "physical lines: validate");
    failed |= fixture_check(counts.accepted == 1 && counts.skipped == (unsigned)!header
                                && counts.total == 1U + (unsigned)!header,
                            "physical lines: validation counts only the next row as accepted");
    dsd_state* state = calloc(1, sizeof(*state));
    if (!state) {
        DSD_FPRINTF(stderr, "FAIL: physical lines: out of memory\n");
        return 1;
    }
    if (kind == 0) {
        char name[50] = {0};
        failed |= fixture_check(csvGroupImportPath(path, state) == 0, "physical lines: group import");
        failed |= fixture_check(!dsd_tg_policy_lookup_label(state, 1, NULL, 0, name, sizeof(name)),
                                "physical lines: group 1 is not imported");
        failed |= fixture_check(!dsd_tg_policy_lookup_label(state, 2, NULL, 0, name, sizeof(name)),
                                "physical lines: group 2 is not imported");
        failed |= fixture_check(dsd_tg_policy_lookup_label(state, 3, NULL, 0, name, sizeof(name))
                                    && strcmp(name, "Next") == 0,
                                "physical lines: group 3 imports as Next");
    } else if (kind == 3) {
        failed |= fixture_check(csvP25BandplanImportPath(path, state) == 0, "physical lines: band plan import");
        failed |= fixture_check(state->p25_bandplan_row_count == 1 && state->p25_bandplan_rows[0].iden == 3,
                                "physical lines: only band plan row 3 imports");
    } else {
        failed |= fixture_check(
            (kind == 1 ? csvKeyImportDecPath(path, 0, state, NULL) : csvKeyImportHexPath(path, 0, state, NULL)) == 0,
            "physical lines: key import");
        failed |=
            fixture_check(!state->rkey_array_loaded[1] && !state->rkey_array_loaded[2] && state->rkey_array_loaded[3],
                          "physical lines: only key 3 loads");
    }
    free_test_state(state);
    return failed;
}

static int
test_csv_physical_lines(void) {
    int failed = 0;
    for (size_t kind = 0; kind < sizeof(physical_lines_cases) / sizeof(physical_lines_cases[0]); ++kind) {
        for (int header = 0; header < 2; ++header) {
            for (int nul = 0; nul < 2; ++nul) {
                char path[DSD_TEST_PATH_MAX];
                int fd = dsd_test_mkstemp(path, sizeof(path), "csv-physical-lines");
                assert(fd >= 0);
                int case_failed = 0;
                if (dsd_close(fd) != 0
                    || write_physical_lines_fixture(path, &physical_lines_cases[kind], header, nul) != 0) {
                    DSD_FPRINTF(stderr, "FAIL: physical lines: could not write %s\n", path);
                    case_failed = 1;
                } else {
                    case_failed = check_physical_lines_case(kind, path, header);
                }
                case_failed |= remove_fixture(path);
                if (case_failed) {
                    DSD_FPRINTF(stderr, "  in physical-lines case %zu (header %d, nul %d)\n", kind, header, nul);
                    failed = 1;
                }
            }
        }
    }
    return failed;
}

/* Writes the mapping file: a header, a row whose third cell is cut by a NUL byte or padded to 998 bytes, and a row
 * after it. Returns 0, or -1 when a write failed. */
static int
write_mapping_lines_fixture(const char* path, int nul) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    int ok = fputs("id,value\n1,123,", fp) >= 0;
    if (nul) {
        ok = ok && fputc('\0', fp) != EOF;
    } else {
        for (int n = 6; ok && n < 998; ++n) {
            ok = fputc(' ', fp) != EOF;
        }
    }
    ok = ok && fputs("2,456\n", fp) >= 0;
    return fclose(fp) == 0 && ok ? 0 : -1;
}

/* Imports the mapping file as each mapping table, and with a NUL byte as a channel map; returns 1 when a check
 * failed. */
static int
check_mapping_lines(const char* path, int nul) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "FAIL: mapping lines: out of memory\n");
        free(opts);
        free_test_state(state);
        return 1;
    }
    int failed = fixture_check(csvDmrTgKeyImport(state, path) == -1, "mapping lines: the DMR TG key map is refused");
    failed |= fixture_check(csvVertexKsImport(state, path) == -1, "mapping lines: the Vertex KS map is refused");
    if (nul) {
        DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "%s", path);
        state->trunk_chan_map[1] = 851000000;
        failed |= fixture_check(csvChanImport(opts, state) == -1, "mapping lines: the channel map is refused");
        failed |= fixture_check(state->trunk_chan_map[1] == 851000000, "mapping lines: channel 1 keeps its frequency");
    }
    free(opts);
    free_test_state(state);
    return failed;
}

static int
test_mapping_and_channel_nul_rows_are_atomic(void) {
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof(path), "csv-mapping-lines");
    assert(fd >= 0);
    int failed = 0;
    int written = dsd_close(fd) == 0;
    for (int nul = 0; written && nul < 2; ++nul) {
        written = write_mapping_lines_fixture(path, nul) == 0;
        if (written) {
            failed |= check_mapping_lines(path, nul);
        }
    }
    if (!written) {
        DSD_FPRINTF(stderr, "FAIL: mapping lines: could not write %s\n", path);
        failed = 1;
    }
    failed |= remove_fixture(path);
    return failed;
}

/* Issue #521: every shipped channel-map example -- including the scoped-options one that
 * documents --squelch-db -- imports through the real parser with no skipped row and no row
 * diagnostic, so the documented spellings cannot drift from the grammar unnoticed. */
static int
test_channel_map_examples_import_cleanly(void) {
    static const char* const examples[] = {"capacity_plus_chan.csv",
                                           "connect_plus_chan.csv",
                                           "conventional_scan_analog.csv",
                                           "conventional_scan_keyed.csv",
                                           "conventional_scan_modes.csv",
                                           "conventional_scan_named.csv",
                                           "conventional_scan_options.csv",
                                           "dmr_t3_chan.csv",
                                           "edacs_channel_map.csv",
                                           "hytera_xpt_chan.csv",
                                           "nxdn_chan_map.csv"};
    int rc = 0;
    for (size_t i = 0; i < sizeof(examples) / sizeof(examples[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (!opts || !state) {
            free(opts);
            free_test_state(state);
            return 1;
        }
        DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s/%s", DSD_NEO_TEST_EXAMPLES_DIR, examples[i]);
        dsd_csv_validation stats = {0};
        const int validated = dsd_csv_validate_chan_file(opts->chan_in_file, &stats);
        dsd_test_capture_stderr cap;
        char log[8192] = {0};
        int imported = -1;
        if (dsd_test_capture_stderr_begin(&cap, "chan_example") == 0) {
            imported = csvChanImport(opts, state);
            (void)dsd_test_capture_stderr_end(&cap);
            (void)dsd_test_capture_stderr_read(&cap, log, sizeof log);
        }
        if (validated != 0 || stats.skipped != 0U || stats.accepted == 0U || imported != 0 || state->lcn_freq_count <= 0
            || strstr(log, " row ") || strstr(log, "WARNING")) {
            DSD_FPRINTF(stderr, "%s: validate=%d accepted=%u skipped=%u import=%d channels=%d\n%s\n", examples[i],
                        validated, stats.accepted, stats.skipped, imported, state->lcn_freq_count, log);
            rc = 1;
        }
        free(opts);
        free_test_state(state);
    }
    return rc;
}

/* --- Issue #526: nfm channel-map rows --- */

typedef struct {
    size_t count;
    char mode[6][16];
    int bandwidth_hz[6];
    int squelch_db_set[6];
    int squelch_mode[6];
    int squelch_margin_db[6];
    int key_source[6];
    int tone_filter[6];
    char tone_list[6][96];
} nfm_profiles;

static void
collect_nfm_profile(const dsd_csv_channel_profile* row, void* context) {
    nfm_profiles* seen = (nfm_profiles*)context;
    if (seen->count < 6) {
        DSD_SNPRINTF(seen->mode[seen->count], sizeof seen->mode[seen->count], "%s", row->mode);
        seen->bandwidth_hz[seen->count] = row->bandwidth_hz;
        seen->squelch_db_set[seen->count] = row->squelch_db_set;
        seen->squelch_mode[seen->count] = row->squelch_mode;
        seen->squelch_margin_db[seen->count] = row->squelch_margin_db;
        seen->key_source[seen->count] = row->key_source;
        seen->tone_filter[seen->count] = row->tone_filter;
        DSD_SNPRINTF(seen->tone_list[seen->count], sizeof seen->tone_list[seen->count], "%s", row->tone_list);
    }
    seen->count++;
}

/* import_channel_map_text() could not write or import the map; csvChanImport() itself returns only 0 or -1. */
#define CHANNEL_MAP_NOT_IMPORTED (-2)

/* Import @p body as a channel map; returns csvChanImport()'s result and the diagnostics it logged, or
 * CHANNEL_MAP_NOT_IMPORTED with an empty log when the map could not be written or imported. A failure returns rather
 * than asserts, so the caller still removes @p path, and it must count as a failed check. */
static int
import_channel_map_text(const char* path, const char* body, char* log, size_t log_size) {
    log[0] = '\0';
    if (write_text_file(path, body) != 0) {
        DSD_FPRINTF(stderr, "could not write channel map %s\n", path);
        return CHANNEL_MAP_NOT_IMPORTED;
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    int imported = CHANNEL_MAP_NOT_IMPORTED;
    dsd_test_capture_stderr cap;
    if (opts && state && dsd_test_capture_stderr_begin(&cap, "chan_nfm") == 0) {
        DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", path);
        imported = csvChanImport(opts, state);
        (void)dsd_test_capture_stderr_end(&cap);
        (void)dsd_test_capture_stderr_read(&cap, log, log_size);
    } else {
        DSD_FPRINTF(stderr, "could not import channel map %s\n", path);
    }
    free(opts);
    free_test_state(state);
    return imported;
}

static int
expect_import_refused(const char* path, const char* body, const char* diagnostic) {
    char log[4096];
    const int imported = import_channel_map_text(path, body, log, sizeof log);
    if (imported != -1 || !strstr(log, diagnostic)) {
        DSD_FPRINTF(stderr, "want refusal '%s', got import=%d log:\n%s\n", diagnostic, imported, log);
        return 1;
    }
    return 0;
}

/* A map mixing nfm and digital rows imports with each row's class and options, previews the
 * nfm row's width, and refuses the settings an analog channel cannot use with a row diagnostic. */
static int
test_nfm_channel_map_rows(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "nfm-map-");
    assert(fd >= 0);
    dsd_close(fd);
    char log[4096];
    int rc = 0;
    const char* mixed = "channel,frequency_hz,name,mode,options\n"
                        "1,461000000,DMR,dmr,--scan-max-visit-ms 20000\n"
                        "2,154430000,Fire,NFM,--nfm-bandwidth-hz 12500 --squelch-db -60 --scan-max-visit-ms 5000\n"
                        "3,851012500,P25,p25,\n"
                        "4,155475000,Ops, nfm ,--squelch noise+12\n"
                        "5,150000000,Blank,,\n";
    if (import_channel_map_text(path, mixed, log, sizeof log) != 0 || strstr(log, " row ")) {
        DSD_FPRINTF(stderr, "mixed nfm map: %s\n", log);
        rc = 1;
    }
    nfm_profiles seen = {0};
    rc |= fixture_check(dsd_csv_inspect_channel_profiles(path, &seen, collect_nfm_profile) == 0,
                        "mixed nfm map: profiles inspected");
    rc |= fixture_check(seen.count == 5, "mixed nfm map: 5 rows");
    rc |= fixture_check(strcmp(seen.mode[0], "dmr") == 0 && seen.bandwidth_hz[0] == -1, "mixed nfm map: row 1");
    rc |= fixture_check(strcmp(seen.mode[1], "nfm") == 0 && seen.bandwidth_hz[1] == 12500 && seen.squelch_db_set[1],
                        "mixed nfm map: row 2");
    rc |= fixture_check(strcmp(seen.mode[3], "nfm") == 0 && seen.bandwidth_hz[3] == -1 && seen.key_source[3] == 0,
                        "mixed nfm map: row 4");
    rc |= fixture_check(seen.squelch_mode[1] == DSD_SQUELCH_MODE_LEVEL && seen.squelch_margin_db[1] == 0,
                        "mixed nfm map: row 2's level squelch");
    rc |= fixture_check(seen.squelch_db_set[3] && seen.squelch_mode[3] == DSD_SQUELCH_MODE_NOISE
                            && seen.squelch_margin_db[3] == 12,
                        "mixed nfm map: row 4's noise squelch");
    rc |= fixture_check(strcmp(seen.mode[4], "") == 0, "mixed nfm map: row 5");

    const char* header = "channel,frequency_hz,mode,options\n";

    const struct {
        const char* row;
        const char* diagnostic;
    } refused[] = {
        {"1,154430000,nfm,-G groups.csv\n", "row 2: -G: not supported for this mode/target"},
        {"1,154430000,nfm,--strict-crc\n", "row 2: --strict-crc: not supported for this mode/target"},
        {"1,154430000,nfm,--scan-voice-only\n", "row 2: --scan-voice-only: not supported for this mode/target"},
        /* Skip-silent and its reading length (#834) are session-wide: an options cell refuses both, on every class. */
        {"1,154430000,nfm,--scan-skip-silent\n", "row 2: options: unsupported switch or positional argument"},
        {"1,154430000,nfm,--scan-skip-silent-ms 50\n", "row 2: options: unsupported switch or positional argument"},
        {"1,461000000,dmr,--scan-skip-silent\n", "row 2: options: unsupported switch or positional argument"},
        {"1,461000000,dmr,--scan-skip-silent-ms 50\n", "row 2: options: unsupported switch or positional argument"},
        {"1,461000000,dmr,--scan-skip-silent-ms=120\n", "row 2: options: unsupported switch or positional argument"},
        {"1,461000000,,--scan-skip-silent-ms 50\n", "row 2: options: unsupported switch or positional argument"},
        {"1,154430000,nfm,-b 1\n", "row 2: -b: not supported for this mode/target"},
        {"1,154430000,nfm,--nfm-bandwidth-hz 30000\n",
         "row 2: --nfm-bandwidth-hz: expects whole Hz from 8000 to 25000"},
        {"1,461000000,dmr,--nfm-bandwidth-hz 12500\n", "row 2: --nfm-bandwidth-hz: needs mode nfm"},
        {"1,461000000,,--nfm-bandwidth-hz 12500\n", "row 2: --nfm-bandwidth-hz: needs mode nfm"},
        {"1,154430000,fm,\n", "row 2: invalid mode 'fm' (use nfm)"},
        {"1,154430000,Analog,\n", "row 2: invalid mode 'Analog' (use nfm)"},
        {"1,154430000,wfm,\n", "row 2: invalid mode 'wfm' (use nfm)"},
        {"1,154430000,typo,\n",
         "row 2: invalid mode; expected p25, dmr, nxdn96, nxdn48, dpmr, dstar, ysf, m17, nfm, am, tetra-dmo "
         "or an empty cell"},
    };

    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        char body[256];
        DSD_SNPRINTF(body, sizeof body, "%s%s", header, refused[i].row);
        rc |= expect_import_refused(path, body, refused[i].diagnostic);
    }
    /* Legacy key columns load key material, which an analog row has no use for: refused on the
     * options path and without it, and the key text never reaches the diagnostic. */
    const char* keyed[] = {
        "channel,frequency_hz,mode,single_key_dec\n1,154430000,nfm,SECRET123\n",
        "channel,frequency_hz,mode,keys_hex_csv\n1,154430000,nfm,keys.csv\n",
        "channel,frequency_hz,mode,single_key_hex,options\n1,154430000,nfm,SECRETAB,--squelch-db -60\n"};
    for (size_t i = 0; i < sizeof(keyed) / sizeof(keyed[0]); i++) {
        rc |= expect_import_refused(path, keyed[i], "row 2: key columns are not supported for mode nfm");
        const int imported = import_channel_map_text(path, keyed[i], log, sizeof log);
        rc |= fixture_check(imported != CHANNEL_MAP_NOT_IMPORTED && strstr(log, "SECRET") == NULL,
                            "keyed nfm row: the key text stays out of the log");
    }
    assert(remove(path) == 0);
    return rc;
}

/* --- Issue #526: am channel-map rows --- */

/* A map mixing am, nfm and digital rows imports with each row's class and its own width, spelled for its kind, which
 * the preview reports; an am row refuses the settings an analog channel cannot use, and the other kind's width, with a
 * row diagnostic, and a digital or blank row that names the AM width is told the mode it needs. */
static int
test_am_channel_map_rows(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "am-map-");
    assert(fd >= 0);
    dsd_close(fd);
    char log[4096];
    int rc = 0;
    const char* mixed = "channel,frequency_hz,name,mode,options\n"
                        "1,118300000,Tower, Am ,--am-bandwidth-hz 8333 --squelch-db -55 --scan-max-visit-ms 30000\n"
                        "2,154430000,Fire,nfm,--nfm-bandwidth-hz 12500 --squelch-db -60\n"
                        "3,461000000,DMR,dmr,\n"
                        "4,121500000,Guard,am,\n"
                        "5,150000000,Blank,,\n";
    if (import_channel_map_text(path, mixed, log, sizeof log) != 0 || strstr(log, " row ")) {
        DSD_FPRINTF(stderr, "mixed am map: %s\n", log);
        rc = 1;
    }
    nfm_profiles seen = {0};
    rc |= fixture_check(dsd_csv_inspect_channel_profiles(path, &seen, collect_nfm_profile) == 0,
                        "mixed am map: profiles inspected");
    rc |= fixture_check(seen.count == 5, "mixed am map: 5 rows");
    rc |= fixture_check(strcmp(seen.mode[0], "am") == 0 && seen.bandwidth_hz[0] == 8333 && seen.squelch_db_set[0],
                        "mixed am map: row 1");
    rc |= fixture_check(strcmp(seen.mode[1], "nfm") == 0 && seen.bandwidth_hz[1] == 12500, "mixed am map: row 2");
    rc |= fixture_check(strcmp(seen.mode[2], "dmr") == 0 && seen.bandwidth_hz[2] == -1, "mixed am map: row 3");
    rc |= fixture_check(strcmp(seen.mode[3], "am") == 0 && seen.bandwidth_hz[3] == -1 && seen.key_source[3] == 0,
                        "mixed am map: row 4");
    rc |= fixture_check(strcmp(seen.mode[4], "") == 0, "mixed am map: row 5");

    const char* header = "channel,frequency_hz,mode,options\n";

    const struct {
        const char* row;
        const char* diagnostic;
    } refused[] = {
        {"1,118300000,am,-G groups.csv\n", "row 2: -G: not supported for this mode/target"},
        {"1,118300000,am,--strict-crc\n", "row 2: --strict-crc: not supported for this mode/target"},
        {"1,118300000,am,-e\n", "row 2: -e: not supported for this mode/target"},
        {"1,118300000,am,--no-force-key\n", "row 2: --no-force-key: not supported for this mode/target"},
        {"1,118300000,am,-b 1\n", "row 2: -b: not supported for this mode/target"},
        {"1,118300000,am,--nfm-bandwidth-hz 12500\n", "row 2: --nfm-bandwidth-hz: not supported for this mode/target"},
        {"1,154430000,nfm,--am-bandwidth-hz 8333\n", "row 2: --am-bandwidth-hz: not supported for this mode/target"},
        {"1,118300000,am,--am-bandwidth-hz 25000\n", "row 2: --am-bandwidth-hz: expects whole Hz from 5000 to 20000"},
        {"1,118300000,am,--squelch noise\n", "row 2: --squelch: expects"},
        {"1,118300000,am,--am-bandwidth-hz 8333 --am-bandwidth-hz 8333\n",
         "row 2: --am-bandwidth-hz: duplicate option"},
        {"1,461000000,dmr,--am-bandwidth-hz 8333\n", "row 2: --am-bandwidth-hz: needs mode am"},
        {"1,461000000,,--am-bandwidth-hz 8333\n", "row 2: --am-bandwidth-hz: needs mode am"},
        {"1,118300000,am-conventional,\n", "row 2: invalid mode; expected p25, dmr, nxdn96, nxdn48, dpmr, dstar, ysf, "
                                           "m17, nfm, am, tetra-dmo or an empty cell"},
    };

    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        char body[256];
        DSD_SNPRINTF(body, sizeof body, "%s%s", header, refused[i].row);
        rc |= expect_import_refused(path, body, refused[i].diagnostic);
    }
    const char* keyed[] = {
        "channel,frequency_hz,mode,single_key_dec\n1,118300000,am,SECRET123\n",
        "channel,frequency_hz,mode,single_key_hex,options\n1,118300000,am,SECRETAB,--squelch-db -60\n"};
    for (size_t i = 0; i < sizeof(keyed) / sizeof(keyed[0]); i++) {
        rc |= expect_import_refused(path, keyed[i], "row 2: key columns are not supported for mode am");
        const int imported = import_channel_map_text(path, keyed[i], log, sizeof log);
        rc |= fixture_check(imported != CHANNEL_MAP_NOT_IMPORTED && strstr(log, "SECRET") == NULL,
                            "keyed am row: the key text stays out of the log");
    }
    assert(remove(path) == 0);
    return rc;
}

/* --- Issue #527: tone lists on nfm channel-map rows --- */

/* A row's tone list is written with '/'. Rows with one import, a column after the options cell included; a list the
 * parser refuses is refused by entry number, never echoed; and one written with commas -- which the splitter cuts at
 * the first, dropping the rest past the header or handing it to the next column -- is refused with the hint rather
 * than imported short, without echoing what the comma cut off. */
static int
test_nfm_channel_map_tone_lists(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "nfm-tone-map-");
    assert(fd >= 0);
    dsd_close(fd);
    char log[4096];
    int rc = 0;
    const char* accepted[] = {
        "channel,frequency_hz,name,mode,options\n"
        "1,154430000,Fire,nfm,--tone-allow 100.0/D023N --squelch-db -60\n"
        "2,155475000,Works,nfm,--tone-block=67/d047i\n"
        "3,155520000,Shared,nfm,--no-tone-filter\n"
        "4,155535000,Trailing,nfm,--tone-allow 100.0,\n",
        "channel,frequency_hz,mode,options,name\n1,154430000,nfm,--tone-allow 100.0,Fire\n",
        "channel,frequency_hz,mode,options,notes\n1,154430000,nfm,--tone-block 100.0,County, north side\n",
        /* A name after a list that starts with a tone or code but has a space in it is the name's own. */
        "channel,frequency_hz,mode,options,name\n"
        "1,154430000,nfm,--tone-allow 100.0,100 Main St\n"
        "2,155475000,nfm,--tone-allow 67.0,67 Fire\n"
        "3,155520000,nfm,--tone-block D023N,D023 Repeater\n",
    };
    for (size_t i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
        if (import_channel_map_text(path, accepted[i], log, sizeof log) != 0 || strstr(log, " row ")) {
            DSD_FPRINTF(stderr, "tone map %zu: %s\n", i, log);
            rc = 1;
        }
    }
    /* The channel-map review a frontend shows before an import names each nfm row's own policy with its list as
     * displayed, and nothing for a row that runs the configured policy, an am row's included. */
    const char* reviewed = "channel,frequency_hz,name,mode,options\n"
                           "1,154430000,Fire,nfm,--tone-allow 100.0/D023N --squelch-db -60\n"
                           "2,155475000,Works,nfm,--tone-block=67/d047i\n"
                           "3,155520000,Shared,nfm,--no-tone-filter\n"
                           "4,155535000,Plain,nfm,--squelch-db -60\n"
                           "5,118300000,Tower,am,--am-bandwidth-hz 8333\n"
                           "6,461000000,DMR,dmr,\n";
    if (import_channel_map_text(path, reviewed, log, sizeof log) != 0 || strstr(log, " row ")) {
        DSD_FPRINTF(stderr, "reviewed tone map: %s\n", log);
        rc = 1;
    }
    nfm_profiles seen = {0};
    if (dsd_csv_inspect_channel_profiles(path, &seen, collect_nfm_profile) != 0 || seen.count != 6) {
        DSD_FPRINTF(stderr, "tone review: inspected %zu rows, want 6\n", seen.count);
        rc = 1;
    }
    static const int want_filter[] = {DSD_TONE_FILTER_ALLOW, DSD_TONE_FILTER_BLOCK, DSD_TONE_FILTER_OFF, -1, -1, -1};
    static const char* const want_list[] = {"100.0 Hz/D023N", "67.0 Hz/D047I", "", "", "", ""};
    for (size_t i = 0; i < 6; i++) {
        if (seen.tone_filter[i] != want_filter[i] || strcmp(seen.tone_list[i], want_list[i]) != 0) {
            DSD_FPRINTF(stderr, "tone review row %zu: %d '%s', want %d '%s'\n", i, seen.tone_filter[i],
                        seen.tone_list[i], want_filter[i], want_list[i]);
            rc = 1;
        }
    }

    const struct {
        const char* body;
        const char* diagnostic;
    } refused[] = {
        {"channel,frequency_hz,name,mode,options\n1,154430000,Fire,nfm,--tone-allow 100.0,67.0\n",
         "row 2: --tone-allow: use / between entries, not commas"},
        {"channel,frequency_hz,name,mode,options\n1,154430000,Fire,nfm,--tone-block=100.0,SECRET\n",
         "row 2: --tone-block: use / between entries, not commas"},
        {"channel,frequency_hz,mode,options,name\n1,154430000,nfm,--tone-allow 100.0,67.0/D023N,Fire\n",
         "row 2: --tone-allow: use / between entries, not commas"},
        /* The rest of a split list followed by more of the cell's options: not a name that starts with a tone. */
        {"channel,frequency_hz,mode,options,name\n1,154430000,nfm,--tone-block 100.0,67.0 --squelch-db -60,Fire\n",
         "row 2: --tone-block: use / between entries, not commas"},
        /* The list's rest in a column checked before the options, the mode or an analog row's key column, is named as
         * the split, not as that column's own error. */
        {"channel,frequency_hz,options,mode\n1,154430000,--tone-allow 100.0,67.0,nfm\n",
         "row 2: --tone-allow: use / between entries, not commas"},
        {"channel,frequency_hz,mode,options,single_key_dec\n1,154430000,nfm,--tone-block D023N,d047i\n",
         "row 2: --tone-block: use / between entries, not commas"},
        {"channel,frequency_hz,name,mode,options\n1,154430000,Fire,nfm,--tone-allow 67.0/161.0\n",
         "row 2: --tone-allow: entry 2 is not a standard CTCSS tone or DCS code"},
        {"channel,frequency_hz,name,mode,options\n1,154430000,Fire,nfm,--tone-allow 100.0/D023N/D047I\n",
         "row 2: --tone-allow: entry 3 is the same DCS signal as entry 2 (D023N)"},
        {"channel,frequency_hz,name,mode,options\n1,461000000,DMR,dmr,--tone-allow 100.0\n",
         "row 2: --tone-allow: needs mode nfm"},
        {"channel,frequency_hz,name,mode,options\n1,461000000,Blank,,--no-tone-filter\n",
         "row 2: --no-tone-filter: needs mode nfm"},
        /* The AM monitor hears no CTCSS or DCS: an am row refuses the policy as it refuses the NFM width. */
        {"channel,frequency_hz,name,mode,options\n1,118300000,Tower,am,--tone-allow 100.0\n",
         "row 2: --tone-allow: not supported for this mode/target"},
        {"channel,frequency_hz,name,mode,options\n1,118300000,Tower,am,--am-bandwidth-hz 8333 --no-tone-filter\n",
         "row 2: --no-tone-filter: not supported for this mode/target"},
    };

    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        rc |= expect_import_refused(path, refused[i].body, refused[i].diagnostic);
        const int imported = import_channel_map_text(path, refused[i].body, log, sizeof log);
        if (imported == CHANNEL_MAP_NOT_IMPORTED || strstr(log, "SECRET") || strstr(log, "161.0")
            || strstr(log, "D047I")) {
            DSD_FPRINTF(stderr, "tone refusal %zu echoed the row or was not imported: %s\n", i, log);
            rc = 1;
        }
    }
    /* The dry run a frontend previews through refuses the same row. */
    const int dry_run_written = write_text_file(path, refused[0].body) == 0;
    if (!dry_run_written) {
        DSD_FPRINTF(stderr, "tone dry run: could not write %s\n", path);
        rc = 1;
    }
    dsd_csv_validation stats = {0};
    dsd_test_capture_stderr cap;
    if (dry_run_written && dsd_test_capture_stderr_begin(&cap, "chan_tone_validate") == 0) {
        rc |= dsd_csv_validate_chan_file(path, &stats) == 0 ? 1 : 0;
        (void)dsd_test_capture_stderr_end(&cap);
        (void)remove(cap.path);
    }
    assert(remove(path) == 0);
    return rc;
}

/* Issue #890 key matrix on -Y rows: a ysf, dstar, tetra-dmo, m17 or dpmr row takes no legacy key column (each says why,
   never echoing the cell), a dpmr row takes its scoped -R in the options cell, and an m17 row refuses -R there. */
static int
test_simplex_channel_map_keys(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "simplex-map-");
    assert(fd >= 0);
    dsd_close(fd);
    char log[4096];
    int rc = 0;

    static const struct {
        const char* mode;
        const char* why;
    } modes[] = {
        {"ysf", "key columns are not supported for mode ysf: it decrypts nothing"},
        {"dstar", "key columns are not supported for mode dstar: it decrypts nothing"},
        {"tetra-dmo", "key columns are not supported for mode tetra-dmo: it decrypts nothing"},
        {"m17", "key columns are not supported for mode m17: it takes no keys of its own: the session's keys apply"},
        {"dpmr", "key columns are not supported for mode dpmr: it takes only an -R scrambler key in its options"},
    };

    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        char body[256];
        DSD_SNPRINTF(body, sizeof body, "channel,frequency_hz,mode,single_key_dec\n1,433000000,%s,SECRET123\n",
                     modes[i].mode);
        rc |= expect_import_refused(path, body, modes[i].why);
        const int imported = import_channel_map_text(path, body, log, sizeof log);
        rc |= fixture_check(imported != CHANNEL_MAP_NOT_IMPORTED && strstr(log, "SECRET") == NULL,
                            "keyed simplex row: the key text stays out of the log");
        DSD_SNPRINTF(body, sizeof body, "channel,frequency_hz,mode,keys_hex_csv,options\n1,433000000,%s,keys.csv,\n",
                     modes[i].mode);
        rc |= expect_import_refused(path, body, modes[i].why);
    }
    rc |= fixture_check(
        import_channel_map_text(path, "channel,frequency_hz,mode,options\n1,446100000,dpmr,-R 17 -4\n", log, sizeof log)
            == 0,
        "a dpmr row takes its scoped -R");
    rc |= expect_import_refused(path, "channel,frequency_hz,mode,options\n1,433475000,m17,-R 17\n",
                                "row 2: -R: a m17 row or target takes no key setting");
    assert(remove(path) == 0);
    return rc;
}

/* A key or mapping file for the wipe rows: header plus @p rows. Returns 0 with @p path set. */
static int
write_wipe_fixture(char* path, size_t path_sz, const char* header, const char* rows) {
    int fd = dsd_test_mkstemp(path, path_sz, "dsd-neo-test-key-wipe");
    if (fd < 0) {
        return -1;
    }
    (void)dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        (void)remove(path);
        return -1;
    }
    DSD_FPRINTF(fp, "%s\n%s", header, rows);
    fclose(fp);
    return 0;
}

#define VERTEX_ROW_WIPES "vertex_ks_parse_row:&key", "vertex_ks_parse_row:parsed_bits", "csv_mapping_import_rows:buffer"

/* One Vertex mapping file through the importer: result @p want_rc and the wipe set of every Vertex row path. */
static int
vertex_wipe_row(dsd_state* state, const char* path_label, const char* rows, int want_rc, const char* had) {
    char path[512];
    if (write_wipe_fixture(path, sizeof path, "key_hex,keystream_spec", rows) != 0) {
        return 1;
    }
    int failed = 0;
    begin_wipe_path();
    const int rc = csvVertexKsImport(state, path);
    failed |= fixture_check(rc == want_rc, path_label);
    failed |= check_wipes(path_label, WANT(VERTEX_ROW_WIPES, "csvVertexKsImport:tmp"));
    failed |= check_wipe_size(path_label, "csvVertexKsImport:tmp", sizeof(vertex_map_tmp_t));
    if (want_rc == 0) {
        failed |= check_had_data(path_label, "csvVertexKsImport:tmp");
    }
    failed |= check_had_data(path_label, had);

    dsd_csv_validation stats;
    begin_wipe_path();
    failed |= fixture_check(dsd_csv_validate_vertex_file(path, &stats) == want_rc, path_label);
    failed |= check_wipes(path_label, WANT(VERTEX_ROW_WIPES, "dsd_csv_validate_vertex_file:tmp"));
    failed |= check_wipe_size(path_label, "dsd_csv_validate_vertex_file:tmp", sizeof(vertex_map_tmp_t));
    (void)remove(path);
    return failed;
}

static int
test_vertex_import_wipes(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }
    int failed = 0;
    failed |= vertex_wipe_row(state, "vertex ok", "1234567891,8:F0:2:3\nABCDEF,8:0F\n0,8:AA\n", 0,
                              "vertex_ks_parse_row:parsed_bits");
    failed |= vertex_wipe_row(state, "vertex bad key", "12zz,8:F0\n", -1, "csv_mapping_import_rows:buffer");
    failed |= vertex_wipe_row(state, "vertex bad spec", "1234,8:zz\n", -1, "vertex_ks_parse_row:&key");
    failed |= vertex_wipe_row(state, "vertex no spec", "1234\n", -1, "csv_mapping_import_rows:buffer");
    failed |= vertex_wipe_row(state, "vertex after a good row", "1234,8:F0\n5678,8:zz\n", -1,
                              "vertex_ks_parse_row:parsed_bits");

    char dir[128];
    if (pick_missing_dir(dir, sizeof dir) == 0) {
        begin_wipe_path();
        failed |= fixture_check(csvVertexKsImport(state, dir) != 0, "vertex missing file");
        failed |= check_wipes("vertex missing file", WANT("csvVertexKsImport:tmp"));
        failed |= check_wipe_size("vertex missing file", "csvVertexKsImport:tmp", sizeof(vertex_map_tmp_t));
    }
    free_test_state(state);
    return failed;
}

/* Every -k / -K row path: the staged row, its key line, the line buffer. */
#define KEY_DEC_ROW_WIPES "key_import_dec_row:&row", "key_import_take_row:&line", "key_import_file:buffer"
#define KEY_HEX_ROW_WIPES "key_import_hex_row:&row", "key_import_take_row:&line", "key_import_file:buffer"

/* The -k and -K key lists: the parsed values, the key text (written only when keys are shown), the segment values and
   the row. Each row's staged row and key line are counted (check_row_wipes()), so the -K list's four-value row is
   checked apart from its scalar row. */
static int
test_key_list_import_wipes(void) {
    char dec_path[512];
    char hex_path[512];
    if (write_wipe_fixture(dec_path, sizeof dec_path, "key id (dec),key value (dec)", "2,70\n3,123456\n") != 0) {
        return 1;
    }
    if (write_wipe_fixture(hex_path, sizeof hex_path, "key id(hex),key value (hex)",
                           "C197,A753BC945DE5E0F1,0,D9DF2FAC6278FA93,0\n1A,0123456789ABCDEF\n")
        != 0) {
        (void)remove(dec_path);
        return 1;
    }
    int failed = 0;
    for (int show_keys = 0; show_keys < 2; show_keys++) {
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (!state) {
            failed = 1;
            break;
        }
        begin_wipe_path();
        failed |= fixture_check(csvKeyImportDecPath(dec_path, show_keys, state, NULL) == 0, "dec import");
        failed |= check_wipes("dec import", WANT(KEY_DEC_ROW_WIPES, "key_import_announce:key_text"));
        failed |= check_row_wipes("dec import", "key_import_dec_row:&row", 2);
        failed |= check_row_wipes("dec import", "key_import_take_row:&line", 2);
        if (show_keys != 0) {
            failed |= check_row_wipes("dec import", "key_import_announce:key_text", 2);
        }

        begin_wipe_path();
        failed |= fixture_check(csvKeyImportHexPath(hex_path, show_keys, state, NULL) == 0, "hex import");
        failed |= check_wipes("hex import",
                              WANT(KEY_HEX_ROW_WIPES, "key_import_announce:key_text", "key_hex_log_segments:seg"));
        failed |= check_row_wipes("hex import", "key_import_hex_row:&row", 2);
        failed |= check_row_wipes("hex import", "key_import_take_row:&line", 2);
        if (show_keys != 0) {
            failed |= check_row_wipes("hex import", "key_import_announce:key_text", 2);
            failed |= check_had_data("hex import", "key_hex_log_segments:seg");
        }

        /* A quiet load (the live import): the row paths are wiped, and no key text is formatted. */
        dsd_csv_validation quiet_stats = {0};
        begin_wipe_path();
        failed |=
            fixture_check(csvKeyImportPathQuiet(hex_path, 1, 0, state, &quiet_stats) == 0 && quiet_stats.accepted == 2,
                          "quiet hex import");
        failed |= check_wipes("quiet hex import", WANT(KEY_HEX_ROW_WIPES));
        failed |= check_row_wipes("quiet hex import", "key_import_hex_row:&row", 2);
        failed |= check_row_wipes("quiet hex import", "key_import_take_row:&line", 2);
        free_test_state(state);
    }

    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (state) {
        /* A counted load: statistics, no key line. */
        dsd_csv_validation stats = {0};
        begin_wipe_path();
        failed |= fixture_check(csvKeyImportDecPath(dec_path, 0, state, &stats) == 0, "dec counted load");
        failed |= check_wipes("dec counted load", WANT(KEY_DEC_ROW_WIPES));
        failed |= check_row_wipes("dec counted load", "key_import_dec_row:&row", 2);
        failed |= check_row_wipes("dec counted load", "key_import_take_row:&line", 2);

        /* The validators' dry run (KEY_IMPORT_DRY_RUN): every row path is wiped as in a load, the staged row and its
           key line holding the material they were wiped of. */
        dsd_csv_validation dry = {0};
        begin_wipe_path();
        failed |= fixture_check(dsd_csv_validate_key_file_dec(dec_path, &dry) == 0 && dry.accepted == 2, "dec dry run");
        failed |= check_wipes("dec dry run", WANT(KEY_DEC_ROW_WIPES));
        failed |= check_row_wipes("dec dry run", "key_import_dec_row:&row", 2);
        failed |= check_row_wipes("dec dry run", "key_import_take_row:&line", 2);
        DSD_MEMSET(&dry, 0, sizeof dry);
        begin_wipe_path();
        failed |= fixture_check(dsd_csv_validate_key_file_hex(hex_path, &dry) == 0 && dry.accepted == 2, "hex dry run");
        failed |= check_wipes("hex dry run", WANT(KEY_HEX_ROW_WIPES));
        failed |= check_row_wipes("hex dry run", "key_import_hex_row:&row", 2);
        failed |= check_row_wipes("hex dry run", "key_import_take_row:&line", 2);

        /* A row refused at its hole after value0 was staged: the staging is wiped all the same (and the file, with no
           usable row, is refused). */
        char hole_path[512];
        if (write_wipe_fixture(hole_path, sizeof hole_path, "key id(hex),key value (hex)", "1A,0123456789ABCDEF,,BB\n")
            == 0) {
            begin_wipe_path();
            failed |= fixture_check(csvKeyImportHexPath(hole_path, 0, state, NULL) == -1, "hex hole import");
            failed |= check_wipes("hex hole import", WANT(KEY_HEX_ROW_WIPES));
            failed |= check_had_data("hex hole import", "key_import_hex_row:&row");
            failed |= fixture_check(state->rkey_array_loaded[0x1A] == 0U, "hex hole import stores nothing");
            DSD_MEMSET(&dry, 0, sizeof dry);
            begin_wipe_path();
            failed |= fixture_check(dsd_csv_validate_key_file_hex(hole_path, &dry) == 0 && dry.accepted == 0U
                                        && dry.skipped == 1U,
                                    "hex hole dry run");
            failed |= check_wipes("hex hole dry run", WANT(KEY_HEX_ROW_WIPES));
            failed |= check_had_data("hex hole dry run", "key_import_hex_row:&row");
            (void)remove(hole_path);
        } else {
            failed = 1;
        }
        free_test_state(state);
    } else {
        failed = 1;
    }
    (void)remove(dec_path);
    (void)remove(hex_path);
    return failed;
}

/* ---- Key lists read by position (issue #1037 B15) ---- */

/* Every keyring cell a row test looks at, seeded with a value and loaded, so a write by a refused row shows. 0x1FF00
   is the base slot of 1FF00,AA,BB, whose second value has no slot: its value0 would fit, and must not be written. */
static const size_t k_seeded_slots[] = {0x0U,           0x5U,           0x6U,           0x1AU,
                                        0x1AU + 0x101U, 0x1AU + 0x201U, 0x1AU + 0x301U, 0x1FF00U};

static void
seed_keyring(dsd_state* state) {
    for (size_t i = 0; i < sizeof k_seeded_slots / sizeof k_seeded_slots[0]; i++) {
        state->rkey_array[k_seeded_slots[i]] = 0x5EED0000ULL + i;
        state->rkey_array_loaded[k_seeded_slots[i]] = 1U;
    }
}

/* Whether seeded @p slot still holds its seed (value and flag). */
static int
slot_seeded(const dsd_state* state, size_t slot) {
    for (size_t i = 0; i < sizeof k_seeded_slots / sizeof k_seeded_slots[0]; i++) {
        if (k_seeded_slots[i] == slot) {
            return state->rkey_array[slot] == 0x5EED0000ULL + i && state->rkey_array_loaded[slot] == 1U;
        }
    }
    return 0;
}

/* A -k (@p hex 0) or -K (1) file of header plus @p rows, imported over a seeded keyring into @p state (calloc'd by the
   caller); the import's result, with the stderr it printed in @p err. */
static int
import_key_rows(dsd_state* state, int hex, const char* rows, char* err, size_t err_size) {
    char path[512];
    if (write_wipe_fixture(path, sizeof path, "key id,value", rows) != 0) {
        return 99;
    }
    seed_keyring(state);
    dsd_test_capture_stderr cap;
    int rc = dsd_test_capture_stderr_begin(&cap, "keyrows") != 0 ? 99 : 0;
    if (rc == 0) {
        rc = hex ? csvKeyImportHexPath(path, 0, state, NULL) : csvKeyImportDecPath(path, 0, state, NULL);
        (void)dsd_test_capture_stderr_end(&cap);
        (void)dsd_test_capture_stderr_read(&cap, err, err_size);
    }
    (void)remove(path);
    return rc;
}

/* -K: a value cell left empty before a given one is a hole and refuses the row; so do an empty or malformed key ID or
   value. Before, the cells closed up: 1A,,1111222233334444 loaded the second value as value0. Unused trailing value
   cells, empty, and a note after value3 are fine. A refused row writes nothing (its own slots, their offsets and slot
   0 keep their seeds); a good row in the same file loads. */
static int
test_hex_key_rows_by_position(void) {
    static const struct {
        const char* row;
        const char* says;
    } refused[] = {
        {"1A,,1111222233334444\n", "row 2: column 2 is empty; row skipped."},
        {"1A,AA,,BB\n", "row 2: column 3 is empty; row skipped."},
        {"1A,AA,BB,,CC\n", "row 2: column 4 is empty; row skipped."},
        {"1A,AA,ZZ\n", "row 2: column 3 is not a hex number; row skipped."},
        {"1A, \n", "row 2: column 2 is empty; row skipped."},
        {",AA\n", "row 2: column 1 is empty; row skipped."},
        {"ZZ,AA\n", "row 2: column 1 is not a hex number; row skipped."},
        {"1FFFF,AA\n", "row 2: the key ID is out of range; row skipped."},
        {"1FF00,AA,BB\n", "row 2: the key ID is out of range; row skipped."},
    };

    int failed = 0;
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (state == NULL) {
            return 1;
        }
        char rows[128];
        char err[512] = {0};
        DSD_SNPRINTF(rows, sizeof rows, "%s2B,1234\n", refused[i].row);
        const int rc = import_key_rows(state, 1, rows, err, sizeof err);
        int ok = rc == 0 && state->rkey_array[0x2B] == 0x1234ULL && state->rkey_array_loaded[0x2B] == 1U;
        for (size_t k = 0; k < sizeof k_seeded_slots / sizeof k_seeded_slots[0]; k++) {
            ok = ok && slot_seeded(state, k_seeded_slots[k]);
        }
        ok = ok && strstr(err, refused[i].says) != NULL && strstr(err, "Key [001A]") == NULL;
        if (!ok) {
            DSD_FPRINTF(stderr, "FAIL: hex key row %zu (\"%s\"): rc %d, stderr \"%s\"\n", i, refused[i].row, rc, err);
            failed = 1;
        }
        free_test_state(state);
    }

    /* Unused trailing value cells and a note: value0 loads, the offsets keep their seeds. */
    static const char* const accepted[] = {"1A,AA,,,\n", "1A,AA,,,,note\n", "1A,AA\n", " 1A , AA \n"};
    for (size_t i = 0; i < sizeof accepted / sizeof accepted[0]; i++) {
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (state == NULL) {
            return 1;
        }
        char err[512] = {0};
        const int rc = import_key_rows(state, 1, accepted[i], err, sizeof err);
        if (rc != 0 || state->rkey_array[0x1A] != 0xAAULL || !slot_seeded(state, 0x1AU + 0x101U)
            || !slot_seeded(state, 0x1AU + 0x201U) || !slot_seeded(state, 0x1AU + 0x301U) || !slot_seeded(state, 0)
            || strstr(err, "skipped") != NULL) {
            DSD_FPRINTF(stderr, "FAIL: hex key row \"%s\" not loaded as value0 alone\n", accepted[i]);
            failed = 1;
        }
        free_test_state(state);
    }

    /* All four values, then a note column. */
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (state == NULL) {
        return 1;
    }
    char err[512] = {0};
    if (import_key_rows(state, 1, "1A,A1,A2,A3,A4,note\n", err, sizeof err) != 0 || state->rkey_array[0x1A] != 0xA1ULL
        || state->rkey_array[0x1AU + 0x101U] != 0xA2ULL || state->rkey_array[0x1AU + 0x201U] != 0xA3ULL
        || state->rkey_array[0x1AU + 0x301U] != 0xA4ULL || !slot_seeded(state, 0)) {
        DSD_FPRINTF(stderr, "FAIL: hex key row with four values and a note\n");
        failed = 1;
    }
    free_test_state(state);
    return failed;
}

/* -k: an empty or malformed key ID or value refuses the row and writes nothing. Before, 5,,70 loaded 70 as key 5, a
   value that did not parse cleared key 5 (value 0, not loaded), and an ID that did not parse wrote its value to slot
   0. A note after the value is fine. */
static int
test_dec_key_rows_by_position(void) {
    static const struct {
        const char* row;
        const char* says;
    } refused[] = {
        {"5,,70\n", "row 2: column 2 is empty; row skipped."},
        {"5,abc\n", "row 2: column 2 is not a decimal number; row skipped."},
        {"5\n", "row 2: column 2 is empty; row skipped."},
        {"xyz,70\n", "row 2: column 1 is not a decimal number; row skipped."},
        {",70\n", "row 2: column 1 is empty; row skipped."},
        {"1A,70\n", "row 2: column 1 is not a decimal number; row skipped."},
    };

    int failed = 0;
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (state == NULL) {
            return 1;
        }
        char rows[64];
        char err[512] = {0};
        DSD_SNPRINTF(rows, sizeof rows, "%s7,99\n", refused[i].row);
        const int rc = import_key_rows(state, 0, rows, err, sizeof err);
        int ok = rc == 0 && state->rkey_array[7] == 99ULL && state->rkey_array_loaded[7] == 1U;
        for (size_t k = 0; k < sizeof k_seeded_slots / sizeof k_seeded_slots[0]; k++) {
            ok = ok && slot_seeded(state, k_seeded_slots[k]);
        }
        ok = ok && strstr(err, refused[i].says) != NULL && strstr(err, "Key [005]") == NULL
             && strstr(err, "Key [000]") == NULL;
        if (!ok) {
            DSD_FPRINTF(stderr, "FAIL: dec key row %zu (\"%s\"): rc %d, stderr \"%s\"\n", i, refused[i].row, rc, err);
            failed = 1;
        }
        free_test_state(state);
    }

    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (state == NULL) {
        return 1;
    }
    char err[512] = {0};
    if (import_key_rows(state, 0, "5,70,,note\n6, 80 \n", err, sizeof err) != 0 || state->rkey_array[5] != 70ULL
        || state->rkey_array[6] != 80ULL || !slot_seeded(state, 0) || strstr(err, "skipped") != NULL) {
        DSD_FPRINTF(stderr, "FAIL: dec key rows with a note and blanks\n");
        failed = 1;
    }
    free_test_state(state);
    return failed;
}

/* Vertex and the TG key map: an empty second cell is that cell, so the file is refused and the earlier map stays.
   Before, 1,,8:AA loaded 8:AA and 123,,7B loaded key ID 7B. */
static int
test_mapping_rows_by_position(void) {
    int failed = 0;
    int kept = 0;
    if (vertex_import_over_seed("1,,8:AA\n", &kept) != -1 || !kept) {
        DSD_FPRINTF(stderr, "FAIL: vertex row with an empty keystream cell\n");
        failed = 1;
    }
    if (vertex_import_over_seed("1,8:AA,,note\n", &kept) != 0 || kept) {
        DSD_FPRINTF(stderr, "FAIL: vertex row with notes after an empty cell\n");
        failed = 1;
    }
    static const char* const tg_rows[] = {"123,,7B\n", ",123,7B\n", "123, ,7B\n"};
    for (size_t i = 0; i < sizeof tg_rows / sizeof tg_rows[0]; i++) {
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        char path[DSD_TEST_PATH_MAX];
        if (state == NULL || write_tg_key_csv(path, sizeof path, tg_rows[i]) != 0) {
            free_test_state(state);
            return 1;
        }
        state->dmr_tg_key_map_tg[0] = 999U;
        state->dmr_tg_key_map_kid[0] = 0x11;
        state->dmr_tg_key_map_count = 1;
        if (csvDmrTgKeyImport(state, path) != -1 || state->dmr_tg_key_map_count != 1
            || state->dmr_tg_key_map_tg[0] != 999U || state->dmr_tg_key_map_kid[0] != 0x11) {
            DSD_FPRINTF(stderr, "FAIL: TG key map row \"%s\" not refused\n", tg_rows[i]);
            failed = 1;
        }
        (void)remove(path);
        free_test_state(state);
    }
    return failed;
}

/* A row a load refuses is counted as skipped, as the dry run counts it, and an overlong line once (it never reaches the
   cell checks). Every load names the refused rows in the log, statistics or not -- the key-set loader that scan rows,
   trunk-scan targets and live defaults use passes statistics -- while the dry run stays quiet. */
static int
test_key_load_counts_and_names_refused_rows(void) {
    char overlong[1100];
    DSD_MEMSET(overlong, 'x', sizeof overlong - 1U);
    overlong[sizeof overlong - 1U] = '\0';
    static const char* const kRowWarning = "row 2: column 2 is empty; row skipped.";
    static const char* const kLineWarning = "row 3 is overlong or contains NUL; skipped.";
    int failed = 0;
    for (int hex = 0; hex < 2; hex++) {
        char rows[1200];
        DSD_SNPRINTF(rows, sizeof rows, "%s%s\n%s", hex ? "1A,,BB\n" : "5,,70\n", overlong, hex ? "2B,11\n" : "6,80\n");
        char path[512];
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (state == NULL || write_wipe_fixture(path, sizeof path, "key id,value", rows) != 0) {
            free_test_state(state);
            return 1;
        }
        char err[4096] = {0};
        dsd_test_capture_stderr cap;
        dsd_csv_validation loaded = {0U, 0U, 0U};
        int ok = dsd_test_capture_stderr_begin(&cap, "keyloadstats") == 0;
        ok &= (hex ? csvKeyImportHexPath(path, 0, state, &loaded) : csvKeyImportDecPath(path, 0, state, &loaded)) == 0;
        (void)dsd_test_capture_stderr_end(&cap);
        (void)dsd_test_capture_stderr_read(&cap, err, sizeof err);
        ok &= loaded.accepted == 1U && loaded.skipped == 2U && loaded.total == 3U;
        ok &= strstr(err, kRowWarning) != NULL && strstr(err, kLineWarning) != NULL;

        dsd_csv_validation checked = {0U, 0U, 0U};
        DSD_MEMSET(err, 0, sizeof err);
        ok &= dsd_test_capture_stderr_begin(&cap, "keydryrun") == 0;
        ok &=
            (hex ? dsd_csv_validate_key_file_hex(path, &checked) : dsd_csv_validate_key_file_dec(path, &checked)) == 0;
        (void)dsd_test_capture_stderr_end(&cap);
        (void)dsd_test_capture_stderr_read(&cap, err, sizeof err);
        ok &= checked.accepted == loaded.accepted && checked.skipped == loaded.skipped && checked.total == loaded.total;
        ok &= err[0] == '\0';

        dsd_key_set set;
        DSD_MEMSET(&set, 0, sizeof set);
        DSD_MEMSET(err, 0, sizeof err);
        ok &= dsd_test_capture_stderr_begin(&cap, "keysetload") == 0;
        ok &= dsd_key_set_load_csv(&set, hex ? path : NULL, hex ? NULL : path, 0) == 0;
        (void)dsd_test_capture_stderr_end(&cap);
        (void)dsd_test_capture_stderr_read(&cap, err, sizeof err);
        ok &= strstr(err, kRowWarning) != NULL && strstr(err, kLineWarning) != NULL
              && strstr(err, "Loaded 1 of 3 entries") != NULL;
        dsd_key_set_free(&set);
        if (!ok) {
            DSD_FPRINTF(stderr, "FAIL: key load (hex %d) counts %u/%u/%u, dry run %u/%u/%u, stderr \"%s\"\n", hex,
                        loaded.accepted, loaded.skipped, loaded.total, checked.accepted, checked.skipped, checked.total,
                        err);
            failed = 1;
        }
        (void)remove(path);
        free_test_state(state);
    }
    return failed;
}

/* S6: a key file with data rows none of which loads is refused whole by every load (the CLI path, the Path form with
   and without statistics, the key-set loader the scan rows and live defaults use) and changes no key; a dry run still
   reports its counts, and a header-only file still loads nothing and succeeds. */
static int
test_key_file_without_usable_row_is_refused(void) {
    static const struct {
        int hex;
        const char* rows;
    } files[] = {
        {1, "1A,,1111222233334444\n1A,AA,,BB\n"},
        {0, "5,,70\n6,abc\n"},
        {0, "xyz,70\n"},
    };

    int failed = 0;
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        char path[512];
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        if (state == NULL || opts == NULL
            || write_wipe_fixture(path, sizeof path, "key id,value", files[i].rows) != 0) {
            free(opts);
            free_test_state(state);
            return 1;
        }
        int ok = 1;
        char err[2048] = {0};
        seed_keyring(state);
        DSD_SNPRINTF(opts->key_in_file, sizeof opts->key_in_file, "%s", path);
        dsd_test_capture_stderr cap;
        ok &= dsd_test_capture_stderr_begin(&cap, "keyunusable") == 0;
        ok &= (files[i].hex ? csvKeyImportHex(opts, state) : csvKeyImportDec(opts, state)) == -1;
        (void)dsd_test_capture_stderr_end(&cap);
        (void)dsd_test_capture_stderr_read(&cap, err, sizeof err);
        ok &= strstr(err, "has no usable row; no key was changed.") != NULL;

        dsd_csv_validation stats = {0U, 0U, 0U};
        ok &= (files[i].hex ? csvKeyImportHexPath(path, 0, state, &stats) : csvKeyImportDecPath(path, 0, state, &stats))
              == -1;
        ok &= (files[i].hex ? csvKeyImportHexPath(path, 1, state, NULL) : csvKeyImportDecPath(path, 1, state, NULL))
              == -1;
        for (size_t k = 0; k < sizeof k_seeded_slots / sizeof k_seeded_slots[0]; k++) {
            ok &= slot_seeded(state, k_seeded_slots[k]);
        }

        dsd_key_set set;
        DSD_MEMSET(&set, 0, sizeof set);
        set.keyloader = 7;
        ok &= dsd_key_set_load_csv(&set, files[i].hex ? path : NULL, files[i].hex ? NULL : path, 0) == -1;
        ok &= set.keyloader == 7 && set.entries == NULL;

        DSD_MEMSET(&stats, 0, sizeof stats);
        ok &= (files[i].hex ? dsd_csv_validate_key_file_hex(path, &stats) : dsd_csv_validate_key_file_dec(path, &stats))
              == 0;
        ok &= stats.accepted == 0U && stats.total != 0U && stats.skipped == stats.total;
        if (!ok) {
            DSD_FPRINTF(stderr, "FAIL: key file %zu without a usable row was not refused whole\n", i);
            failed = 1;
        }
        (void)remove(path);
        free(opts);
        free_test_state(state);
    }

    /* Header only, and a header with blank lines: nothing loads, nothing is refused. */
    static const char* const empty_bodies[] = {"", "\n   \n"};
    for (size_t i = 0; i < sizeof empty_bodies / sizeof empty_bodies[0]; i++) {
        for (int hex = 0; hex < 2; hex++) {
            char path[512];
            dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
            if (state == NULL || write_wipe_fixture(path, sizeof path, "key id,value", empty_bodies[i]) != 0) {
                free_test_state(state);
                return 1;
            }
            seed_keyring(state);
            const int rc = hex ? csvKeyImportHexPath(path, 0, state, NULL) : csvKeyImportDecPath(path, 0, state, NULL);
            if (rc != 0 || !slot_seeded(state, 0x1A)) {
                DSD_FPRINTF(stderr, "FAIL: header-only key file %zu (hex %d) refused\n", i, hex);
                failed = 1;
            }
            (void)remove(path);
            free_test_state(state);
        }
    }

    /* One usable row among refused ones loads it (the per-row policy). */
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (state == NULL) {
        return 1;
    }
    char err[512] = {0};
    if (import_key_rows(state, 1, "1A,,BB\n2B,1234\n", err, sizeof err) != 0 || state->rkey_array[0x2B] != 0x1234ULL) {
        DSD_FPRINTF(stderr, "FAIL: a mixed key file does not load its good row\n");
        failed = 1;
    }
    free_test_state(state);
    return failed;
}

int
main(void) {
    if (test_bandplan_offset_boundaries() != 0) {
        return 1;
    }
    if (test_bandplan_usable_import_and_suppression() != 0) {
        return 1;
    }
    if (test_csv_physical_lines() != 0) {
        return 1;
    }
    if (test_channel_map_examples_import_cleanly() != 0) {
        return 1;
    }
    if (test_channel_import_warns_unreachable_names() != 0) {
        return 1;
    }
    if (test_simplex_channel_map_keys() != 0) {
        return 1;
    }
    if (test_nfm_channel_map_rows() != 0) {
        return 1;
    }
    if (test_am_channel_map_rows() != 0) {
        return 1;
    }
    if (test_nfm_channel_map_tone_lists() != 0) {
        return 1;
    }
    if (test_mapping_and_channel_nul_rows_are_atomic() != 0) {
        return 1;
    }
    if (test_source_csv() != 0) {
        return 1;
    }
    if (test_group_import_missing_file() != 0) {
        return 1;
    }
    if (test_channel_import_missing_file() != 0) {
        return 1;
    }
    if (test_channel_import_rejects_directory() != 0) {
        return 1;
    }
    if (test_decimal_key_import_and_group_hash() != 0) {
        return 1;
    }
    if (test_hex_key_import_preserves_zero_segments_for_keyring() != 0) {
        return 1;
    }
#if !DSD_PLATFORM_WIN_NATIVE
    if (test_channel_import_rejects_final_symlink() != 0) {
        return 1;
    }
#endif
    if (test_group_import_large_exact_file() != 0) {
        return 1;
    }
    if (test_group_import_large_file_policy() != 0) {
        return 1;
    }
    if (test_group_import_policy_and_basic_headers() != 0) {
        return 1;
    }
    if (test_group_import_invalid_ids_and_required_fields() != 0) {
        return 1;
    }
    if (test_channel_import_rejects_malformed_rows_without_reusing_previous_channel() != 0) {
        return 1;
    }
    if (test_channel_import_refuses_rows_past_the_trunk_ceiling() != 0) {
        return 1;
    }
    if (test_channel_import_extends_past_26_entries() != 0) {
        return 1;
    }
    if (test_channel_import_accepts_hex_and_iden_chan_keys() != 0) {
        return 1;
    }
    if (test_channel_import_key_zero_writes_map_row_zero() != 0) {
        return 1;
    }
    if (test_p25_bandplan_import_rows_units_and_seed() != 0) {
        return 1;
    }
    if (test_p25_bandplan_import_rejects_empty_and_missing() != 0) {
        return 1;
    }
    if (test_p25_bandplan_export_round_trip() != 0) {
        return 1;
    }
    if (test_channel_import_name_column_stores_names_by_row_index() != 0) {
        return 1;
    }
    if (test_channel_import_name_column_requires_header_opt_in() != 0) {
        return 1;
    }
    if (test_channel_import_name_column_sanitizes_names() != 0) {
        return 1;
    }
    if (test_channel_import_row_key_columns() != 0) {
        return 1;
    }
    if (test_channel_import_direct_key_columns() != 0) {
        return 1;
    }
    if (test_channel_import_row_key_relative_subdir() != 0) {
        return 1;
    }
    if (test_channel_import_row_key_long_path() != 0) {
        return 1;
    }
    if (test_group_import_range_after_many_exact_rows() != 0) {
        return 1;
    }
    if (test_group_import_patterns() != 0) {
        return 1;
    }
    if (test_vertex_import_missing_file() != 0) {
        return 1;
    }
    if (test_vertex_import_and_apply() != 0) {
        return 1;
    }
    if (test_vertex_import_refuses_empty_spec_fields() != 0) {
        return 1;
    }
    if (test_dmr_tg_key_import_and_lookup() != 0) {
        return 1;
    }
    if (test_dmr_tg_key_import_rejects_bad_rows() != 0) {
        return 1;
    }
    if (test_dmr_tg_key_import_missing_file() != 0) {
        return 1;
    }
    if (test_hashed_key_id_lead_in_keeps_its_bytes() != 0) {
        return 1;
    }
    if (test_hex_key_segments_continue_the_key_line() != 0) {
        return 1;
    }
    if (test_vertex_import_wipes() != 0) {
        return 1;
    }
    if (test_key_list_import_wipes() != 0) {
        return 1;
    }
    if (test_hex_key_rows_by_position() != 0) {
        return 1;
    }
    if (test_dec_key_rows_by_position() != 0) {
        return 1;
    }
    if (test_mapping_rows_by_position() != 0) {
        return 1;
    }
    if (test_key_load_counts_and_names_refused_rows() != 0) {
        return 1;
    }
    if (test_key_file_without_usable_row_is_refused() != 0) {
        return 1;
    }
    return 0;
}
