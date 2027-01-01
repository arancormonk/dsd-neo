// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/protocol/nxdn/nxdn_lfsr.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include "../../src/core/util/key_set_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "test_support.h"

void
LFSRN(const char* BufferIn, char* BufferOut, dsd_state* state) {
    (void)BufferIn;
    (void)BufferOut;
    (void)state;
}

/*
 * A read error partway through a file is the one way a validator can fail after it has
 * already counted rows, and the import pickers show whatever counts come back. Faulting
 * the stream is the only way to reach it: every real regular file the parser accepts
 * reads to EOF. The build arms this only where --wrap and fopencookie() both exist, and
 * the fault itself stays off unless a case turns it on, so every other case here opens
 * its file for real.
 */
#if defined(DSD_TEST_FAULT_READS)
// IWYU pragma: no_include <bits/types/cookie_io_functions_t.h>

static int g_fault_reads;
static int g_fault_hits;
static char g_fault_content[1400];
static size_t g_fault_size;
static size_t g_fault_offset;

// GNU ld --wrap requires these exact external symbol names.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
FILE* __real_dsd_path_fopen_resolved_read_file(const char* resolved, char* out, size_t out_size);
FILE* __wrap_dsd_path_fopen_resolved_read_file(const char* resolved, char* out, size_t out_size);

static ssize_t
fault_read(void* cookie, char* buf, size_t size) {
    (void)cookie;
    if (g_fault_offset >= g_fault_size) {
        g_fault_hits++;
        errno = EIO;
        return -1;
    }
    size_t n = g_fault_size - g_fault_offset;
    if (n > size) {
        n = size;
    }
    DSD_MEMCPY(buf, g_fault_content + g_fault_offset, n);
    g_fault_offset += n;
    return (ssize_t)n;
}

FILE*
__wrap_dsd_path_fopen_resolved_read_file(const char* resolved, char* out, size_t out_size) {
    if (!g_fault_reads) {
        return __real_dsd_path_fopen_resolved_read_file(resolved, out, out_size);
    }
    if (out && out_size > 0) {
        DSD_SNPRINTF(out, out_size, "%s", resolved ? resolved : "");
    }
    g_fault_offset = 0;
    cookie_io_functions_t io = {0};
    io.read = fault_read;
    return fopencookie(NULL, "r", io);
}

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)

/* Header, then a row too long to be a row (counted as skipped), then the fault. */
static int
test_p25_bandplan_read_error_reports_no_counts(void) {
    const char* header = "iden,base_hz,spacing_hz\n";
    const size_t header_len = strlen(header);
    DSD_MEMCPY(g_fault_content, header, header_len);
    DSD_MEMSET(g_fault_content + header_len, 'x', sizeof(g_fault_content) - header_len);
    g_fault_content[sizeof(g_fault_content) - 1] = '\n';
    g_fault_size = sizeof(g_fault_content);

    dsd_csv_validation v = {9U, 9U, 9U};
    g_fault_hits = 0;
    g_fault_reads = 1;
    const int rc = dsd_csv_validate_p25_bandplan_file("faulted-bandplan.csv", &v);
    g_fault_reads = 0;

    /* Without the wrap in place the opener would fail outright and the counts would
       be zero for the wrong reason, which would pass this case without testing it. */
    if (g_fault_hits == 0 || g_fault_offset != g_fault_size) {
        DSD_FPRINTF(stderr, "the faulted stream never served the file: hits=%d offset=%zu size=%zu\n", g_fault_hits,
                    g_fault_offset, g_fault_size);
        return 1;
    }

    if (rc == 0) {
        DSD_FPRINTF(stderr, "bandplan validate reported success on a read error\n");
        return 1;
    }
    if (v.accepted != 0U || v.skipped != 0U || v.total != 0U) {
        DSD_FPRINTF(stderr, "failed bandplan validate kept counts: accepted=%u skipped=%u total=%u\n", v.accepted,
                    v.skipped, v.total);
        return 1;
    }
    return 0;
}
#endif

static int
write_temp_csv(char* tmpl, const char* contents) {
    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        return -1;
    }
    (void)dsd_close(fd);
    FILE* fp = dsd_fopen_private(tmpl, "w");
    if (!fp) {
        (void)remove(tmpl);
        return -1;
    }
    DSD_FPRINTF(fp, "%s", contents);
    fclose(fp);
    return 0;
}

/* @p contents in a new file in the test's temporary directory, whose path goes to @p path. */
static int
write_test_csv(char* path, size_t path_size, const char* prefix, const char* contents) {
    int fd = dsd_test_mkstemp(path, path_size, prefix);
    if (fd < 0) {
        return -1;
    }
    (void)dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        (void)remove(path);
        return -1;
    }
    DSD_FPRINTF(fp, "%s", contents);
    fclose(fp);
    return 0;
}

/* The file name of @p path: map cells name their companions relative to the map, and the fixtures share one folder,
   so a cell never holds the folder's own characters (a comma, a quote) or its encoding. */
static const char*
fixture_name(const char* path) {
    const char* name = path;
    for (const char* p = path; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\') {
            name = p + 1;
        }
    }
    return name;
}

static int
test_missing_file_fails(void) {
    int (*validators[])(const char*, dsd_csv_validation*) = {
        dsd_csv_validate_src_file,     dsd_csv_validate_group_file,   dsd_csv_validate_chan_file,
        dsd_csv_validate_key_file_dec, dsd_csv_validate_key_file_hex, dsd_csv_validate_p25_bandplan_file,
    };
    const char* bad_paths[] = {NULL, "", "dsd-neo-test-validate-missing-dir/missing.csv"};
    for (size_t i = 0; i < sizeof(validators) / sizeof(validators[0]); ++i) {
        for (size_t j = 0; j < sizeof(bad_paths) / sizeof(bad_paths[0]); ++j) {
            dsd_csv_validation counts = {9, 9, 9};
            assert(validators[i](bad_paths[j], &counts) == -1);
            assert(counts.accepted == 0 && counts.skipped == 0 && counts.total == 0);
        }
    }
    dsd_csv_validation v = {9U, 9U, 9U};
    if (dsd_csv_validate_group_file("dsd-neo-test-validate-missing-dir/missing.csv", &v) == 0) {
        DSD_FPRINTF(stderr, "group validate accepted a missing file\n");
        return 1;
    }
    if (dsd_csv_validate_chan_file("dsd-neo-test-validate-missing-dir/missing.csv", &v) == 0) {
        DSD_FPRINTF(stderr, "chan validate accepted a missing file\n");
        return 1;
    }
    if (dsd_csv_validate_group_file(NULL, &v) == 0 || dsd_csv_validate_group_file("", &v) == 0) {
        DSD_FPRINTF(stderr, "group validate accepted an empty path\n");
        return 1;
    }
    return 0;
}

static int
test_group_header_only(void) {
    char tmpl[] = "dsd-neo-test-validate-group-hdr-XXXXXX";
    if (write_temp_csv(tmpl, "TG,Mode,Name\n") != 0) {
        return 1;
    }
    dsd_csv_validation v = {9U, 9U, 9U};
    int failed = 0;
    if (dsd_csv_validate_group_file(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "group validate failed on header-only file\n");
        failed = 1;
    }
    if (v.accepted != 0U || v.skipped != 0U || v.total != 0U) {
        DSD_FPRINTF(stderr, "group header-only counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

static int
test_group_counts_mixed_rows(void) {
    char tmpl[] = "dsd-neo-test-validate-group-mix-XXXXXX";
    if (write_temp_csv(tmpl, "TG,Mode,Name\n"
                             "101,D,Dispatch\n"
                             "201-210,D,Ops Range\n"
                             "bogus,D,Bad Id\n"
                             "301\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_group_file(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "group validate failed on mixed file\n");
        failed = 1;
    }
    if (v.accepted != 2U || v.skipped != 2U || v.total != 4U) {
        DSD_FPRINTF(stderr, "group mixed counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

/* Digit patterns count as rows in both lists; a bad pattern is skipped like a bad ID. */
static int
test_group_counts_pattern_rows(void) {
    char tmpl[] = "dsd-neo-test-validate-group-pat-XXXXXX";
    if (write_temp_csv(tmpl, "id,mode,name\n"
                             "1xxx,A,Thousands\n"
                             "12*,B,Twelve\n"
                             "*,A,All\n"
                             "05x,A,Leading zero\n"
                             "1x-2x,A,Pattern range\n"
                             "4294967296*,A,Too big\n"
                             "300,A,Exact\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_group_file(tmpl, &v) != 0 || v.accepted != 4U || v.skipped != 3U || v.total != 7U) {
        DSD_FPRINTF(stderr, "group pattern counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);

    char src[] = "dsd-neo-test-validate-src-pat-XXXXXX";
    if (write_temp_csv(src, "id,name\n1xxx,Radios\n42,Unit\n05x,Leading zero\n2*,\n") != 0) {
        return 1;
    }
    v = (dsd_csv_validation){0U, 0U, 0U};
    if (dsd_csv_validate_src_file(src, &v) != 0 || v.accepted != 2U || v.skipped != 2U || v.total != 4U) {
        DSD_FPRINTF(stderr, "radio list pattern counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(src);
    return failed;
}

/* A radio list with policy columns counts unnamed policy rows as accepted; the same rows without them are skipped. */
static int
test_src_counts_policy_rows(void) {
    char src[] = "dsd-neo-test-validate-src-policy-XXXXXX";
    if (write_temp_csv(src, "id,name,mode,audio,record,stream,tags\n"
                            "1234,,B\n"
                            "2*,Fire,A,on,off,on,Fire\n"
                            "1xx-5,,A\n"
                            "1300,Unit,DE\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_src_file(src, &v) != 0 || v.accepted != 3U || v.skipped != 1U || v.total != 4U) {
        DSD_FPRINTF(stderr, "radio policy counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(src);

    char basic[] = "dsd-neo-test-validate-src-basic-XXXXXX";
    if (write_temp_csv(basic, "id,name,tags\n1234,,B\n1235,Unit,Ops\n") != 0) {
        return 1;
    }
    v = (dsd_csv_validation){0U, 0U, 0U};
    if (dsd_csv_validate_src_file(basic, &v) != 0 || v.accepted != 1U || v.skipped != 1U || v.total != 2U) {
        DSD_FPRINTF(stderr, "radio labels-only counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(basic);
    return failed;
}

static int
test_chan_counts_mixed_rows(void) {
    char tmpl[] = "dsd-neo-test-validate-chan-mix-XXXXXX";
    if (write_temp_csv(tmpl, "channel_number,frequency_hz\n"
                             "1,851000000\n"
                             "2,notafreq\n"
                             "notachan,852000000\n"
                             "3,852500000\n"
                             "4\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_chan_file(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "chan validate failed on mixed file\n");
        failed = 1;
    }
    if (v.accepted != 2U || v.skipped != 3U || v.total != 5U) {
        DSD_FPRINTF(stderr, "chan mixed counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

static int
test_key_dec_counts_mixed_rows(void) {
    char tmpl[] = "dsd-neo-test-validate-keydec-XXXXXX";
    if (write_temp_csv(tmpl, "key id (dec),key value (dec)\n"
                             "2,70\n"
                             "3,notanumber\n"
                             "5\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_key_file_dec(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "dec key validate failed on mixed file\n");
        failed = 1;
    }
    if (v.accepted != 1U || v.skipped != 2U || v.total != 3U) {
        DSD_FPRINTF(stderr, "dec key mixed counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

static int
test_key_hex_counts_mixed_rows(void) {
    char tmpl[] = "dsd-neo-test-validate-keyhex-XXXXXX";
    if (write_temp_csv(tmpl, "key id (hex),key value (hex)\n"
                             "C197,A753BC945DE5E0F1\n"
                             "C198,nothexatall\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_key_file_hex(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "hex key validate failed on mixed file\n");
        failed = 1;
    }
    if (v.accepted != 1U || v.skipped != 1U || v.total != 2U) {
        DSD_FPRINTF(stderr, "hex key mixed counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

/*
 * Key list cells are read by position (issue #1037 B15): a row with an empty cell before a given one, or an empty
 * required cell, is skipped, while unused trailing value cells and notes are not. Before, the empty cell closed up and
 * every row below counted as accepted.
 */
static int
test_key_rows_with_holes_are_skipped(void) {
    static const struct {
        int hex;
        const char* contents;
        unsigned accepted;
        unsigned skipped;
    } cases[] = {
        {1, "key id (hex),value0\n1A,,1111222233334444\n1B,AA,,BB\n1C,CC,,,\n1D,DD,,,,note\n1E,EE,ZZ\n", 2U, 3U},
        {0, "key id (dec),value\n5,,70\n6,80,,note\n7,abc\n,90\n", 1U, 3U},
        /* none usable: the dry run still reports the counts (the loaders refuse such a file) */
        {1, "key id (hex),value0\n1A,,BB\n1B,CC,,DD\n", 0U, 2U},
    };

    int failed = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char tmpl[DSD_TEST_PATH_MAX];
        if (write_test_csv(tmpl, sizeof tmpl, "dsd-neo-test-validate-keyholes", cases[i].contents) != 0) {
            return 1;
        }
        dsd_csv_validation v = {0U, 0U, 0U};
        const int rc = cases[i].hex ? dsd_csv_validate_key_file_hex(tmpl, &v) : dsd_csv_validate_key_file_dec(tmpl, &v);
        if (rc != 0 || v.accepted != cases[i].accepted || v.skipped != cases[i].skipped
            || v.total != cases[i].accepted + cases[i].skipped) {
            DSD_FPRINTF(stderr, "key holes case %zu: rc %d accepted=%u skipped=%u total=%u\n", i, rc, v.accepted,
                        v.skipped, v.total);
            failed = 1;
        }
        (void)remove(tmpl);
    }
    return failed;
}

/* A channel map row whose key file has data rows none of which loads fails validation, as the scan row's key load
   would (issue #1037 S6); a header-only key file still validates. */
static int
test_chan_key_file_without_usable_row_fails(void) {
    char keys[DSD_TEST_PATH_MAX];
    char empty_keys[DSD_TEST_PATH_MAX];
    char chan[DSD_TEST_PATH_MAX];
    if (write_test_csv(keys, sizeof keys, "dsd-neo-test-validate-chankeys", "key id (hex),value0\n1A,,BB\n") != 0) {
        return 1;
    }
    if (write_test_csv(empty_keys, sizeof empty_keys, "dsd-neo-test-validate-chanempty", "key id (hex),value0\n")
        != 0) {
        (void)remove(keys);
        return 1;
    }
    int failed = 0;
    const char* const key_files[] = {keys, empty_keys};
    for (size_t i = 0; i < 2; i++) {
        char body[DSD_TEST_PATH_MAX + 64];
        DSD_SNPRINTF(body, sizeof body, "channel,frequency,keys_hex_csv\n1,851012500,%s\n", fixture_name(key_files[i]));
        if (write_test_csv(chan, sizeof chan, "dsd-neo-test-validate-chanmap", body) != 0) {
            failed = 1;
            break;
        }
        dsd_csv_validation v = {0U, 0U, 0U};
        const int rc = dsd_csv_validate_chan_file(chan, &v);
        if ((i == 0) != (rc != 0)) {
            DSD_FPRINTF(stderr, "chan map naming key file %zu: rc %d\n", i, rc);
            failed = 1;
        }
        (void)remove(chan);
    }
    (void)remove(keys);
    (void)remove(empty_keys);
    return failed;
}

/* ---- Live key import (issue #1037 T2): prepared quietly on a copy of the global keyring, committed only when it
   succeeds, then reported in one summary line ---- */

void dsd_key_set_test_alloc_fail_after(long count);

/* What the log printed while counting: per-key output (a "Key [...]" line or the "Hashed " lead-in) and summary lines
   ("NOTICE: Loaded ..."), the last of which is kept. The tap is installed once, by main(). */
static int g_key_lines;
static int g_summary_lines;
static char g_summary[DSD_TEST_PATH_MAX + 128];
static int g_counting_key_lines;
static int g_row_warnings; /* a refused key row, or an overlong or NUL line, named */
static int g_refusals;     /* a key file refused whole */

static void
count_key_lines(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    if (!g_counting_key_lines || text == NULL) {
        return;
    }
    if (strstr(text, "Key [") != NULL || strstr(text, "Hashed") != NULL) {
        g_key_lines++;
    }
    if (strstr(text, "NOTICE: Loaded") != NULL) {
        g_summary_lines++;
        DSD_SNPRINTF(g_summary, sizeof g_summary, "%s", text);
    }
    if (strstr(text, "row skipped") != NULL || strstr(text, "is overlong or contains NUL") != NULL) {
        g_row_warnings++;
    }
    if (strstr(text, "has no usable row") != NULL) {
        g_refusals++;
    }
}

static void
start_counting(void) {
    g_key_lines = 0;
    g_summary_lines = 0;
    g_summary[0] = '\0';
    g_row_warnings = 0;
    g_refusals = 0;
    g_counting_key_lines = 1;
}

/* The global keyring a live import edits: an explicit-zero key at 3, keys at 4 and 7, keyloader off. */
static void
seed_live_keys(dsd_state* state) {
    state->rkey_array[3] = 0ULL;
    state->rkey_array_loaded[3] = 1U;
    state->rkey_array[4] = 0x44ULL;
    state->rkey_array_loaded[4] = 1U;
    state->rkey_array[7] = 0x5EEDULL;
    state->rkey_array_loaded[7] = 1U;
    state->keyloader = 0;
}

/* Parks @p state on a keyed row (key 9 = 999) over its global keys; @p baseline gets a copy of the parked baseline.
   0, or -1. */
static int
park_on_keyed_row(dsd_state* state, dsd_key_set* row, dsd_key_set* baseline) {
    DSD_MEMSET(row, 0, sizeof(*row));
    DSD_MEMSET(baseline, 0, sizeof(*baseline));
    row->entries = (dsd_key_set_entry*)calloc(1U, sizeof(*row->entries));
    if (row->entries == NULL) {
        return -1;
    }
    row->count = 1U;
    row->present = 1;
    row->keyloader = 1;
    row->entries[0].index = 9U;
    row->entries[0].value = 999ULL;
    row->entries[0].loaded = 1U;
    if (dsd_scan_keys_enter(state, row) != 1 || dsd_key_set_copy(baseline, &state->scan_keys_baseline) != 0) {
        return -1;
    }
    return 0;
}

/* Imports @p path live (-K when @p hex), counting what it prints. */
static int
live_import_counting(dsd_state* state, const char* path, int hex) {
    start_counting();
    const int rc = dsd_scan_keys_import_csv(state, path, hex);
    g_counting_key_lines = 0;
    return rc;
}

/* A committed live import printed no per-key output and one summary, the key-set loads' own, naming @p path. */
static int
live_import_reported(const char* path, int hex, const char* counts) {
    /* The path is checked by its file name only: an ASCII-only console prints other characters as '?'. */
    char want[sizeof g_summary];
    DSD_SNPRINTF(want, sizeof want, "NOTICE: Loaded %s entries (%s file) from '", counts, hex ? "hex" : "dec");
    char tail[DSD_TEST_PATH_MAX + 8];
    DSD_SNPRINTF(tail, sizeof tail, "%s'.\n", fixture_name(path));
    const size_t got_len = strlen(g_summary);
    const size_t tail_len = strlen(tail);
    const int matches = strncmp(g_summary, want, strlen(want)) == 0 && got_len >= tail_len
                        && strcmp(g_summary + got_len - tail_len, tail) == 0;
    if (g_key_lines != 0 || g_summary_lines != 1 || !matches) {
        DSD_FPRINTF(stderr, "live import (hex %d): %d per-key outputs, %d summaries, last \"%s\"\n", hex, g_key_lines,
                    g_summary_lines, g_summary);
        return 1;
    }
    return 0;
}

/* An allocation that fails while the parked baseline takes the import: -1, the baseline and the row's keys unchanged,
   and nothing printed, neither a key line nor the summary. A successful import then prints the summary alone, after
   its commit, parked or off any scan; a hashed decimal ID prints no "Hashed " lead-in either. */
static int
test_live_key_import_reports_one_summary(void) {
    char path[DSD_TEST_PATH_MAX];
    char hashed[DSD_TEST_PATH_MAX];
    if (write_test_csv(path, sizeof path, "dsd-neo-test-live-keys", "key id,value\n7,11\n5,,9\n") != 0) {
        return 1;
    }
    if (write_test_csv(hashed, sizeof hashed, "dsd-neo-test-live-hashed", "key id,value\n65536,254\n") != 0) {
        (void)remove(path);
        return 1;
    }
    int failed = 0;
    for (int hex = 0; hex < 2; hex++) {
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (state == NULL) {
            failed = 1;
            break;
        }
        seed_live_keys(state);
        dsd_key_set row;
        dsd_key_set before;
        if (park_on_keyed_row(state, &row, &before) != 0) {
            failed = 1;
        } else {
            dsd_key_set_test_alloc_fail_after(0);
            const int rc = live_import_counting(state, path, hex);
            dsd_key_set_test_alloc_fail_after(-1);
            if (rc != -1 || g_key_lines != 0 || g_summary_lines != 0 || state->rkey_array[9] != 999ULL
                || !dsd_key_set_equal(&before, &state->scan_keys_baseline)) {
                DSD_FPRINTF(stderr,
                            "live import (hex %d) failing its baseline commit: rc %d, %d key lines, %d summaries\n",
                            hex, rc, g_key_lines, g_summary_lines);
                failed = 1;
            }
            if (live_import_counting(state, path, hex) != 0 || state->rkey_array[9] != 999ULL) {
                failed = 1;
            }
            failed |= live_import_reported(path, hex, "1 of 2");
            dsd_scan_keys_leave(state);
        }
        dsd_key_set_free(&before);
        dsd_key_set_free(&row);

        seed_live_keys(state);
        if (live_import_counting(state, path, hex) != 0 || state->keyloader != 1
            || state->rkey_array[7] != (hex ? 0x11ULL : 11ULL) || state->rkey_array_loaded[7] != 1U) {
            DSD_FPRINTF(stderr, "live import (hex %d) off any scan did not commit\n", hex);
            failed = 1;
        }
        failed |= live_import_reported(path, hex, "1 of 2");
        if (hex == 0) {
            failed |= live_import_counting(state, hashed, 0) != 0;
            failed |= live_import_reported(hashed, 0, "1 of 1");
        }
        dsd_key_state_secure_wipe(state);
        dsd_state_ext_free_all(state);
        free(state);
    }
    (void)remove(path);
    (void)remove(hashed);
    return failed;
}

/* ---- A channel map's validation and preview (issue #1037): each row's key files are read as the scan load reads
   them and refused the same, but nothing is printed per key row, nor a summary; the scan load still names each refused
   row ---- */

static void
count_profile_rows(const dsd_csv_channel_profile* row, void* context) {
    int* keyed = (int*)context;
    if (row->key_source == 2) {
        (*keyed)++;
    }
}

/* Validates and previews @p map, counting what they print: 0 when both pass, see @p want_keyed rows with keys from a
   file, and print nothing per key row. */
static int
chan_preview_is_silent(const char* label, const char* map, int want_keyed) {
    dsd_csv_validation v = {0U, 0U, 0U};
    int keyed = 0;
    start_counting();
    const int validated = dsd_csv_validate_chan_file(map, &v);
    const int inspected = dsd_csv_inspect_channel_profiles(map, &keyed, count_profile_rows);
    g_counting_key_lines = 0;
    if (validated != 0 || inspected != 0 || keyed != want_keyed || g_key_lines != 0 || g_summary_lines != 0
        || g_row_warnings != 0 || g_refusals != 0) {
        DSD_FPRINTF(stderr,
                    "%s preview: validate %d, inspect %d, %d keyed rows; printed %d key lines, %d summaries, %d row "
                    "warnings, %d refusals\n",
                    label, validated, inspected, keyed, g_key_lines, g_summary_lines, g_row_warnings, g_refusals);
        return 1;
    }
    return 0;
}

enum { PREVIEW_REFUSED_ROWS = 40 };

static int
test_chan_preview_prints_no_key_rows(void) {
    /* One good row, PREVIEW_REFUSED_ROWS rows with a hole, one overlong line. */
    char* keys_text = (char*)calloc(1U, 64U + (PREVIEW_REFUSED_ROWS * 8U) + 2100U);
    if (keys_text == NULL) {
        return 1;
    }
    size_t used = (size_t)DSD_SNPRINTF(keys_text, 64U, "key id,value\n7,11\n");
    for (int i = 0; i < PREVIEW_REFUSED_ROWS; i++) {
        DSD_MEMCPY(keys_text + used, "5,,70\n", 6U);
        used += 6U;
    }
    DSD_MEMSET(keys_text + used, '9', 2000U);
    used += 2000U;
    keys_text[used] = '\n';
    char keys[DSD_TEST_PATH_MAX];
    char refused[DSD_TEST_PATH_MAX];
    const int made_keys = write_test_csv(keys, sizeof keys, "dsd-neo-test-preview-keys", keys_text) == 0;
    const int made_refused =
        made_keys
        && write_test_csv(refused, sizeof refused, "dsd-neo-test-preview-refused", "key id,value\n5,,70\n") == 0;
    free(keys_text);
    if (!made_refused) {
        if (made_keys) {
            (void)remove(keys);
        }
        return 1;
    }
    char body[(3 * DSD_TEST_PATH_MAX) + 128];
    char map[DSD_TEST_PATH_MAX] = {0};
    char options_map[DSD_TEST_PATH_MAX] = {0};
    char refused_map[DSD_TEST_PATH_MAX] = {0};
    int failed = 0;
    const char* const keys_name = fixture_name(keys);
    DSD_SNPRINTF(body, sizeof body, "channel,frequency,keys_dec_csv\n1,851012500,%s\n2,851025000,%s\n", keys_name,
                 keys_name);
    failed |= write_test_csv(map, sizeof map, "dsd-neo-test-preview-map", body) != 0;
    DSD_SNPRINTF(body, sizeof body, "channel,frequency,mode,options\n1,851012500,dmr,-k '%s'\n", keys_name);
    failed |= failed || write_test_csv(options_map, sizeof options_map, "dsd-neo-test-preview-options", body) != 0;
    DSD_SNPRINTF(body, sizeof body, "channel,frequency,keys_dec_csv\n1,851012500,%s\n", fixture_name(refused));
    failed |= failed || write_test_csv(refused_map, sizeof refused_map, "dsd-neo-test-preview-refusedmap", body) != 0;
    if (failed) {
        const char* const made[] = {map, options_map, refused_map, keys, refused};
        for (size_t i = 0; i < sizeof made / sizeof made[0]; i++) {
            if (made[i][0] != '\0') {
                (void)remove(made[i]);
            }
        }
        return 1;
    }

    failed |= chan_preview_is_silent("key column", map, 2);
    failed |= chan_preview_is_silent("options cell", options_map, 1);

    /* A key file the load refuses is refused here too, and said to be, once. */
    dsd_csv_validation v = {0U, 0U, 0U};
    start_counting();
    const int refused_rc = dsd_csv_validate_chan_file(refused_map, &v);
    g_counting_key_lines = 0;
    if (refused_rc == 0 || g_refusals != 1 || g_row_warnings != 0) {
        DSD_FPRINTF(stderr, "refused companion preview: rc %d, %d refusals, %d row warnings\n", refused_rc, g_refusals,
                    g_row_warnings);
        failed = 1;
    }

    /* The scan load names every refused row of each row's file, and prints each file's summary. */
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    if (opts == NULL || state == NULL) {
        failed = 1;
    } else {
        DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", map);
        start_counting();
        const int loaded = csvChanImport(opts, state);
        g_counting_key_lines = 0;
        if (loaded != 0 || g_row_warnings != 2 * (PREVIEW_REFUSED_ROWS + 1) || g_summary_lines != 2) {
            DSD_FPRINTF(stderr, "channel map load: rc %d, %d row warnings, %d summaries\n", loaded, g_row_warnings,
                        g_summary_lines);
            failed = 1;
        }
        dsd_state_ext_free_all(state);
        dsd_state_trunk_lcn_free(state);
        dsd_key_state_secure_wipe(state);
    }
    free(opts);
    free(state);
    (void)remove(map);
    (void)remove(options_map);
    (void)remove(refused_map);
    (void)remove(keys);
    (void)remove(refused);
    return failed;
}

#if defined(DSD_TEST_FAULT_READS)
static int
live_keys_kept(const dsd_state* state) {
    return state->rkey_array[3] == 0ULL && state->rkey_array_loaded[3] == 1U && state->rkey_array[4] == 0x44ULL
           && state->rkey_array_loaded[4] == 1U && state->rkey_array[7] == 0x5EEDULL
           && state->rkey_array_loaded[7] == 1U && state->keyloader == 0;
}

/* A live import that stages the valid row 7,11 and then hits a read error (EIO): -1, and key 7 keeps its value, its
   presence flag and the keyloader as they were, off any scan and parked on a keyed row (whose baseline stays); nothing
   is printed, neither a key line nor the summary. An import made in place would leave 7 loaded. */
static int
live_import_faulted(dsd_state* state, int hex) {
    static const char content[] = "key id,value\n7,11\n";
    DSD_MEMCPY(g_fault_content, content, sizeof content - 1U);
    g_fault_size = sizeof content - 1U;
    g_fault_hits = 0;
    g_fault_reads = 1;
    const int rc = live_import_counting(state, "faulted-keys.csv", hex);
    g_fault_reads = 0;
    /* Without the wrap the opener would fail outright, and the import would fail for the wrong reason. */
    return g_fault_hits == 0 || g_fault_offset != g_fault_size ? 99 : rc;
}

static int
test_live_key_import_read_error_changes_nothing(void) {
    int failed = 0;
    for (int hex = 0; hex < 2; hex++) {
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (state == NULL) {
            return 1;
        }
        seed_live_keys(state);
        int rc = live_import_faulted(state, hex);
        if (rc != -1 || g_key_lines != 0 || g_summary_lines != 0 || !live_keys_kept(state)) {
            DSD_FPRINTF(stderr, "faulted live import (hex %d) off any scan: rc %d, %d key lines, %d summaries\n", hex,
                        rc, g_key_lines, g_summary_lines);
            failed = 1;
        }
        dsd_key_set row;
        dsd_key_set before;
        if (park_on_keyed_row(state, &row, &before) != 0) {
            failed = 1;
        } else {
            rc = live_import_faulted(state, hex);
            if (rc != -1 || g_key_lines != 0 || g_summary_lines != 0 || state->rkey_array[9] != 999ULL
                || !dsd_key_set_equal(&before, &state->scan_keys_baseline)) {
                DSD_FPRINTF(stderr, "faulted live import (hex %d) parked: rc %d, %d key lines, %d summaries\n", hex, rc,
                            g_key_lines, g_summary_lines);
                failed = 1;
            }
            dsd_scan_keys_leave(state);
            if (!live_keys_kept(state)) {
                DSD_FPRINTF(stderr, "faulted parked live import (hex %d) reached the globals\n", hex);
                failed = 1;
            }
        }
        dsd_key_set_free(&before);
        dsd_key_set_free(&row);
        dsd_key_state_secure_wipe(state);
        dsd_state_ext_free_all(state);
        free(state);
    }
    return failed;
}
#endif

/*
 * A trailing empty line is filler, not a malformed row — editors and several
 * exporters leave one behind, and counting it would tell the user a clean file
 * had rows it could not read.
 */
static int
test_blank_lines_are_not_rows(void) {
    char tmpl[] = "dsd-neo-test-validate-blank-XXXXXX";
    if (write_temp_csv(tmpl, "TG,Mode,Name\n"
                             "101,D,Dispatch\n"
                             "\n"
                             "102,D,Fire\n"
                             "   \n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_group_file(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "group validate failed on file with blank lines\n");
        failed = 1;
    }
    if (v.accepted != 2U || v.skipped != 0U || v.total != 2U) {
        DSD_FPRINTF(stderr, "blank-line counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

/*
 * A key id that is not decimal normalizes to 0, so every such row would "store"
 * onto slot 0 together. Reporting them as loaded is how a hex-id file passed off
 * as decimal validates as "N keys" while exactly one key exists.
 */
static int
test_key_dec_bad_id_is_skipped(void) {
    char tmpl[] = "dsd-neo-test-validate-keyid-XXXXXX";
    if (write_temp_csv(tmpl, "key id (dec),key value (dec)\n"
                             "C197,1234\n"
                             "C198,5678\n"
                             "7,9012\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_key_file_dec(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "dec key validate failed on bad-id file\n");
        failed = 1;
    }
    if (v.accepted != 1U || v.skipped != 2U || v.total != 3U) {
        DSD_FPRINTF(stderr, "dec key bad-id counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

/*
 * A channel map row and a decimal key row are both `number,number`, and the
 * header line is free text, so nothing in the file says which it is. Picking a
 * key list as a channel map used to validate as "N channels" and load its
 * values as frequencies -- the doc's own example row `2,70` became a channel at
 * 70 Hz, which the trunking SM would then try to tune. The frequency column
 * being a plausible RF frequency is what tells them apart.
 */
static int
test_chan_rejects_a_key_list(void) {
    char tmpl[] = "dsd-neo-test-validate-chan-keys-XXXXXX";
    /* docs/csv-formats.md's own decimal key example, verbatim. */
    if (write_temp_csv(tmpl, "key id or tg id (dec),key number or value (dec)\n"
                             "2,70\n"
                             "12,48713912656\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_chan_file(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "chan validate failed to open a key list\n");
        failed = 1;
    }
    /* Nothing usable, which is what the imports screen reports as "no usable
     * rows" and what svc_import_channel_map() refuses to adopt. */
    if (v.accepted != 0U || v.skipped != 2U || v.total != 2U) {
        DSD_FPRINTF(stderr, "key list read as a channel map: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

/* The bounds are generous on purpose -- they reject numbers that cannot be
 * trunk channel frequencies at all, not frequencies outside a band plan. */
static int
test_chan_frequency_bounds(void) {
    char tmpl[] = "dsd-neo-test-validate-chan-bounds-XXXXXX";
    if (write_temp_csv(tmpl, "channel_number,frequency_hz\n"
                             "1,0\n"          /* a blank column parses to this */
                             "2,99999\n"      /* just under the floor */
                             "3,100000\n"     /* the floor itself: HF, kept */
                             "4,2147483647\n" /* the ceiling, the same on every platform: kept */
                             "5,2147483648\n" /* one past it: refused, not stored or tuned */
                             "6,851000000\n")
        != 0) {
        return 1;
    }
    const unsigned want_accepted = 3U;
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_chan_file(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "chan validate failed on the bounds file\n");
        failed = 1;
    }
    if (v.accepted != want_accepted || v.skipped != 6U - want_accepted || v.total != 6U) {
        DSD_FPRINTF(stderr, "chan bounds counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

/* The optional name column is a label, not a row the counters treat differently:
 * a named row still stands or falls on its frequency. */
static int
test_chan_counts_with_name_column(void) {
    char tmpl[] = "dsd-neo-test-validate-chan-name-XXXXXX";
    if (write_temp_csv(tmpl, "channel,frequency_hz,name\n"
                             "1,851000000,Dispatch\n"
                             "2,notafreq,Ops\n"
                             "3,852000000,Fireground\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_chan_file(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "chan validate failed on a named file\n");
        failed = 1;
    }
    if (v.accepted != 2U || v.skipped != 1U || v.total != 3U) {
        DSD_FPRINTF(stderr, "chan name-column counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

/* Empty fields are kept rather than collapsed, so column 2 of `1,,851000000` is
 * the (blank) frequency and the row is skipped. Collapsing them used to promote
 * the third column into the frequency's place and silently load a shifted row. */
static int
test_chan_empty_frequency_field_is_skipped(void) {
    char tmpl[] = "dsd-neo-test-validate-chan-empty-XXXXXX";
    if (write_temp_csv(tmpl, "channel_number,frequency_hz\n"
                             "1,,851000000\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_chan_file(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "chan validate failed on an empty-field file\n");
        failed = 1;
    }
    if (v.accepted != 0U || v.skipped != 1U || v.total != 1U) {
        DSD_FPRINTF(stderr, "chan empty-field counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

/* Key columns ride along without moving the counters: a keyed row still stands
 * or falls on its frequency, and validation opens the key files, so an
 * unloadable key path fails validation the way it fails the import. */
static int
test_chan_counts_with_key_columns(void) {
    char key_tmpl[] = "dsd-neo-test-validate-rowkey-XXXXXX";
    char tmpl[] = "dsd-neo-test-validate-chan-keys-XXXXXX";
    char body[1024];
    if (write_temp_csv(key_tmpl, "key id(hex),key value (hex)\n0010,AAAAAAAAAAAAAAAA\n") != 0) {
        return 1;
    }
    body[0] = '\0';
    (void)DSD_SNPRINTF(body + strlen(body), sizeof(body) - strlen(body),
                       "channel,frequency_hz,keys_hex_csv\n"
                       "1,851000000,%s\n"
                       "2,notafreq,%s\n"
                       "3,852000000,\n",
                       key_tmpl, key_tmpl);
    if (write_temp_csv(tmpl, body) != 0) {
        (void)remove(key_tmpl);
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_chan_file(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "chan validate failed on a keyed file\n");
        failed = 1;
    }
    if (v.accepted != 2U || v.skipped != 1U || v.total != 3U) {
        DSD_FPRINTF(stderr, "chan key-column counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(key_tmpl);
    (void)remove(tmpl);
    return failed;
}

static int
test_chan_key_column_bad_path_fails(void) {
    char tmpl[] = "dsd-neo-test-validate-chan-badkey-XXXXXX";
    if (write_temp_csv(tmpl, "channel,frequency_hz,keys_hex_csv\n"
                             "1,851000000,dsd-neo-test-validate-missing-dir/missing.csv\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_chan_file(tmpl, &v) == 0) {
        DSD_FPRINTF(stderr, "chan validate accepted an unloadable key path\n");
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

static int
test_chan_direct_key_columns_validate(void) {
    char valid_tmpl[] = "dsd-neo-test-validate-chan-direct-XXXXXX";
    char conflict_tmpl[] = "dsd-neo-test-validate-chan-direct-mix-XXXXXX";
    char invalid_tmpl[] = "dsd-neo-test-validate-chan-direct-bad-XXXXXX";
    char skipped_conflict_tmpl[] = "dsd-neo-test-validate-chan-direct-skip-mix-XXXXXX";
    char skipped_invalid_tmpl[] = "dsd-neo-test-validate-chan-direct-skip-bad-XXXXXX";
    if (write_temp_csv(valid_tmpl, "channel,frequency_hz,single_key_dec,single_key_hex\n"
                                   "1,851000000,1,0123456789\n"
                                   "2,notafreq,2,00112233445566778899AABBCCDDEEFF\n"
                                   "3,852000000,0,\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_chan_file(valid_tmpl, &v) != 0 || v.accepted != 2U || v.skipped != 1U || v.total != 3U) {
        DSD_FPRINTF(stderr, "chan direct-key validation mismatch: accepted=%u skipped=%u total=%u\n", v.accepted,
                    v.skipped, v.total);
        failed = 1;
    }
    if (write_temp_csv(conflict_tmpl, "channel,frequency_hz,keys_hex_csv,single_key_dec\n"
                                      "1,851000000,keys.csv,1\n")
            != 0
        || dsd_csv_validate_chan_file(conflict_tmpl, &v) == 0) {
        DSD_FPRINTF(stderr, "chan validation accepted mixed direct/file key sources\n");
        failed = 1;
    }
    if (write_temp_csv(invalid_tmpl, "channel,frequency_hz,single_key_hex\n"
                                     "1,851000000,invalid-secret-value\n")
            != 0
        || dsd_csv_validate_chan_file(invalid_tmpl, &v) == 0) {
        DSD_FPRINTF(stderr, "chan validation accepted an invalid direct key\n");
        failed = 1;
    }
    if (write_temp_csv(skipped_invalid_tmpl, "channel,frequency_hz,single_key_hex\n"
                                             "bad,851000000,invalid-secret-value\n")
            != 0
        || dsd_csv_validate_chan_file(skipped_invalid_tmpl, &v) == 0) {
        DSD_FPRINTF(stderr, "chan validation skipped an invalid direct key on a no-slot row\n");
        failed = 1;
    }
    if (write_temp_csv(skipped_conflict_tmpl, "channel,frequency_hz,keys_hex_csv,single_key_dec\n"
                                              "bad,851000000,keys.csv,1\n")
            != 0
        || dsd_csv_validate_chan_file(skipped_conflict_tmpl, &v) == 0) {
        DSD_FPRINTF(stderr, "chan validation skipped mixed key sources on a no-slot row\n");
        failed = 1;
    }
    (void)remove(valid_tmpl);
    (void)remove(conflict_tmpl);
    (void)remove(invalid_tmpl);
    (void)remove(skipped_conflict_tmpl);
    (void)remove(skipped_invalid_tmpl);
    return failed;
}

static int
test_p25_bandplan_counts_mixed_rows(void) {
    char tmpl[] = "dsd-neo-test-validate-bandplan-XXXXXX";
    if (write_temp_csv(tmpl, "iden,base_hz,spacing_hz,type,tx_offset_hz,bandwidth_hz,wacn,sysid\n"
                             "0,851006250,6250,1,-45000000,12500,,\n"
                             "1,851006251,6250,1,,,,\n"
                             "\n"
                             "2,762006250,6250,3,,,BEE00,3A1\n"
                             "16,851006250,6250,,,,,\n")
        != 0) {
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_p25_bandplan_file(tmpl, &v) != 0) {
        DSD_FPRINTF(stderr, "bandplan validate failed on mixed file\n");
        failed = 1;
    }
    if (v.accepted != 2U || v.skipped != 2U || v.total != 4U) {
        DSD_FPRINTF(stderr, "bandplan mixed counts wrong: accepted=%u skipped=%u total=%u\n", v.accepted, v.skipped,
                    v.total);
        failed = 1;
    }
    (void)remove(tmpl);
    return failed;
}

static int
test_p25_bandplan_rejects_other_kinds(void) {
    // The Android library checks the kind the user picked by content: a channel map or a key
    // list yields zero accepted band-plan rows (too few columns, or a base that is not a
    // multiple of 5 Hz).
    char chan[] = "dsd-neo-test-validate-bandplan-chan-XXXXXX";
    char plan[] = "dsd-neo-test-validate-bandplan-plan-XXXXXX";
    if (write_temp_csv(chan, "channel,freq\n"
                             "1,851000000\n"
                             "2,70\n")
        != 0) {
        return 1;
    }
    if (write_temp_csv(plan, "iden,base_hz,spacing_hz\n"
                             "0,851006250,6250\n")
        != 0) {
        (void)remove(chan);
        return 1;
    }
    dsd_csv_validation v = {0U, 0U, 0U};
    int failed = 0;
    if (dsd_csv_validate_p25_bandplan_file(chan, &v) != 0 || v.accepted != 0U || v.total != 2U) {
        DSD_FPRINTF(stderr, "bandplan validate accepted a channel map: accepted=%u total=%u\n", v.accepted, v.total);
        failed = 1;
    }
    if (dsd_csv_validate_p25_bandplan_file("dsd-neo-test-validate-missing-dir/missing.csv", &v) == 0) {
        DSD_FPRINTF(stderr, "bandplan validate accepted a missing file\n");
        failed = 1;
    }
    (void)remove(chan);
    (void)remove(plan);
    return failed;
}

static void
test_source_validation_example(void) {
    const char* path = "source-validate.csv";
    FILE* fp = dsd_fopen_private(path, "w");
    assert(fp);
    assert(fputs("id,name,tags\n1234567,Engine 21,Fire\n1234568,Ladder 4,Fire\n2000000-2000999,Dispatch consoles,Ops\n",
                 fp)
           >= 0);
    assert(fclose(fp) == 0);
    dsd_csv_validation v;
    assert(dsd_csv_validate_src_file(path, &v) == 0 && v.accepted == 3 && v.skipped == 0 && v.total == 3);
    assert(remove(path) == 0);
}

int
main(void) {
    test_source_validation_example();
    if (test_missing_file_fails() != 0) {
        return 1;
    }
    if (test_chan_rejects_a_key_list() != 0) {
        return 1;
    }
    if (test_chan_frequency_bounds() != 0) {
        return 1;
    }
    if (test_group_header_only() != 0) {
        return 1;
    }
    if (test_group_counts_mixed_rows() != 0) {
        return 1;
    }
    if (test_group_counts_pattern_rows() != 0) {
        return 1;
    }
    if (test_src_counts_policy_rows() != 0) {
        return 1;
    }
    if (test_chan_counts_mixed_rows() != 0) {
        return 1;
    }
    if (test_chan_counts_with_name_column() != 0) {
        return 1;
    }
    if (test_chan_empty_frequency_field_is_skipped() != 0) {
        return 1;
    }
    if (test_chan_counts_with_key_columns() != 0) {
        return 1;
    }
    if (test_chan_key_column_bad_path_fails() != 0) {
        return 1;
    }
    if (test_chan_direct_key_columns_validate() != 0) {
        return 1;
    }
    if (test_key_dec_counts_mixed_rows() != 0) {
        return 1;
    }
    if (test_key_hex_counts_mixed_rows() != 0) {
        return 1;
    }
    if (test_blank_lines_are_not_rows() != 0) {
        return 1;
    }
    if (test_key_rows_with_holes_are_skipped() != 0) {
        return 1;
    }
    if (test_chan_key_file_without_usable_row_fails() != 0) {
        return 1;
    }
    if (test_key_dec_bad_id_is_skipped() != 0) {
        return 1;
    }
    if (test_p25_bandplan_counts_mixed_rows() != 0) {
        return 1;
    }
    if (test_p25_bandplan_rejects_other_kinds() != 0) {
        return 1;
    }
    dsd_neo_log_set_tap(count_key_lines, NULL);
    if (test_live_key_import_reports_one_summary() != 0) {
        return 1;
    }
    if (test_chan_preview_prints_no_key_rows() != 0) {
        return 1;
    }
#if defined(DSD_TEST_FAULT_READS)
    if (test_p25_bandplan_read_error_reports_no_counts() != 0) {
        return 1;
    }
    if (test_live_key_import_read_error_changes_nothing() != 0) {
        return 1;
    }
#endif
    return 0;
}
