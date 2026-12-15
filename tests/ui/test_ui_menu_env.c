// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <float.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/config.h>

#include "dsd-neo/ui/ui_prims.h"
#include "locale_test_support.h"
#include "menu_env.h"
#include "test_env.h"

static int g_actions[4];
static int g_action_count;
static int g_action_saw_new_config;

/* The decoder side of a re-parse (issue #672, B10): what the menu asked the decoder to do, and whether the config it
   re-parsed was already published when it asked. */
int
dsd_app_command_action(int cmd_id) {
    if (g_action_count < (int)(sizeof g_actions / sizeof g_actions[0])) {
        g_actions[g_action_count] = cmd_id;
    }
    g_action_count++;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    g_action_saw_new_config = cfg && cfg->dmr_t3_heur_is_set && cfg->dmr_t3_heur_enable;
    return DSD_APP_COMMAND_SUBMIT_QUEUED;
}

/* The terminal's environment edits are session overrides (#782): they read back through the store, win over an
   exported value and never write the process environment, which the decoder thread reads concurrently. */
static void
test_int_env_writer(void) {
    (void)dsd_test_unsetenv("DSD_NEO_TEST_MENU_INT");
    char text[32];
    env_set_int("DSD_NEO_TEST_MENU_INT", -42);
    assert(dsd_env_read("DSD_NEO_TEST_MENU_INT", text, sizeof text) != NULL && strcmp(text, "-42") == 0);
    assert(getenv("DSD_NEO_TEST_MENU_INT") == NULL);

    /* An edit wins over an exported value and leaves the exported text alone. */
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    (void)dsd_test_setenv("DSD_NEO_TEST_MENU_INT", "12junk", 1);
    env_set_int("DSD_NEO_TEST_MENU_INT", 5);
    assert(dsd_env_read("DSD_NEO_TEST_MENU_INT", text, sizeof text) != NULL && strcmp(text, "5") == 0);
    const char* exported = getenv("DSD_NEO_TEST_MENU_INT");
    assert(exported != NULL && strcmp(exported, "12junk") == 0);

    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    (void)dsd_test_unsetenv("DSD_NEO_TEST_MENU_INT");
}

static void
test_double_env_defaults_and_validation(void) {
    (void)dsd_test_unsetenv("DSD_NEO_TEST_MENU_DOUBLE");
    assert(fabs(env_get_double("DSD_NEO_TEST_MENU_DOUBLE", 1.25) - 1.25) < 0.000001);

    env_set_double("DSD_NEO_TEST_MENU_DOUBLE", -3.5);
    assert(fabs(env_get_double("DSD_NEO_TEST_MENU_DOUBLE", 1.25) - -3.5) < 0.000001);
    assert(getenv("DSD_NEO_TEST_MENU_DOUBLE") == NULL);

    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    (void)dsd_test_setenv("DSD_NEO_TEST_MENU_DOUBLE", "3.25x", 1);
    assert(fabs(env_get_double("DSD_NEO_TEST_MENU_DOUBLE", 1.25)) < 0.000001);

    /* Not a finite number: read as 0 (issue #1037), checked by the value's bits, so a build that assumes no NaN or
       infinity cannot pass a NaN through. */
    static const char* const non_finite[] = {"nan", "NAN", "inf", "-inf", "infinity", "1e999", "0x1p-1074"};
    for (size_t i = 0; i < sizeof non_finite / sizeof non_finite[0]; i++) {
        assert(dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_TEST_MENU_DOUBLE", non_finite[i]) == 0);
        const double got = env_get_double("DSD_NEO_TEST_MENU_DOUBLE", 1.25);
        if (dsd_double_kind_of(got, NULL) != DSD_DOUBLE_ZERO) {
            DSD_FPRINTF(stderr, "the menu read \"%s\" as %g\n", non_finite[i], got);
            assert(0);
        }
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);

    (void)dsd_test_unsetenv("DSD_NEO_TEST_MENU_DOUBLE");
}

/* Issue #1037: the menu writes and reads its numbers in the "C" locale, as the runtime does. Under a comma locale it
   wrote "17,5", which the runtime refused (the 6 dB default instead), and read a "17.5" override as 0. */
static void
test_double_env_in_a_comma_locale(void) {
    static const char* const comma_locales[] = {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "fr_FR.utf8", "de_DE"};
    const char* chosen = NULL;
    for (size_t i = 0; i < sizeof comma_locales / sizeof comma_locales[0] && chosen == NULL; i++) {
        if (setlocale(LC_NUMERIC, comma_locales[i]) != NULL) {
            char probe[16];
            DSD_SNPRINTF(probe, sizeof probe, "%.1f", 1.5);
            chosen = strcmp(probe, "1,5") == 0 ? comma_locales[i] : NULL;
        }
    }
    if (chosen == NULL) {
        (void)setlocale(LC_NUMERIC, "C");
        printf("UI_MENU_ENV: no comma-decimal locale installed; the comma-locale check is skipped\n");
        return;
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    (void)dsd_test_unsetenv("DSD_NEO_AUTO_PPM_SNR_DB");
    /* As the SNR callback does: write, then publish through the menu's re-parse (no refresh of the test's own). */
    env_set_double("DSD_NEO_AUTO_PPM_SNR_DB", 17.5);
    char text[64];
    const char* written = dsd_env_read("DSD_NEO_AUTO_PPM_SNR_DB", text, sizeof text);
    env_reparse_runtime_cfg();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (written == NULL || strcmp(written, "17.5") != 0 || cfg == NULL || !cfg->auto_ppm_snr_db_is_set
        || !(fabs(cfg->auto_ppm_snr_db - 17.5) <= 1e-12)) {
        DSD_FPRINTF(stderr, "under %s the menu wrote \"%s\", the runtime took %g (set %d)\n", chosen,
                    written ? written : "-", cfg ? cfg->auto_ppm_snr_db : 0.0, cfg ? cfg->auto_ppm_snr_db_is_set : 0);
        assert(0);
    }
    assert(dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", "17.25") == 0);
    const double read = env_get_double("DSD_NEO_AUTO_PPM_SNR_DB", 6.0);
    if (!(fabs(read - 17.25) <= 1e-12)) {
        DSD_FPRINTF(stderr, "under %s the menu read \"17.25\" as %g\n", chosen, read);
        assert(0);
    }
    (void)setlocale(LC_NUMERIC, "C");
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
}

/* Issue #672 (B10): a re-parse publishes the runtime config on the menu's thread and then asks the decoder to apply it
   to the options it owns. It takes no options to write (the decoder's are never touched from the UI thread). */
static void
test_reparse_hands_the_config_to_the_decoder(void) {
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    assert(dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_DMR_T3_HEUR", "1") == 0);
    g_action_count = 0;
    g_action_saw_new_config = 0;
    assert(env_reparse_runtime_cfg() == 0);
    assert(g_action_count == 1);
    assert(g_actions[0] == DSD_APP_CMD_RUNTIME_CONFIG_APPLY);
    assert(g_action_saw_new_config == 1);

    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
}

static int
same_bits(double a, double b) {
    uint64_t abits = 0;
    uint64_t bbits = 0;
    DSD_MEMCPY(&abits, &a, sizeof abits);
    DSD_MEMCPY(&bbits, &b, sizeof bbits);
    return abits == bbits;
}

static double
from_bits(uint64_t bits) {
    double v = 0.0;
    DSD_MEMCPY(&v, &bits, sizeof v);
    return v;
}

/* The setting a row's variable gives the decoder: the published runtime config's field (UI_MENU_LABELS pins that the
   rows show it). */
static double
effective(const char* name) {
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    assert(c != NULL);
    if (strcmp(name, "DSD_NEO_P25_VC_GRACE") == 0) {
        return c->p25_vc_grace_s;
    }
    if (strcmp(name, "DSD_NEO_P25P1_ERR_HOLD_PCT") == 0) {
        return c->p25p1_err_hold_pct_is_set ? c->p25p1_err_hold_pct : 0.0;
    }
    if (strcmp(name, "DSD_NEO_P25P1_ERR_HOLD_S") == 0) {
        return c->p25p1_err_hold_s_is_set ? c->p25p1_err_hold_s : 0.0;
    }
    if (strcmp(name, "DSD_NEO_AUTO_PPM_SNR_DB") == 0) {
        return c->auto_ppm_snr_db;
    }
    if (strcmp(name, "DSD_NEO_AUTO_PPM_PWR_DB") == 0) {
        return c->auto_ppm_pwr_db;
    }
    if (strcmp(name, "DSD_NEO_AUTO_PPM_ZEROLOCK_PPM") == 0) {
        return c->auto_ppm_zerolock_ppm;
    }
    assert(strcmp(name, "DSD_NEO_AUTO_PPM_ZEROLOCK_HZ") == 0);
    return (double)c->auto_ppm_zerolock_hz;
}

static env_edit_result
edit(const char* name, double v, char* why, size_t why_size) {
    if (strcmp(name, "DSD_NEO_AUTO_PPM_ZEROLOCK_HZ") == 0) {
        return env_edit_int(name, (int)v, why, why_size);
    }
    return env_edit_double(name, v, why, why_size);
}

/* Issue #1037: a status sentence fits the menu's two status rows at its narrowest, "Status: " included. The narrowest
   menu is its key-help footer ("Enter/Right: select  h: help  Esc/Left: back", 44 columns) plus 2 of padding and 2
   borders, 48 wide; the status text runs from column 2 to the right border, 45 columns (menu_render.c). */
#define MENU_STATUS_COLS 45
#define MENU_STATUS_ROWS 2

static void
expect_status_fits(const char* why) {
    char text[288];
    DSD_SNPRINTF(text, sizeof text, "Status: %s", why);
    UiTextSlice rows[MENU_STATUS_ROWS];
    size_t consumed = 0;
    (void)ui_text_wrap(text, MENU_STATUS_COLS, MENU_STATUS_ROWS, rows, &consumed);
    if (consumed != strlen(text)) {
        DSD_FPRINTF(stderr, "\"%s\" does not fit two %d-column status rows\n", text, MENU_STATUS_COLS);
        assert(0);
    }
}

/* The text the session holds for @p name, read whole as a double (dsd_parse_double_strict(): no trailing text). */
static double
stored_double(const char* name) {
    char text[64];
    assert(dsd_env_read(name, text, sizeof text) != NULL);
    double v = 0.0;
    if (dsd_parse_double_strict(text, -DBL_MAX, DBL_MAX, &v) != 0) {
        DSD_FPRINTF(stderr, "%s holds \"%s\", which is not a whole number text\n", name, text);
        assert(0);
    }
    return v;
}

/* Issue #1037 (S5): the writer leaves text that reads back as the same double, not six digits. */
static void
test_double_writer_round_trips(void) {
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    static const double values[] = {12.345678901234567, 0.1, -80.000000000000014, 1e-300};
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        env_set_double("DSD_NEO_TEST_MENU_DOUBLE", values[i]);
        assert(same_bits(stored_double("DSD_NEO_TEST_MENU_DOUBLE"), values[i]));
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
}

/* Issue #1037 (D11): each numeric row's range is the one the runtime config reads its variable with. Both ends are
   taken and in force when the call returns (with the decoder asked to apply it); a value just outside is refused
   before anything is written, with the reason, and the setting in force stays. */
static void
test_row_ranges_match_the_runtime(void) {
    static const struct {
        const char* name;
        double lo;
        double hi;
        double below;
        double above;
        const char* refusal;
    } rows[] = {
        {"DSD_NEO_P25_VC_GRACE", 0.0, 10.0, -0.001, 10.001, "Refused: VC grace must be 0..10 s"},
        {"DSD_NEO_P25P1_ERR_HOLD_PCT", 0.0, 100.0, -0.1, 100.1, "Refused: Phase 1 error hold must be 0..100%"},
        {"DSD_NEO_P25P1_ERR_HOLD_S", 0.0, 120.0, -1.0, 120.25, "Refused: Phase 1 error hold time must be 0..120 s"},
        {"DSD_NEO_AUTO_PPM_SNR_DB", 0.0, 60.0, -5.0, 61.0, "Refused: Auto-PPM SNR threshold must be 0..60 dB"},
        {"DSD_NEO_AUTO_PPM_PWR_DB", -1e300, 0.0, -DBL_MAX, 0.5, "Refused: Auto-PPM minimum power must be 0 dB or less"},
        {"DSD_NEO_AUTO_PPM_ZEROLOCK_PPM", 0.0, 2.0, -0.01, 2.01, "Refused: Auto-PPM zero-lock PPM must be 0..2"},
        {"DSD_NEO_AUTO_PPM_ZEROLOCK_HZ", 10.0, 500.0, 9.0, 501.0, "Refused: Auto-PPM zero-lock Hz must be 10..500 Hz"},
    };

    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        char why[160];
        /* Set first, off the default: an end that is the default of an unset variable is not written (below). */
        assert(edit(rows[i].name, (rows[i].lo + rows[i].hi) / 2.0, why, sizeof why) == ENV_EDIT_APPLIED);
        const double ends[] = {rows[i].lo, rows[i].hi};
        for (size_t e = 0; e < 2; e++) {
            g_action_count = 0;
            why[0] = '\0';
            assert(edit(rows[i].name, ends[e], why, sizeof why) == ENV_EDIT_APPLIED);
            assert(why[0] == '\0');
            assert(same_bits(effective(rows[i].name), ends[e]));
            assert(g_action_count == 1 && g_actions[0] == DSD_APP_CMD_RUNTIME_CONFIG_APPLY);
        }
        /* The minimum power's lower end is a finite value: -DBL_MAX is taken, as the runtime takes it. */
        const double outside[] = {rows[i].below, rows[i].above};
        for (size_t e = 0; e < 2; e++) {
            if (strcmp(rows[i].name, "DSD_NEO_AUTO_PPM_PWR_DB") == 0 && e == 0) {
                assert(edit(rows[i].name, outside[e], why, sizeof why) == ENV_EDIT_APPLIED);
                assert(same_bits(effective(rows[i].name), -DBL_MAX));
                continue;
            }
            const double before = effective(rows[i].name);
            char text_before[64];
            const char* had = dsd_env_read(rows[i].name, text_before, sizeof text_before);
            assert(had != NULL);
            g_action_count = 0;
            assert(edit(rows[i].name, outside[e], why, sizeof why) == ENV_EDIT_OUT_OF_RANGE);
            assert(strcmp(why, rows[i].refusal) == 0);
            expect_status_fits(why);
            assert(same_bits(effective(rows[i].name), before));
            char text_after[64];
            assert(dsd_env_read(rows[i].name, text_after, sizeof text_after) != NULL);
            assert(strcmp(text_before, text_after) == 0);
            assert(g_action_count == 0);
        }
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
}

/* NaN, the infinities and subnormals (which the runtime's strtod() refuses with ERANGE) are refused by their bits, so
   no build's float model lets one through; so is a variable that has no row. */
static void
test_values_the_runtime_cannot_read_are_refused(void) {
    static const uint64_t bad[] = {0x7FF8000000000000ULL, 0x7FF0000000000000ULL, 0xFFF0000000000000ULL,
                                   0x0000000000000001ULL, 0x000FFFFFFFFFFFFFULL};
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    char why[160];
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        g_action_count = 0;
        assert(env_edit_double("DSD_NEO_AUTO_PPM_SNR_DB", from_bits(bad[i]), why, sizeof why) == ENV_EDIT_OUT_OF_RANGE);
        assert(env_edit_double("DSD_NEO_AUTO_PPM_PWR_DB", from_bits(bad[i] | 0x8000000000000000ULL), why, sizeof why)
               == ENV_EDIT_OUT_OF_RANGE);
        assert(g_action_count == 0);
        char text[64];
        assert(dsd_env_read("DSD_NEO_AUTO_PPM_SNR_DB", text, sizeof text) == NULL);
        assert(dsd_env_read("DSD_NEO_AUTO_PPM_PWR_DB", text, sizeof text) == NULL);
    }
    assert(env_edit_double("DSD_NEO_P25_CC_GRACE", 5.0, why, sizeof why) == ENV_EDIT_OUT_OF_RANGE);
    assert(strcmp(why, "Refused: DSD_NEO_P25_CC_GRACE has no terminal range") == 0);
    expect_status_fits(why);
    assert(env_edit_int("DSD_NEO_TCP_BUFSZ", 16384, why, sizeof why) == ENV_EDIT_OUT_OF_RANGE);
    char text[64];
    assert(dsd_env_read("DSD_NEO_P25_CC_GRACE", text, sizeof text) == NULL);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
}

/* Issue #1037 (S5): a prompt accepted unchanged hands back the value in force; written and re-parsed, that value is
   still the one in force, at full precision (it used to become 12.3457). UI_PROMPT_VALIDATION runs the same through
   the real prompt. */
static void
test_unchanged_high_precision_value_keeps_its_setting(void) {
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    assert(dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", "12.345678901234567") == 0);
    assert(dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_P25_VC_GRACE", "0.123456789012345678") == 0);
    dsd_neo_config_init();
    const double snr = effective("DSD_NEO_AUTO_PPM_SNR_DB");
    const double grace = effective("DSD_NEO_P25_VC_GRACE");
    char why[160];
    assert(env_edit_double("DSD_NEO_AUTO_PPM_SNR_DB", snr, why, sizeof why) == ENV_EDIT_APPLIED);
    assert(env_edit_double("DSD_NEO_P25_VC_GRACE", grace, why, sizeof why) == ENV_EDIT_APPLIED);
    assert(same_bits(effective("DSD_NEO_AUTO_PPM_SNR_DB"), snr));
    assert(same_bits(effective("DSD_NEO_P25_VC_GRACE"), grace));
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
}

/* Issue #1037: the rtl_tcp rows take the ranges the runtime reads (prebuffer 5..1000 ms, SO_RCVBUF a positive byte
   count, SO_RCVTIMEO 100..60000 ms), apply them at once, and refuse anything else with the setting kept. For SO_RCVBUF
   and SO_RCVTIMEO, 0 drops the session's value, so the stream opens with the default again (4 MiB, 2000 ms): it never
   meant "system default" or "off". */
static int
tcp_setting(const char* name) {
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    assert(c != NULL);
    if (strcmp(name, "DSD_NEO_TCP_PREBUF_MS") == 0) {
        return c->tcp_prebuf_ms;
    }
    if (strcmp(name, "DSD_NEO_TCP_RCVBUF") == 0) {
        return c->tcp_rcvbuf_bytes;
    }
    return c->tcp_rcvtimeo_ms;
}

static void
test_rtl_tcp_rows(void) {
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    char why[160];

    static const struct {
        const char* name;
        int value;
        env_edit_result want;
    } edits[] = {
        {"DSD_NEO_TCP_PREBUF_MS", 5, ENV_EDIT_APPLIED},      {"DSD_NEO_TCP_PREBUF_MS", 1000, ENV_EDIT_APPLIED},
        {"DSD_NEO_TCP_PREBUF_MS", 4, ENV_EDIT_OUT_OF_RANGE}, {"DSD_NEO_TCP_PREBUF_MS", 1001, ENV_EDIT_OUT_OF_RANGE},
        {"DSD_NEO_TCP_PREBUF_MS", 0, ENV_EDIT_OUT_OF_RANGE}, {"DSD_NEO_TCP_RCVBUF", 1, ENV_EDIT_APPLIED},
        {"DSD_NEO_TCP_RCVBUF", INT_MAX, ENV_EDIT_APPLIED},   {"DSD_NEO_TCP_RCVBUF", -1, ENV_EDIT_OUT_OF_RANGE},
        {"DSD_NEO_TCP_RCVTIMEO", 100, ENV_EDIT_APPLIED},     {"DSD_NEO_TCP_RCVTIMEO", 60000, ENV_EDIT_APPLIED},
        {"DSD_NEO_TCP_RCVTIMEO", 99, ENV_EDIT_OUT_OF_RANGE}, {"DSD_NEO_TCP_RCVTIMEO", 60001, ENV_EDIT_OUT_OF_RANGE},
        {"DSD_NEO_TCP_RCVTIMEO", -5, ENV_EDIT_OUT_OF_RANGE},
    };

    for (size_t i = 0; i < sizeof edits / sizeof edits[0]; i++) {
        const int was = tcp_setting(edits[i].name);
        g_action_count = 0;
        why[0] = '\0';
        assert(env_edit_int(edits[i].name, edits[i].value, why, sizeof why) == edits[i].want);
        if (edits[i].want == ENV_EDIT_APPLIED) {
            assert(tcp_setting(edits[i].name) == edits[i].value);
            assert(g_action_count == 1 && why[0] == '\0');
        } else {
            assert(tcp_setting(edits[i].name) == was);
            assert(g_action_count == 0);
        }
    }
    assert(env_edit_int("DSD_NEO_TCP_PREBUF_MS", 2000, why, sizeof why) == ENV_EDIT_OUT_OF_RANGE);
    assert(strcmp(why, "Refused: rtl_tcp prebuffer must be 5..1000 ms") == 0);
    expect_status_fits(why);
    assert(env_edit_int("DSD_NEO_TCP_RCVBUF", -1, why, sizeof why) == ENV_EDIT_OUT_OF_RANGE);
    assert(strcmp(why, "Refused: rtl_tcp SO_RCVBUF must be 0 (default) or a positive byte count") == 0);
    expect_status_fits(why);
    assert(env_edit_int("DSD_NEO_TCP_RCVTIMEO", 50, why, sizeof why) == ENV_EDIT_OUT_OF_RANGE);
    assert(strcmp(why, "Refused: rtl_tcp SO_RCVTIMEO must be 0 (default) or 100..60000 ms") == 0);
    expect_status_fits(why);

    /* 0 clears: the defaults are in force again at once. */
    assert(env_edit_int("DSD_NEO_TCP_RCVBUF", 65536, why, sizeof why) == ENV_EDIT_APPLIED);
    assert(env_edit_int("DSD_NEO_TCP_RCVTIMEO", 1500, why, sizeof why) == ENV_EDIT_APPLIED);
    assert(tcp_setting("DSD_NEO_TCP_RCVBUF") == 65536 && tcp_setting("DSD_NEO_TCP_RCVTIMEO") == 1500);
    g_action_count = 0;
    assert(env_edit_int("DSD_NEO_TCP_RCVBUF", 0, why, sizeof why) == ENV_EDIT_APPLIED);
    assert(env_edit_int("DSD_NEO_TCP_RCVTIMEO", 0, why, sizeof why) == ENV_EDIT_APPLIED);
    assert(g_action_count == 2);
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    assert(!c->tcp_rcvbuf_is_set && c->tcp_rcvbuf_bytes == 4 * 1024 * 1024);
    assert(!c->tcp_rcvtimeo_is_set && c->tcp_rcvtimeo_ms == 2000);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
}

/* The config field a row's variable sets, and whether the runtime took a value for it. */
static double
in_force(const char* name, int* is_set) {
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    assert(c != NULL);

    static const struct {
        const char* name;
        size_t value_at;
        size_t set_at;
        int is_int;
    } fields[] = {
        {"DSD_NEO_P25_VC_GRACE", offsetof(dsdneoRuntimeConfig, p25_vc_grace_s),
         offsetof(dsdneoRuntimeConfig, p25_vc_grace_is_set), 0},
        {"DSD_NEO_P25P1_ERR_HOLD_PCT", offsetof(dsdneoRuntimeConfig, p25p1_err_hold_pct),
         offsetof(dsdneoRuntimeConfig, p25p1_err_hold_pct_is_set), 0},
        {"DSD_NEO_P25P1_ERR_HOLD_S", offsetof(dsdneoRuntimeConfig, p25p1_err_hold_s),
         offsetof(dsdneoRuntimeConfig, p25p1_err_hold_s_is_set), 0},
        {"DSD_NEO_AUTO_PPM_SNR_DB", offsetof(dsdneoRuntimeConfig, auto_ppm_snr_db),
         offsetof(dsdneoRuntimeConfig, auto_ppm_snr_db_is_set), 0},
        {"DSD_NEO_AUTO_PPM_PWR_DB", offsetof(dsdneoRuntimeConfig, auto_ppm_pwr_db),
         offsetof(dsdneoRuntimeConfig, auto_ppm_pwr_db_is_set), 0},
        {"DSD_NEO_AUTO_PPM_ZEROLOCK_PPM", offsetof(dsdneoRuntimeConfig, auto_ppm_zerolock_ppm),
         offsetof(dsdneoRuntimeConfig, auto_ppm_zerolock_ppm_is_set), 0},
        {"DSD_NEO_AUTO_PPM_ZEROLOCK_HZ", offsetof(dsdneoRuntimeConfig, auto_ppm_zerolock_hz),
         offsetof(dsdneoRuntimeConfig, auto_ppm_zerolock_hz_is_set), 1},
        {"DSD_NEO_TCP_PREBUF_MS", offsetof(dsdneoRuntimeConfig, tcp_prebuf_ms),
         offsetof(dsdneoRuntimeConfig, tcp_prebuf_ms_is_set), 1},
        {"DSD_NEO_TCP_RCVBUF", offsetof(dsdneoRuntimeConfig, tcp_rcvbuf_bytes),
         offsetof(dsdneoRuntimeConfig, tcp_rcvbuf_is_set), 1},
        {"DSD_NEO_TCP_RCVTIMEO", offsetof(dsdneoRuntimeConfig, tcp_rcvtimeo_ms),
         offsetof(dsdneoRuntimeConfig, tcp_rcvtimeo_is_set), 1},
    };

    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        if (strcmp(fields[i].name, name) == 0) {
            const unsigned char* base = (const unsigned char*)c;
            DSD_MEMCPY(is_set, base + fields[i].set_at, sizeof *is_set);
            if (fields[i].is_int) {
                int v = 0;
                DSD_MEMCPY(&v, base + fields[i].value_at, sizeof v);
                return (double)v;
            }
            double v = 0.0;
            DSD_MEMCPY(&v, base + fields[i].value_at, sizeof v);
            return v;
        }
    }
    assert(0);
    return 0.0;
}

/* rigctl's receive timeout, as connect_recv_timeout_ms() (dsd_rigctl.c) takes it from the published config:
   DSD_NEO_RIGCTL_RCVTIMEO, else an explicit DSD_NEO_TCP_RCVTIMEO, else 1500 ms. */
static int
rigctl_timeout_ms(void) {
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    assert(c != NULL);
    int to_ms = c->rigctl_rcvtimeo_ms;
    if (!c->rigctl_rcvtimeo_is_set && c->tcp_rcvtimeo_is_set) {
        to_ms = c->tcp_rcvtimeo_ms;
    }
    return to_ms > 0 ? to_ms : 1500;
}

/* Issue #1037 (review): a prompt opens on the default an unset variable gives; accepting it unchanged writes nothing,
   so the variable stays unset. Setting DSD_NEO_TCP_RCVTIMEO to its 2000 ms default would also have moved rigctl's
   timeout from its own 1500 ms default to 2000 ms. */
static void
test_unset_default_is_not_written(void) {
    static const char* const names[] = {"DSD_NEO_P25_VC_GRACE",         "DSD_NEO_P25P1_ERR_HOLD_PCT",
                                        "DSD_NEO_P25P1_ERR_HOLD_S",     "DSD_NEO_AUTO_PPM_SNR_DB",
                                        "DSD_NEO_AUTO_PPM_PWR_DB",      "DSD_NEO_AUTO_PPM_ZEROLOCK_PPM",
                                        "DSD_NEO_AUTO_PPM_ZEROLOCK_HZ", "DSD_NEO_TCP_PREBUF_MS",
                                        "DSD_NEO_TCP_RCVBUF",           "DSD_NEO_TCP_RCVTIMEO"};
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    assert(rigctl_timeout_ms() == 1500);
    char why[160];
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        int set = 1;
        const double prefill = in_force(names[i], &set);
        assert(set == 0);
        const int is_int = strstr(names[i], "_HZ") != NULL || strstr(names[i], "_TCP_") != NULL;
        g_action_count = 0;
        const env_edit_result r = is_int ? env_edit_int(names[i], (int)prefill, why, sizeof why)
                                         : env_edit_double(names[i], prefill, why, sizeof why);
        if (r != ENV_EDIT_UNCHANGED) {
            DSD_FPRINTF(stderr, "accepting %s's default %.17g gave %d\n", names[i], prefill, (int)r);
            assert(0);
        }
        assert(env_edit_took(r));
        char text[64];
        assert(dsd_env_read(names[i], text, sizeof text) == NULL);
        assert(same_bits(in_force(names[i], &set), prefill) && set == 0);
        assert(g_action_count == 0);
    }
    int timeout_set = 1;
    assert(in_force("DSD_NEO_TCP_RCVTIMEO", &timeout_set) > 1999.0 && timeout_set == 0);
    assert(rigctl_timeout_ms() == 1500);

    /* Another value is written, and so is the default once the variable is set. */
    assert(env_edit_int("DSD_NEO_TCP_RCVTIMEO", 2500, why, sizeof why) == ENV_EDIT_APPLIED);
    assert(rigctl_timeout_ms() == 2500);
    assert(env_edit_int("DSD_NEO_TCP_RCVTIMEO", 2000, why, sizeof why) == ENV_EDIT_APPLIED);
    char text[64];
    assert(dsd_env_read("DSD_NEO_TCP_RCVTIMEO", text, sizeof text) != NULL && strcmp(text, "2000") == 0);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
}

/* Issue #1037 (review): the checked writer writes the "C" locale's '.' while a decimal-comma locale is active, and the
   runtime publishes what it wrote. */
static void
test_checked_edit_in_a_comma_locale(void) {
    const char* chosen = dsd_test_use_comma_numeric_locale();
    if (chosen == NULL) {
        printf("UI_MENU_ENV: no comma-decimal locale installed; the checked-edit comma check is skipped\n");
        return;
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    char why[160];
    assert(env_edit_double("DSD_NEO_AUTO_PPM_SNR_DB", 17.5, why, sizeof why) == ENV_EDIT_APPLIED);
    assert(env_edit_double("DSD_NEO_P25P1_ERR_HOLD_S", 0.125, why, sizeof why) == ENV_EDIT_APPLIED);
    char text[64];
    assert(dsd_env_read("DSD_NEO_AUTO_PPM_SNR_DB", text, sizeof text) != NULL);
    if (strcmp(text, "17.5") != 0) {
        DSD_FPRINTF(stderr, "under %s the checked edit wrote \"%s\"\n", chosen, text);
        assert(0);
    }
    assert(dsd_env_read("DSD_NEO_P25P1_ERR_HOLD_S", text, sizeof text) != NULL && strcmp(text, "0.125") == 0);
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    assert(c->auto_ppm_snr_db_is_set && same_bits(c->auto_ppm_snr_db, 17.5));
    assert(c->p25p1_err_hold_s_is_set && same_bits(c->p25p1_err_hold_s, 0.125));
    (void)setlocale(LC_NUMERIC, "C");
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
}

/* A write that the store takes but no config can be published for is said: the decoder is asked for nothing, and the
   config in force is still the earlier one. */
static void
test_unpublished_edit_is_reported(void) {
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    const double before = effective("DSD_NEO_AUTO_PPM_ZEROLOCK_PPM");
    char why[160];
    g_action_count = 0;
    dsd_neo_config_test_fail_allocs(1);
    /* A value no earlier snapshot held, so the publication needs a new one. */
    assert(env_edit_double("DSD_NEO_AUTO_PPM_ZEROLOCK_PPM", 1.0625, why, sizeof why) == ENV_EDIT_NOT_PUBLISHED);
    dsd_neo_config_test_fail_allocs(0);
    assert(strcmp(why, "Not applied (out of memory): Auto-PPM zero-lock PPM") == 0);
    expect_status_fits(why);
    assert(g_action_count == 0);
    assert(same_bits(effective("DSD_NEO_AUTO_PPM_ZEROLOCK_PPM"), before));
    g_action_count = 0;
    assert(env_reparse_runtime_cfg() == 0);
    assert(g_action_count == 1);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
}

/* A write the session store refuses (its table full) changes nothing and is said. Runs last: the table stays full. */
static void
test_refused_write_is_reported(void) {
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    const double before = effective("DSD_NEO_P25P1_ERR_HOLD_S");
    for (int i = 0; i < DSD_ENV_MAX_NAMES; i++) {
        char name[48];
        DSD_SNPRINTF(name, sizeof name, "DSD_NEO_TEST_MENU_FILL_%d", i);
        (void)dsd_env_set(DSD_ENV_LAYER_SESSION, name, "1");
    }
    char why[160];
    g_action_count = 0;
    assert(env_edit_double("DSD_NEO_P25P1_ERR_HOLD_S", 7.5, why, sizeof why) == ENV_EDIT_NOT_WRITTEN);
    assert(strcmp(why, "Not set (too many variables changed): Phase 1 error hold time") == 0);
    expect_status_fits(why);
    assert(g_action_count == 0);
    assert(same_bits(effective("DSD_NEO_P25P1_ERR_HOLD_S"), before));
    char text[64];
    assert(dsd_env_read("DSD_NEO_P25P1_ERR_HOLD_S", text, sizeof text) == NULL);

    /* Every row's refused write fits the status rows. */
    static const struct {
        const char* name;
        double value;
    } rows[] = {{"DSD_NEO_P25_VC_GRACE", 1.5},          {"DSD_NEO_P25P1_ERR_HOLD_PCT", 40.0},
                {"DSD_NEO_AUTO_PPM_SNR_DB", 30.0},      {"DSD_NEO_AUTO_PPM_PWR_DB", -40.0},
                {"DSD_NEO_AUTO_PPM_ZEROLOCK_PPM", 1.5}, {"DSD_NEO_AUTO_PPM_ZEROLOCK_HZ", 250.0},
                {"DSD_NEO_TCP_PREBUF_MS", 250.0},       {"DSD_NEO_TCP_RCVBUF", 65536.0},
                {"DSD_NEO_TCP_RCVTIMEO", 1500.0}};

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        const int is_int = strstr(rows[i].name, "_HZ") != NULL || strstr(rows[i].name, "_TCP_") != NULL;
        const env_edit_result r = is_int ? env_edit_int(rows[i].name, (int)rows[i].value, why, sizeof why)
                                         : env_edit_double(rows[i].name, rows[i].value, why, sizeof why);
        assert(r == ENV_EDIT_NOT_WRITTEN);
        assert(strncmp(why, "Not set (too many variables changed): ", 38) == 0);
        expect_status_fits(why);
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
}

int
main(void) {
    /* None of the rows' variables comes from the host's environment. */
    static const char* const names[] = {
        "DSD_NEO_P25_VC_GRACE",         "DSD_NEO_P25P1_ERR_HOLD_PCT", "DSD_NEO_P25P1_ERR_HOLD_S",
        "DSD_NEO_AUTO_PPM_SNR_DB",      "DSD_NEO_AUTO_PPM_PWR_DB",    "DSD_NEO_AUTO_PPM_ZEROLOCK_PPM",
        "DSD_NEO_AUTO_PPM_ZEROLOCK_HZ", "DSD_NEO_P25_CC_GRACE",       "DSD_NEO_DMR_T3_HEUR",
        "DSD_NEO_TCP_PREBUF_MS",        "DSD_NEO_TCP_RCVBUF",         "DSD_NEO_TCP_RCVTIMEO",
        "DSD_NEO_RIGCTL_RCVTIMEO"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        (void)dsd_test_unsetenv(names[i]);
    }
    test_int_env_writer();
    test_double_env_defaults_and_validation();
    test_double_env_in_a_comma_locale();
    test_reparse_hands_the_config_to_the_decoder();
    test_double_writer_round_trips();
    test_row_ranges_match_the_runtime();
    test_values_the_runtime_cannot_read_are_refused();
    test_unchanged_high_precision_value_keeps_its_setting();
    test_rtl_tcp_rows();
    test_unset_default_is_not_written();
    test_checked_edit_in_a_comma_locale();
    test_unpublished_edit_is_reported();
    test_refused_write_is_reported();
    printf("UI_MENU_ENV: OK\n");
    return 0;
}
