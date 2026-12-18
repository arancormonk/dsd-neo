// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-multi-level-implicit-pointer-conversion,clang-analyzer-optin.core.EnumCastOutOfRange)
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Unit tests for config validation with diagnostics.
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_schema.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <sys/types.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/platform/file_compat.h"
#include "locale_test_support.h"
#include "test_support.h"

static int
write_temp_config(const char* contents, char* out_path, size_t out_sz) {
    char tmpl[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(tmpl, sizeof(tmpl), "dsdneo_config_val");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "dsd_test_mkstemp failed: %s\n", strerror(errno));
        return 1;
    }
    size_t len = strlen(contents);
    ssize_t wr = dsd_write(fd, contents, len);
    if (wr < 0 || (size_t)wr != len) {
        DSD_FPRINTF(stderr, "write failed: %s\n", strerror(errno));
        (void)dsd_close(fd);
        (void)remove(tmpl);
        return 1;
    }
    (void)dsd_close(fd);
    DSD_SNPRINTF(out_path, out_sz, "%s", tmpl);
    out_path[out_sz - 1] = '\0';
    return 0;
}

static int
write_config_file(const char* path, const char* contents) {
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        DSD_FPRINTF(stderr, "fopen(%s) failed: %s\n", path, strerror(errno));
        return 1;
    }
    if (fputs(contents, fp) < 0) {
        DSD_FPRINTF(stderr, "write(%s) failed: %s\n", path, strerror(errno));
        fclose(fp);
        return 1;
    }
    return fclose(fp) == 0 ? 0 : 1;
}

static const char*
path_basename(const char* path) {
    const char* slash = strrchr(path, '/');
    const char* backslash = strrchr(path, '\\');
    const char* separator = slash;
    if (!separator || (backslash && backslash > separator)) {
        separator = backslash;
    }
    return separator ? separator + 1 : path;
}

static int
test_valid_config(void) {
    static const char* ini = "[input]\n"
                             "source = \"pulse\"\n"
                             "\n"
                             "[output]\n"
                             "backend = \"pulse\"\n"
                             "\n"
                             "[mode]\n"
                             "decode = \"auto\"\n"
                             "\n"
                             "[trunking]\n"
                             "enabled = false\n"
                             "\n"
                             "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"/tmp/targets.csv\"\n"
                             "idle_dwell_ms = 3000\n"
                             "activity_hold_ms = 1200\n"
                             "\n"
                             "[alerts]\n"
                             "enabled = true\n"
                             "voice_start = true\n"
                             "voice_end = false\n"
                             "data = true\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: valid config returned error %d\n", rc);
        result = 1;
    }
    if (diags.error_count > 0) {
        DSD_FPRINTF(stderr, "FAIL: valid config has %d errors\n", diags.error_count);
        result = 1;
    }
    if (diags.warning_count > 0) {
        DSD_FPRINTF(stderr, "FAIL: valid config has %d warnings\n", diags.warning_count);
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_persisted_v1_validation_boundary(void) {
    struct persisted_config_case {
        const char* label;
        const char* contents;
        const char* expected_error;
    } cases[] = {
        {"persisted version 1", "version = 1\n\n[input]\nsource = \"pulse\"\n", NULL},
        {"unsupported version", "version = 2\n\n[input]\nsource = \"pulse\"\n", "unsupported persisted config version"},
        {"non-integer version", "version = old\n\n[input]\nsource = \"pulse\"\n", "version must be an integer"},
    };

    int result = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char path[DSD_TEST_PATH_MAX];
        if (write_temp_config(cases[i].contents, path, sizeof path) != 0) {
            return 1;
        }

        dsdcfg_diagnostics_t diags;
        DSD_MEMSET(&diags, 0, sizeof diags);
        int validate_rc = dsd_user_config_validate(path, &diags);
        if (!cases[i].expected_error) {
            if (validate_rc != 0 || diags.error_count != 0) {
                DSD_FPRINTF(stderr, "%s should validate (rc=%d errors=%d)\n", cases[i].label, validate_rc,
                            diags.error_count);
                result = 1;
            }
        } else {
            int found = 0;
            for (int j = 0; j < diags.count; j++) {
                if (diags.items[j].level == DSDCFG_DIAG_ERROR && strcmp(diags.items[j].key, "version") == 0
                    && diags.items[j].source_path[0] == '\0'
                    && strstr(diags.items[j].message, cases[i].expected_error) != NULL) {
                    found = 1;
                    break;
                }
            }
            if (validate_rc == 0 || !found) {
                DSD_FPRINTF(stderr, "%s should fail validation with '%s'\n", cases[i].label, cases[i].expected_error);
                result = 1;
            }
        }

        dsdcfg_diags_free(&diags);
        (void)remove(path);
    }
    return result;
}

static int
test_included_persisted_version_validation_boundary(void) {
    struct persisted_config_case {
        const char* label;
        const char* contents;
        const char* expected_error;
    } cases[] = {
        {"persisted version 1 include", "version = 1\n\n[input]\nsource = \"pulse\"\n", NULL},
        {"unsupported version include", "version = 2\n\n[input]\nsource = \"pulse\"\n",
         "unsupported persisted config version"},
        {"non-integer version include", "version = old\n\n[input]\nsource = \"pulse\"\n", "version must be an integer"},
    };

    int result = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char included_path[DSD_TEST_PATH_MAX];
        if (write_temp_config(cases[i].contents, included_path, sizeof included_path) != 0) {
            return 1;
        }

        char root_ini[DSD_TEST_PATH_MAX + 32];
        DSD_SNPRINTF(root_ini, sizeof root_ini, "include = \"%s\"\n", included_path);
        char root_path[DSD_TEST_PATH_MAX];
        if (write_temp_config(root_ini, root_path, sizeof root_path) != 0) {
            (void)remove(included_path);
            return 1;
        }

        dsdcfg_diagnostics_t diags;
        DSD_MEMSET(&diags, 0, sizeof diags);
        int validate_rc = dsd_user_config_validate(root_path, &diags);
        if (!cases[i].expected_error) {
            if (validate_rc != 0 || diags.error_count != 0) {
                DSD_FPRINTF(stderr, "%s should validate (rc=%d errors=%d)\n", cases[i].label, validate_rc,
                            diags.error_count);
                result = 1;
            }
        } else {
            int found = 0;
            for (int j = 0; j < diags.count; j++) {
                if (diags.items[j].level == DSDCFG_DIAG_ERROR && strcmp(diags.items[j].key, "version") == 0
                    && strstr(diags.items[j].source_path, path_basename(included_path)) != NULL
                    && strstr(diags.items[j].message, cases[i].expected_error) != NULL) {
                    found = 1;
                    break;
                }
            }
            if (validate_rc == 0 || !found) {
                DSD_FPRINTF(stderr, "%s should fail included-version validation\n", cases[i].label);
                result = 1;
            }
        }

        dsdcfg_diags_free(&diags);
        (void)remove(root_path);
        (void)remove(included_path);
    }
    return result;
}

static int
test_included_unknown_and_invalid_value_diagnostics(void) {
    int result = 0;
    char included_path[DSD_TEST_PATH_MAX];
    if (write_temp_config("[input]\nunknown_future_key = true\n[future]\nsource = \"rtl\"\n", included_path,
                          sizeof included_path)
        != 0) {
        return 1;
    }
    char root_ini[DSD_TEST_PATH_MAX + 32];
    DSD_SNPRINTF(root_ini, sizeof root_ini, "include = \"%s\"\n", included_path);
    char root_path[DSD_TEST_PATH_MAX];
    if (write_temp_config(root_ini, root_path, sizeof root_path) != 0) {
        (void)remove(included_path);
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof diags);
    int validate_rc = dsd_user_config_validate(root_path, &diags);
    int found_unknown_key = 0;
    int found_unknown_section = 0;
    for (int i = 0; i < diags.count; i++) {
        found_unknown_key |= diags.items[i].level == DSDCFG_DIAG_WARNING
                             && strstr(diags.items[i].source_path, path_basename(included_path)) != NULL
                             && strstr(diags.items[i].message, "Unknown key 'unknown_future_key'") != NULL;
        found_unknown_section |= diags.items[i].level == DSDCFG_DIAG_WARNING
                                 && strstr(diags.items[i].source_path, path_basename(included_path)) != NULL
                                 && strstr(diags.items[i].message, "Unknown section [future]") != NULL;
    }
    if (validate_rc != 0 || !found_unknown_key || !found_unknown_section) {
        DSD_FPRINTF(stderr, "included unknown entries should produce warnings only (rc=%d warnings=%d)\n", validate_rc,
                    diags.warning_count);
        result = 1;
    }
    dsdcfg_diags_free(&diags);
    (void)remove(root_path);
    (void)remove(included_path);

    if (write_temp_config("[input]\nsource = definitely-invalid\n", included_path, sizeof included_path) != 0) {
        return 1;
    }
    DSD_SNPRINTF(root_ini, sizeof root_ini, "include = \"%s\"\n", included_path);
    if (write_temp_config(root_ini, root_path, sizeof root_path) != 0) {
        (void)remove(included_path);
        return 1;
    }
    DSD_MEMSET(&diags, 0, sizeof diags);
    validate_rc = dsd_user_config_validate(root_path, &diags);
    int found_invalid_enum = 0;
    for (int i = 0; i < diags.count; i++) {
        found_invalid_enum |= diags.items[i].level == DSDCFG_DIAG_ERROR
                              && strstr(diags.items[i].source_path, path_basename(included_path)) != NULL
                              && strstr(diags.items[i].message, "Invalid value (allowed: ") != NULL;
    }
    if (validate_rc == 0 || !found_invalid_enum) {
        DSD_FPRINTF(stderr, "included invalid enum should fail validation (rc=%d errors=%d)\n", validate_rc,
                    diags.error_count);
        result = 1;
    }
    dsdcfg_diags_free(&diags);
    (void)remove(root_path);
    (void)remove(included_path);
    return result;
}

static int
test_inline_comments_match_composed_loader(void) {
    static const char* included_ini = "version = 1 # persisted writer marker\n"
                                      "\n"
                                      "[input]\n"
                                      "source = \"pulse\" ; inherited input\n";

    char included_path[DSD_TEST_PATH_MAX];
    if (write_temp_config(included_ini, included_path, sizeof included_path) != 0) {
        return 1;
    }

    char root_ini[DSD_TEST_PATH_MAX + 384];
    DSD_SNPRINTF(root_ini, sizeof root_ini,
                 "include = \"%s\" ; inherited settings\n"
                 "\n"
                 "[logging]\n"
                 "event_log = \"/tmp/dsd#event;log.txt\" # quoted comment markers are data\n"
                 "\n"
                 "[profile.demo]\n"
                 "input.source = \"pulse\" ; profile input\n",
                 included_path);

    char root_path[DSD_TEST_PATH_MAX];
    if (write_temp_config(root_ini, root_path, sizeof root_path) != 0) {
        (void)remove(included_path);
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof diags);
    int validate_rc = dsd_user_config_validate(root_path, &diags);
    int result = 0;
    if (validate_rc != 0 || diags.error_count != 0 || diags.warning_count != 0) {
        DSD_FPRINTF(stderr, "inline comments should validate like composed loading (rc=%d errors=%d warnings=%d)\n",
                    validate_rc, diags.error_count, diags.warning_count);
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(root_path);
    (void)remove(included_path);
    return result;
}

static int
test_include_cycle_and_depth_validation(void) {
    char paths[5][DSD_TEST_PATH_MAX];
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        if (write_temp_config("", paths[i], sizeof paths[i]) != 0) {
            for (size_t j = 0; j < i; j++) {
                (void)remove(paths[j]);
            }
            return 1;
        }
    }

    int result = 0;
    char contents[DSD_TEST_PATH_MAX + 64];
    DSD_SNPRINTF(contents, sizeof contents, "include = \"./%s\"\n", path_basename(paths[0]));
    result |= write_config_file(paths[0], contents);

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof diags);
    int validate_rc = dsd_user_config_validate(paths[0], &diags);
    if (validate_rc != 0 || diags.error_count != 0) {
        DSD_FPRINTF(stderr, "direct circular include should be skipped (rc=%d errors=%d)\n", validate_rc,
                    diags.error_count);
        dsdcfg_diags_print(&diags, stderr, paths[0]);
        result = 1;
    }
    dsdcfg_diags_free(&diags);
    dsdneoUserConfig cfg;
    if (dsd_user_config_load_profile(paths[0], NULL, &cfg) != 0) {
        DSD_FPRINTF(stderr, "loader should skip direct ./ circular include\n");
        result = 1;
    }

    DSD_SNPRINTF(contents, sizeof contents, "include = \"./%s\"\n", path_basename(paths[1]));
    result |= write_config_file(paths[0], contents);
    DSD_SNPRINTF(contents, sizeof contents, "include = \"sub/../%s\"\n[input]\nsource = \"pulse\"\n",
                 path_basename(paths[0]));
    result |= write_config_file(paths[1], contents);
    DSD_MEMSET(&diags, 0, sizeof diags);
    validate_rc = dsd_user_config_validate(paths[0], &diags);
    if (validate_rc != 0 || diags.error_count != 0) {
        DSD_FPRINTF(stderr, "indirect circular include should be skipped (rc=%d errors=%d)\n", validate_rc,
                    diags.error_count);
        dsdcfg_diags_print(&diags, stderr, paths[0]);
        result = 1;
    }
    dsdcfg_diags_free(&diags);
    if (dsd_user_config_load_profile(paths[0], NULL, &cfg) != 0 || cfg.input_source != DSDCFG_INPUT_PULSE) {
        DSD_FPRINTF(stderr, "loader should skip indirect sub/../ circular include\n");
        result = 1;
    }

    for (size_t i = 0; i < 3; i++) {
        DSD_SNPRINTF(contents, sizeof contents, "include = \"%s\"\n", path_basename(paths[i + 1]));
        result |= write_config_file(paths[i], contents);
    }
    result |= write_config_file(paths[3], "[input]\nsource = \"pulse\"\n");
    result |= write_config_file(paths[4], "[input]\nsource = \"rtl\"\n");

    DSD_MEMSET(&diags, 0, sizeof diags);
    validate_rc = dsd_user_config_validate(paths[0], &diags);
    if (validate_rc != 0 || diags.error_count != 0) {
        DSD_FPRINTF(stderr, "include level 3 should validate (rc=%d errors=%d)\n", validate_rc, diags.error_count);
        result = 1;
    }
    dsdcfg_diags_free(&diags);

    DSD_SNPRINTF(contents, sizeof contents, "include = \"%s\"\n", path_basename(paths[4]));
    result |= write_config_file(paths[3], contents);
    DSD_MEMSET(&diags, 0, sizeof diags);
    validate_rc = dsd_user_config_validate(paths[0], &diags);
    int found_depth_error = 0;
    for (int i = 0; i < diags.count; i++) {
        found_depth_error |= diags.items[i].level == DSDCFG_DIAG_ERROR
                             && strstr(diags.items[i].message, "include nesting exceeds maximum depth 3") != NULL;
    }
    if (validate_rc == 0 || !found_depth_error) {
        DSD_FPRINTF(stderr, "include level 4 should fail validation (rc=%d errors=%d)\n", validate_rc,
                    diags.error_count);
        result = 1;
    }
    dsdcfg_diags_free(&diags);

    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        (void)remove(paths[i]);
    }
    return result;
}

static int
has_trunk_scan_required_diag(const dsdcfg_diagnostics_t* diags, const char* section, const char* key) {
    if (!diags || !section || !key) {
        return 0;
    }
    for (int i = 0; i < diags->count; i++) {
        if (diags->items[i].level == DSDCFG_DIAG_ERROR && strcmp(diags->items[i].section, section) == 0
            && strcmp(diags->items[i].key, key) == 0 && strstr(diags->items[i].message, "required")) {
            return 1;
        }
    }
    return 0;
}

static int
has_trunk_scan_channel_map_conflict_diag(const dsdcfg_diagnostics_t* diags, const char* section, const char* key) {
    if (!diags || !section || !key) {
        return 0;
    }
    for (int i = 0; i < diags->count; i++) {
        if (diags->items[i].level == DSDCFG_DIAG_ERROR && strcmp(diags->items[i].section, section) == 0
            && strcmp(diags->items[i].key, key) == 0 && strstr(diags->items[i].message, "trunking.chan_csv")) {
            return 1;
        }
    }
    return 0;
}

static int
has_trunk_scan_p25_bandplan_conflict_diag(const dsdcfg_diagnostics_t* diags, const char* section, const char* key) {
    if (!diags || !section || !key) {
        return 0;
    }
    for (int i = 0; i < diags->count; i++) {
        if (diags->items[i].level == DSDCFG_DIAG_ERROR && strcmp(diags->items[i].section, section) == 0
            && strcmp(diags->items[i].key, key) == 0 && strstr(diags->items[i].message, "trunking.p25_bandplan_csv")) {
            return 1;
        }
    }
    return 0;
}

/* Validate @p ini and report whether an error names [@p section] @p key with @p text; @p out_rc gets the verdict. */
static int
validate_ini_has_error(const char* ini, const char* section, const char* key, const char* text, int* out_rc) {
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return -1;
    }
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    *out_rc = dsd_user_config_validate(path, &diags);
    int found = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level == DSDCFG_DIAG_ERROR && strcmp(diags.items[i].section, section) == 0
            && strcmp(diags.items[i].key, key) == 0 && (!text || strstr(diags.items[i].message, text))) {
            found = 1;
        }
    }
    const int errors = diags.error_count;
    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return found ? 1 : (errors > 0 ? 2 : 0);
}

/*
 * Issue #527: [analog] tone_filter and tone_list. A list is refused by entry number, never echoed; allow or block needs
 * a list, while off keeps one; the mode is one of off, allow and block. Each refusal is an ERROR, since the loader
 * keeps the policy off rather than guess.
 */
static int
test_analog_tone_policy_validation(void) {
    int result = 0;
    int rc = 0;
    static const char* const clean[] = {
        "[analog]\ntone_filter = allow\ntone_list = 100.0/D023N\n",
        "[analog]\ntone_filter = \"block\"\ntone_list = \"67/d047i\"\n",
        "[analog]\ntone_filter = off\ntone_list = 100.0\n",
        "[analog]\ntone_list = 100.0\n",
        "[analog]\ntone_filter = off\n",
        "[profile.fire]\nanalog.tone_filter = allow\nanalog.tone_list = 156.7\n",
    };
    for (size_t i = 0; i < sizeof clean / sizeof clean[0]; i++) {
        if (validate_ini_has_error(clean[i], "", "", NULL, &rc) != 0 || rc != 0) {
            DSD_FPRINTF(stderr, "FAIL: %s should validate (rc=%d)\n", clean[i], rc);
            result = 1;
        }
    }

    static const struct {
        const char* ini;
        const char* section;
        const char* key;
        const char* text;
    } bad[] = {
        {"[analog]\ntone_list = 100.0,67.0\n", "analog", "tone_list", "use / between entries, not commas"},
        {"[analog]\ntone_list = 67.0/SECRET\n", "analog", "tone_list",
         "entry 2 is not a standard CTCSS tone or DCS code"},
        {"[analog]\ntone_list = D023N/D047I\n", "analog", "tone_list", "entry 2 is the same DCS signal as entry 1"},
        {"[analog]\ntone_filter = allow\n", "analog", "tone_filter", "tone_filter = allow needs a tone_list"},
        {"[analog]\ntone_filter = block\ntone_list = \n", "analog", "tone_filter",
         "tone_filter = block needs a tone_list"},
        {"[analog]\ntone_filter = deny\ntone_list = 100.0\n", "analog", "tone_filter", NULL},
        {"[profile.fire]\nanalog.tone_filter = allow\n", "profile.fire", "analog.tone_filter",
         "tone_filter = allow needs a tone_list"},
    };

    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (validate_ini_has_error(bad[i].ini, bad[i].section, bad[i].key, bad[i].text, &rc) != 1 || rc == 0) {
            DSD_FPRINTF(stderr, "FAIL: %s should be an error on %s.%s naming \"%s\" (rc=%d)\n", bad[i].ini,
                        bad[i].section, bad[i].key, bad[i].text ? bad[i].text : "", rc);
            result = 1;
        }
    }
    return result;
}

/* The WARNINGs and ERRORs validating @p ini gives, and whether a WARNING on @p section/@p key holds @p text. */
static int
validate_ini_warning(const char* ini, const char* section, const char* key, const char* text, int* warnings,
                     int* errors) {
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return -1;
    }
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    const int rc = dsd_user_config_validate(path, &diags);
    int found = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level == DSDCFG_DIAG_WARNING && strcmp(diags.items[i].section, section) == 0
            && strcmp(diags.items[i].key, key) == 0 && strstr(diags.items[i].message, text)) {
            found = 1;
        }
    }
    *warnings = diags.warning_count;
    *errors = diags.error_count;
    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return rc != 0 ? -1 : found;
}

/*
 * Issue #637: a service name the configured receive or tone filters reject never shows. It is kept, so validation
 * WARNS (after includes and profiles are composed, whatever the key order), and never refuses it.
 */
static int
test_receive_unreachable_names_validation(void) {
    int result = 0;
    int warnings = 0;
    int errors = 0;

    static const struct {
        const char* ini;
        const char* section;
        const char* key;
        const char* text;
    } stranded[] = {
        {"[receive]\nnames = --dcc-name 7=Hospital\ndcc_enabled = true\ndcc_block = 7\n", "receive", "names", "DCC 7"},
        {"[analog]\ntone_filter = allow\ntone_list = 97.4\n[receive]\nnames = --tone-name '141.3=20R Traveler'\n",
         "receive", "names", "CTCSS 141.3"},
        {"[receive]\nnames = --dcc-name 7=Hospital\n[profile.mall]\nreceive.dcc_enabled = true\n"
         "receive.dcc_allow = 2\n",
         "profile.mall", "receive.names", "DCC 7"},
    };

    for (size_t i = 0; i < sizeof stranded / sizeof stranded[0]; i++) {
        if (validate_ini_warning(stranded[i].ini, stranded[i].section, stranded[i].key, stranded[i].text, &warnings,
                                 &errors)
                != 1
            || errors != 0) {
            DSD_FPRINTF(stderr, "FAIL: %s should warn on %s.%s naming \"%s\" (errors=%d)\n", stranded[i].ini,
                        stranded[i].section, stranded[i].key, stranded[i].text, errors);
            result = 1;
        }
    }
    static const char* const clean[] = {
        "[receive]\nnames = --dcc-name 7=Hospital\ndcc_enabled = true\ndcc_allow = 2/7\n",
        "[receive]\nnames = --dcc-name 7=Hospital\ndcc_enabled = false\ndcc_block = 7\n",
        "[analog]\ntone_filter = allow\ntone_list = 97.4/141.3\n[receive]\nnames = --tone-name '141.3=Traveler'\n",
    };
    for (size_t i = 0; i < sizeof clean / sizeof clean[0]; i++) {
        if (validate_ini_warning(clean[i], "receive", "names", "never shown", &warnings, &errors) != 0 || warnings != 0
            || errors != 0) {
            DSD_FPRINTF(stderr, "FAIL: %s should validate clean (warnings=%d errors=%d)\n", clean[i], warnings, errors);
            result = 1;
        }
    }
    return result;
}

/*
 * Issue #524: [mode] decode = am and [analog] am_bandwidth_hz. An in-range whole-Hz width validates; one outside
 * 5000..20000 or not whole Hz is an error carrying the parser's text (the loader refuses it rather than clamping),
 * not the schema walk's out-of-range warning.
 */
static int
test_analog_am_bandwidth_validation(void) {
    int result = 0;
    int rc = 0;
    if (validate_ini_has_error("[mode]\ndecode = am\n[analog]\nam_bandwidth_hz = 8000\n", "analog", "am_bandwidth_hz",
                               NULL, &rc)
            != 0
        || rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: decode = am with am_bandwidth_hz = 8000 should validate (rc=%d)\n", rc);
        result = 1;
    }

    static const struct {
        const char* ini;
        const char* text;
    } bad[] = {
        {"[analog]\nam_bandwidth_hz = 25000\n",
         "AM bandwidth 25000 Hz is outside the supported range of 5000 to 20000"},
        {"[analog]\nam_bandwidth_hz = 4999\n", "AM bandwidth 4999 Hz is outside the supported range"},
        {"[analog]\nam_bandwidth_hz = 6k\n", "AM bandwidth must be a whole number of Hz from 5000 to 20000"},
    };

    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (validate_ini_has_error(bad[i].ini, "analog", "am_bandwidth_hz", bad[i].text, &rc) != 1 || rc == 0) {
            DSD_FPRINTF(stderr, "FAIL: %s should be an error naming \"%s\" (rc=%d)\n", bad[i].ini, bad[i].text, rc);
            result = 1;
        }
    }

    /* The AM width a decode = am config runs, the 6 kHz default included, is held to the DSP rate the RTL-SDR or
     * rtl_tcp input it builds runs at (rtl_bw_khz), as the startup check holds it: the same actionable text. */
    static const struct {
        const char* ini;
        const char* text; /* NULL: validates */
    } rate[] = {
        {"[input]\nsource = rtl\nrtl_freq = 118.1M\nrtl_bw_khz = 16\n[mode]\ndecode = am\n[analog]\n"
         "am_bandwidth_hz = 20000\n",
         "AM bandwidth 20 kHz does not fit the 16 kHz DSP rate (the largest width it fits is 13.2 kHz); set the RTL "
         "DSP "
         "bandwidth to 24, 48 or 72 kHz"},
        {"[input]\nsource = rtltcp\nrtltcp_host = 127.0.0.1\nrtl_freq = 118.1M\nrtl_bw_khz = 6\n[mode]\ndecode = am\n",
         "AM bandwidth 6 kHz does not fit the 6 kHz DSP rate (the largest width it fits is 4.2 kHz)"},
        {"[input]\nsource = rtl\nrtl_freq = 118.1M\nrtl_bw_khz = 24\n[mode]\ndecode = am\n[analog]\n"
         "am_bandwidth_hz = 20000\n",
         NULL},
        {"[input]\nsource = rtl\nrtl_freq = 118.1M\nrtl_bw_khz = 8\n[mode]\ndecode = am\n", NULL},
        /* Issue #806: a SoapySDR or Airspy device runs at its DSP bandwidth (its capture rate is stepped to it), so
         * its width is held to rtl_bw_khz as an RTL-SDR's is, with the bandwidths that fit as the fix (D5: an Airspy
         * at 6 kHz runs no AM default). Before, a device was left to its stream start. */
        {"[input]\nsource = soapy\nrtl_bw_khz = 6\n[mode]\ndecode = am\n",
         "AM bandwidth 6 kHz does not fit the 6 kHz DSP rate (the largest width it fits is 4.2 kHz); set the DSP "
         "bandwidth to 8, 12, 16, 24, 48 or 72 kHz"},
        {"[input]\nsource = airspy\nrtl_bw_khz = 6\n[mode]\ndecode = am\n",
         "AM bandwidth 6 kHz does not fit the 6 kHz DSP rate (the largest width it fits is 4.2 kHz); set the DSP "
         "bandwidth to 8, 12, 16, 24, 48 or 72 kHz"},
        {"[input]\nsource = airspy\nrtl_bw_khz = 8\n[mode]\ndecode = am\n", NULL},
        /* Not the AM preset, and an rtl source startup does not build (no rtl_freq): nothing to hold the width to
         * here. */
        {"[input]\nsource = rtl\nrtl_freq = 118.1M\nrtl_bw_khz = 6\n[mode]\ndecode = analog\n", NULL},
        {"[input]\nsource = rtl\nrtl_bw_khz = 6\n[mode]\ndecode = am\n", NULL},
    };

    for (size_t i = 0; i < sizeof rate / sizeof rate[0]; i++) {
        const int found = validate_ini_has_error(rate[i].ini, "analog", "am_bandwidth_hz", rate[i].text, &rc);
        const int ok = rate[i].text ? (found == 1 && rc != 0) : (found == 0 && rc == 0);
        if (!ok) {
            DSD_FPRINTF(stderr, "FAIL: %s: want %s (found=%d rc=%d)\n", rate[i].ini,
                        rate[i].text ? rate[i].text : "no error", found, rc);
            result = 1;
        }
    }
    return result;
}

/* [output] terminal_mouse_wheel is a known BOOL: a boolean validates cleanly and anything else is an error. */
static int
test_terminal_mouse_wheel_validation(void) {
    static const char* const good = "[output]\nterminal_mouse_wheel = true\n";
    static const char* const bad = "[output]\nterminal_mouse_wheel = maybe\n";
    int result = 0;
    for (int i = 0; i < 2; i++) {
        char path[DSD_TEST_PATH_MAX];
        if (write_temp_config(i == 0 ? good : bad, path, sizeof path) != 0) {
            return 1;
        }
        dsdcfg_diagnostics_t diags;
        DSD_MEMSET(&diags, 0, sizeof(diags));
        const int rc = dsd_user_config_validate(path, &diags);
        const int clean = (rc == 0 && diags.error_count == 0 && diags.warning_count == 0);
        if (clean != (i == 0)) {
            DSD_FPRINTF(stderr, "FAIL: terminal_mouse_wheel %s should %s (rc=%d errors=%d warnings=%d)\n",
                        i == 0 ? "true" : "maybe", i == 0 ? "validate cleanly" : "be rejected", rc, diags.error_count,
                        diags.warning_count);
            result = 1;
        }
        dsdcfg_diags_free(&diags);
        (void)remove(path);
    }
    return result;
}

static int
test_trunk_scan_enabled_requires_targets_csv(void) {
    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: trunk_scan enabled without targets_csv should cause error\n");
        result = 1;
    }
    if (!has_trunk_scan_required_diag(&diags, "trunk_scan", "targets_csv")) {
        DSD_FPRINTF(stderr, "FAIL: missing trunk_scan targets_csv diagnostic\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_trunk_scan_rejects_global_channel_map(void) {
    static const char* ini = "[trunking]\n"
                             "chan_csv = \"/tmp/chan.csv\"\n"
                             "\n"
                             "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"/tmp/targets.csv\"\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: trunk_scan with trunking.chan_csv should cause error\n");
        result = 1;
    }
    if (!has_trunk_scan_channel_map_conflict_diag(&diags, "trunking", "chan_csv")) {
        DSD_FPRINTF(stderr, "FAIL: missing trunk_scan/global channel map diagnostic\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

/*
 * Issue #671 (round 4): startup refuses a trunk scan beside the -Y scanner ("Trunk scan cannot be combined with
 * conventional -Y scanner mode"), so the composed check does too, for the file and for a profile that inherits the
 * scanner. Trunking on wins over the scanner, at startup as in the loader, so that combination stays valid.
 */
static int
test_trunk_scan_rejects_scanner(void) {
    static const char* const scanner = "[trunking]\n"
                                       "enabled = false\n"
                                       "scanner = true\n"
                                       "\n"
                                       "[trunk_scan]\n"
                                       "enabled = true\n"
                                       "targets_csv = \"/tmp/targets.csv\"\n";
    static const char* const inherited = "[trunking]\n"
                                         "scanner = true\n"
                                         "\n"
                                         "[profile.scan]\n"
                                         "trunk_scan.enabled = true\n"
                                         "trunk_scan.targets_csv = \"/tmp/targets.csv\"\n";
    static const char* const trunking_wins = "[trunking]\n"
                                             "enabled = true\n"
                                             "scanner = true\n"
                                             "\n"
                                             "[trunk_scan]\n"
                                             "enabled = true\n"
                                             "targets_csv = \"/tmp/targets.csv\"\n";
    static const char k_text[] = "trunking.scanner cannot be combined with trunk_scan.enabled";
    int result = 0;
    int rc = 0;
    if (validate_ini_has_error(scanner, "trunking", "scanner", k_text, &rc) != 1 || rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: trunk_scan with trunking.scanner should cause error\n");
        result = 1;
    }
    if (validate_ini_has_error(inherited, "profile.scan", "trunking.scanner", k_text, &rc) != 1 || rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: profile trunk_scan with inherited trunking.scanner should cause error\n");
        result = 1;
    }
    if (validate_ini_has_error(trunking_wins, "", "", NULL, &rc) != 0 || rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: trunk_scan with trunking on and the scanner should validate\n");
        result = 1;
    }
    return result;
}

static int
test_trunk_scan_include_composed_targets_csv_is_valid(void) {
    static const char* inc = "[trunk_scan]\n"
                             "targets_csv = \"/tmp/included-targets.csv\"\n";

    char inc_path[DSD_TEST_PATH_MAX];
    if (write_temp_config(inc, inc_path, sizeof inc_path) != 0) {
        return 1;
    }

    char ini[DSD_TEST_PATH_MAX + 128];
    DSD_SNPRINTF(ini, sizeof ini, "include = \"%s\"\n\n[trunk_scan]\nenabled = true\n", inc_path);

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        (void)remove(inc_path);
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc != 0 || diags.error_count > 0) {
        DSD_FPRINTF(stderr, "FAIL: include-composed trunk_scan targets_csv should validate (rc=%d errors=%d)\n", rc,
                    diags.error_count);
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    (void)remove(inc_path);
    return result;
}

static int
test_profile_trunk_scan_rejects_inherited_channel_map(void) {
    static const char* ini = "[trunking]\n"
                             "chan_csv = \"/tmp/chan.csv\"\n"
                             "\n"
                             "[profile.scan]\n"
                             "trunk_scan.enabled = true\n"
                             "trunk_scan.targets_csv = \"/tmp/targets.csv\"\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: profile trunk_scan with inherited trunking.chan_csv should cause error\n");
        result = 1;
    }
    if (!has_trunk_scan_channel_map_conflict_diag(&diags, "profile.scan", "trunking.chan_csv")) {
        DSD_FPRINTF(stderr, "FAIL: missing profile trunk_scan/global channel map diagnostic\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_trunk_scan_rejects_global_p25_bandplan(void) {
    static const char* ini = "[trunking]\n"
                             "p25_bandplan_csv = \"/tmp/plan.csv\"\n"
                             "\n"
                             "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"/tmp/targets.csv\"\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: trunk_scan with trunking.p25_bandplan_csv should cause error\n");
        result = 1;
    }
    if (!has_trunk_scan_p25_bandplan_conflict_diag(&diags, "trunking", "p25_bandplan_csv")) {
        DSD_FPRINTF(stderr, "FAIL: missing trunk_scan/global band plan diagnostic\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_profile_trunk_scan_rejects_inherited_p25_bandplan(void) {
    static const char* ini = "[trunking]\n"
                             "p25_bandplan_csv = \"/tmp/plan.csv\"\n"
                             "\n"
                             "[profile.scan]\n"
                             "trunk_scan.enabled = true\n"
                             "trunk_scan.targets_csv = \"/tmp/targets.csv\"\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: profile trunk_scan with inherited trunking.p25_bandplan_csv should cause error\n");
        result = 1;
    }
    if (!has_trunk_scan_p25_bandplan_conflict_diag(&diags, "profile.scan", "trunking.p25_bandplan_csv")) {
        DSD_FPRINTF(stderr, "FAIL: missing profile trunk_scan/global band plan diagnostic\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_profile_trunk_scan_enabled_requires_targets_csv(void) {
    static const char* ini = "[profile.scan]\n"
                             "trunk_scan.enabled = true\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: profile trunk_scan enabled without targets_csv should cause error\n");
        result = 1;
    }
    if (!has_trunk_scan_required_diag(&diags, "profile.scan", "trunk_scan.targets_csv")) {
        DSD_FPRINTF(stderr, "FAIL: missing profile trunk_scan targets_csv diagnostic\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_profile_trunk_scan_inherits_base_targets_csv(void) {
    static const char* ini = "[trunk_scan]\n"
                             "enabled = false\n"
                             "targets_csv = \"/tmp/base-targets.csv\"\n"
                             "\n"
                             "[profile.scan]\n"
                             "trunk_scan.enabled = true\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc != 0 || diags.error_count > 0) {
        DSD_FPRINTF(stderr, "FAIL: profile trunk_scan should inherit base targets_csv (rc=%d errors=%d)\n", rc,
                    diags.error_count);
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
validate_config_contents(const char* contents, dsdcfg_diagnostics_t* diags) {
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(contents, path, sizeof path) != 0) {
        return -1;
    }
    int rc = dsd_user_config_validate(path, diags);
    (void)remove(path);
    return rc;
}

static int
has_global_diag_message(const dsdcfg_diagnostics_t* diags, const char* message) {
    if (!diags || !message) {
        return 0;
    }
    for (int i = 0; i < diags->count; i++) {
        if (diags->items[i].level == DSDCFG_DIAG_ERROR && diags->items[i].section[0] == '\0'
            && diags->items[i].key[0] == '\0' && strstr(diags->items[i].message, message)) {
            return 1;
        }
    }
    return 0;
}

static int
test_validate_rejects_null_path(void) {
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(NULL, &diags);

    int result = 0;
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: null config validation path should return error\n");
        result = 1;
    }
    if (!has_global_diag_message(&diags, "No config path provided")) {
        DSD_FPRINTF(stderr, "FAIL: missing null path validation diagnostic\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    return result;
}

static int
test_validate_stream_runs_composed_trunk_scan_checks(void) {
    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n";

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = validate_config_contents(ini, &diags);

    int result = 0;
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: stream trunk_scan without targets_csv should cause error\n");
        result = 1;
    }
    if (!has_trunk_scan_required_diag(&diags, "trunk_scan", "targets_csv")) {
        DSD_FPRINTF(stderr, "FAIL: missing stream trunk_scan targets_csv diagnostic\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    return result;
}

static int
test_validate_stream_runs_profile_composed_checks(void) {
    static const char* ini = "[profile.scan]\n"
                             "trunk_scan.enabled = true\n";

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = validate_config_contents(ini, &diags);

    int result = 0;
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: stream profile trunk_scan without targets_csv should cause error\n");
        result = 1;
    }
    if (!has_trunk_scan_required_diag(&diags, "profile.scan", "trunk_scan.targets_csv")) {
        DSD_FPRINTF(stderr, "FAIL: missing stream profile trunk_scan targets_csv diagnostic\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    return result;
}

static int
test_validate_stream_accepts_profile_inherited_targets_csv(void) {
    static const char* ini = "[trunk_scan]\n"
                             "enabled = false\n"
                             "targets_csv = \"/tmp/base-targets.csv\"\n"
                             "\n"
                             "[profile.scan]\n"
                             "trunk_scan.enabled = true\n";

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = validate_config_contents(ini, &diags);

    int result = 0;
    if (rc != 0 || diags.error_count > 0) {
        DSD_FPRINTF(stderr, "FAIL: stream profile trunk_scan should inherit base targets_csv (rc=%d errors=%d)\n", rc,
                    diags.error_count);
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    return result;
}

static int
test_compat_aliases_validate_without_unknown_key_warnings(void) {
    static const char* ini = "[input]\n"
                             "pulse_input = compat-source\n"
                             "rtl_auto_ppm = true\n"
                             "[output]\n"
                             "pulse_output = compat-sink\n"
                             "ncurses_ui = true\n"
                             "[logging]\n"
                             "event_log_file = /tmp/dsd-neo-compat-events.log\n"
                             "[alerts]\n"
                             "call_alert = true\n"
                             "start = true\n"
                             "end = false\n"
                             "[mode]\n"
                             "decode = analog_monitor\n"
                             "[profile.compat]\n"
                             "mode.decode = p25p1_only\n"
                             "output.ncurses_ui = false\n"
                             "output.frontend = native\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof diags);
    int validate_rc = dsd_user_config_validate(path, &diags);
    int result = 0;
    if (validate_rc != 0 || diags.error_count != 0 || diags.warning_count != 0) {
        DSD_FPRINTF(stderr,
                    "FAIL: persisted compatibility aliases should validate cleanly "
                    "(rc=%d errors=%d warnings=%d)\n",
                    validate_rc, diags.error_count, diags.warning_count);
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_unknown_key_warning(void) {
    static const char* ini = "[input]\n"
                             "source = \"pulse\"\n"
                             "unknown_key = \"value\"\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    // Should succeed (warnings don't cause failure)
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: unknown key caused failure (rc=%d)\n", rc);
        result = 1;
    }
    // Should have a warning for unknown key
    if (diags.warning_count == 0) {
        DSD_FPRINTF(stderr, "FAIL: no warning for unknown key\n");
        result = 1;
    }

    // Check that the warning mentions the unknown key
    int found_warning = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level == DSDCFG_DIAG_WARNING && strstr(diags.items[i].message, "unknown_key")) {
            found_warning = 1;
            break;
        }
    }
    if (!found_warning) {
        DSD_FPRINTF(stderr, "FAIL: warning doesn't mention unknown_key\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_unknown_section_warning(void) {
    static const char* ini = "[unknown_section]\n"
                             "key = \"value\"\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    // Should succeed (warnings don't cause failure)
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: unknown section caused failure (rc=%d)\n", rc);
        result = 1;
    }
    // Should have a warning for unknown section
    if (diags.warning_count == 0) {
        DSD_FPRINTF(stderr, "FAIL: no warning for unknown section\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_invalid_enum_error(void) {
    static const char* ini = "[input]\n"
                             "source = \"invalid_source_type\"\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    // Should return error for invalid enum
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: invalid enum should cause error\n");
        result = 1;
    }
    if (diags.error_count == 0) {
        DSD_FPRINTF(stderr, "FAIL: no error for invalid enum value\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_soapy_source_valid(void) {
    static const char* ini = "[input]\n"
                             "source = \"soapy\"\n"
                             "soapy_args = \"driver=airspy\"\n"
                             "soapy_settings = \"rfnotch_ctrl=true,rx:agc_setpoint=-30\"\n"
                             "rtl_freq = \"162.550M\"\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: soapy source config returned error %d\n", rc);
        result = 1;
    }
    if (diags.error_count > 0) {
        DSD_FPRINTF(stderr, "FAIL: soapy source config has %d errors\n", diags.error_count);
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_invalid_source_rejected_after_soapy_added(void) {
    static const char* ini = "[input]\n"
                             "source = \"soapyy\"\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: invalid source soapyy should cause error\n");
        result = 1;
    }
    if (diags.error_count == 0) {
        DSD_FPRINTF(stderr, "FAIL: no error for invalid source soapyy\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_int_out_of_range(void) {
    static const char* ini = "[input]\n"
                             "source = \"rtl\"\n"
                             "rtl_device = 999\n"; // device index out of range [0, 255]

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);
    (void)rc;

    int result = 0;
    // Should have a warning for out-of-range value
    if (diags.warning_count == 0) {
        DSD_FPRINTF(stderr, "FAIL: no warning for out-of-range rtl_device=999\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

/* rtl_bw_khz takes the selectable DSP bandwidths, 72 kHz among them, with no warning; any other value warns with the list
   and the 48 kHz default that runs instead, inside the schema's range (60) or outside it (96). */
static int
test_rtl_bw_khz_selectable_list(void) {
    static const struct {
        const char* value;
        const char* want; /* the warning, or NULL for none */
    } cases[] = {
        {"72", NULL},
        {"48", NULL},
        {"4", NULL},
        {"60", "Value 60 is not a DSP bandwidth (4, 6, 8, 12, 16, 24, 48 or 72 kHz); 48 kHz is used"},
        {"96", "Value 96 is not a DSP bandwidth (4, 6, 8, 12, 16, 24, 48 or 72 kHz); 48 kHz is used"},
    };

    int result = 0;
    for (const auto& c : cases) {
        char ini[128];
        DSD_SNPRINTF(ini, sizeof ini, "[input]\nsource = \"rtl\"\nrtl_freq = \"420.1M\"\nrtl_bw_khz = %s\n", c.value);
        char path[DSD_TEST_PATH_MAX];
        if (write_temp_config(ini, path, sizeof path) != 0) {
            return 1;
        }
        dsdcfg_diagnostics_t diags;
        DSD_MEMSET(&diags, 0, sizeof(diags));
        (void)dsd_user_config_validate(path, &diags);
        const int want_warnings = c.want ? 1 : 0;
        int matched = 0;
        for (int i = 0; i < diags.count; i++) {
            if (c.want && strcmp(diags.items[i].key, "rtl_bw_khz") == 0
                && strcmp(diags.items[i].message, c.want) == 0) {
                matched++;
            }
        }
        if (diags.error_count != 0 || diags.warning_count != want_warnings || matched != want_warnings) {
            DSD_FPRINTF(stderr, "FAIL: rtl_bw_khz = %s: %d error(s), %d warning(s), %d matching\n", c.value,
                        diags.error_count, diags.warning_count, matched);
            dsdcfg_diags_print(&diags, stderr, path);
            result = 1;
        }
        dsdcfg_diags_free(&diags);
        (void)remove(path);
    }
    return result;
}

static int
test_int_out_of_range_negative_max(void) {
    // rtl_sql has range [-120, 0], so positive values are out of range
    static const char* ini = "[input]\n"
                             "source = \"rtl\"\n"
                             "rtl_sql = 10\n"; // out of range [-120, 0]

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);
    (void)rc;

    int result = 0;
    // Should have a warning for out-of-range value
    if (diags.warning_count == 0) {
        DSD_FPRINTF(stderr, "FAIL: no warning for out-of-range rtl_sql=10\n");
        result = 1;
    }

    // Check that the warning mentions the out-of-range value
    int found_warning = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level == DSDCFG_DIAG_WARNING && strstr(diags.items[i].key, "rtl_sql")
            && strstr(diags.items[i].message, "out of range")) {
            found_warning = 1;
            break;
        }
    }
    if (!found_warning) {
        DSD_FPRINTF(stderr, "FAIL: missing out-of-range warning for rtl_sql=10\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

/* Each scan-voice millisecond key warns below its 100 ms floor; one case per key so a
 * regression in either key's schema bounds is caught on its own. */
static int
run_scan_voice_ms_out_of_range_case(const char* key) {
    char ini[128];
    DSD_SNPRINTF(ini, sizeof ini, "[trunking]\n%s = 50\n", key);

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);
    (void)rc;

    int result = 0;
    if (diags.warning_count == 0) {
        DSD_FPRINTF(stderr, "FAIL: no warning for out-of-range %s=50\n", key);
        result = 1;
    }

    int found_warning = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level == DSDCFG_DIAG_WARNING && strstr(diags.items[i].key, key)
            && strstr(diags.items[i].message, "out of range")) {
            found_warning = 1;
            break;
        }
    }
    if (!found_warning) {
        DSD_FPRINTF(stderr, "FAIL: missing out-of-range warning for %s=50\n", key);
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_scan_voice_ms_out_of_range(void) {
    int rc = 0;
    rc |= run_scan_voice_ms_out_of_range_case("scan_voice_qualify_ms");
    rc |= run_scan_voice_ms_out_of_range_case("scan_voice_hold_ms");
    return rc;
}

/* The loader is deliberately range-free, so a 1..999 cap - a value the engine treats as
 * disabled - is only caught here. It is a WARNING, not an error: the rest of the config still
 * loads, matching how an unknown key is treated. */
static int
run_scan_max_visit_ms_case(const char* ini, int expect_warning) {
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    (void)dsd_user_config_validate(path, &diags);

    int result = 0;
    int found = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level == DSDCFG_DIAG_WARNING && strstr(diags.items[i].key, "scan_max_visit_ms")) {
            found++;
        }
    }
    if (expect_warning && found == 0) {
        DSD_FPRINTF(stderr, "FAIL: expected a scan_max_visit_ms warning for:\n%s", ini);
        result = 1;
    }
    if (!expect_warning && found != 0) {
        DSD_FPRINTF(stderr, "FAIL: unexpected %d scan_max_visit_ms warning(s) for:\n%s", found, ini);
        result = 1;
    }
    if (diags.error_count != 0) {
        DSD_FPRINTF(stderr, "FAIL: scan_max_visit_ms case reported %d error(s) for:\n%s", diags.error_count, ini);
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_scan_max_visit_ms_validation(void) {
    int rc = 0;
    /* Below the 1000 ms floor: inside the schema window (min 0) but ignored by the engine. */
    rc |= run_scan_max_visit_ms_case("[trunking]\nscan_max_visit_ms = 500\n", 1);
    /* Above the ceiling: the schema walk warns. */
    rc |= run_scan_max_visit_ms_case("[trunking]\nscan_max_visit_ms = 3600001\n", 1);
    /* 0 disables the cap, and both bounds of the accepted window are silent. */
    rc |= run_scan_max_visit_ms_case("[trunking]\nscan_max_visit_ms = 0\n", 0);
    rc |= run_scan_max_visit_ms_case("[trunking]\nscan_max_visit_ms = 1000\n", 0);
    rc |= run_scan_max_visit_ms_case("[trunking]\nscan_max_visit_ms = 3600000\n", 0);
    /* The composed rule is paired onto profiles the same way the other composed rules are. */
    rc |= run_scan_max_visit_ms_case("[profile.cap]\ntrunking.scan_max_visit_ms = 500\n", 1);
    return rc;
}

/* The skip-silent reading length (#834): [trunking] scan_skip_silent_ms takes 0 or 10..500. The loader refuses any other
 * value and keeps the one it had, so 1..9, past 500 and negative are each an ERROR naming the window, at the top level
 * and in a profile alike; text that is no whole number is the schema walk's integer error. 0, 10, 85 and 500 are
 * silent. @p level is DSDCFG_DIAG_ERROR, or -1 for no diagnostic at all. */
static int
run_scan_skip_silent_ms_case(const char* ini, const char* section, const char* key, int level, const char* text) {
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    (void)dsd_user_config_validate(path, &diags);

    int found = 0;
    for (int i = 0; i < diags.count; i++) {
        if (strcmp(diags.items[i].section, section) == 0 && strcmp(diags.items[i].key, key) == 0) {
            found++;
            if ((int)diags.items[i].level != level || (text && !strstr(diags.items[i].message, text))) {
                found += 100;
            }
        }
    }
    const int want = level < 0 ? 0 : 1;
    int result = 0;
    if (found != want || diags.count != want) {
        DSD_FPRINTF(stderr, "FAIL: %s: %d diagnostic(s) on %s.%s, %d in all, want %d\n", ini, found, section, key,
                    diags.count, want);
        for (int i = 0; i < diags.count; i++) {
            DSD_FPRINTF(stderr, "  %s.%s: %s\n", diags.items[i].section, diags.items[i].key, diags.items[i].message);
        }
        result = 1;
    }
    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_scan_skip_silent_ms_validation(void) {
    static const char* const window = "use 0 for the calibrated reading or 10..500";
    int rc = 0;
    for (const char* value : {"0", "10", "85", "500"}) {
        char ini[128];
        DSD_SNPRINTF(ini, sizeof ini, "[trunking]\nscan_skip_silent_ms = %s\n", value);
        rc |= run_scan_skip_silent_ms_case(ini, "trunking", "scan_skip_silent_ms", -1, NULL);
        DSD_SNPRINTF(ini, sizeof ini, "[profile.quick]\ntrunking.scan_skip_silent_ms = %s\n", value);
        rc |= run_scan_skip_silent_ms_case(ini, "profile.quick", "trunking.scan_skip_silent_ms", -1, NULL);
    }
    for (const char* value : {"1", "9", "501", "-10"}) {
        char ini[128];
        char text[96];
        DSD_SNPRINTF(text, sizeof text, "Value %s is refused, not clamped; %s", value, window);
        DSD_SNPRINTF(ini, sizeof ini, "[trunking]\nscan_skip_silent_ms = %s\n", value);
        rc |= run_scan_skip_silent_ms_case(ini, "trunking", "scan_skip_silent_ms", DSDCFG_DIAG_ERROR, text);
        DSD_SNPRINTF(ini, sizeof ini, "[profile.quick]\ntrunking.scan_skip_silent_ms = %s\n", value);
        rc |=
            run_scan_skip_silent_ms_case(ini, "profile.quick", "trunking.scan_skip_silent_ms", DSDCFG_DIAG_ERROR, text);
    }
    for (const char* value : {"abc", "50ms"}) {
        char ini[128];
        const char* text = "Invalid integer value"; /* the value is never quoted (issue #931) */
        DSD_SNPRINTF(ini, sizeof ini, "[trunking]\nscan_skip_silent_ms = %s\n", value);
        rc |= run_scan_skip_silent_ms_case(ini, "trunking", "scan_skip_silent_ms", DSDCFG_DIAG_ERROR, text);
        DSD_SNPRINTF(ini, sizeof ini, "[profile.quick]\ntrunking.scan_skip_silent_ms = %s\n", value);
        rc |=
            run_scan_skip_silent_ms_case(ini, "profile.quick", "trunking.scan_skip_silent_ms", DSDCFG_DIAG_ERROR, text);
    }
    return rc;
}

/* [input] rtl_serial names the dongle exactly: a serial the RTL-SDR input refuses (':' or '"' in it, a space at either
 * end, a control character or past DSD_RTL_SERIAL_MAX bytes) is an ERROR, since the loader marks it refused and the next
 * start refuses the input. An empty one (select by rtl_device), and serials with spaces inside, '#', ';', '=' or digits
 * only, are silent: the quoted value reads back whole. */
static int
test_rtl_serial_validation(void) {
    static const char* const why = "Not a serial the RTL-SDR input can open";
    int rc = 0;
    for (const char* value : {"\"\"", "\"00000001\"", "\"A B#;=x\"", "1090", "\"SN 1\""}) {
        char ini[128];
        DSD_SNPRINTF(ini, sizeof ini, "[input]\nsource = rtl\nrtl_serial = %s\n", value);
        rc |= run_scan_skip_silent_ms_case(ini, "input", "rtl_serial", -1, NULL);
    }
    std::string too_long(DSD_RTL_SERIAL_MAX + 1, 'A');
    const std::string long_ini = "[input]\nrtl_serial = \"" + too_long + "\"\n";
    for (const char* ini : {"[input]\nrtl_serial = \"A:B\"\n", "[input]\nrtl_serial = \" A\"\n",
                            "[input]\nrtl_serial = \"A \"\n", "[input]\nrtl_serial = \"A\tB\"\n", long_ini.c_str()}) {
        rc |= run_scan_skip_silent_ms_case(ini, "input", "rtl_serial", DSDCFG_DIAG_ERROR, why);
    }
    return rc;
}

/* Issue #756: [recording] analog_max_gap_ms. Outside 0..10000 is an ERROR, as an analog width is: the loader refuses
 * it and keeps the value it had, never clamping. A value that is not a whole number is an ERROR too. Both ends of the
 * range, and the 200 ms default, are silent. @p level is DSDCFG_DIAG_ERROR, or -1 for no diagnostic. */
namespace {
int
run_recording_key_case(const char* key, const char* value, int level, const char* text) {
    char ini[128];
    DSD_SNPRINTF(ini, sizeof ini, "[recording]\n%s = %s\n", key, value);
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    (void)dsd_user_config_validate(path, &diags);

    int found = 0;
    for (int i = 0; i < diags.count; i++) {
        if (strcmp(diags.items[i].key, key) == 0) {
            found++;
            if ((int)diags.items[i].level != level || (text && !strstr(diags.items[i].message, text))) {
                found += 100;
            }
        }
    }
    const int want = level < 0 ? 0 : 1;
    int result = 0;
    if (found != want || diags.count != want) {
        DSD_FPRINTF(stderr, "FAIL: %s = %s: %d diagnostic(s) on the key, %d in all, want %d\n", key, value, found,
                    diags.count, want);
        for (int i = 0; i < diags.count; i++) {
            DSD_FPRINTF(stderr, "  %s.%s: %s\n", diags.items[i].section, diags.items[i].key, diags.items[i].message);
        }
        result = 1;
    }
    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

int
run_analog_max_gap_case(const char* value, int level, const char* text) {
    return run_recording_key_case("analog_max_gap_ms", value, level, text);
}

int
test_analog_max_gap_validation(void) {
    int rc = 0;
    rc |= run_analog_max_gap_case("0", -1, NULL);
    rc |= run_analog_max_gap_case("200", -1, NULL);
    rc |= run_analog_max_gap_case("10000", -1, NULL);
    rc |= run_analog_max_gap_case("-1", DSDCFG_DIAG_ERROR, "Value -1 is out of range [0, 10000] and is refused");
    rc |= run_analog_max_gap_case("10001", DSDCFG_DIAG_ERROR, "Value 10001 is out of range [0, 10000] and is refused");
    rc |= run_analog_max_gap_case("99999999999", DSDCFG_DIAG_ERROR, "Invalid integer value");
    rc |= run_analog_max_gap_case("2s", DSDCFG_DIAG_ERROR, "Invalid integer value");
    return rc;
}

/* Issue #668: [recording] analog_preroll_ms (0..1000) is refused outside its range, as the NFM max gap is. */
int
test_analog_preroll_validation(void) {
    int rc = 0;
    rc |= run_recording_key_case("analog_preroll_ms", "0", -1, NULL);
    rc |= run_recording_key_case("analog_preroll_ms", "200", -1, NULL);
    rc |= run_recording_key_case("analog_preroll_ms", "1000", -1, NULL);
    rc |= run_recording_key_case("analog_preroll_ms", "-1", DSDCFG_DIAG_ERROR,
                                 "Value -1 is out of range [0, 1000] and is refused");
    rc |= run_recording_key_case("analog_preroll_ms", "1001", DSDCFG_DIAG_ERROR,
                                 "Value 1001 is out of range [0, 1000] and is refused");
    rc |= run_recording_key_case("analog_preroll_ms", "2s", DSDCFG_DIAG_ERROR, "Invalid integer value");
    return rc;
}

/* Issue #931: [recording] rdio_system_by_frequency takes the project's bool values, and anything else is an ERROR. */
int
test_rdio_system_by_frequency_validation(void) {
    int rc = 0;
    rc |= run_recording_key_case("rdio_system_by_frequency", "true", -1, NULL);
    rc |= run_recording_key_case("rdio_system_by_frequency", "false", -1, NULL);
    rc |= run_recording_key_case("rdio_system_by_frequency", "yes", -1, NULL);
    rc |= run_recording_key_case("rdio_system_by_frequency", "0", -1, NULL);
    rc |= run_recording_key_case("rdio_system_by_frequency", "maybe", DSDCFG_DIAG_ERROR, "Invalid boolean value");
    return rc;
}

/* Issue #668: [recording] rdio_analog_system_id and rdio_analog_talkgroup (0..2147483647, the system ID since issue
 * #931) are refused outside their range, as the NFM max gap is: an ERROR, never the schema walk's clamping warning.
 * Issue #931: rdio_system_id is refused the same way. */
int
test_rdio_analog_validation(void) {
    int rc = 0;
    /* Issue #931 (B7): the loader refuses an invalid or empty rdio_mode, and the validator reports both as errors. */
    rc |= run_recording_key_case("rdio_mode", "DirWatch", -1, NULL);
    rc |= run_recording_key_case("rdio_mode", "dirwach", DSDCFG_DIAG_ERROR, "Invalid value (allowed: ");
    rc |= run_recording_key_case("rdio_mode", "\"\"", DSDCFG_DIAG_ERROR, "Invalid value (allowed: ");
    for (const char* key : {"rdio_system_id", "rdio_analog_system_id"}) {
        rc |= run_recording_key_case(key, "0", -1, NULL);
        rc |= run_recording_key_case(key, "65536", -1, NULL);
        rc |= run_recording_key_case(key, "154437", -1, NULL);
        rc |= run_recording_key_case(key, "2147483647", -1, NULL);
        rc |= run_recording_key_case(key, "-1", DSDCFG_DIAG_ERROR,
                                     "Value -1 is out of range [0, 2147483647] and is refused");
        rc |= run_recording_key_case(key, "2147483648", DSDCFG_DIAG_ERROR, "Invalid integer value");
        rc |= run_recording_key_case(key, "9x", DSDCFG_DIAG_ERROR, "Invalid integer value");
    }
    rc |= run_recording_key_case("rdio_analog_talkgroup", "0", -1, NULL);
    rc |= run_recording_key_case("rdio_analog_talkgroup", "2147483647", -1, NULL);
    rc |= run_recording_key_case("rdio_analog_talkgroup", "-1", DSDCFG_DIAG_ERROR,
                                 "Value -1 is out of range [0, 2147483647] and is refused");
    rc |= run_recording_key_case("rdio_analog_talkgroup", "2147483648", DSDCFG_DIAG_ERROR, "Invalid integer value");
    return rc;
}

/* Issue #931 (gate r1): --validate-config reads a physical line longer than 8191 bytes as one line, an error that
 * quotes none of it: its tail used to be read as a line of its own, and "PRIVATE-SUFFIX=value" past the cut of a key
 * was reported as an unknown key, part of the credential printed. The lines after it keep their numbers. */
int
test_config_line_too_long_validation(void) {
    const std::string prefix = "rdio_api_key = \"";
    const std::string ini = std::string("[recording]\n") + prefix + std::string(8191U - prefix.size(), 'q')
                            + "PRIVATE-SUFFIX=value\"\nno_such_key = 1\n";
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini.c_str(), path, sizeof path) != 0) {
        return 1;
    }
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    (void)dsd_user_config_validate(path, &diags);
    int long_line = 0;
    int unknown_on_3 = 0;
    bool leaked = false;
    for (int i = 0; i < diags.count; i++) {
        if (strstr(diags.items[i].message, "PRIVATE") || strstr(diags.items[i].key, "PRIVATE")
            || strstr(diags.items[i].message, "qqqq") || strstr(diags.items[i].key, "qqqq")) {
            leaked = true;
        }
        if (diags.items[i].level == DSDCFG_DIAG_ERROR && diags.items[i].line_number == 2
            && strstr(diags.items[i].message, "longer than 8191 bytes") != nullptr) {
            long_line++;
        }
        if (diags.items[i].line_number == 3 && strcmp(diags.items[i].key, "no_such_key") == 0) {
            unknown_on_3++;
        }
    }
    int rc = 0;
    if (leaked || long_line != 1 || unknown_on_3 != 1) {
        DSD_FPRINTF(stderr, "FAIL: oversized line: leaked=%d long_line=%d unknown_on_3=%d\n", leaked ? 1 : 0, long_line,
                    unknown_on_3);
        for (int i = 0; i < diags.count; i++) {
            DSD_FPRINTF(stderr, "  %d %s.%.40s: %.80s\n", diags.items[i].line_number, diags.items[i].section,
                        diags.items[i].key, diags.items[i].message);
        }
        rc = 1;
    }
    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return rc;
}

/* Issue #931 (gate r2): --validate-config reads lines by the loader's rule. A line holding a NUL is one error that
 * quotes none of it, and so is an oversized line in an included file, reported against that file
 * (child.ini:1, never the root's include line). */
int
test_config_line_invalid_validation(void) {
    int rc = 0;
    std::string nul_ini = "[recording]\nrdio_api_key = \"PRIVATE";
    nul_ini.push_back('\0');
    nul_ini += "SUFFIX=value\"\nno_such_key = 1\n";
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_config_val_nul");
    if (fd < 0) {
        return 1;
    }
    const ssize_t wr = dsd_write(fd, nul_ini.data(), nul_ini.size());
    (void)dsd_close(fd);
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    if (wr < 0 || (size_t)wr != nul_ini.size()) {
        (void)remove(path);
        return 1;
    }
    (void)dsd_user_config_validate(path, &diags);
    int nul_error = 0;
    bool leaked = false;
    for (int i = 0; i < diags.count; i++) {
        leaked = leaked || strstr(diags.items[i].message, "PRIVATE") || strstr(diags.items[i].key, "PRIVATE")
                 || strstr(diags.items[i].message, "SUFFIX") || strstr(diags.items[i].key, "SUFFIX");
        nul_error += diags.items[i].level == DSDCFG_DIAG_ERROR && diags.items[i].line_number == 2
                     && strstr(diags.items[i].message, "NUL byte") != nullptr;
    }
    if (leaked || nul_error != 1) {
        DSD_FPRINTF(stderr, "FAIL: a line with a NUL: leaked=%d errors=%d\n", leaked ? 1 : 0, nul_error);
        rc = 1;
    }
    dsdcfg_diags_free(&diags);
    (void)remove(path);

    /* An oversized first line of an included file is that file's line 1. */
    char child[DSD_TEST_PATH_MAX];
    const std::string child_ini = std::string("rdio_api_key = \"") + std::string(9000U, 'q') + "\"\n";
    if (write_temp_config(child_ini.c_str(), child, sizeof child) != 0) {
        return 1;
    }
    char root_ini[DSD_TEST_PATH_MAX + 32];
    DSD_SNPRINTF(root_ini, sizeof root_ini, "include = \"%s\"\n", child);
    char root[DSD_TEST_PATH_MAX];
    if (write_temp_config(root_ini, root, sizeof root) != 0) {
        (void)remove(child);
        return 1;
    }
    DSD_MEMSET(&diags, 0, sizeof(diags));
    (void)dsd_user_config_validate(root, &diags);
    int attributed = 0;
    for (int i = 0; i < diags.count; i++) {
        attributed += diags.items[i].line_number == 1 && strstr(diags.items[i].message, "longer than 8191") != nullptr
                      && strstr(diags.items[i].source_path, path_basename(child)) != nullptr;
    }
    if (attributed != 1) {
        DSD_FPRINTF(stderr, "FAIL: an included file's oversized line is not reported against it\n");
        for (int i = 0; i < diags.count; i++) {
            DSD_FPRINTF(stderr, "  %s:%d %.80s\n", diags.items[i].source_path, diags.items[i].line_number,
                        diags.items[i].message);
        }
        rc = 1;
    }
    dsdcfg_diags_free(&diags);
    (void)remove(root);
    (void)remove(child);
    return rc;
}

/* Issue #931 (gate r3fix): --validate-config never quotes a value it refuses: a credential put in an rdio key by
 * mistake is reported by key and expected form, and printed nowhere, whatever the key's type. */
int
test_validation_never_quotes_values(void) {
    int rc = 0;

    static const struct {
        const char* key;
        const char* want;
    } cases[] = {
        {"rdio_system_id", "Invalid integer value"},
        {"rdio_analog_system_id", "Invalid integer value"},
        {"rdio_upload_retries", "Invalid integer value"},
        {"rdio_mode", "Invalid value (allowed: off|dirwatch|api|both)"},
        {"rdio_system_by_frequency", "Invalid boolean value (use true/false/yes/no/1/0)"},
    };

    for (const auto& c : cases) {
        char ini[192];
        DSD_SNPRINTF(ini, sizeof ini, "[recording]\n%s = \"https://u:SENTINELPW@host.invalid/\"\n", c.key);
        char path[DSD_TEST_PATH_MAX];
        if (write_temp_config(ini, path, sizeof path) != 0) {
            return 1;
        }
        dsdcfg_diagnostics_t diags;
        DSD_MEMSET(&diags, 0, sizeof(diags));
        (void)dsd_user_config_validate(path, &diags);
        int want = 0;
        bool leaked = false;
        for (int i = 0; i < diags.count; i++) {
            leaked = leaked || strstr(diags.items[i].message, "SENTINEL") != nullptr;
            want += strcmp(diags.items[i].key, c.key) == 0 && strcmp(diags.items[i].message, c.want) == 0;
        }
        if (leaked || want != 1) {
            DSD_FPRINTF(stderr, "FAIL: %s with a credential: leaked=%d matched=%d\n", c.key, leaked ? 1 : 0, want);
            rc = 1;
        }
        dsdcfg_diags_free(&diags);
        (void)remove(path);
    }
    return rc;
}

/* Issue #931 (gate r3): --validate-config parses an include directive from the whole line, as the loader does, so a
 * directive after 1030 spaces still has its file checked: the child's 9001-byte comment line is an error reported
 * against the child, and the validation fails. */
int
test_config_include_after_long_indent_validation(void) {
    char child[DSD_TEST_PATH_MAX];
    const std::string child_ini = std::string("#") + std::string(9000U, 'c') + "\n[recording]\nrdio_system_id = 5\n";
    if (write_temp_config(child_ini.c_str(), child, sizeof child) != 0) {
        return 1;
    }
    const std::string root_ini = std::string(1030U, ' ') + "include = \"" + child + "\"\n";
    char root[DSD_TEST_PATH_MAX];
    if (write_temp_config(root_ini.c_str(), root, sizeof root) != 0) {
        (void)remove(child);
        return 1;
    }
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    const int rc_validate = dsd_user_config_validate(root, &diags);
    int child_errors = 0;
    for (int i = 0; i < diags.count; i++) {
        child_errors += diags.items[i].level == DSDCFG_DIAG_ERROR && diags.items[i].line_number == 1
                        && strstr(diags.items[i].source_path, path_basename(child)) != nullptr;
    }
    int rc = 0;
    if (rc_validate == 0 || child_errors != 1) {
        DSD_FPRINTF(stderr, "FAIL: an include after a long indent: rc=%d child errors=%d\n", rc_validate, child_errors);
        for (int i = 0; i < diags.count; i++) {
            DSD_FPRINTF(stderr, "  %s:%d %.80s\n", diags.items[i].source_path, diags.items[i].line_number,
                        diags.items[i].message);
        }
        rc = 1;
    }
    dsdcfg_diags_free(&diags);
    (void)remove(root);
    (void)remove(child);
    return rc;
}

/* Issue #931 (B11): an rdio_api_url or rdio_api_key the loader refuses as too long is an error that never quotes the
 * value; the largest value that fits is none. */
int
test_rdio_credential_length_validation(void) {
    static const struct {
        const char* key;
        size_t capacity;
    } fields[] = {
        {"rdio_api_url", sizeof(dsdneoUserConfig::rdio_api_url)},
        {"rdio_api_key", sizeof(dsdneoUserConfig::rdio_api_key)},
    };

    int rc = 0;
    for (const auto& field : fields) {
        for (size_t len = field.capacity - 1U; len <= field.capacity; len++) {
            std::string value(len, 'q');
            value.replace(0, 10, "SECRETMARK");
            const std::string ini = std::string("[recording]\n") + field.key + " = \"" + value + "\"\n";
            char path[DSD_TEST_PATH_MAX];
            if (write_temp_config(ini.c_str(), path, sizeof path) != 0) {
                return 1;
            }
            dsdcfg_diagnostics_t diags;
            DSD_MEMSET(&diags, 0, sizeof(diags));
            (void)dsd_user_config_validate(path, &diags);
            const bool fits = len < field.capacity;
            bool ok = diags.count == (fits ? 0 : 1);
            for (int i = 0; i < diags.count; i++) {
                ok = ok && diags.items[i].level == DSDCFG_DIAG_ERROR && strcmp(diags.items[i].key, field.key) == 0
                     && strstr(diags.items[i].message, "too long") != nullptr
                     && strstr(diags.items[i].message, "SECRETMARK") == nullptr;
            }
            if (!ok) {
                DSD_FPRINTF(stderr, "FAIL: %s of %zu bytes: %d diagnostic(s)\n", field.key, len, diags.count);
                for (int i = 0; i < diags.count; i++) {
                    DSD_FPRINTF(stderr, "  %s.%s: %s\n", diags.items[i].section, diags.items[i].key,
                                diags.items[i].message);
                }
                rc = 1;
            }
            dsdcfg_diags_free(&diags);
            (void)remove(path);
        }
    }
    return rc;
}

/* Issue #947 B1: [input] pulse_source and [output] pulse_sink (and their aliases pulse_input, pulse_output) hold a
 * device name of up to DSD_AUDIO_DEVICE_NAME_MAX bytes, ':' and all, whole; the loader kept 255. One byte more is an
 * error naming the limit, and the config does not load at all (DSD_USER_CONFIG_DEVICE_NAME_REFUSED), so nothing of it
 * opens the default device, or a cut name, in place of the one named. */
int
test_pulse_source_length(void) {
    int rc = 0;
    for (const char* key : {"pulse_source", "pulse_input", "pulse_sink", "pulse_output"}) {
        const bool out = strcmp(key, "pulse_sink") == 0 || strcmp(key, "pulse_output") == 0;
        for (size_t len :
             {(size_t)255U, (size_t)256U, (size_t)DSD_AUDIO_DEVICE_NAME_MAX, (size_t)DSD_AUDIO_DEVICE_NAME_MAX + 1U}) {
            std::string value(len, 'r');
            value.replace(0, 13, "Receiver:USB:");
            const std::string ini =
                std::string(out ? "[output]\nbackend = \"pulse\"\n" : "[input]\nsource = \"pulse\"\n") + key + " = \""
                + value + "\"\n[recording]\nrdio_system_id = 154\n";
            char path[DSD_TEST_PATH_MAX];
            if (write_temp_config(ini.c_str(), path, sizeof path) != 0) {
                return 1;
            }
            const bool fits = len <= DSD_AUDIO_DEVICE_NAME_MAX;
            dsdcfg_diagnostics_t diags;
            DSD_MEMSET(&diags, 0, sizeof(diags));
            (void)dsd_user_config_validate(path, &diags);
            bool ok = diags.count == (fits ? 0 : 1);
            for (int i = 0; i < diags.count; i++) {
                ok = ok && diags.items[i].level == DSDCFG_DIAG_ERROR && strcmp(diags.items[i].key, key) == 0
                     && strstr(diags.items[i].message, "511 bytes") != nullptr
                     && strstr(diags.items[i].message, "not loaded") != nullptr;
            }
            static dsdneoUserConfig cfg;
            DSD_MEMSET(&cfg, 0, sizeof cfg);
            const int load_rc = dsd_user_config_load(path, &cfg);
            ok = ok && load_rc == (fits ? 0 : DSD_USER_CONFIG_DEVICE_NAME_REFUSED);
            ok = ok && strcmp(out ? cfg.pulse_output : cfg.pulse_input, fits ? value.c_str() : "") == 0;
            /* Nothing of a refused file is kept: its other keys neither. */
            ok = ok && cfg.rdio_system_id == (fits ? 154 : 0);
            if (!ok) {
                DSD_FPRINTF(stderr, "FAIL: %s of %zu bytes: %d diagnostic(s), load %d, loaded %zu bytes\n", key, len,
                            diags.count, load_rc, strlen(out ? cfg.pulse_output : cfg.pulse_input));
                rc = 1;
            }
            dsdcfg_diags_free(&diags);
            (void)remove(path);
        }
    }
    return rc;
}

/* Whether @p text holds the whole line @p line, read as the loader reads a line: up to an LF, a CR before it dropped. A
   save writes in text mode, so its lines end in CRLF on Windows. */
static bool
has_logical_line(const std::string& text, const char* line) {
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        size_t len = end - start;
        if (len > 0 && text[start + len - 1] == '\r') {
            len--;
        }
        if (text.compare(start, len, line) == 0 && strlen(line) == len) {
            return true;
        }
        start = end + 1;
    }
    return false;
}

/* @p text with each line ending written as CRLF, as a text-mode save writes it on Windows: an LF a CR already precedes
   (a Windows save read back) is left as it is, so the conversion is the same however often it runs. */
static std::string
with_crlf(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) {
            out += '\r';
        }
        out += text[i];
    }
    return out;
}

/* The bytes of the file at @p path into @p text; 0, or 1 when it does not read. */
static int
read_file_text(const char* path, std::string* text) {
    text->clear();
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (!fp) {
        return 1;
    }
    char buf[4096];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof buf, fp)) > 0) {
        text->append(buf, n);
    }
    fclose(fp);
    return 0;
}

/* A save, over a file holding @p before, of a config naming @p source as pulse_source and @p sink as pulse_sink (NULL:
   a pulse_sink of 512 bytes with no terminator in its field): the save's result in *@p save_rc, the file's text after
   it in @p text, and the config loaded back from it into *@p back (and checked by --validate-config: its diagnostics in
   *@p diag_count). 0, or 1 when a fixture step failed. */
static int
save_device_names(const char* before, const char* source, const char* sink, int* save_rc, std::string* text,
                  dsdneoUserConfig* back, int* diag_count) {
    static dsdneoUserConfig cfg;
    dsd_user_config_init(&cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_PULSE;
    DSD_SNPRINTF(cfg.pulse_input, sizeof cfg.pulse_input, "%s", source);
    cfg.has_output = 1;
    cfg.output_backend = DSDCFG_OUTPUT_PULSE;
    if (sink) {
        DSD_SNPRINTF(cfg.pulse_output, sizeof cfg.pulse_output, "%s", sink);
    } else {
        DSD_MEMSET(cfg.pulse_output, 'n', sizeof cfg.pulse_output);
        DSD_MEMSET(&cfg.frontend_kind, 0, sizeof cfg.frontend_kind); /* a zero byte just past the field */
    }
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(before, path, sizeof path) != 0) {
        return 1;
    }
    *save_rc = dsd_user_config_save_atomic(path, &cfg);
    DSD_MEMSET(back, 0, sizeof *back);
    int rc = read_file_text(path, text);
    if (*save_rc == 0) {
        rc |= dsd_user_config_load(path, back) != 0;
        dsdcfg_diagnostics_t diags;
        DSD_MEMSET(&diags, 0, sizeof(diags));
        (void)dsd_user_config_validate(path, &diags);
        *diag_count = diags.count;
        dsdcfg_diags_free(&diags);
    }
    (void)remove(path);
    return rc;
}

/* save_device_names() with @p name as both names. */
static int
save_device_name(const char* before, const char* name, int* save_rc, std::string* text, dsdneoUserConfig* back,
                 int* diag_count) {
    return save_device_names(before, name, name, save_rc, text, back, diag_count);
}

static char g_log_text[4096];

static void
capture_log(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    const size_t used = strlen(g_log_text);
    if (text && used < sizeof g_log_text - 1U) {
        DSD_SNPRINTF(g_log_text + used, sizeof g_log_text - used, "%s", text);
    }
}

/* Issue #947: pulse_source and pulse_sink hold a device name literally, as they always have, so a config saved before
   keeps naming the same device (a %XX form read "Receiver%20USB" as "Receiver USB"). A save writes a name literally
   when the real loader reads its line back unchanged, judged by what breaks the physical line or its parsing: a tab,
   a CR, another control byte, ';' or '#' inside the quotes, a '"' with no comment character after it, '%', and spaces
   at either end all survive, and so does a '#' the name's own quotes leave inside quotes on the written line
   (`a"b"#c`). A name the loader would not read back (a line break; a '#' or ';' outside quotes on the written line,
   which the loader cuts at) cannot be held: the save fails and leaves the file as it was, never writing a name that
   reads back as another device, or a marker. Each field is checked on its own: an unholdable sink beside a good
   source, and a sink with no terminator in its field (read no further), fail the save naming pulse_sink. */
int
test_pulse_names_survive_save_and_load(void) {
    int rc = 0;
    static const char* const literal[] = {"Receiver:USB", "50% ; mix",   "Receiver#2", "a\"b",       "%22 literal",
                                          "  spaced  ",   "\"quoted\"",  "USB\tMic",   "cr\rinside", "bell\x01here",
                                          "trailing\r",   "\fform feed", ":",          "a\"b\"#c"};
    static dsdneoUserConfig back;
    std::string text;
    for (const char* name : literal) {
        int save_rc = -1;
        int diags = -1;
        const int failed = save_device_name("", name, &save_rc, &text, &back, &diags);
        /* The saved lines as whole lines, whatever their ending: a Windows save writes CRLF, checked here too. */
        const std::string source_line = std::string("pulse_source = \"") + name + "\"";
        const std::string sink_line = std::string("pulse_sink = \"") + name + "\"";
        const bool written = has_logical_line(text, source_line.c_str()) && has_logical_line(text, sink_line.c_str())
                             && has_logical_line(with_crlf(text), source_line.c_str())
                             && has_logical_line(with_crlf(with_crlf(text)), sink_line.c_str());
        if (failed || save_rc != 0 || !written || strcmp(back.pulse_input, name) != 0
            || strcmp(back.pulse_output, name) != 0 || diags != 0) {
            DSD_FPRINTF(stderr, "FAIL: device name [%s]: save %d, written %d, back [%s] / [%s], %d diag(s)\n", name,
                        save_rc, written ? 1 : 0, back.pulse_input, back.pulse_output, diags);
            rc = 1;
        }
    }
    static const char before[] = "[input]\nsource = \"pulse\"\npulse_source = \"Kept\"\n";
    static const char* const unholdable[] = {"Receiver\"#1", "a\";b", "line\nbreak", "crlf\r\nbreak"};
    for (const char* name : unholdable) {
        int save_rc = 0;
        int diags = 0;
        g_log_text[0] = '\0';
        dsd_neo_log_set_tap(capture_log, NULL);
        const int failed = save_device_name(before, name, &save_rc, &text, &back, &diags);
        dsd_neo_log_set_tap(NULL, NULL);
        if (failed || save_rc == 0 || text != before || strstr(g_log_text, "pulse_source") == nullptr) {
            DSD_FPRINTF(stderr, "FAIL: device name the loader would not read back: save %d, file %s (log: '%.200s')\n",
                        save_rc, text == before ? "kept" : "changed", g_log_text);
            rc = 1;
        }
    }
    static const char* const sink_only[] = {"Receiver\"#1", "line\nbreak", nullptr};
    for (const char* sink : sink_only) {
        int save_rc = 0;
        int diags = 0;
        g_log_text[0] = '\0';
        dsd_neo_log_set_tap(capture_log, NULL);
        const int failed = save_device_names(before, "Good source", sink, &save_rc, &text, &back, &diags);
        dsd_neo_log_set_tap(NULL, NULL);
        if (failed || save_rc == 0 || text != before || strstr(g_log_text, "pulse_sink") == nullptr) {
            DSD_FPRINTF(stderr, "FAIL: sink %s beside a good source: save %d, file %s (log: '%.200s')\n",
                        sink ? "the loader would not read back" : "with no terminator", save_rc,
                        text == before ? "kept" : "changed", g_log_text);
            rc = 1;
        }
    }
    /* A config written before: its names load literally, '%' and all. */
    const char* legacy = "[input]\nsource = \"pulse\"\npulse_source = \"Receiver%20USB\"\n"
                         "[output]\nbackend = \"pulse\"\npulse_sink = \"Speaker%00Left\"\n";
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(legacy, path, sizeof path) != 0) {
        return 1;
    }
    DSD_MEMSET(&back, 0, sizeof back);
    if (dsd_user_config_load(path, &back) != 0 || strcmp(back.pulse_input, "Receiver%20USB") != 0
        || strcmp(back.pulse_output, "Speaker%00Left") != 0) {
        DSD_FPRINTF(stderr, "FAIL: a saved config's names: [%s] / [%s]\n", back.pulse_input, back.pulse_output);
        rc = 1;
    }
    (void)remove(path);
    /* The conversion the line checks use is the same however often it runs: a Windows save read back already ends its
       lines in CRLF. */
    if (with_crlf("a\nb\r\nc\n") != "a\r\nb\r\nc\r\n" || with_crlf(with_crlf("a\nb\n")) != with_crlf("a\nb\n")) {
        DSD_FPRINTF(stderr, "FAIL: the CRLF conversion is not idempotent\n");
        rc = 1;
    }
    return rc;
}

/* Issue #888: [recording] rdio_unknown_talkgroup (0..2147483647) is refused outside its range, as the analog talkgroup
 * is: an ERROR, never the schema walk's clamping warning. */
int
test_rdio_unknown_talkgroup_validation(void) {
    int rc = 0;
    rc |= run_recording_key_case("rdio_unknown_talkgroup", "0", -1, NULL);
    rc |= run_recording_key_case("rdio_unknown_talkgroup", "2147483647", -1, NULL);
    rc |= run_recording_key_case("rdio_unknown_talkgroup", "-1", DSDCFG_DIAG_ERROR,
                                 "Value -1 is out of range [0, 2147483647] and is refused");
    rc |= run_recording_key_case("rdio_unknown_talkgroup", "2147483648", DSDCFG_DIAG_ERROR, "Invalid integer value");
    rc |= run_recording_key_case("rdio_unknown_talkgroup", "9x", DSDCFG_DIAG_ERROR, "Invalid integer value");
    return rc;
}
} // namespace

/* Issue #525: [analog] nfm_bandwidth_hz. A width outside 8000..25000 Hz, or anything but whole Hz, is an ERROR
 * (never a warning the loader would clamp); so is an explicit width the configured RTL DSP bandwidth cannot filter,
 * but only where that bandwidth sets the DSP rate (rtl and rtltcp) and the analog preset uses the width. An empty
 * @p message expects no diagnostic at all on the key. */
static int
run_analog_width_case(const char* ini, const char* message, const char* message2) {
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    (void)dsd_user_config_validate(path, &diags);

    int result = 0;
    int matched = 0;
    int on_key = 0;
    for (int i = 0; i < diags.count; i++) {
        const dsdcfg_diagnostic_t* d = &diags.items[i];
        /* A profile line reports its section.key split at the dot, so the message names the setting there. */
        if (strstr(d->key, "nfm_bandwidth_hz") == NULL && strstr(d->message, "NFM bandwidth") == NULL) {
            if (strstr(d->message, "Unknown section") || strstr(d->message, "Unknown key")) {
                DSD_FPRINTF(stderr, "FAIL: [analog] is not known to the schema: %s\n", d->message);
                result = 1;
            }
            continue;
        }
        on_key++;
        if (message[0] != '\0' && d->level == DSDCFG_DIAG_ERROR && strstr(d->message, message)
            && (!message2 || strstr(d->message, message2))) {
            matched++;
        }
    }
    if (message[0] == '\0' && (on_key != 0 || diags.error_count != 0)) {
        DSD_FPRINTF(stderr, "FAIL: expected no diagnostics, got %d on the key and %d error(s) for:\n%s", on_key,
                    diags.error_count, ini);
        result = 1;
    }
    if (message[0] != '\0' && matched != 1) {
        DSD_FPRINTF(stderr, "FAIL: expected one nfm_bandwidth_hz error naming \"%s\"%s%s (got %d of %d) for:\n%s",
                    message, message2 ? " and " : "", message2 ? message2 : "", matched, on_key, ini);
        for (int i = 0; i < diags.count; i++) {
            DSD_FPRINTF(stderr, "  diag: [%s] %s: %s\n", diags.items[i].section, diags.items[i].key,
                        diags.items[i].message);
        }
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_analog_nfm_bandwidth_validation(void) {
    int rc = 0;
    rc |= run_analog_width_case("[analog]\nnfm_bandwidth_hz = 12500\n", "", NULL);
    rc |= run_analog_width_case("[analog]\nnfm_bandwidth_hz = 8000\n", "", NULL);
    rc |= run_analog_width_case("[analog]\nnfm_bandwidth_hz = 25000\n", "", NULL);
    /* Out of range and malformed: the value, the range and the unit are in the message. */
    rc |= run_analog_width_case("[analog]\nnfm_bandwidth_hz = 7999\n", "7999 Hz", "8000 to 25000");
    rc |= run_analog_width_case("[analog]\nnfm_bandwidth_hz = 25001\n", "25001 Hz", "8000 to 25000");
    rc |= run_analog_width_case("[analog]\nnfm_bandwidth_hz = 0\n", "0 Hz", "8000 to 25000");
    rc |= run_analog_width_case("[analog]\nnfm_bandwidth_hz = 12.5k\n", "whole number of Hz", "12.5k");
    rc |= run_analog_width_case("[profile.narrow]\nanalog.nfm_bandwidth_hz = 30000\n", "30000 Hz", "8000 to 25000");

    /* The composed rate rule: the width against the DSP rate rtl_bw_khz gives an RTL or rtl_tcp input that startup
       builds with it (an rtl_freq, and for rtl_tcp a host). */
    rc |= run_analog_width_case("[input]\nsource = \"rtl\"\nrtl_freq = \"146.52M\"\nrtl_bw_khz = 24\n[mode]\n"
                                "decode = \"analog\"\n[analog]\nnfm_bandwidth_hz = 25000\n",
                                "does not fit the 24 kHz DSP rate", "set the RTL DSP bandwidth to 48 or 72 kHz");
    rc |= run_analog_width_case("[input]\nsource = \"rtltcp\"\nrtltcp_host = \"127.0.0.1\"\nrtl_freq = \"146.52M\"\n"
                                "rtl_bw_khz = 16\n[mode]\ndecode = \"analog\"\n[analog]\nnfm_bandwidth_hz = 16000\n",
                                "does not fit the 16 kHz DSP rate", "24, 48 or 72 kHz");
    rc |= run_analog_width_case("[input]\nsource = \"rtl\"\nrtl_freq = \"146.52M\"\nrtl_bw_khz = 16\n[mode]\n"
                                "decode = \"analog\"\n[analog]\nnfm_bandwidth_hz = 12500\n",
                                "", NULL);
    /* rtl_bw_khz left out is the 48 kHz default, which fits every NFM width. */
    rc |= run_analog_width_case("[input]\nsource = \"rtl\"\nrtl_freq = \"146.52M\"\n[mode]\ndecode = \"analog\"\n"
                                "[analog]\nnfm_bandwidth_hz = 25000\n",
                                "", NULL);
    /* Without rtl_freq, startup does not build the input with rtl_bw_khz: an rtl source leaves the input as it was,
       and rtl_tcp connects as "rtltcp:host:port" at the 48 kHz default, where 25 kHz runs. */
    rc |= run_analog_width_case("[input]\nsource = \"rtl\"\nrtl_bw_khz = 24\n[mode]\ndecode = \"analog\"\n"
                                "[analog]\nnfm_bandwidth_hz = 25000\n",
                                "", NULL);
    rc |= run_analog_width_case("[input]\nsource = \"rtltcp\"\nrtltcp_host = \"127.0.0.1\"\nrtltcp_port = 1234\n"
                                "rtl_bw_khz = 24\n[mode]\ndecode = \"analog\"\n[analog]\nnfm_bandwidth_hz = 25000\n",
                                "", NULL);
    /* Not the analog preset: the width is not in use. */
    rc |= run_analog_width_case("[input]\nsource = \"rtl\"\nrtl_freq = \"146.52M\"\nrtl_bw_khz = 24\n[mode]\n"
                                "decode = \"dmr\"\n[analog]\nnfm_bandwidth_hz = 25000\n",
                                "", NULL);
    /* Issue #806: a SoapySDR or Airspy device runs at its DSP bandwidth, so its width is held to it here, as the
       startup check holds it (D5: an Airspy's limits are an RTL-SDR's; a device was left to its stream start
       before). Whether a SoapySDR device delivers a rate stepped to it is known only when it opens. */
    rc |= run_analog_width_case("[input]\nsource = \"soapy\"\nrtl_freq = \"146.52M\"\nrtl_bw_khz = 24\n[mode]\n"
                                "decode = \"analog\"\n[analog]\nnfm_bandwidth_hz = 25000\n",
                                "does not fit the 24 kHz DSP rate", "; set the DSP bandwidth to 48 or 72 kHz");
    rc |= run_analog_width_case("[input]\nsource = \"airspy\"\nrtl_bw_khz = 24\n[mode]\n"
                                "decode = \"analog\"\n[analog]\nnfm_bandwidth_hz = 25000\n",
                                "does not fit the 24 kHz DSP rate", "; set the DSP bandwidth to 48 or 72 kHz");
    rc |= run_analog_width_case("[input]\nsource = \"airspy\"\nrtl_bw_khz = 12\n[mode]\n"
                                "decode = \"analog\"\n[analog]\nnfm_bandwidth_hz = 12500\n",
                                "does not fit the 12 kHz DSP rate", "set the DSP bandwidth to 16, 24, 48 or 72 kHz");
    rc |= run_analog_width_case("[input]\nsource = \"airspy\"\nrtl_bw_khz = 24\n[mode]\n"
                                "decode = \"analog\"\n[analog]\nnfm_bandwidth_hz = 12500\n",
                                "", NULL);
    /* Profiles compose the same rule. */
    rc |= run_analog_width_case("[input]\nsource = \"rtl\"\nrtl_freq = \"146.52M\"\nrtl_bw_khz = 24\n[mode]\n"
                                "decode = \"analog\"\n[profile.wide]\nanalog.nfm_bandwidth_hz = 25000\n",
                                "does not fit the 24 kHz DSP rate", NULL);
    return rc;
}

static int
test_input_warn_db_double_validation(void) {
    // In-range double: no diagnostics for the key
    static const char* valid_ini = "[input]\n"
                                   "source = \"rtl\"\n"
                                   "input_warn_db = -60\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(valid_ini, path, sizeof path) != 0) {
        return 1;
    }

    int result = 0;
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);
    (void)rc;

    for (int i = 0; i < diags.count; i++) {
        if (strstr(diags.items[i].key, "input_warn_db")) {
            DSD_FPRINTF(stderr, "FAIL: valid input_warn_db produced a diagnostic: %s\n", diags.items[i].message);
            result = 1;
        }
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);

    // Below the [-200, 0] window: warning mentioning out of range
    static const char* range_ini = "[input]\n"
                                   "source = \"rtl\"\n"
                                   "input_warn_db = -250\n";
    if (write_temp_config(range_ini, path, sizeof path) != 0) {
        return 1;
    }
    DSD_MEMSET(&diags, 0, sizeof(diags));
    rc = dsd_user_config_validate(path, &diags);
    (void)rc;

    int found_range_warning = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level == DSDCFG_DIAG_WARNING && strstr(diags.items[i].key, "input_warn_db")
            && strstr(diags.items[i].message, "out of range")) {
            found_range_warning = 1;
            break;
        }
    }
    if (!found_range_warning) {
        DSD_FPRINTF(stderr, "FAIL: missing out-of-range warning for input_warn_db=-250\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);

    // Non-numeric value: error mentioning the invalid value
    static const char* junk_ini = "[input]\n"
                                  "source = \"rtl\"\n"
                                  "input_warn_db = abc\n";
    if (write_temp_config(junk_ini, path, sizeof path) != 0) {
        return 1;
    }
    DSD_MEMSET(&diags, 0, sizeof(diags));
    rc = dsd_user_config_validate(path, &diags);
    (void)rc;

    int found_invalid_error = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level == DSDCFG_DIAG_ERROR && strstr(diags.items[i].key, "input_warn_db")
            && strstr(diags.items[i].message, "Invalid numeric value")) {
            found_invalid_error = 1;
            break;
        }
    }
    if (!found_invalid_error) {
        DSD_FPRINTF(stderr, "FAIL: missing invalid-value error for input_warn_db=abc\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_diags_have_line_numbers(void) {
    static const char* ini = "[input]\n"
                             "source = \"pulse\"\n"
                             "bad_key = \"value\"\n"; // line 5

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    dsd_user_config_validate(path, &diags);

    int result = 0;
    // Check that diagnostics have line numbers
    int found_line_num = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].line_number > 0) {
            found_line_num = 1;
            // The bad_key should be on line 5
            if (strstr(diags.items[i].key, "bad_key") && diags.items[i].line_number == 5) {
                break;
            }
        }
    }
    if (diags.count > 0 && !found_line_num) {
        DSD_FPRINTF(stderr, "FAIL: diagnostics missing line numbers\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_empty_config(void) {
    static const char* ini = "";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    // Empty config should not crash and should succeed (no errors)
    int result = 0;
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: empty config returned error %d\n", rc);
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_nonexistent_file(void) {
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate("/nonexistent/path/config.ini", &diags);

    // Should return error for nonexistent file
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: nonexistent file should return error\n");
        dsdcfg_diags_free(&diags);
        return 1;
    }

    dsdcfg_diags_free(&diags);
    return 0;
}

static int
test_profile_invalid_enum(void) {
    // Profile with invalid enum value - should produce error
    static const char* ini = "[input]\n"
                             "source = \"pulse\"\n"
                             "\n"
                             "[profile.test]\n"
                             "mode.decode = \"invalid_mode\"\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    // Should return error for invalid enum in profile
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: profile with invalid enum should cause error\n");
        result = 1;
    }
    if (diags.error_count == 0) {
        DSD_FPRINTF(stderr, "FAIL: no error for invalid enum in profile\n");
        result = 1;
    }

    // The error names the allowed values, never the invalid one (issue #931: a value can be a credential)
    int found_error = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level == DSDCFG_DIAG_ERROR && strstr(diags.items[i].message, "Invalid value (allowed: ")
            && !strstr(diags.items[i].message, "invalid_mode")) {
            found_error = 1;
            break;
        }
    }
    if (!found_error) {
        DSD_FPRINTF(stderr, "FAIL: error doesn't name the allowed values, or quotes invalid_mode\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_profile_int_out_of_range(void) {
    // Profile with out-of-range integer - should produce warning
    static const char* ini = "[input]\n"
                             "source = \"rtl\"\n"
                             "\n"
                             "[profile.test]\n"
                             "input.rtl_device = 999\n"; // out of range [0, 255]

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    dsd_user_config_validate(path, &diags);

    int result = 0;
    // Should have warning for out-of-range value in profile
    if (diags.warning_count == 0) {
        DSD_FPRINTF(stderr, "FAIL: no warning for out-of-range value in profile\n");
        result = 1;
    }

    // Check warning mentions out of range
    int found_warning = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level == DSDCFG_DIAG_WARNING && strstr(diags.items[i].message, "out of range")) {
            found_warning = 1;
            break;
        }
    }
    if (!found_warning) {
        DSD_FPRINTF(stderr, "FAIL: warning doesn't mention out of range for profile value\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_profile_invalid_bool(void) {
    // Profile with invalid boolean - should produce error
    static const char* ini = "[input]\n"
                             "source = \"pulse\"\n"
                             "\n"
                             "[profile.test]\n"
                             "trunking.enabled = \"maybe\"\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    // Should return error for invalid boolean in profile
    if (rc == 0) {
        DSD_FPRINTF(stderr, "FAIL: profile with invalid bool should cause error\n");
        result = 1;
    }
    if (diags.error_count == 0) {
        DSD_FPRINTF(stderr, "FAIL: no error for invalid bool in profile\n");
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_profile_valid_values(void) {
    // Profile with valid values - should pass validation
    static const char* ini = "[input]\n"
                             "source = \"pulse\"\n"
                             "\n"
                             "[profile.p25_trunk]\n"
                             "mode.decode = \"p25p1\"\n"
                             "trunking.enabled = true\n"
                             "input.rtl_gain = 30\n";

    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(ini, path, sizeof path) != 0) {
        return 1;
    }

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));

    int rc = dsd_user_config_validate(path, &diags);

    int result = 0;
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: valid profile config returned error %d\n", rc);
        result = 1;
    }
    if (diags.error_count > 0) {
        DSD_FPRINTF(stderr, "FAIL: valid profile config has %d errors\n", diags.error_count);
        result = 1;
    }

    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_schema_accessors_and_type_names(void) {
    int result = 0;
    int count = dsdcfg_schema_count();
    if (count <= 0) {
        DSD_FPRINTF(stderr, "FAIL: schema count should be positive\n");
        return 1;
    }

    if (dsdcfg_schema_get(-1) != NULL || dsdcfg_schema_get(count) != NULL) {
        DSD_FPRINTF(stderr, "FAIL: schema_get accepted out-of-range index\n");
        result = 1;
    }

    const dsdcfg_schema_entry_t* source = dsdcfg_schema_find("INPUT", "SOURCE");
    if (!source || strcmp(source->section, "input") != 0 || strcmp(source->key, "source") != 0
        || source->type != DSDCFG_TYPE_ENUM || !source->allowed || !strstr(source->allowed, "rtltcp")) {
        DSD_FPRINTF(stderr, "FAIL: schema_find failed for case-insensitive input.source\n");
        result = 1;
    }
    if (dsdcfg_schema_find(NULL, "source") != NULL || dsdcfg_schema_find("input", NULL) != NULL
        || dsdcfg_schema_find("input", "missing") != NULL) {
        DSD_FPRINTF(stderr, "FAIL: schema_find accepted null or unknown key\n");
        result = 1;
    }

    const char* sections[16];
    DSD_MEMSET(sections, 0, sizeof(sections));
    int section_count = dsdcfg_schema_sections(sections, 16);
    if (section_count < 8 || !sections[0] || strcmp(sections[0], "input") != 0) {
        DSD_FPRINTF(stderr, "FAIL: schema_sections did not return expected section list\n");
        result = 1;
    }
    if (dsdcfg_schema_sections(NULL, 16) != 0 || dsdcfg_schema_sections(sections, 0) != 0) {
        DSD_FPRINTF(stderr, "FAIL: schema_sections accepted invalid output arguments\n");
        result = 1;
    }
    const char* one_section[1] = {NULL};
    if (dsdcfg_schema_sections(one_section, 1) != 1 || !one_section[0] || strcmp(one_section[0], "input") != 0) {
        DSD_FPRINTF(stderr, "FAIL: schema_sections did not honor max_sections\n");
        result = 1;
    }

    return result;
}

static int
test_diagnostics_direct_api_and_print_formats(void) {
    dsdcfg_diags_init(NULL);
    dsdcfg_diags_add(NULL, DSDCFG_DIAG_ERROR, 1, "input", "source", "ignored");
    dsdcfg_diags_free(NULL);
    dsdcfg_diags_print(NULL, stderr, NULL);

    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    dsdcfg_diags_init(&diags);
    if (diags.items != NULL || diags.count != 0 || diags.capacity != 0 || diags.error_count != 0
        || diags.warning_count != 0) {
        DSD_FPRINTF(stderr, "FAIL: diagnostics init did not clear structure\n");
        return 1;
    }

    dsdcfg_diags_add(&diags, DSDCFG_DIAG_WARNING, 7, "input", "source", "source warning");
    dsdcfg_diags_add(&diags, DSDCFG_DIAG_ERROR, 9, "mode", "decode", "invalid mode");
    dsdcfg_diags_add(&diags, DSDCFG_DIAG_INFO, 3, "trunking", NULL, "section info");
    dsdcfg_diags_add(&diags, DSDCFG_DIAG_INFO, 0, NULL, NULL, "global info");
    if (diags.count != 4 || diags.warning_count != 1 || diags.error_count != 1) {
        DSD_FPRINTF(stderr, "FAIL: diagnostics counts mismatch\n");
        dsdcfg_diags_free(&diags);
        return 1;
    }

    int result = 0;
    if (strcmp(diags.items[0].section, "input") != 0 || strcmp(diags.items[0].key, "source") != 0
        || strcmp(diags.items[0].message, "source warning") != 0) {
        DSD_FPRINTF(stderr, "FAIL: diagnostic field storage mismatch\n");
        result = 1;
    }

    FILE* tmp = tmpfile();
    if (!tmp) {
        DSD_FPRINTF(stderr, "FAIL: tmpfile() failed\n");
        dsdcfg_diags_free(&diags);
        return 1;
    }

    dsdcfg_diags_print(&diags, tmp, "config.ini");
    if (fseek(tmp, 0, SEEK_SET) != 0) {
        DSD_FPRINTF(stderr, "FAIL: fseek() failed for diagnostics output\n");
        fclose(tmp);
        dsdcfg_diags_free(&diags);
        return 1;
    }
    char output[2048];
    size_t n = fread(output, 1, sizeof(output) - 1U, tmp);
    output[n] = '\0';
    fclose(tmp);

    if (!strstr(output, "config.ini:7: warning [input] source: source warning")
        || !strstr(output, "config.ini:9: error [mode] decode: invalid mode")
        || !strstr(output, "config.ini:3: info [trunking]: section info") || !strstr(output, "info: global info")
        || !strstr(output, "Summary: 1 error(s), 1 warning(s)")) {
        DSD_FPRINTF(stderr, "FAIL: diagnostics path print output mismatch\n%s\n", output);
        result = 1;
    }

    tmp = tmpfile();
    if (!tmp) {
        DSD_FPRINTF(stderr, "FAIL: tmpfile() failed for no-path diagnostics output\n");
        dsdcfg_diags_free(&diags);
        return 1;
    }
    dsdcfg_diags_print(&diags, tmp, NULL);
    if (fseek(tmp, 0, SEEK_SET) != 0) {
        DSD_FPRINTF(stderr, "FAIL: fseek() failed for no-path diagnostics output\n");
        fclose(tmp);
        dsdcfg_diags_free(&diags);
        return 1;
    }
    n = fread(output, 1, sizeof(output) - 1U, tmp);
    output[n] = '\0';
    fclose(tmp);
    if (!strstr(output, "line 7: warning [input] source: source warning")) {
        DSD_FPRINTF(stderr, "FAIL: diagnostics no-path line format mismatch\n%s\n", output);
        result = 1;
    }

    dsdcfg_diags_print(&diags, NULL, NULL);
    dsdcfg_diags_free(&diags);
    if (diags.items != NULL || diags.count != 0 || diags.capacity != 0 || diags.error_count != 0
        || diags.warning_count != 0) {
        DSD_FPRINTF(stderr, "FAIL: diagnostics free did not clear structure\n");
        result = 1;
    }

    return result;
}

static int
test_dmr_lrrp_ports_validation(void) {
    int result = 0;

    // A well-formed list produces no diagnostic for the key.
    static const char* valid_ini = "[mode]\n"
                                   "dmr_lrrp_ports = \"5000,5001\"\n";
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(valid_ini, path, sizeof path) != 0) {
        return 1;
    }
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    (void)dsd_user_config_validate(path, &diags);
    for (int i = 0; i < diags.count; i++) {
        if (strstr(diags.items[i].key, "dmr_lrrp_ports")) {
            DSD_FPRINTF(stderr, "FAIL: valid dmr_lrrp_ports produced a diagnostic: %s\n", diags.items[i].message);
            result = 1;
        }
    }
    dsdcfg_diags_free(&diags);
    (void)remove(path);

    // Two unusable entries (not a number, out of range) are reported once as a warning, not an error.
    static const char* bad_ini = "[mode]\n"
                                 "dmr_lrrp_ports = \"5000,abc,70000\"\n";
    if (write_temp_config(bad_ini, path, sizeof path) != 0) {
        return 1;
    }
    DSD_MEMSET(&diags, 0, sizeof(diags));
    (void)dsd_user_config_validate(path, &diags);
    int found_warning = 0;
    for (int i = 0; i < diags.count; i++) {
        if (strstr(diags.items[i].key, "dmr_lrrp_ports")) {
            if (diags.items[i].level == DSDCFG_DIAG_WARNING && strstr(diags.items[i].message, "ignores 2 entries")) {
                found_warning++;
            } else {
                DSD_FPRINTF(stderr, "FAIL: unexpected dmr_lrrp_ports diagnostic level=%d: %s\n",
                            (int)diags.items[i].level, diags.items[i].message);
                result = 1;
            }
        }
    }
    if (found_warning != 1) {
        DSD_FPRINTF(stderr, "FAIL: expected one dmr_lrrp_ports warning, found %d\n", found_warning);
        result = 1;
    }
    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return result;
}

static int
test_dmr_udp_comp_ports_validation(void) {
    int result = 0;

    // A well-formed list, at the top level or in a profile, produces no diagnostic for the key.
    static const char* valid_ini = "[mode]\n"
                                   "dmr_udp_comp_ports = \"97=4005, 98=4007,127=65535,97=4005\"\n"
                                   "[profile.site]\n"
                                   "mode.dmr_udp_comp_ports = \"95=4001\"\n";
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(valid_ini, path, sizeof path) != 0) {
        return 1;
    }
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    (void)dsd_user_config_validate(path, &diags);
    for (int i = 0; i < diags.count; i++) {
        if (strstr(diags.items[i].key, "dmr_udp_comp_ports")) {
            DSD_FPRINTF(stderr, "FAIL: valid dmr_udp_comp_ports produced a diagnostic: %s\n", diags.items[i].message);
            result = 1;
        }
    }
    dsdcfg_diags_free(&diags);
    (void)remove(path);

    // Four unusable entries (a reserved index, one past 127, a second port for 97, port 0) are reported once as a
    // warning, not an error.
    static const char* bad_ini = "[mode]\n"
                                 "dmr_udp_comp_ports = \"97=4005,50=4005,128=4005,97=4007,98=0\"\n";
    if (write_temp_config(bad_ini, path, sizeof path) != 0) {
        return 1;
    }
    DSD_MEMSET(&diags, 0, sizeof(diags));
    (void)dsd_user_config_validate(path, &diags);
    int found_warning = 0;
    for (int i = 0; i < diags.count; i++) {
        if (strstr(diags.items[i].key, "dmr_udp_comp_ports")) {
            if (diags.items[i].level == DSDCFG_DIAG_WARNING && strstr(diags.items[i].message, "ignores 4 entries")) {
                found_warning++;
            } else {
                DSD_FPRINTF(stderr, "FAIL: unexpected dmr_udp_comp_ports diagnostic level=%d: %s\n",
                            (int)diags.items[i].level, diags.items[i].message);
                result = 1;
            }
        }
    }
    if (found_warning != 1) {
        DSD_FPRINTF(stderr, "FAIL: expected one dmr_udp_comp_ports warning, found %d\n", found_warning);
        result = 1;
    }
    dsdcfg_diags_free(&diags);
    (void)remove(path);

    // A profile's list is checked the same way and the warning names the profile key.
    int warnings = 0;
    int errors = 0;
    if (validate_ini_warning("[profile.site]\nmode.dmr_udp_comp_ports = \"94=4005\"\n", "profile.site",
                             "mode.dmr_udp_comp_ports", "ignores 1 entry", &warnings, &errors)
            != 1
        || errors != 0) {
        DSD_FPRINTF(stderr, "FAIL: expected a profile.site mode.dmr_udp_comp_ports warning (errors=%d)\n", errors);
        result = 1;
    }
    return result;
}

/* Issue #1037 (gate r12): soapy_gains and soapy_settings longer than the key holds are refused by the loader (the
   previous value is kept), so the validator reports them at the same capacity: one byte under passes, the capacity is an
   ERROR. Before, --validate-config --strict-config certified a value startup dropped. */
static int
test_soapy_text_capacity(void) {
    int rc = 0;

    static const struct {
        const char* key;
        size_t capacity;
    } keys[] = {{"soapy_gains", sizeof(dsdneoUserConfig::soapy_gains)},
                {"soapy_settings", sizeof(dsdneoUserConfig::soapy_settings)}};

    for (const auto& k : keys) {
        for (size_t len = k.capacity - 1U; len <= k.capacity; len++) {
            std::string ini =
                std::string("[input]\nsource = \"soapy\"\n") + k.key + " = \"" + std::string(len, 'A') + "\"\n";
            char path[DSD_TEST_PATH_MAX];
            if (write_temp_config(ini.c_str(), path, sizeof path) != 0) {
                return 1;
            }
            dsdcfg_diagnostics_t diags;
            DSD_MEMSET(&diags, 0, sizeof(diags));
            (void)dsd_user_config_validate(path, &diags);
            int errors = 0;
            for (int i = 0; i < diags.count; i++) {
                if (strcmp(diags.items[i].key, k.key) == 0 && diags.items[i].level == DSDCFG_DIAG_ERROR
                    && strstr(diags.items[i].message, "too long") != nullptr) {
                    errors++;
                }
            }
            const int want = len >= k.capacity ? 1 : 0;
            if (errors != want) {
                DSD_FPRINTF(stderr, "FAIL: %s of %zu bytes: %d too-long errors, want %d\n", k.key, len, errors, want);
                rc = 1;
            }
            dsdcfg_diags_free(&diags);
            (void)remove(path);
        }
    }
    return rc;
}

/* Issue #1037: an rtl_freq whose text is no number (with an optional K/M/G suffix) is an ERROR: startup reads it as 0 Hz
   (no frequency), so --validate-config --strict-config must not certify it. A valid frequency, an empty value and an
   explicit zero pass. (iq_freq and if_freq are checked with their source elsewhere.) */
static int
test_frequency_keys_read_whole(void) {
    static const struct {
        const char* key;
        const char* value;
        int want_errors;
    } cases[] = {
        {"rtl_freq", "451abcM", 1},   {"rtl_freq", "451,0125M", 1}, {"rtl_freq", "M", 1}, {"rtl_freq", "nan", 1},
        {"rtl_freq", "451.0125M", 0}, {"rtl_freq", "451012500", 0}, {"rtl_freq", "", 0},  {"rtl_freq", "0", 0},
    };

    int rc = 0;
    for (const auto& c : cases) {
        std::string ini = std::string("[input]\n") + c.key + " = \"" + c.value + "\"\n";
        char path[DSD_TEST_PATH_MAX];
        if (write_temp_config(ini.c_str(), path, sizeof path) != 0) {
            return 1;
        }
        dsdcfg_diagnostics_t diags;
        DSD_MEMSET(&diags, 0, sizeof(diags));
        (void)dsd_user_config_validate(path, &diags);
        int errors = 0;
        for (int i = 0; i < diags.count; i++) {
            if (strcmp(diags.items[i].key, c.key) == 0 && diags.items[i].level == DSDCFG_DIAG_ERROR
                && strstr(diags.items[i].message, "frequency") != nullptr) {
                errors++;
            }
        }
        if (errors != c.want_errors) {
            DSD_FPRINTF(stderr, "FAIL: %s = \"%s\": %d frequency errors, want %d\n", c.key, c.value, errors,
                        c.want_errors);
            rc = 1;
        }
        dsdcfg_diags_free(&diags);
        (void)remove(path);
    }
    return rc;
}

/* Issue #1037: an out-of-range number is quoted with the '.' the config reads, whatever LC_NUMERIC a host set. */
static int
test_out_of_range_message_in_a_comma_locale(void) {
    if (dsd_test_use_comma_numeric_locale() == nullptr) {
        printf("CONFIG_VALIDATION: no comma-decimal locale installed; the comma-locale check is skipped\n");
        return 0;
    }
    char path[DSD_TEST_PATH_MAX];
    int rc = 0;
    if (write_temp_config("[input]\ninput_warn_db = -250.5\n", path, sizeof path) != 0) {
        (void)setlocale(LC_NUMERIC, "C");
        return 1;
    }
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof(diags));
    (void)dsd_user_config_validate(path, &diags);
    (void)setlocale(LC_NUMERIC, "C");
    int found = 0;
    for (int i = 0; i < diags.count; i++) {
        found |= strstr(diags.items[i].message, "Value -250.5 is out of range [-200, 0]") != nullptr ? 1 : 0;
    }
    if (!found) {
        DSD_FPRINTF(stderr, "FAIL: input_warn_db = -250.5 under a comma locale:\n");
        for (int i = 0; i < diags.count; i++) {
            DSD_FPRINTF(stderr, "  %s\n", diags.items[i].message);
        }
        rc = 1;
    }
    dsdcfg_diags_free(&diags);
    (void)remove(path);
    return rc;
}

/* Issue #1043: the validator's printed lines show the file's own control bytes ('[profile.a<ESC>b]', a key holding
   one) as '?', in the section, the key and the message, for a syntax and a composed diagnostic; the diagnostics keep
   the bytes. */
static int
test_diagnostics_print_shows_no_control_bytes(void) {
    static const char k_ini[] = "[mode]\ndecode = \"dmr\"\n\n[profile.a\x1b[2Jb]\nbad\x1bkey\x7f = 1\n"
                                "mode.dmr_lrrp_ports = \"99999999\"\n";
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(k_ini, path, sizeof path) != 0) {
        return 1;
    }
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof diags);
    (void)dsd_user_config_validate(path, &diags);
    (void)remove(path);
    int kept = 0;
    for (int i = 0; i < diags.count; i++) {
        kept |= strchr(diags.items[i].section, '\x1b') != nullptr;
    }
    char out_path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(out_path, sizeof out_path, "config_validation_print");
    FILE* tmp = fd >= 0 ? dsd_test_fdopen(fd, "w+b") : nullptr;
    if (!tmp) {
        if (fd >= 0) {
            (void)dsd_close(fd);
            (void)remove(out_path);
        }
        dsdcfg_diags_free(&diags);
        return 1;
    }
    dsdcfg_diags_print(&diags, tmp, "config.ini");
    std::string output;
    if (fseek(tmp, 0, SEEK_SET) == 0) {
        char buf[1024];
        size_t n = 0;
        while ((n = fread(buf, 1, sizeof buf, tmp)) > 0) {
            output.append(buf, n);
        }
    }
    fclose(tmp);
    (void)remove(out_path);
    dsdcfg_diags_free(&diags);
    const bool control = output.find_first_of("\x1b\x7f") != std::string::npos;
    if (!kept || control || output.find("[profile.a?[2jb] bad?key?") == std::string::npos
        || output.find("[profile.a?[2Jb] mode.dmr_lrrp_ports") == std::string::npos) {
        DSD_FPRINTF(stderr, "FAIL: printed diagnostics carry control bytes (kept %d):\n%s\n", kept, output.c_str());
        return 1;
    }
    return 0;
}

/* Issue #1043: validation composes at most 64 profiles (each composition reopens the file) and fails, never OK, when the
   file has more; a profile spelled twice by case is composed once, so its warning is reported once. */
static int
test_validation_profile_bound_and_folds(void) {
    int rc = 0;
    std::string many;
    for (int i = 1; i <= 66; i++) {
        char header[32];
        DSD_SNPRINTF(header, sizeof header, "[profile.p%02d]\n", i);
        many += header;
    }
    many += "[profile.p67]\nmode.dmr_lrrp_ports = \"99999999\"\n";
    char path[DSD_TEST_PATH_MAX];
    if (write_temp_config(many.c_str(), path, sizeof path) != 0) {
        return 1;
    }
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof diags);
    (void)dsd_user_config_validate(path, &diags);
    (void)remove(path);
    int bound = 0;
    for (int i = 0; i < diags.count; i++) {
        bound |=
            diags.items[i].level == DSDCFG_DIAG_ERROR
            && strcmp(diags.items[i].message, "3 profile sections not checked: validation checks at most 64 profiles")
                   == 0;
    }
    if (!bound || diags.error_count < 1) {
        DSD_FPRINTF(stderr, "FAIL: 67 profiles validated without saying 3 were not checked (%d errors)\n",
                    diags.error_count);
        rc = 1;
    }
    dsdcfg_diags_free(&diags);

    static const char k_dup[] = "[profile.n]\nmode.dmr_lrrp_ports = \"99999999\"\n[profile.N]\nmode.decode = \"dmr\"\n";
    if (write_temp_config(k_dup, path, sizeof path) != 0) {
        return 1;
    }
    DSD_MEMSET(&diags, 0, sizeof diags);
    (void)dsd_user_config_validate(path, &diags);
    (void)remove(path);
    int composed = 0;
    for (int i = 0; i < diags.count; i++) {
        composed += diags.items[i].line_number == 0 && strstr(diags.items[i].key, "dmr_lrrp_ports") != nullptr;
    }
    if (composed != 1) {
        DSD_FPRINTF(stderr, "FAIL: a profile spelled twice by case was composed %d times\n", composed);
        rc = 1;
    }
    dsdcfg_diags_free(&diags);
    return rc;
}

int
main(void) {
    int rc = 0;

    rc |= test_schema_accessors_and_type_names();
    rc |= test_diagnostics_direct_api_and_print_formats();
    rc |= test_diagnostics_print_shows_no_control_bytes();
    rc |= test_validation_profile_bound_and_folds();
    rc |= test_valid_config();
    rc |= test_out_of_range_message_in_a_comma_locale();
    rc |= test_soapy_text_capacity();
    rc |= test_frequency_keys_read_whole();
    rc |= test_receive_unreachable_names_validation();
    rc |= test_persisted_v1_validation_boundary();
    rc |= test_included_persisted_version_validation_boundary();
    rc |= test_included_unknown_and_invalid_value_diagnostics();
    rc |= test_inline_comments_match_composed_loader();
    rc |= test_include_cycle_and_depth_validation();
    rc |= test_trunk_scan_enabled_requires_targets_csv();
    rc |= test_terminal_mouse_wheel_validation();
    rc |= test_trunk_scan_rejects_global_channel_map();
    rc |= test_trunk_scan_rejects_scanner();
    rc |= test_trunk_scan_include_composed_targets_csv_is_valid();
    rc |= test_profile_trunk_scan_rejects_inherited_channel_map();
    rc |= test_trunk_scan_rejects_global_p25_bandplan();
    rc |= test_profile_trunk_scan_rejects_inherited_p25_bandplan();
    rc |= test_profile_trunk_scan_enabled_requires_targets_csv();
    rc |= test_profile_trunk_scan_inherits_base_targets_csv();
    rc |= test_validate_rejects_null_path();
    rc |= test_validate_stream_runs_composed_trunk_scan_checks();
    rc |= test_validate_stream_runs_profile_composed_checks();
    rc |= test_validate_stream_accepts_profile_inherited_targets_csv();
    rc |= test_compat_aliases_validate_without_unknown_key_warnings();
    rc |= test_unknown_key_warning();
    rc |= test_unknown_section_warning();
    rc |= test_invalid_enum_error();
    rc |= test_soapy_source_valid();
    rc |= test_invalid_source_rejected_after_soapy_added();
    rc |= test_int_out_of_range();
    rc |= test_int_out_of_range_negative_max();
    rc |= test_rtl_bw_khz_selectable_list();
    rc |= test_scan_voice_ms_out_of_range();
    rc |= test_scan_max_visit_ms_validation();
    rc |= test_scan_skip_silent_ms_validation();
    rc |= test_rtl_serial_validation();
    rc |= test_analog_max_gap_validation();
    rc |= test_analog_preroll_validation();
    rc |= test_rdio_analog_validation();
    rc |= test_rdio_system_by_frequency_validation();
    rc |= test_rdio_credential_length_validation();
    rc |= test_pulse_source_length();
    rc |= test_pulse_names_survive_save_and_load();
    rc |= test_config_line_too_long_validation();
    rc |= test_config_line_invalid_validation();
    rc |= test_config_include_after_long_indent_validation();
    rc |= test_validation_never_quotes_values();
    rc |= test_rdio_unknown_talkgroup_validation();
    rc |= test_analog_nfm_bandwidth_validation();
    rc |= test_input_warn_db_double_validation();
    rc |= test_dmr_lrrp_ports_validation();
    rc |= test_dmr_udp_comp_ports_validation();
    rc |= test_diags_have_line_numbers();
    rc |= test_empty_config();
    rc |= test_nonexistent_file();
    rc |= test_profile_invalid_enum();
    rc |= test_profile_int_out_of_range();
    rc |= test_profile_invalid_bool();
    rc |= test_profile_valid_values();
    rc |= test_analog_am_bandwidth_validation();
    rc |= test_analog_tone_policy_validation();

    if (rc == 0) {
        printf("All config_validation tests passed\n");
    }

    return rc;
}

// NOLINTEND(bugprone-multi-level-implicit-pointer-conversion,clang-analyzer-optin.core.EnumCastOutOfRange)
