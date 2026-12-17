// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/scan_options.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/app_control/trunk_scan_document_internal.h"
#include "../test_support/test_env.h"
#include "../test_support/test_support.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/platform/file_compat.h"
#include "dsd-neo/platform/posix_compat.h"

/* --- Issue #521: per-target squelch --- */

typedef struct {
    size_t count;
    int squelch_set[4];
    int squelch_db[4];
    int squelch_mode[4];
    int squelch_margin[4];
} squelch_targets;

static void
collect_target(const dsd_app_scan_csv_target* target, void* context) {
    squelch_targets* seen = (squelch_targets*)context;
    if (seen->count < 4) {
        seen->squelch_set[seen->count] = target->squelch_db_set;
        seen->squelch_db[seen->count] = target->squelch_db;
        seen->squelch_mode[seen->count] = target->squelch_mode;
        seen->squelch_margin[seen->count] = target->squelch_margin_db;
    }
    seen->count++;
}

static void
write_targets(const char* path, const char* body) {
    FILE* fp = dsd_fopen_private(path, "w");
    assert(fp);
    fputs("id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n", fp);
    fputs(body, fp);
    fclose(fp);
}

/* Squelch is legal on every target type; the inspector a frontend previews through accepts the
 * same rows the engine does and reports each target's own value, and malformed, duplicate and
 * out-of-range values are refused with a diagnostic that names the row. */
static void
test_target_squelch(const char* path) {
    write_targets(path, "trunk,p25-trunk,851000000,,3000,,,--squelch-db -60\n"
                        "conv,dmr-conventional,461000000,,1500,1200,,--squelch-db=0\n"
                        "plain,nxdn48-conventional,461556250,,1500,1200,,\n"
                        "cc,nxdn-trunk,461037500,,3000,,,--squelch-db -100 --scan-max-visit-ms 5000\n");
    int count = 0;
    char err[256] = {0};
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) == 0);
    assert(count == 4 && err[0] == '\0');
    squelch_targets seen = {0};
    const dsd_app_scan_csv_callbacks callbacks = {collect_target, NULL, &seen, NULL};
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0);
    assert(seen.count == 4);
    assert(seen.squelch_set[0] && seen.squelch_db[0] == -60);
    assert(seen.squelch_set[1] && seen.squelch_db[1] == 0);
    assert(!seen.squelch_set[2]);
    assert(seen.squelch_set[3] && seen.squelch_db[3] == -100);

    const struct {
        const char* cell;
        const char* reason;
    } bad[] = {{"--squelch-db 5", "row 3: --squelch-db: expects whole dB from -120 to 0 (0 = off)"},
               {"--squelch-db=-121", "row 3: --squelch-db: expects whole dB from -120 to 0 (0 = off)"},
               {"--squelch-db -5.5", "row 3: --squelch-db: expects whole dB from -120 to 0 (0 = off)"},
               {"--squelch-db", "row 3: --squelch-db: requires a valid argument"},
               {"--squelch-db 0 --squelch-db -40", "row 3: --squelch-db: duplicate option"}};

    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char body[256];
        DSD_SNPRINTF(body, sizeof body,
                     "ok,p25-trunk,851000000,,3000,,,--squelch-db -60\nbad,p25-trunk,852000000,,3000,,,%s\n",
                     bad[i].cell);
        write_targets(path, body);
        assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) != 0);
        if (!strstr(err, bad[i].reason)) {
            DSD_FPRINTF(stderr, "want '%s', got '%s'\n", bad[i].reason, err);
            assert(0);
        }
        assert(count == 0);
    }

    /* Issue #518 follow-up: an nfm-conventional target's own noise squelch and an am-conventional one's auto
       squelch preview with their modes; an am-conventional target refuses the noise squelch. */
    write_targets(path, "fire,nfm-conventional,154430000,,1500,1200,,--squelch noise+9\n"
                        "tower,am-conventional,118300000,,1500,1200,,--squelch auto+6\n");
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) == 0 && count == 2);
    squelch_targets dynamic = {0};
    const dsd_app_scan_csv_callbacks dynamic_callbacks = {collect_target, NULL, &dynamic, NULL};
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &dynamic_callbacks, err, sizeof err) == 0);
    assert(dynamic.count == 2 && dynamic.squelch_set[0] && dynamic.squelch_mode[0] == DSD_SQUELCH_MODE_NOISE
           && dynamic.squelch_margin[0] == 9);
    assert(dynamic.squelch_mode[1] == DSD_SQUELCH_MODE_AUTO && dynamic.squelch_margin[1] == 6);
    assert(seen.squelch_mode[0] == DSD_SQUELCH_MODE_LEVEL && seen.squelch_margin[0] == 0);
    write_targets(path, "tower,am-conventional,118300000,,1500,1200,,--squelch noise\n");
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) != 0);
    assert(strstr(err, "row 2: --squelch: expects") != NULL && count == 0);
}

/* --- Issue #1037 B4: a target's key profile reference --- */

/* A target's --key-profile-ref is the one reference grammar in either form: the validator and the companion inspector
   a frontend previews and imports with both refuse one outside it, by row, never by value; a valid one passes both. */
static void
test_target_key_profile_ref(const char* path) {
    int count = 0;
    char err[256] = {0};
    const dsd_app_scan_csv_callbacks callbacks = {NULL, NULL, NULL, NULL};
    write_targets(path, "ok,dmr-conventional,461000000,,1500,1200,,--key-profile-ref=site-A_1\n");
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) == 0 && count == 1);
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0);

    static const char* const bad[] = {"--key-profile-ref=-SENTINEL", "--key-profile-ref=--print-config",
                                      "--key-profile-ref 'SENTINEL ref'"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char body[256];
        DSD_SNPRINTF(body, sizeof body,
                     "ok,dmr-conventional,461000000,,1500,1200,,\nbad,dmr-conventional,462000000,,1500,1200,,%s\n",
                     bad[i]);
        write_targets(path, body);
        DSD_MEMSET(err, 0, sizeof err);
        assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) != 0 && count == 0);
        if (!strstr(err, "row 3: --key-profile-ref: expects 1 to 63 letters, digits, '_' or '-', not starting with '-'")
            || strstr(err, "SENTINEL")) {
            DSD_FPRINTF(stderr, "ref '%s': validator said '%s'\n", bad[i], err);
            assert(0);
        }
        DSD_MEMSET(err, 0, sizeof err);
        if (dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0
            || !strstr(err,
                       "row 3: --key-profile-ref: expects 1 to 63 letters, digits, '_' or '-', not starting with '-'")
            || strstr(err, "SENTINEL")) {
            DSD_FPRINTF(stderr, "ref '%s': inspector said '%s'\n", bad[i], err);
            assert(0);
        }
    }
}

/* --- Issue #526: nfm-conventional targets --- */

typedef struct {
    size_t count;
    char type[4][24];
    char modulation[4][8];
    int bandwidth_hz[4];
    int tone_filter[4];
    char tone_list[4][96];
} nfm_targets;

static void
collect_nfm_target(const dsd_app_scan_csv_target* target, void* context) {
    nfm_targets* seen = (nfm_targets*)context;
    if (seen->count < 4) {
        DSD_SNPRINTF(seen->type[seen->count], sizeof seen->type[seen->count], "%s", target->type);
        DSD_SNPRINTF(seen->modulation[seen->count], sizeof seen->modulation[seen->count], "%s", target->modulation);
        seen->bandwidth_hz[seen->count] = target->bandwidth_hz;
        seen->tone_filter[seen->count] = target->tone_filter;
        DSD_SNPRINTF(seen->tone_list[seen->count], sizeof seen->tone_list[seen->count], "%s", target->tone_list);
    }
    seen->count++;
}

/* A list mixing nfm-conventional and digital targets validates through the facade a frontend
 * previews with, and each row reports its canonical type and its own channel width; the facade
 * refuses what the engine refuses, with the same row diagnostic. */
static void
test_nfm_targets(const char* path) {
    write_targets(path, "fire,nfm-conventional,154430000,,1500,2000,,--nfm-bandwidth-hz 12500 --squelch-db -60\n"
                        "dmr,dmr-conventional,461000000,,1500,1200,,\n"
                        "ops,nfm-conventional,155475000,,1500,2000,,\n");
    int count = 0;
    char err[256] = {0};
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) == 0);
    assert(count == 3 && err[0] == '\0');
    nfm_targets seen = {0};
    const dsd_app_scan_csv_callbacks callbacks = {collect_nfm_target, NULL, &seen, NULL};
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0);
    assert(seen.count == 3);
    assert(strcmp(seen.type[0], "nfm-conventional") == 0 && seen.bandwidth_hz[0] == 12500);
    assert(strcmp(seen.modulation[0], "") == 0);
    assert(strcmp(seen.type[1], "dmr-conventional") == 0 && seen.bandwidth_hz[1] == -1);
    assert(strcmp(seen.type[2], "nfm-conventional") == 0 && seen.bandwidth_hz[2] == -1);

    write_targets(path, "fire,nfm-trunk,154430000,,1500,2000,,\n");
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) != 0);
    assert(strstr(err, "row 2: analog targets are conventional only (use nfm-conventional)") && count == 0);
    write_targets(path, "fire,nfm-conventional,154430000,,1500,2000,,--strict-crc\n");
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) != 0);
    assert(strstr(err, "row 2: --strict-crc: not supported for this mode/target"));
}

/* A list mixing am-conventional, nfm-conventional and digital targets validates through the same facade, and the
 * preview reports each canonical type with its own width, spelled for its kind; the engine gives the row diagnostics.
 */
static void
test_am_targets(const char* path) {
    write_targets(path, "tower,am-conventional,118300000,,1500,2000,,--am-bandwidth-hz 8333 --squelch-db -55\n"
                        "fire,nfm-conventional,154430000,,1500,2000,,--nfm-bandwidth-hz 12500\n"
                        "dmr,dmr-conventional,461000000,,1500,1200,,\n"
                        "guard,am-conventional,121500000,,1500,2000,,\n");
    int count = 0;
    char err[256] = {0};
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) == 0);
    assert(count == 4 && err[0] == '\0');
    nfm_targets seen = {0};
    const dsd_app_scan_csv_callbacks callbacks = {collect_nfm_target, NULL, &seen, NULL};
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0);
    assert(seen.count == 4);
    assert(strcmp(seen.type[0], "am-conventional") == 0 && seen.bandwidth_hz[0] == 8333);
    assert(strcmp(seen.modulation[0], "") == 0);
    assert(strcmp(seen.type[1], "nfm-conventional") == 0 && seen.bandwidth_hz[1] == 12500);
    assert(strcmp(seen.type[2], "dmr-conventional") == 0 && seen.bandwidth_hz[2] == -1);
    assert(strcmp(seen.type[3], "am-conventional") == 0 && seen.bandwidth_hz[3] == -1);

    const struct {
        const char* row;
        const char* reason;
    } bad[] = {
        {"a,am-trunk,118300000,,,,,\n", "row 2: analog targets are conventional only (use am-conventional)"},
        {"a,am,118300000,,,,,\n", "row 2 has invalid target type 'am' (use am-conventional)"},
        {"a,AM-conventional,118300000,,,,,\n", "row 2 has invalid target type 'AM-conventional'; expected"},
        {"a,am-conventional,118300000,,,,,--nfm-bandwidth-hz 12500\n",
         "row 2: --nfm-bandwidth-hz: not supported for this mode/target"},
        {"a,am-conventional,118300000,,,,,--scan-voice-only\n",
         "row 2: --scan-voice-only: not supported for this mode/target"},
        {"a,dmr-conventional,461000000,,,,,--am-bandwidth-hz 8333\n", "row 2: --am-bandwidth-hz: needs mode am"},
    };

    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        write_targets(path, bad[i].row);
        assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) != 0);
        if (!strstr(err, bad[i].reason)) {
            DSD_FPRINTF(stderr, "want '%s', got '%s'\n", bad[i].reason, err);
            assert(0);
        }
        assert(count == 0);
    }
}

/* --- Issue #527: tone lists on nfm-conventional targets --- */

static void
write_targets_with_header(const char* path, const char* header, const char* body) {
    FILE* fp = dsd_fopen_private(path, "w");
    assert(fp);
    fputs(header, fp);
    fputs(body, fp);
    fclose(fp);
}

/* --- Issue #890: the simplex digital target types --- */

static const char k_every_type[] =
    "expected p25-trunk, p25-conventional, dmr-trunk, dmr-conventional, nxdn-trunk, nxdn-conventional, "
    "nxdn48-conventional, nxdn48-trunk, nfm-conventional, am-conventional, ysf-conventional, dstar-conventional, "
    "dpmr-conventional, m17-conventional or tetra-dmo-conventional";

/* The simplex types validate through the facade a frontend previews with, and the preview names each by the parser's
 * own spelling with its modulation; an unknown type, however long the cell, is refused with every accepted spelling,
 * alone and as a named list among several. */
static void
test_simplex_targets(const char* path) {
    static const char k_header[] = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,modulation\n";
    write_targets_with_header(path, k_header,
                              "ysf,ysf-conventional,145500000,,1500,1200,,auto\n"
                              "dst,dstar-conventional,145670000,,1500,1200,,\n"
                              "dpm,dpmr-conventional,446006250,,1500,1200,,\n"
                              "dmo,tetra-dmo-conventional,425000000,,1500,1200,,\n");
    int count = 0;
    char err[DSD_TRUNK_SCAN_ERROR_MAX] = {0};
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) == 0);
    assert(count == 4 && err[0] == '\0');
    nfm_targets seen = {0};
    const dsd_app_scan_csv_callbacks callbacks = {collect_nfm_target, NULL, &seen, NULL};
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0);
    assert(seen.count == 4);
    assert(strcmp(seen.type[0], "ysf-conventional") == 0 && strcmp(seen.modulation[0], "auto") == 0);
    assert(strcmp(seen.type[1], "dstar-conventional") == 0 && strcmp(seen.modulation[1], "") == 0);
    assert(strcmp(seen.type[2], "dpmr-conventional") == 0);
    assert(strcmp(seen.type[3], "tetra-dmo-conventional") == 0);

    write_targets_with_header(path, k_header, "m17,m17-conventional,145500000,,1500,1200,,gfsk\n");
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) != 0);
    assert(strstr(err, "row 2 has modulation 'gfsk'; m17-conventional targets take only auto or an empty cell"));

    char cell[301];
    DSD_MEMSET(cell, 'q', sizeof cell - 1U);
    cell[sizeof cell - 1U] = '\0';
    char body[512];
    DSD_SNPRINTF(body, sizeof body, "bad,%s,145500000,,1500,1200,,\n", cell);
    write_targets_with_header(path, k_header, body);
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) != 0);
    if (!strstr(err, k_every_type)) {
        DSD_FPRINTF(stderr, "validator: '%s'\n", err);
        assert(0);
    }
    const char* paths[] = {path};
    const char* names[] = {"simplex"};
    DSD_MEMSET(err, 0, sizeof err);
    assert(dsd_app_trunk_scan_validate_target_lists(paths, names, 1, &count, err, sizeof err) != 0);
    if (strncmp(err, "simplex: row 2", strlen("simplex: row 2")) != 0 || !strstr(err, k_every_type)) {
        DSD_FPRINTF(stderr, "list validator: '%s'\n", err);
        assert(0);
    }
}

/* A target's tone list validates through the facade a frontend previews with; a list the parser refuses is refused by
 * entry number without echoing it; and an unquoted list written with commas, which the splitter cuts at the first, is
 * refused with the hint -- not imported short when the rest falls past the header, nor blamed on the column the rest
 * lands in. A quoted cell reaches the parser whole, which refuses the comma itself; an RTL gain after the cell is its
 * own column's. */
static void
test_nfm_target_tone_lists(const char* path) {
    int count = 0;
    char err[256] = {0};
    write_targets(path, "fire,nfm-conventional,154430000,,1500,2000,,--tone-allow 100.0/D023N --squelch-db -60\n"
                        "works,nfm-conventional,155475000,,1500,2000,,--tone-block=67/d047i\n"
                        "shared,nfm-conventional,155520000,,1500,2000,,--no-tone-filter\n"
                        "tower,am-conventional,118300000,,1500,2000,,--am-bandwidth-hz 8333\n");
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) == 0);
    assert(count == 4 && err[0] == '\0');
    /* The target preview names each nfm target's own policy with its list as displayed, and nothing for a target that
     * runs the configured policy, an am target's included. */
    nfm_targets seen = {0};
    const dsd_app_scan_csv_callbacks callbacks = {collect_nfm_target, NULL, &seen, NULL};
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0 && seen.count == 4);
    assert(seen.tone_filter[0] == DSD_TONE_FILTER_ALLOW && strcmp(seen.tone_list[0], "100.0 Hz/D023N") == 0);
    assert(seen.tone_filter[1] == DSD_TONE_FILTER_BLOCK && strcmp(seen.tone_list[1], "67.0 Hz/D047I") == 0);
    assert(seen.tone_filter[2] == DSD_TONE_FILTER_OFF && seen.tone_list[2][0] == '\0');
    assert(seen.tone_filter[3] == -1 && seen.tone_list[3][0] == '\0');
    write_targets_with_header(path, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options,rtl_gain\n",
                              "fire,nfm-conventional,154430000,,1500,2000,,--tone-allow 100.0,30\n");
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) == 0 && count == 1);

    const struct {
        const char* header;
        const char* row;
        const char* reason;
    } bad[] = {
        {NULL, "fire,nfm-conventional,154430000,,1500,2000,,--tone-allow 100.0,67.0\n",
         "row 2: --tone-allow: use / between entries, not commas"},
        {"id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options,p25_bandplan_csv\n",
         "fire,nfm-conventional,154430000,,1500,2000,,--tone-block 100.0,67.0/D023N\n",
         "row 2: --tone-block: use / between entries, not commas"},
        /* The list's rest and the cell's next option, cut off by the same comma into the band-plan column. */
        {"id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options,p25_bandplan_csv\n",
         "fire,nfm-conventional,154430000,,1500,2000,,--tone-block 100.0,67.0 --squelch-db -60\n",
         "row 2: --tone-block: use / between entries, not commas"},
        {NULL, "fire,nfm-conventional,154430000,,1500,2000,,\"--tone-allow 100.0,67.0\"\n",
         "row 2: --tone-allow: use / between entries, not commas"},
        {NULL, "fire,nfm-conventional,154430000,,1500,2000,,--tone-allow 67.0/161.0\n",
         "row 2: --tone-allow: entry 2 is not a standard CTCSS tone or DCS code"},
        {NULL, "dmr,dmr-conventional,461000000,,1500,1200,,--tone-allow 100.0\n",
         "row 2: --tone-allow: needs mode nfm"},
        /* The AM monitor hears no CTCSS or DCS: an am-conventional target refuses the policy. */
        {NULL, "tower,am-conventional,118300000,,1500,2000,,--tone-block 100.0\n",
         "row 2: --tone-block: not supported for this mode/target"},
        {NULL, "tower,am-conventional,118300000,,1500,2000,,--no-tone-filter --squelch-db -55\n",
         "row 2: --no-tone-filter: not supported for this mode/target"},
    };

    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (bad[i].header) {
            write_targets_with_header(path, bad[i].header, bad[i].row);
        } else {
            write_targets(path, bad[i].row);
        }
        assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) != 0);
        if (!strstr(err, bad[i].reason) || strstr(err, "161.0") || strstr(err, "p25_bandplan")) {
            DSD_FPRINTF(stderr, "want '%s', got '%s'\n", bad[i].reason, err);
            assert(0);
        }
        assert(count == 0);
    }
}

/* Every shipped trunk-scan example parses through the engine's own loader with no diagnostic, so
 * the documented option spellings cannot drift from the parser. */
static void
test_trunk_scan_examples_validate(void) {
    static const char* const examples[] = {"trunk_scan_targets.csv"};
    for (size_t i = 0; i < sizeof examples / sizeof examples[0]; i++) {
        char path[1024];
        DSD_SNPRINTF(path, sizeof path, "%s/%s", DSD_NEO_TEST_EXAMPLES_DIR, examples[i]);
        int count = 0;
        char err[256] = {0};
        if (dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) != 0 || count <= 0) {
            DSD_FPRINTF(stderr, "%s: %s\n", examples[i], err);
            assert(0);
        }
        assert(err[0] == '\0');
    }
}

/* --- One validation call checks each referenced file once --- */

static void
write_file_in(const char* dir, const char* name, const char* body) {
    char path[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(path, sizeof path, "%s/%s", dir, name);
    FILE* fp = dsd_fopen_private(path, "w");
    assert(fp);
    fputs(body, fp);
    fclose(fp);
}

/* @p rows targets rows, each naming @p map (and, at @p odd_row when nonzero, @p odd_map instead). */
static void
write_bundle_targets(const char* dir, int rows, const char* map, int odd_row, const char* odd_map) {
    char body[4096] = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n";
    for (int i = 1; i <= rows; i++) {
        char row[128];
        DSD_SNPRINTF(row, sizeof row, "t%d,p25-trunk,%d,%s,250,,\n", i, 851000000 + 12500 * i,
                     i == odd_row ? odd_map : map);
        const size_t used = strlen(body);
        DSD_SNPRINTF(body + used, sizeof body - used, "%s", row);
    }
    write_file_in(dir, "targets.csv", body);
}

/* Many rows naming one channel map inspect it, and dry-run it and its shared key list, once; the result and the error
 * a later bad row reports are what they were when every row checked them again. */
static void
test_bundle_checks_each_file_once(void) {
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "trunk-scan-bundle-"));
    write_file_in(dir, "keys.csv", "id,value\n01,ABCDEF0123\n");
    write_file_in(dir, "map.csv",
                  "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n"
                  "2,851025000,p25,keys.csv\n");
    write_file_in(dir, "badmap.csv", "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,gone.csv\n");
    char targets[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(targets, sizeof targets, "%s/targets.csv", dir);

    write_bundle_targets(dir, 12, "map.csv", 0, NULL);
    int count = 0;
    char err[256] = {0};
    dsd_app_trunk_scan_test_reset_counts();
    assert(dsd_app_trunk_scan_validate_bundle(targets, &count, NULL, err, sizeof err) == 0);
    assert(count == 12 && err[0] == '\0');
    /* Twelve rows, one map and one key list it names on two rows: each inspected or dry-run once (36 dry runs and 12
     * inspections when every row checked them again). */
    assert(dsd_app_trunk_scan_test_channel_inspections() == 1);
    assert(dsd_app_trunk_scan_test_file_validations() == 2);

    /* The first bad row reports what it did when every row was checked on its own. */
    write_bundle_targets(dir, 12, "map.csv", 9, "missing.csv");
    assert(dsd_app_trunk_scan_validate_bundle(targets, &count, NULL, err, sizeof err) != 0 && count == 0);
    assert(strcmp(err, "row 10 chan_csv: Cannot open CSV. Select an existing imported file.") == 0);
    write_bundle_targets(dir, 12, "map.csv", 9, "badmap.csv");
    assert(dsd_app_trunk_scan_validate_bundle(targets, &count, NULL, err, sizeof err) != 0 && count == 0);
    assert(strcmp(err, "row 10 chan_csv: channel row 2 keys_hex_csv companion is missing, unreadable or invalid") == 0);

    const char* const files[] = {"keys.csv", "map.csv", "badmap.csv", "targets.csv", NULL};
    assert(dsd_test_remove_temp_dir(dir, files) == 0);
}

/* --- Issue #1037 S6: a key companion with rows none of which loads --- */

/* A target's dec or hex key companion whose data rows are all refused fails the bundle, as the target's key load would;
 * a header-only one passes, and so does a file with one usable row. */
static void
test_key_companion_without_usable_row(void) {
    static const struct {
        const char* column;
        const char* keys;
        int ok;
    } cases[] = {
        {"keys_hex_csv", "id,value\n1A,,1111222233334444\n1B,AA,,BB\n", 0},
        {"keys_dec_csv", "id,value\n5,,70\n", 0},
        {"keys_hex_csv", "id,value\n", 1},
        {"keys_dec_csv", "id,value\n5,,70\n6,80\n", 1},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char dir[DSD_TEST_PATH_MAX];
        assert(dsd_test_mkdtemp(dir, sizeof dir, "trunk-scan-keys-"));
        write_file_in(dir, "keys.csv", cases[i].keys);
        char body[512];
        DSD_SNPRINTF(body, sizeof body,
                     "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,%s\n"
                     "Mall,dmr-conventional,464125000,,500,,,keys.csv\n",
                     cases[i].column);
        write_file_in(dir, "targets.csv", body);
        char path[DSD_TEST_PATH_MAX];
        DSD_SNPRINTF(path, sizeof path, "%s/targets.csv", dir);
        int count = 0;
        char err[256] = {0};
        const int rc = dsd_app_trunk_scan_validate_bundle(path, &count, NULL, err, sizeof err);
        if (cases[i].ok) {
            assert(rc == 0 && count == 1);
        } else {
            assert(rc != 0 && count == 0 && strstr(err, cases[i].column) != NULL);
        }
        const char* const files[] = {"keys.csv", "targets.csv", NULL};
        assert(dsd_test_remove_temp_dir(dir, files) == 0);
    }
}

/* The companion a bundle admits is the file the engine loads: relative to the document as expanded (`${NAME}`), never to
 * the working directory, which the unexpanded text would name. Each case puts a good key file on one side and a refused
 * one on the other. */
static void
test_key_companion_beside_the_expanded_document(void) {
    static const char k_var[] = "DSD_NEO_TEST_SCAN_DOC";
    static const char k_good[] = "id,value\n6,80\n";
    static const char k_refused[] = "id,value\n5,,70\n";
    assert(getenv(k_var) == NULL);
    char outer[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(outer, sizeof outer, "trunk-scan-env-"));
    char nested[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(nested, sizeof nested, "%s/nested", outer);
    assert(dsd_mkdir(nested, 0700) == 0);
    write_file_in(nested, "targets.csv",
                  "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_dec_csv\n"
                  "Mall,dmr-conventional,464125000,,500,,,keys.csv\n");
    char document[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(document, sizeof document, "%s/targets.csv", nested);
    assert(dsd_test_setenv(k_var, document, 1) == 0);
    dsd_test_temp_cwd cwd;
    assert(dsd_test_temp_cwd_enter(&cwd, "trunk-scan-env-cwd-") == 0);

    /* The engine reads the document's companion beside it. */
    dsd_trunk_scan_target_list list;
    DSD_MEMSET(&list, 0, sizeof list);
    char err[256] = {0};
    char want[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(want, sizeof want, "%s/keys.csv", nested);
    assert(dsd_trunk_scan_load_targets_csv("${DSD_NEO_TEST_SCAN_DOC}", NULL, &list, err, sizeof err) == 0);
    assert(list.count == 1U && strcmp(list.targets[0].keys_dec_csv, want) == 0);
    dsd_trunk_scan_target_list_reset(&list);

    for (int beside_good = 0; beside_good < 2; beside_good++) {
        write_file_in(nested, "keys.csv", beside_good ? k_good : k_refused);
        write_file_in(cwd.dir, "keys.csv", beside_good ? k_refused : k_good);
        int count = 0;
        err[0] = '\0';
        const int rc = dsd_app_trunk_scan_validate_bundle("${DSD_NEO_TEST_SCAN_DOC}", &count, NULL, err, sizeof err);
        if (beside_good) {
            assert(rc == 0 && count == 1);
        } else {
            assert(rc != 0 && count == 0 && strstr(err, "keys_dec_csv") != NULL);
        }
    }

    assert(remove("keys.csv") == 0);
    assert(dsd_test_temp_cwd_leave(&cwd) == 0);
    assert(dsd_test_unsetenv(k_var) == 0);
    const char* const nested_files[] = {"keys.csv", "targets.csv", NULL};
    assert(dsd_test_remove_temp_dir(nested, nested_files) == 0);
    const char* const none[] = {NULL};
    assert(dsd_test_remove_temp_dir(outer, none) == 0);
}

/* A target CSV line ends at its first CR, as the engine reads it: a key column the header names before an embedded CR
 * is a key column, and a key path before one in a row is the path, so the bundle admits the companion the engine loads
 * and refuses the one it refuses. */
static void
test_key_companion_before_an_embedded_cr(void) {
    static const struct {
        const char* header_tail;
        const char* row_tail;
        const char* keys;
        int ok;
    } cases[] = {
        {",keys_dec_csv\rNote", "keys.csv", "id,value\n5,,70\n", 0},
        {",keys_dec_csv\rNote", "keys.csv", "id,value\n6,80\n", 1},
        {",keys_dec_csv", "keys.csv\rspare", "id,value\n6,80\n", 1},
        {",keys_dec_csv", "keys.csv\rspare", "id,value\n5,,70\n", 0},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char dir[DSD_TEST_PATH_MAX];
        assert(dsd_test_mkdtemp(dir, sizeof dir, "trunk-scan-cr-"));
        write_file_in(dir, "keys.csv", cases[i].keys);
        char body[512];
        DSD_SNPRINTF(body, sizeof body,
                     "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes%s\n"
                     "Mall,dmr-conventional,464125000,,500,,,%s\n",
                     cases[i].header_tail, cases[i].row_tail);
        write_file_in(dir, "targets.csv", body);
        char path[DSD_TEST_PATH_MAX];
        DSD_SNPRINTF(path, sizeof path, "%s/targets.csv", dir);

        /* What the engine reads: the key column, naming keys.csv beside the list. */
        dsd_trunk_scan_target_list list;
        DSD_MEMSET(&list, 0, sizeof list);
        char err[256] = {0};
        char want[DSD_TEST_PATH_MAX];
        DSD_SNPRINTF(want, sizeof want, "%s/keys.csv", dir);
        assert(dsd_trunk_scan_load_targets_csv(path, NULL, &list, err, sizeof err) == 0);
        assert(list.count == 1U && strcmp(list.targets[0].keys_dec_csv, want) == 0);
        dsd_trunk_scan_target_list_reset(&list);

        int count = 0;
        const int rc = dsd_app_trunk_scan_validate_bundle(path, &count, NULL, err, sizeof err);
        if (cases[i].ok) {
            assert(rc == 0 && count == 1);
        } else {
            assert(rc != 0 && count == 0 && strstr(err, "keys_dec_csv") != NULL);
        }
        const char* const files[] = {"keys.csv", "targets.csv", NULL};
        assert(dsd_test_remove_temp_dir(dir, files) == 0);
    }
}

/* --- Issue #637: options cells a spreadsheet quoted --- */

typedef struct {
    size_t count;
    char path[4][64];
} csv_references;

static void
collect_reference(const dsd_app_scan_csv_reference* reference, void* context) {
    csv_references* seen = (csv_references*)context;
    if (seen->count < 4) {
        DSD_SNPRINTF(seen->path[seen->count], sizeof seen->path[seen->count], "%s", reference->path);
    }
    seen->count++;
}

static void
read_file_in(const char* dir, const char* name, char* out, size_t size) {
    char path[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(path, sizeof path, "%s/%s", dir, name);
    FILE* fp = dsd_fopen_private(path, "rb");
    assert(fp);
    const size_t n = fread(out, 1, size - 1, fp);
    out[n] = '\0';
    fclose(fp);
}

/* Inspect @p name in @p dir (a channel map when @p channel_map), expect its one companion @p before, rewrite it to
   keys.csv as @p rewritten, and expect the rewritten file to name keys.csv in place of it and to hold @p cell. */
static void
check_quoted_rewrite(const char* dir, const char* name, int channel_map, const char* before, const char* rewritten,
                     const char* cell) {
    char path[DSD_TEST_PATH_MAX];
    char destination[DSD_TEST_PATH_MAX];
    char err[256] = {0};
    DSD_SNPRINTF(path, sizeof path, "%s/%s", dir, name);
    DSD_SNPRINTF(destination, sizeof destination, "%s/%s", dir, rewritten);
    csv_references seen = {0};
    const dsd_app_scan_csv_callbacks callbacks = {NULL, collect_reference, &seen, NULL};
    assert(dsd_app_scan_csv_inspect(path, NULL, channel_map, &callbacks, err, sizeof err) == 0);
    assert(seen.count == 1 && strcmp(seen.path[0], before) == 0);
    const dsd_app_scan_csv_replacement replacement = {0, "keys.csv"};
    assert(dsd_app_scan_csv_rewrite(path, NULL, channel_map, destination, &replacement, 1, err, sizeof err) == 0);
    char text[1024];
    read_file_in(dir, rewritten, text, sizeof text);
    if (!strstr(text, cell)) {
        DSD_FPRINTF(stderr, "rewritten %s:\n%s\nwant cell %s\n", name, text, cell);
        assert(0);
    }
    seen.count = 0;
    assert(dsd_app_scan_csv_inspect(destination, NULL, channel_map, &callbacks, err, sizeof err) == 0);
    assert(seen.count == 1 && strcmp(seen.path[0], "keys.csv") == 0);
}

/* A spreadsheet saves an options cell that holds a double quote wrapped in double quotes, each quote inside doubled.
 * Both loaders take it, the preview and the companion inspector read it as the loaders do, and a companion rewrite
 * leaves a cell both loaders still take, naming the new file. */
static void
test_quoted_options_cells(void) {
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "trunk-scan-quoted-"));
    write_file_in(dir, "old keys.csv", "id,value\n01,ABCDEF0123\n");
    write_file_in(dir, "keys.csv", "id,value\n01,ABCDEF0123\n");
    write_file_in(dir, "targets.csv",
                  "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                  "Mall,dmr-conventional,464125000,,500,,,\"--dcc-name \"\"7=St Mary's\"\" -K \"\"old keys.csv\"\"\"\n"
                  "20R Local,nfm-conventional,462675000,,500,500,,"
                  "\"--tone-allow 97.4/141.3 --tone-name \"\"141.3=20R Traveler\"\"\"\n");
    write_file_in(dir, "map.csv",
                  "channel,frequency,name,mode,options\n"
                  "1,464125000,Mall,dmr,\"--dcc-name \"\"7=St Mary's\"\" -K \"\"old keys.csv\"\"\"\n");
    char path[DSD_TEST_PATH_MAX];
    int count = 0;
    char err[256] = {0};
    DSD_SNPRINTF(path, sizeof path, "%s/targets.csv", dir);
    assert(dsd_app_trunk_scan_validate_bundle(path, &count, NULL, err, sizeof err) == 0 && count == 2);
    DSD_SNPRINTF(path, sizeof path, "%s/map.csv", dir);
    dsd_csv_validation stats = {0};
    assert(dsd_csv_validate_chan_file(path, &stats) == 0 && stats.accepted == 1 && stats.skipped == 0);

    check_quoted_rewrite(dir, "targets.csv", 0, "old keys.csv", "targets2.csv",
                         "\"--dcc-name \"\"7=St Mary's\"\" -K keys.csv\"");
    check_quoted_rewrite(dir, "map.csv", 1, "old keys.csv", "map2.csv",
                         "\"--dcc-name \"\"7=St Mary's\"\" -K keys.csv\"");
    DSD_SNPRINTF(path, sizeof path, "%s/targets2.csv", dir);
    assert(dsd_app_trunk_scan_validate_bundle(path, &count, NULL, err, sizeof err) == 0 && count == 2);
    DSD_SNPRINTF(path, sizeof path, "%s/map2.csv", dir);
    DSD_MEMSET(&stats, 0, sizeof stats);
    assert(dsd_csv_validate_chan_file(path, &stats) == 0 && stats.accepted == 1 && stats.skipped == 0);

    const char* const files[] = {"old keys.csv", "keys.csv", "targets.csv", "map.csv",
                                 "targets2.csv", "map2.csv", NULL};
    assert(dsd_test_remove_temp_dir(dir, files) == 0);
}

/* --- Issue #1111: references as the loaders read them --- */

/* A target row with an options cell takes its key files through the options merge, where a key cell of white space is
 * no key file (profile_text_present()): the inspector names none for it. Without options the loader reads the cell as
 * a file name, and so does the inspector. */
static void
test_blank_key_cells_beside_options(void) {
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "trunk-scan-blank-"));
    char path[DSD_TEST_PATH_MAX];
    char err[256] = {0};
    DSD_SNPRINTF(path, sizeof path, "%s/targets.csv", dir);
    static const char header[] =
        "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options,keys_hex_csv,keys_dec_csv\n";
    csv_references seen = {0};
    const dsd_app_scan_csv_callbacks callbacks = {NULL, collect_reference, &seen, NULL};

    write_targets_with_header(path, header, "conv,dmr-conventional,461000000,,1500,1200,,-F,\"   \",\" \t \"\n");
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0);
    assert(seen.count == 0);

    seen.count = 0;
    write_targets_with_header(path, header, "conv,dmr-conventional,461000000,,1500,1200,,,\"   \",\n");
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0);
    assert(seen.count == 1 && strcmp(seen.path[0], "   ") == 0);

    seen.count = 0;
    write_targets_with_header(path, header, "conv,dmr-conventional,461000000,,1500,1200,,-F,keys.csv,\n");
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0);
    assert(seen.count == 1 && strcmp(seen.path[0], "keys.csv") == 0);

    const char* const files[] = {"targets.csv", NULL};
    assert(dsd_test_remove_temp_dir(dir, files) == 0);
}

typedef struct {
    size_t count;
    char field[8][32];
    size_t capacity[8];
} sized_references;

static void
collect_sized_reference(const dsd_app_scan_csv_reference* reference, void* context) {
    sized_references* seen = (sized_references*)context;
    if (seen->count < 8) {
        DSD_SNPRINTF(seen->field[seen->count], sizeof seen->field[seen->count], "%s", reference->field);
        seen->capacity[seen->count] = reference->path_capacity;
    }
    seen->count++;
}

/* Each reference carries the size of the loader's field its resolved path must fit: a target row's own files and its
 * -K/-k land in the target's 1024-byte fields, -G in the 1024-byte group field everywhere, the rest in 2048. */
static void
test_reference_path_capacity(void) {
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "trunk-scan-capacity-"));
    char path[DSD_TEST_PATH_MAX];
    char err[256] = {0};
    DSD_SNPRINTF(path, sizeof path, "%s/targets.csv", dir);
    write_targets_with_header(
        path, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options,p25_bandplan_csv\n",
        "trunk,p25-trunk,851000000,map.csv,1500,,,,band.csv\n"
        "conv,dmr-conventional,461000000,,1500,1200,,-K k.csv -G g.csv --dmr-tg-key-csv d.csv,\n");
    sized_references seen = {0};
    const dsd_app_scan_csv_callbacks callbacks = {NULL, collect_sized_reference, &seen, NULL};
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0);
    const dsd_trunk_scan_target target = {0};
    const dsd_scan_options options = {0};
    assert(seen.count == 5);
    assert(strcmp(seen.field[0], "chan_csv") == 0 && seen.capacity[0] == sizeof target.chan_csv);
    assert(strcmp(seen.field[1], "p25_bandplan_csv") == 0 && seen.capacity[1] == sizeof target.p25_bandplan_csv);
    assert(strcmp(seen.field[2], "-K") == 0 && seen.capacity[2] == sizeof target.keys_hex_csv);
    assert(strcmp(seen.field[3], "-G") == 0 && seen.capacity[3] == sizeof options.values.group_file);
    assert(strcmp(seen.field[4], "--dmr-tg-key-csv") == 0 && seen.capacity[4] == sizeof options.values.dmr_map_file);
    assert(seen.capacity[0] == 1024U && seen.capacity[3] == 1024U && seen.capacity[4] == 2048U);

    DSD_SNPRINTF(path, sizeof path, "%s/map.csv", dir);
    FILE* fp = dsd_fopen_private(path, "w");
    assert(fp);
    fputs("channel,frequency,mode,keys_dec_csv,options\n1,461000000,dmr,,-K k.csv -G g.csv --dmr-tg-key-csv d.csv\n"
          "2,461100000,dmr,k.csv,\n",
          fp);
    fclose(fp);
    seen.count = 0;
    assert(dsd_app_scan_csv_inspect(path, NULL, 1, &callbacks, err, sizeof err) == 0);
    assert(seen.count == 4);
    assert(strcmp(seen.field[0], "-K") == 0 && seen.capacity[0] == sizeof options.hex_file);
    assert(strcmp(seen.field[1], "-G") == 0 && seen.capacity[1] == sizeof options.values.group_file);
    assert(strcmp(seen.field[2], "--dmr-tg-key-csv") == 0 && seen.capacity[2] == sizeof options.values.dmr_map_file);
    assert(strcmp(seen.field[3], "keys_dec_csv") == 0 && seen.capacity[3] == sizeof options.dec_file);
    assert(seen.capacity[0] == 2048U && seen.capacity[3] == 2048U);

    const char* const files[] = {"targets.csv", "map.csv", NULL};
    assert(dsd_test_remove_temp_dir(dir, files) == 0);
}

/* --- Issue #697: a target file a spreadsheet saved as "CSV UTF-8" --- */

/* A UTF-8 byte order mark before the header: the bundle check takes the file, the companion inspector finds the key
 * file its column names, and a companion rewrite keeps the mark and leaves a file the bundle check still takes. */
static void
test_bom_target_file_bundle(void) {
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "trunk-scan-bom-"));
    write_file_in(dir, "old keys.csv", "id,value\n01,ABCDEF0123\n");
    write_file_in(dir, "keys.csv", "id,value\n01,ABCDEF0123\n");
    write_file_in(dir, "targets.csv",
                  "\xEF\xBB\xBF"
                  "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv\n"
                  "Mall,dmr-conventional,464125000,,500,,,old keys.csv\n");
    char path[DSD_TEST_PATH_MAX];
    int count = 0;
    char err[256] = {0};
    DSD_SNPRINTF(path, sizeof path, "%s/targets.csv", dir);
    assert(dsd_app_trunk_scan_validate_bundle(path, &count, NULL, err, sizeof err) == 0 && count == 1);

    /* No line end in the cell: the file was written in text mode, so it ends CRLF on Windows. */
    check_quoted_rewrite(dir, "targets.csv", 0, "old keys.csv", "targets2.csv", ",,,keys.csv");
    char text[1024];
    read_file_in(dir, "targets2.csv", text, sizeof text);
    static const char bom[] = "\xEF\xBB\xBF";
    assert(strncmp(text, bom, sizeof bom - 1U) == 0 && strncmp(text + sizeof bom - 1U, "id,", 3) == 0);
    DSD_SNPRINTF(path, sizeof path, "%s/targets2.csv", dir);
    assert(dsd_app_trunk_scan_validate_bundle(path, &count, NULL, err, sizeof err) == 0 && count == 1);

    const char* const files[] = {"old keys.csv", "keys.csv", "targets.csv", "targets2.csv", NULL};
    assert(dsd_test_remove_temp_dir(dir, files) == 0);
}

/* --- Issue #832 (B9): a rewrite tells a destination it cannot write from an input it cannot use --- */

static void
test_rewrite_write_failure(void) {
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "trunk-scan-write-"));
    write_file_in(dir, "keys.csv", "id,value\n01,ABCDEF0123\n");
    write_file_in(dir, "targets.csv",
                  "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv\n"
                  "Mall,dmr-conventional,464125000,,500,,,keys.csv\n");
    char path[DSD_TEST_PATH_MAX];
    char destination[DSD_TEST_PATH_MAX];
    char err[256] = {0};
    DSD_SNPRINTF(path, sizeof path, "%s/targets.csv", dir);
    const dsd_app_scan_csv_replacement replacement = {0, "keys.csv"};

    /* No folder for the destination: nothing can be created there. */
    DSD_SNPRINTF(destination, sizeof destination, "%s/missing/out.csv", dir);
    errno = 0;
    assert(dsd_app_scan_csv_rewrite(path, NULL, 0, destination, &replacement, 1, err, sizeof err)
           == DSD_APP_SCAN_CSV_WRITE_FAILED);
    assert(errno != 0 && err[0] != '\0');

    /* A folder where the destination goes: the bytes are written, then cannot take its name; the temporary goes. */
    DSD_SNPRINTF(destination, sizeof destination, "%s/out.csv", dir);
    assert(dsd_mkdir(destination, 0700) == 0);
    errno = 0;
    assert(dsd_app_scan_csv_rewrite(path, NULL, 0, destination, &replacement, 1, err, sizeof err)
           == DSD_APP_SCAN_CSV_WRITE_FAILED);
    assert(errno != 0);
    assert(dsd_test_rmdir(destination) == 0);

    /* The input's own problems stay -1. */
    const dsd_app_scan_csv_replacement unsafe = {0, "-keys.csv"};
    assert(dsd_app_scan_csv_rewrite(path, NULL, 0, destination, &unsafe, 1, err, sizeof err) == -1);
    char missing[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(missing, sizeof missing, "%s/absent.csv", dir);
    assert(dsd_app_scan_csv_rewrite(missing, NULL, 0, destination, &replacement, 1, err, sizeof err) == -1);
    assert(dsd_app_scan_csv_rewrite(path, NULL, 0, destination, &replacement, 1, err, sizeof err) == 0);

    /* Every file is one this test wrote: the failed writes left no temporary behind. */
    const char* const files[] = {"keys.csv", "targets.csv", "out.csv", NULL};
    assert(dsd_test_remove_temp_dir(dir, files) == 0);
}

/* --- Issue #637: previews note service names the filters reject --- */

typedef struct {
    size_t count;
    char summary[4][256];
} receive_summaries;

static void
collect_receive_summary(const dsd_app_scan_csv_target* target, void* context) {
    receive_summaries* seen = (receive_summaries*)context;
    if (seen->count < 4) {
        DSD_SNPRINTF(seen->summary[seen->count], sizeof seen->summary[seen->count], "%s", target->receive_summary);
    }
    seen->count++;
}

static void
collect_channel_summary(const dsd_csv_channel_profile* row, void* context) {
    receive_summaries* seen = (receive_summaries*)context;
    if (seen->count < 4) {
        DSD_SNPRINTF(seen->summary[seen->count], sizeof seen->summary[seen->count], "%s", row->receive_summary);
    }
    seen->count++;
}

/* A row's names are judged over the baseline the frontend passes (the configured policies): one the configured filter
 * rejects is noted, one the row lets through is not; without a baseline only the row's own filters count. */
static void
test_previews_note_unreachable_names(void) {
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "trunk-scan-names-"));
    write_file_in(dir, "targets.csv",
                  "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                  "Mall,dmr-conventional,464125000,,500,,,--dcc-name 7=Hospital\n"
                  "Open,dmr-conventional,464150000,,500,,,--no-dcc-filter --dcc-name 7=Hospital\n"
                  "Own,dmr-conventional,464175000,,500,,,--dcc-block 7 --dcc-name 7=Hospital\n");
    write_file_in(dir, "map.csv",
                  "channel,frequency,name,mode,options\n"
                  "1,464125000,Mall,dmr,--dcc-name 7=Hospital\n"
                  "2,464150000,Open,dmr,--no-dcc-filter --dcc-name 7=Hospital\n"
                  "3,464175000,Own,dmr,--dcc-block 7 --dcc-name 7=Hospital\n");
    dsd_scan_option_baseline configured;
    DSD_MEMSET(&configured, 0, sizeof configured);
    unsigned int seen_options = 0;
    char err[256] = {0};
    assert(dsd_receive_option_apply(&configured.receive, &seen_options, "--dcc-block", "7", err, sizeof err) == 0);
    static const char note[] = "never shown (filtered out): DCC 7";
    char path[DSD_TEST_PATH_MAX];

    DSD_SNPRINTF(path, sizeof path, "%s/targets.csv", dir);
    receive_summaries targets = {0};
    dsd_app_scan_csv_callbacks callbacks = {collect_receive_summary, NULL, &targets, &configured};
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0 && targets.count == 3);
    assert(strstr(targets.summary[0], note) && !strstr(targets.summary[1], note) && strstr(targets.summary[2], note));
    DSD_MEMSET(&targets, 0, sizeof targets);
    callbacks.baseline = NULL;
    assert(dsd_app_scan_csv_inspect(path, NULL, 0, &callbacks, err, sizeof err) == 0 && targets.count == 3);
    assert(!strstr(targets.summary[0], note) && !strstr(targets.summary[1], note) && strstr(targets.summary[2], note));

    DSD_SNPRINTF(path, sizeof path, "%s/map.csv", dir);
    receive_summaries rows = {0};
    assert(dsd_csv_inspect_channel_profiles_against(path, &configured, &rows, collect_channel_summary) == 0);
    assert(rows.count == 3);
    assert(strstr(rows.summary[0], note) && !strstr(rows.summary[1], note) && strstr(rows.summary[2], note));
    DSD_MEMSET(&rows, 0, sizeof rows);
    assert(dsd_csv_inspect_channel_profiles(path, &rows, collect_channel_summary) == 0 && rows.count == 3);
    assert(!strstr(rows.summary[0], note) && !strstr(rows.summary[1], note) && strstr(rows.summary[2], note));

    const char* const files[] = {"targets.csv", "map.csv", NULL};
    assert(dsd_test_remove_temp_dir(dir, files) == 0);
}

/* Issue #697: the lists of one session validate together by the engine's rule: a row whose id an earlier list holds is
   that target, shared and counted once, when its settings are the same, and refused naming both rows and the column
   that differs otherwise; every error names the file it is about by the name the caller gives it. */
static void
test_target_lists_validate_together(void) {
    char a[DSD_TEST_PATH_MAX];
    char b[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(a, sizeof a, "lists-a-");
    assert(fd >= 0);
    dsd_close(fd);
    fd = dsd_test_mkstemp(b, sizeof b, "lists-b-");
    assert(fd >= 0);
    dsd_close(fd);
    write_targets(a, "alpha,p25-conventional,851500000,,1500,1200,,\n"
                     "bravo,dmr-conventional,461000000,,1500,1200,,\n");
    write_targets(b, "charlie,nxdn48-conventional,461556250,,1500,1200,,\n"
                     "delta,p25-conventional,851500000,,1500,1200,,\n");
    const char* paths[] = {a, b};
    const char* names[] = {"security", "hospital"};
    int count = 0;
    char err[512] = {0};
    /* The same type and frequency in two lists is two targets. */
    assert(dsd_app_trunk_scan_validate_target_lists(paths, names, 2, &count, err, sizeof err) == 0);
    assert(count == 4 && err[0] == '\0');

    /* The same row in both lists is one target in both: the total counts it once. */
    write_targets(b, "charlie,nxdn48-conventional,461556250,,1500,1200,,\n"
                     "bravo,dmr-conventional,461000000,,1500,1200,,\n");
    assert(dsd_app_trunk_scan_validate_target_lists(paths, names, 2, &count, err, sizeof err) == 0);
    assert(count == 3 && err[0] == '\0');
    /* One file as both lists: every target shared. */
    const char* twice[] = {a, a};
    assert(dsd_app_trunk_scan_validate_target_lists(twice, names, 2, &count, err, sizeof err) == 0);
    assert(count == 2 && err[0] == '\0');

    write_targets(b, "charlie,nxdn48-conventional,461556250,,1500,1200,,\n"
                     "bravo,p25-conventional,852000000,,1500,1200,,\n");
    assert(dsd_app_trunk_scan_validate_target_lists(paths, names, 2, &count, err, sizeof err) != 0);
    assert(count == 0);
    assert(strcmp(err, "hospital row 3: target id 'bravo' is also security row 3, with another type; a target in two "
                       "lists must have the same settings in both")
           == 0);
    write_targets(b, "bravo,dmr-conventional,461000000,,1500,1300,,\n");
    assert(dsd_app_trunk_scan_validate_target_lists(paths, names, 2, &count, err, sizeof err) != 0);
    assert(strcmp(err, "hospital row 2: target id 'bravo' is also security row 3, with another activity_hold_ms; a "
                       "target in two lists must have the same settings in both")
           == 0);
    /* Without names the paths name the files. */
    assert(dsd_app_trunk_scan_validate_target_lists(paths, NULL, 2, &count, err, sizeof err) != 0);
    assert(strstr(err, b) != NULL && strstr(err, a) != NULL);

    write_targets(b, "charlie,no-such-type,461556250,,1500,1200,,\n");
    assert(dsd_app_trunk_scan_validate_target_lists(paths, names, 2, &count, err, sizeof err) != 0);
    assert(strncmp(err, "hospital: ", 10) == 0);

    const char* nine[DSD_TRUNK_SCAN_MAX_LISTS + 1];
    for (int i = 0; i <= DSD_TRUNK_SCAN_MAX_LISTS; i++) {
        nine[i] = a;
    }
    assert(dsd_app_trunk_scan_validate_target_lists(nine, NULL, DSD_TRUNK_SCAN_MAX_LISTS + 1, &count, err, sizeof err)
           != 0);
    assert(dsd_app_trunk_scan_validate_target_lists(paths, names, 0, &count, err, sizeof err) != 0);
    remove(a);
    remove(b);
}

int
main(void) {
    int count = 99;
    char err[256] = {0};
    assert(dsd_app_trunk_scan_validate_targets_csv(NULL, &count, err, sizeof err) != 0);
    assert(count == 0 && err[0] != '\0');
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "wp0-validate-");
    assert(fd >= 0);
    dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "w");
    assert(fp);
    fputs("id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
          "conv,p25-conventional,851500000,,1500,1200,simplex\n",
          fp);
    fclose(fp);
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) == 0);
    assert(count == 1 && err[0] == '\0');
    assert(dsd_app_trunk_scan_validate_targets_csv(path, NULL, NULL, 0) == 0);
    fp = dsd_fopen_private(path, "w");
    assert(fp);
    fputs("invalid header\n", fp);
    fclose(fp);
    assert(dsd_app_trunk_scan_validate_targets_csv(path, &count, err, sizeof err) != 0);
    assert(count == 0 && err[0] != '\0');
    test_target_squelch(path);
    test_target_key_profile_ref(path);
    test_nfm_targets(path);
    test_am_targets(path);
    test_simplex_targets(path);
    test_nfm_target_tone_lists(path);
    test_trunk_scan_examples_validate();
    test_rewrite_write_failure();
    test_bundle_checks_each_file_once();
    test_key_companion_without_usable_row();
    test_key_companion_beside_the_expanded_document();
    test_key_companion_before_an_embedded_cr();
    test_quoted_options_cells();
    test_bom_target_file_bundle();
    test_blank_key_cells_beside_options();
    test_reference_path_capacity();
    test_previews_note_unreachable_names();
    test_target_lists_validate_together();
    remove(path);
    puts("APP_CONTROL_TRUNK_SCAN_VALIDATE ok");
    return 0;
}
