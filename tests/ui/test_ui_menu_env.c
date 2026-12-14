// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <float.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/config.h>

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

/* Issue #1037 (S5): the writer leaves text that reads back as the same double, not six digits. */
static void
test_double_writer_round_trips(void) {
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    static const double values[] = {12.345678901234567, 0.1, -80.000000000000014, 1e-300};
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        env_set_double("DSD_NEO_TEST_MENU_DOUBLE", values[i]);
        char text[64];
        assert(dsd_env_read("DSD_NEO_TEST_MENU_DOUBLE", text, sizeof text) != NULL);
        assert(same_bits(dsd_strtod_c(text, NULL), values[i]));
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
        {"DSD_NEO_P25_VC_GRACE", 0.0, 10.0, -0.001, 10.001, "VC grace must be 0..10 s; not changed"},
        {"DSD_NEO_P25P1_ERR_HOLD_PCT", 0.0, 100.0, -0.1, 100.1, "Phase 1 error hold must be 0..100%; not changed"},
        {"DSD_NEO_P25P1_ERR_HOLD_S", 0.0, 120.0, -1.0, 120.25, "Phase 1 error hold time must be 0..120 s; not changed"},
        {"DSD_NEO_AUTO_PPM_SNR_DB", 0.0, 60.0, -5.0, 61.0, "Auto-PPM SNR threshold must be 0..60 dB; not changed"},
        {"DSD_NEO_AUTO_PPM_PWR_DB", -1e300, 0.0, -DBL_MAX, 0.5,
         "Auto-PPM minimum power must be 0 dB or less; not changed"},
        {"DSD_NEO_AUTO_PPM_ZEROLOCK_PPM", 0.0, 2.0, -0.01, 2.01, "Auto-PPM zero-lock PPM must be 0..2; not changed"},
        {"DSD_NEO_AUTO_PPM_ZEROLOCK_HZ", 10.0, 500.0, 9.0, 501.0,
         "Auto-PPM zero-lock Hz must be 10..500 Hz; not changed"},
    };

    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        char why[160];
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
    assert(strcmp(why, "DSD_NEO_P25_CC_GRACE has no terminal range; not changed") == 0);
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
    assert(strcmp(why, "rtl_tcp prebuffer must be 5..1000 ms; not changed") == 0);
    assert(env_edit_int("DSD_NEO_TCP_RCVBUF", -1, why, sizeof why) == ENV_EDIT_OUT_OF_RANGE);
    assert(strcmp(why, "rtl_tcp SO_RCVBUF must be 0 (default) or a positive byte count; not changed") == 0);
    assert(env_edit_int("DSD_NEO_TCP_RCVTIMEO", 50, why, sizeof why) == ENV_EDIT_OUT_OF_RANGE);
    assert(strcmp(why, "rtl_tcp SO_RCVTIMEO must be 0 (default) or 100..60000 ms; not changed") == 0);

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
    assert(strcmp(why, "Auto-PPM zero-lock PPM set but not applied: the runtime config could not be published") == 0);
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
    assert(strcmp(why, "Could not set DSD_NEO_P25P1_ERR_HOLD_S: too many variables changed") == 0);
    assert(g_action_count == 0);
    assert(same_bits(effective("DSD_NEO_P25P1_ERR_HOLD_S"), before));
    char text[64];
    assert(dsd_env_read("DSD_NEO_P25P1_ERR_HOLD_S", text, sizeof text) == NULL);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
}

int
main(void) {
    /* None of the rows' variables comes from the host's environment. */
    static const char* const names[] = {
        "DSD_NEO_P25_VC_GRACE",         "DSD_NEO_P25P1_ERR_HOLD_PCT", "DSD_NEO_P25P1_ERR_HOLD_S",
        "DSD_NEO_AUTO_PPM_SNR_DB",      "DSD_NEO_AUTO_PPM_PWR_DB",    "DSD_NEO_AUTO_PPM_ZEROLOCK_PPM",
        "DSD_NEO_AUTO_PPM_ZEROLOCK_HZ", "DSD_NEO_P25_CC_GRACE",       "DSD_NEO_DMR_T3_HEUR",
        "DSD_NEO_TCP_PREBUF_MS",        "DSD_NEO_TCP_RCVBUF",         "DSD_NEO_TCP_RCVTIMEO"};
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
    test_unpublished_edit_is_reported();
    test_refused_write_is_reported();
    printf("UI_MENU_ENV: OK\n");
    return 0;
}
