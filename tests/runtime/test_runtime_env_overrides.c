// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Options, config and menus override variables inside the process and never write its environment (#782).
 *
 * `no-process-writes` (RUNTIME_ENV_NO_PROCESS_WRITES): every path that used to setenv() runs -- a config apply's
 * [dsp], a bootstrap with every option that sets a variable plus an INI with [dsp] and an RTL [input], the
 * --calc-lcn one-shot, --interactive-setup over an exported DSD_NEO_NO_BOOTSTRAP (which it used to unsetenv()), and,
 * with the radio pipeline, the Auto PPM and rtl_tcp autotune services and the two I/Q DSP
 * toggles. The process environment must stay exactly as it was: the same `environ` array, the same entries and the
 * same bytes. On Android adding an entry can free the array another thread's getenv() or localtime_r() is walking.
 * Each value must still reach the runtime config.
 *
 * `session-reset` (RUNTIME_SESSION_OVERRIDES_RESET): an embedding host bootstraps one session after another in the
 * same process (the Android service). A later session without an option must not inherit the earlier session's value
 * of it, while a variable the user exported still applies, and so does a host override (the service's nativeInit
 * sets DSD_NEO_NO_SIGNAL_HANDLERS once per process).
 */

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/config.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dsd-neo/platform/posix_compat.h>
#include "../../src/app_control/commands_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_env.h"
#include "test_support.h"

#ifdef USE_RADIO
#include "../../src/app_control/services.h"
#endif

#if DSD_PLATFORM_WIN_NATIVE
#define TEST_ENVIRON _environ
#else
extern char** environ;
#define TEST_ENVIRON environ
#endif

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", tag);
        return 1;
    }
    return 0;
}

/* A NaN on either side is never near (issue #1037 B22: `fabs(got - want) > 1e-6` was false for a NaN). This file is
   built with IEEE semantics (tests/CMakeLists.txt), so the comparison holds in fast-math builds too. */
static int
expect_near(const char* tag, double got, double want) {
    if (!(fabs(got - want) <= 1e-6)) {
        DSD_FPRINTF(stderr, "FAIL: %s: got %f, want %f\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_value(const char* tag, const char* name, const char* want) {
    char buf[256];
    const char* got = dsd_env_read(name, buf, sizeof buf);
    if (got == NULL || strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: %s reads %s, want %s\n", tag, name, got ? got : "(unset)", want);
        return 1;
    }
    return 0;
}

/* ---- The process environment, entry by entry ---- */

typedef struct {
    char** base;
    size_t count;
    char** entries; /* the pointers environ held */
    char** copies;  /* their bytes */
} env_snapshot;

static void
snapshot_free(env_snapshot* s) {
    for (size_t i = 0; s->copies && i < s->count; i++) {
        free(s->copies[i]);
    }
    free((void*)s->entries);
    free((void*)s->copies);
    DSD_MEMSET(s, 0, sizeof *s);
}

static int
snapshot_take(env_snapshot* s) {
    DSD_MEMSET(s, 0, sizeof *s);
    char** env = TEST_ENVIRON;
    if (env == NULL) {
        return -1;
    }
    s->base = env;
    while (env[s->count]) {
        s->count++;
    }
    s->entries = (char**)calloc(s->count + 1U, sizeof *s->entries);
    s->copies = (char**)calloc(s->count + 1U, sizeof *s->copies);
    if (!s->entries || !s->copies) {
        return -1;
    }
    for (size_t i = 0; i < s->count; i++) {
        s->entries[i] = env[i];
        s->copies[i] = dsd_strdup(env[i]);
        if (!s->copies[i]) {
            return -1;
        }
    }
    return 0;
}

/* Nonzero, with the first difference on stderr, when the environment is not what the snapshot recorded. */
static int
snapshot_differs(const char* stage, const env_snapshot* s) {
    char** env = TEST_ENVIRON;
    if (env == NULL) {
        DSD_FPRINTF(stderr, "FAIL: %s: the environment is gone\n", stage);
        return 1;
    }
    size_t count = 0;
    while (env[count]) {
        count++;
    }
    if (count != s->count) {
        DSD_FPRINTF(stderr, "FAIL: %s: the environment went from %zu to %zu entries\n", stage, s->count, count);
        return 1;
    }
#if !DSD_PLATFORM_WIN_NATIVE
    /* The CRT may rebuild Windows' _environ on its own; elsewhere a new array is a write. */
    if (env != s->base) {
        DSD_FPRINTF(stderr, "FAIL: %s: environ moved\n", stage);
        return 1;
    }
#endif
    for (size_t i = 0; i < count; i++) {
#if !DSD_PLATFORM_WIN_NATIVE
        if (env[i] != s->entries[i]) {
            DSD_FPRINTF(stderr, "FAIL: %s: entry %zu was replaced (%s)\n", stage, i, env[i]);
            return 1;
        }
#endif
        if (strcmp(env[i], s->copies[i]) != 0) {
            DSD_FPRINTF(stderr, "FAIL: %s: entry %zu changed from %s to %s\n", stage, i, s->copies[i], env[i]);
            return 1;
        }
    }
    return 0;
}

/* ---- Sessions ---- */

static int
new_session(dsd_opts** opts_out, dsd_state** state_out) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -1;
    }
    initOpts(opts);
    initState(state);
    *opts_out = opts;
    *state_out = state;
    return 0;
}

static void
free_session(dsd_opts* opts, dsd_state* state) {
    dsd_engine_release_outputs(opts, state);
    freeState(state);
    free(opts);
    free(state);
}

static int
bootstrap(int argc, char** argv, int want) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (new_session(&opts, &state) != 0) {
        return -1;
    }
    int exit_rc = 0;
    const int rc = dsd_runtime_bootstrap(argc, argv, opts, state, NULL, &exit_rc);
    free_session(opts, state);
    return rc == want ? 0 : -1;
}

static int
write_text_file(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    const size_t len = strlen(text);
    const int ok = fwrite(text, 1, len, fp) == len;
    return (fclose(fp) == 0 && ok) ? 0 : -1;
}

/* ---- RUNTIME_ENV_NO_PROCESS_WRITES ---- */

/* A config apply's [dsp] on the decoder thread: the values are the options', and no variable's (issue #1072). */
static int
config_apply_writes_nothing(const env_snapshot* before) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (new_session(&opts, &state) != 0) {
        return expect_true("alloc", 0);
    }
    dsd_app_frontend_runtime_start(opts, state);
    dsdneoUserConfig cfg;
    dsd_user_config_init(&cfg);
    cfg.has_dsp = 1;
    cfg.iq_balance = 1;
    cfg.iq_dc_block = 1;
    int rc = expect_true("config apply submits", dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg)
                                                     == DSD_APP_COMMAND_SUBMIT_QUEUED);
    (void)dsd_app_drain_cmds(opts, state);
    dsd_app_frontend_runtime_stop();
    rc |= expect_true("config apply [dsp]: iq balance", opts->rtl_iq_balance == 1);
    rc |= expect_true("config apply [dsp]: iq dc block", opts->rtl_iq_dc_block == 1);
    free_session(opts, state);
    rc |= snapshot_differs("config apply [dsp]", before);
    rc |= expect_true("config apply [dsp] sets no variable", dsd_env_copy("DSD_NEO_IQ_BALANCE", NULL, 0) == 0
                                                                 && dsd_env_copy("DSD_NEO_IQ_DC_BLOCK", NULL, 0) == 0);
    return rc;
}

/* Every option that sets a variable, beside an INI whose [dsp] and RTL [input] set none. */
static int
bootstrap_writes_nothing(const env_snapshot* before, const char* ini) {
    char* argv[] = {"dsd-neo",
                    "--config",
                    (char*)ini,
                    "--auto-ppm",
                    "--auto-ppm-snr",
                    "8",
                    "--rtltcp-autotune",
                    "--p25-vc-grace",
                    "1.5",
                    "--p25-min-follow-dwell",
                    "2",
                    "--p25-grant-voice-timeout",
                    "3",
                    "--p25-mac-hold",
                    "1",
                    "--p25-cc-grace",
                    "4",
                    "--p25-force-release-extra",
                    "0.5",
                    "--p25-force-release-margin",
                    "0.75",
                    "--p25-p1-err-hold-pct",
                    "20",
                    "--p25-p1-err-hold-sec",
                    "6",
                    "--input-volume",
                    "3",
                    "--input-level-warn-db",
                    "-30",
                    NULL};
    const int argc = (int)(sizeof argv / sizeof argv[0]) - 1;
    int rc = expect_true("bootstrap with every writing option", bootstrap(argc, argv, DSD_BOOTSTRAP_CONTINUE) == 0);
    rc |= snapshot_differs("bootstrap", before);

    /* The values still reach the runtime config (the bootstrap re-reads it after the options). */
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    if (!c) {
        return rc | expect_true("runtime config", 0);
    }
    rc |= expect_true("auto ppm", c->auto_ppm_is_set && c->auto_ppm_enable == 1);
    rc |= expect_near("auto ppm snr", c->auto_ppm_snr_db, 8.0);
    rc |= expect_true("tcp autotune", c->tcp_autotune_is_set && c->tcp_autotune_enable == 1);
    rc |= expect_near("p25 vc grace", c->p25_vc_grace_s, 1.5);
    rc |= expect_near("p25 min follow dwell", c->p25_min_follow_dwell_s, 2.0);
    /* --p25-grant-voice-timeout sets no variable: the P25 state machine reads it from opts (issue #1037 D5) */
    rc |= expect_true("p25 grant voice timeout sets no variable", c->p25_grant_voice_to_is_set == 0);
    rc |= expect_near("p25 mac hold", c->p25_mac_hold_s, 1.0);
    rc |= expect_near("p25 cc grace", c->p25_cc_grace_s, 4.0);
    rc |= expect_near("p25 force release extra", c->p25_force_release_extra_s, 0.5);
    rc |= expect_near("p25 force release margin", c->p25_force_release_margin_s, 0.75);
    rc |= expect_near("p25p1 err hold pct", c->p25p1_err_hold_pct, 20.0);
    rc |= expect_near("p25p1 err hold s", c->p25p1_err_hold_s, 6.0);
    rc |= expect_true("input volume", c->input_volume_is_set && c->input_volume_multiplier == 3);
    rc |= expect_near("input warn db", c->input_warn_db, -30.0);
    rc |= expect_true("iq dc block (INI) sets no variable", c->iq_dc_block_is_set == 0);
    rc |= expect_true("iq balance (INI) sets no variable", c->iq_balance_is_set == 0);
    return rc;
}

/* The --calc-lcn one-shot hands its options to the calculator through the variables it reads. */
static int
calc_lcn_writes_nothing(const env_snapshot* before, const char* csv) {
    char* argv[] = {"dsd-neo",  "--calc-lcn",    (char*)csv, "--calc-step",      "12500", "--calc-cc-freq",
                    "851.0125", "--calc-cc-lcn", "1",        "--calc-start-lcn", "1",     NULL};
    const int argc = (int)(sizeof argv / sizeof argv[0]) - 1;
    int rc = expect_true("the --calc-lcn one-shot exits", bootstrap(argc, argv, DSD_BOOTSTRAP_EXIT) == 0);
    rc |= snapshot_differs("--calc-lcn", before);
    rc |= expect_value("--calc-lcn step", "DSD_NEO_DMR_T3_STEP_HZ", "12500");
    return rc;
}

/* --interactive-setup runs the wizard even when the user exported DSD_NEO_NO_BOOTSTRAP: it hides the variable for the
   session (it used to unsetenv() it), so the config reads it as unset while the environment keeps it. Stdin comes
   from an empty file, so the wizard itself, which needs a terminal, returns at once. */
static int
interactive_setup_hides_no_bootstrap(const env_snapshot* before, const char* empty) {
    FILE* in = dsd_fopen_private(empty, "rb");
    if (!in) {
        return expect_true("empty stdin", 0);
    }
    (void)fflush(stdout);
    const int saved = dsd_dup(DSD_STDIN_FILENO);
    if (saved < 0 || dsd_dup2(dsd_fileno(in), DSD_STDIN_FILENO) < 0) {
        (void)fclose(in);
        return expect_true("redirect stdin", 0);
    }
    char* argv[] = {"dsd-neo", "--interactive-setup", NULL};
    int rc = expect_true("bootstrap with --interactive-setup", bootstrap(2, argv, DSD_BOOTSTRAP_CONTINUE) == 0);
    rc |= expect_true("restore stdin", dsd_dup2(saved, DSD_STDIN_FILENO) >= 0);
    (void)dsd_close(saved);
    (void)fclose(in);

    rc |= snapshot_differs("--interactive-setup", before);
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    rc |= expect_true("the session reads DSD_NEO_NO_BOOTSTRAP as unset", c != NULL && c->no_bootstrap_is_set == 0);
    rc |= expect_true("the store hides it", dsd_env_copy("DSD_NEO_NO_BOOTSTRAP", NULL, 0) == 0);
    const char* exported = getenv("DSD_NEO_NO_BOOTSTRAP");
    rc |= expect_true("the environment keeps it", exported != NULL && strcmp(exported, "1") == 0);
    return rc;
}

#ifdef USE_RADIO
/* The terminal's and the control API's RTL services, and the I/Q DSP toggles, on the decoder thread. */
static int
radio_services_write_nothing(const env_snapshot* before) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (new_session(&opts, &state) != 0) {
        return expect_true("alloc", 0);
    }
    dsd_app_frontend_runtime_start(opts, state);
    int rc = expect_true("auto ppm service", svc_rtl_set_auto_ppm(opts, NULL, 0) == 0);
    rc |= expect_true("autotune service", svc_rtltcp_set_autotune(opts, NULL, 0) == 0);
    rc |= snapshot_differs("RTL services", before);
    dsd_app_dsp_payload dsp;
    DSD_MEMSET(&dsp, 0, sizeof dsp);
    dsp.op = DSD_APP_DSP_OP_TOGGLE_IQBAL;
    (void)dsd_app_command_submit(DSD_APP_CMD_DSP_OP, &dsp, sizeof dsp);
    dsp.op = DSD_APP_DSP_OP_IQ_DC_TOGGLE;
    (void)dsd_app_command_submit(DSD_APP_CMD_DSP_OP, &dsp, sizeof dsp);
    rc |= expect_true("the DSP toggles drain", dsd_app_drain_cmds(opts, state) == 2);
    rc |= snapshot_differs("DSP toggles", before);
    rc |= expect_true("iq balance toggle", opts->rtl_iq_balance == 1);
    rc |= expect_true("iq dc toggle", opts->rtl_iq_dc_block == 1);
    dsd_app_frontend_runtime_stop();
    free_session(opts, state);
    return rc;
}
#endif

static int
run_no_process_writes(void) {
    char dir[DSD_TEST_PATH_MAX];
    char ini[DSD_TEST_PATH_MAX];
    char csv[DSD_TEST_PATH_MAX];
    char empty[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_env_writes") || dsd_test_path_join(ini, sizeof ini, dir, "c.ini")
        || dsd_test_path_join(csv, sizeof csv, dir, "lcn.csv")
        || dsd_test_path_join(empty, sizeof empty, dir, "empty.txt")) {
        return expect_true("temp paths", 0);
    }
    const char* ini_text = "[dsp]\niq_balance = true\niq_dc_block = true\n"
#ifdef USE_RADIO
                           "[input]\nsource = \"rtl\"\nauto_ppm = true\n"
#endif
        ;
    if (write_text_file(ini, ini_text) != 0 || write_text_file(csv, "lcn,freq\n1,851.0125\n2,851.0250\n") != 0
        || write_text_file(empty, "") != 0) {
        return expect_true("temp files", 0);
    }

    /* Every variable these paths set starts unset, so a write would add an entry. */
    static const char* const kNames[] = {"DSD_NEO_AUTO_PPM",
                                         "DSD_NEO_AUTO_PPM_SNR_DB",
                                         "DSD_NEO_TCP_AUTOTUNE",
                                         "DSD_NEO_P25_VC_GRACE",
                                         "DSD_NEO_P25_MIN_FOLLOW_DWELL",
                                         "DSD_NEO_P25_GRANT_VOICE_TO",
                                         "DSD_NEO_P25_MAC_HOLD",
                                         "DSD_NEO_P25_CC_GRACE",
                                         "DSD_NEO_P25_FORCE_RELEASE_EXTRA",
                                         "DSD_NEO_P25P1_ERR_HOLD_PCT",
                                         "DSD_NEO_P25_FORCE_RELEASE_MARGIN",
                                         "DSD_NEO_P25P1_ERR_HOLD_S",
                                         "DSD_NEO_INPUT_VOLUME",
                                         "DSD_NEO_INPUT_WARN_DB",
                                         "DSD_NEO_IQ_BALANCE",
                                         "DSD_NEO_IQ_DC_BLOCK",
                                         "DSD_NEO_DMR_T3_CALC_CSV",
                                         "DSD_NEO_DMR_T3_STEP_HZ",
                                         "DSD_NEO_DMR_T3_CC_FREQ",
                                         "DSD_NEO_DMR_T3_CC_LCN",
                                         "DSD_NEO_DMR_T3_START_LCN",
                                         "DSD_NEO_CONFIG",
                                         NULL};
    for (size_t i = 0; kNames[i] != NULL; i++) {
        (void)dsd_test_unsetenv(kNames[i]);
    }
    /* Exported, as a user would, for --interactive-setup to override. */
    if (dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1) != 0) {
        return expect_true("export DSD_NEO_NO_BOOTSTRAP", 0);
    }

    env_snapshot before;
    if (snapshot_take(&before) != 0) {
        snapshot_free(&before);
        return expect_true("snapshot", 0);
    }
    int rc = config_apply_writes_nothing(&before);
    rc |= bootstrap_writes_nothing(&before, ini);
    rc |= calc_lcn_writes_nothing(&before, csv);
    rc |= interactive_setup_hides_no_bootstrap(&before, empty);
#ifdef USE_RADIO
    rc |= radio_services_write_nothing(&before);
#endif
    snapshot_free(&before);

    (void)dsd_test_unsetenv("DSD_NEO_NO_BOOTSTRAP");
    static const char* const kFiles[] = {"c.ini", "lcn.csv", "empty.txt", NULL};
    rc |= expect_true("temp dir removed", dsd_test_remove_temp_dir(dir, kFiles) == 0);
    return rc;
}

/* ---- RUNTIME_SESSION_OVERRIDES_RESET ---- */

/* The six front-end settings a start resolves (issue #1072): an option, then an exported variable, then the config key,
   then the default. @p exported and @p key are "0", "1" or NULL for none. */
static int
start_order_case(const char* ini, const char* exported, const char* key, int option) {
    static const char* const kVars[] = {"DSD_NEO_AUTO_PPM", "DSD_NEO_IQ_BALANCE", "DSD_NEO_IQ_DC_BLOCK",
                                        "DSD_NEO_TCP_AUTOTUNE"};
    char label[96];
    DSD_SNPRINTF(label, sizeof label, "start: exported %s, key %s, option %d", exported ? exported : "-",
                 key ? key : "-", option);
    for (size_t i = 0; i < sizeof kVars / sizeof kVars[0]; i++) {
        const int set = exported ? dsd_test_setenv(kVars[i], exported, 1) : dsd_test_unsetenv(kVars[i]);
        if (set != 0) {
            return expect_true(label, 0);
        }
    }
    char text[256];
    const char* named = key == NULL ? "" : (key[0] == '1' ? "true" : "false");
    if (key) {
        DSD_SNPRINTF(text, sizeof text,
                     "[input]\nsource = \"rtl\"\nauto_ppm = %s\n[dsp]\niq_balance = %s\niq_dc_block = %s\n", named,
                     named, named);
    } else {
        DSD_SNPRINTF(text, sizeof text, "%s", "[input]\nsource = \"rtl\"\n[dsp]\n");
    }
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (write_text_file(ini, text) != 0 || new_session(&opts, &state) != 0) {
        return expect_true(label, 0);
    }
    char* argv[] = {"dsd-neo", "--config", (char*)ini, "--auto-ppm", "--rtltcp-autotune", NULL};
    int exit_rc = 0;
    int rc = expect_true(label, dsd_runtime_bootstrap(option ? 5 : 3, argv, opts, state, NULL, &exit_rc)
                                    == DSD_BOOTSTRAP_CONTINUE);
    const int below = exported ? exported[0] == '1' : (key != NULL && key[0] == '1');
    rc |= expect_true(label, opts->rtl_auto_ppm == (option ? 1 : below));
    rc |= expect_true(label, opts->rtl_iq_balance == below);
    rc |= expect_true(label, opts->rtl_iq_dc_block == below);
    rc |= expect_true(label, opts->rtltcp_autotune == (option || (exported && exported[0] == '1')));
    rc |= expect_true(label, opts->rtl_iq_dc_shift == 0 && dsd_opts_iq_dc_shift(opts) == 11);
    free_session(opts, state);
    for (size_t i = 0; i < sizeof kVars / sizeof kVars[0]; i++) {
        (void)dsd_test_unsetenv(kVars[i]);
    }
    return rc;
}

/* A session started with --auto-ppm and an exported I/Q balance, then a config that names both off: the config's word
   stands, also when the runtime config is parsed again (a terminal edit of another variable), and a save says so. */
static int
session_goes_on_from_its_start(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (dsd_test_setenv("DSD_NEO_IQ_BALANCE", "1", 1) != 0 || new_session(&opts, &state) != 0) {
        return expect_true("alloc", 0);
    }
    char* argv[] = {"dsd-neo", "--auto-ppm", NULL};
    int exit_rc = 0;
    int rc = expect_true("start with overrides",
                         dsd_runtime_bootstrap(2, argv, opts, state, NULL, &exit_rc) == DSD_BOOTSTRAP_CONTINUE);
    rc |= expect_true("the start's settings", opts->rtl_auto_ppm == 1 && opts->rtl_iq_balance == 1);
    static dsdneoUserConfig cfg;
    dsd_user_config_init(&cfg);
    (void)dsd_user_config_apply_key(&cfg, "input", "source", "rtl");
    (void)dsd_user_config_apply_key(&cfg, "input", "auto_ppm", "false");
    (void)dsd_user_config_apply_key(&cfg, "dsp", "iq_balance", "false");
    dsd_stage_user_config_to_opts(&cfg, opts, state);
    rc |= expect_true("the config's settings", opts->rtl_auto_ppm == 0 && opts->rtl_iq_balance == 0);
    dsd_neo_config_init();
    dsd_apply_runtime_config_to_opts(dsd_neo_get_config(), opts, state);
    rc |= expect_true("a refresh leaves them", opts->rtl_auto_ppm == 0 && opts->rtl_iq_balance == 0);
    static dsdneoUserConfig saved;
    dsd_snapshot_opts_to_user_config(opts, state, &saved);
    rc |= expect_true("a save names I/Q balance off", saved.iq_balance_is_set && saved.iq_balance == 0);

    /* The next session on the same options starts from its own defaults. */
    (void)dsd_test_unsetenv("DSD_NEO_IQ_BALANCE");
    opts->rtl_auto_ppm = 1;
    opts->rtl_iq_balance = 1;
    opts->rtl_iq_dc_block = 1;
    opts->rtl_iq_dc_shift = 15;
    opts->rtl_ted_gain = 0.15f;
    opts->rtltcp_autotune = 1;
    rc |= expect_true("a second session on the same options",
                      dsd_runtime_bootstrap(1, argv, opts, state, NULL, &exit_rc) == DSD_BOOTSTRAP_CONTINUE);
    rc |= expect_true("it starts from the defaults", opts->rtl_auto_ppm == 0 && opts->rtl_iq_balance == 0
                                                         && opts->rtl_iq_dc_block == 0 && opts->rtl_iq_dc_shift == 0
                                                         && !(opts->rtl_ted_gain > 0.0f) && opts->rtltcp_autotune == 0);
    free_session(opts, state);
    return rc;
}

static int
run_start_order(void) {
    char dir[DSD_TEST_PATH_MAX];
    char ini[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_start_order") || dsd_test_path_join(ini, sizeof ini, dir, "c.ini")) {
        return expect_true("temp paths", 0);
    }
    static const char* const kValues[] = {NULL, "0", "1"};
    static const char* const kFrontEnd[] = {"DSD_NEO_AUTO_PPM",    "DSD_NEO_IQ_BALANCE", "DSD_NEO_IQ_DC_BLOCK",
                                            "DSD_NEO_IQ_DC_SHIFT", "DSD_NEO_TED_GAIN",   "DSD_NEO_TCP_AUTOTUNE"};
    for (size_t i = 0; i < sizeof kFrontEnd / sizeof kFrontEnd[0]; i++) {
        (void)dsd_test_unsetenv(kFrontEnd[i]);
    }
    int rc = session_goes_on_from_its_start();
    for (size_t e = 0; e < 3; e++) {
        for (size_t k = 0; k < 3; k++) {
            rc |= start_order_case(ini, kValues[e], kValues[k], 0);
            rc |= start_order_case(ini, kValues[e], kValues[k], 1);
        }
    }
    static const char* const kFiles[] = {"c.ini", NULL};
    rc |= expect_true("temp dir removed", dsd_test_remove_temp_dir(dir, kFiles) == 0);

    /* The two with a number, kept in the range they run in. */
    if (dsd_test_setenv("DSD_NEO_IQ_DC_SHIFT", "99", 1) != 0 || dsd_test_setenv("DSD_NEO_TED_GAIN", "0.06", 1) != 0) {
        return expect_true("export", 0);
    }
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (new_session(&opts, &state) != 0) {
        return expect_true("alloc", 0);
    }
    char* argv[] = {"dsd-neo", NULL};
    int exit_rc = 0;
    rc |= expect_true("start with a shift and a gain",
                      dsd_runtime_bootstrap(1, argv, opts, state, NULL, &exit_rc) == DSD_BOOTSTRAP_CONTINUE);
    rc |= expect_true("exported shift", opts->rtl_iq_dc_shift == 15);
    rc |= expect_near("exported gain", (double)opts->rtl_ted_gain, (double)0.06f);
    free_session(opts, state);
    (void)dsd_test_unsetenv("DSD_NEO_IQ_DC_SHIFT");
    (void)dsd_test_unsetenv("DSD_NEO_TED_GAIN");

    rc |= expect_true("a start's variable names its row", dsd_start_environment_setting("DSD_NEO_IQ_DC_SHIFT") != NULL);
    rc |= expect_true("another variable has none", dsd_start_environment_setting("DSD_NEO_AUTO_PPM_SNR_DB") == NULL);
    return rc;
}

static int
run_session_reset(void) {
    /* An exported calculator CSV would make every bootstrap here the calculator's one-shot. */
    static const char* const calc[] = {"DSD_NEO_DMR_T3_CALC_CSV", "DSD_NEO_DMR_T3_STEP_HZ", "DSD_NEO_DMR_T3_CC_FREQ",
                                       "DSD_NEO_DMR_T3_CC_LCN", "DSD_NEO_DMR_T3_START_LCN"};
    for (size_t i = 0; i < sizeof calc / sizeof calc[0]; i++) {
        (void)dsd_test_unsetenv(calc[i]);
    }
    (void)dsd_test_unsetenv("DSD_NEO_AUTO_PPM");
    (void)dsd_test_unsetenv("DSD_NEO_P25_VC_GRACE");
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_unsetenv("DSD_NEO_NO_SIGNAL_HANDLERS");
    /* A variable the user exported, which an option overrides for one session only. */
    if (dsd_test_setenv("DSD_NEO_INPUT_VOLUME", "2", 1) != 0) {
        return expect_true("export", 0);
    }
    /* What the Android service's nativeInit sets once per process: it must outlive every session's bootstrap. */
    if (dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_NO_SIGNAL_HANDLERS", "1") != 0) {
        return expect_true("host override", 0);
    }

    char* first[] = {"dsd-neo", "--auto-ppm", "--input-volume", "3", "--p25-vc-grace", "1.5", NULL};
    int rc = expect_true("first session", bootstrap(6, first, DSD_BOOTSTRAP_CONTINUE) == 0);
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    rc |= expect_true("first session config", c != NULL);
    if (c) {
        rc |= expect_true("first session: auto ppm", c->auto_ppm_is_set && c->auto_ppm_enable == 1);
        rc |= expect_true("first session: input volume", c->input_volume_multiplier == 3);
        rc |= expect_true("first session: vc grace", c->p25_vc_grace_is_set);
    }

    /* The next session, in the same process, without those options. */
    char* second[] = {"dsd-neo", NULL};
    rc |= expect_true("second session", bootstrap(1, second, DSD_BOOTSTRAP_CONTINUE) == 0);
    c = dsd_neo_get_config();
    rc |= expect_true("second session config", c != NULL);
    if (c) {
        rc |= expect_true("second session: no auto ppm", c->auto_ppm_is_set == 0);
        rc |= expect_true("second session: the exported input volume",
                          c->input_volume_is_set && c->input_volume_multiplier == 2);
        rc |= expect_true("second session: no vc grace", c->p25_vc_grace_is_set == 0);
        rc |= expect_true("second session: the host's no-signal-handlers override",
                          c->no_signal_handlers_is_set && c->no_signal_handlers_enable == 1);
    }
    rc |= expect_true("second session: auto ppm reads unset", dsd_env_copy("DSD_NEO_AUTO_PPM", NULL, 0) == 0);
    rc |= expect_value("second session: exported input volume", "DSD_NEO_INPUT_VOLUME", "2");
    rc |= expect_value("second session: host override", "DSD_NEO_NO_SIGNAL_HANDLERS", "1");
    rc |= expect_true("the host override never reached the environment", getenv("DSD_NEO_NO_SIGNAL_HANDLERS") == NULL);
    dsd_env_clear_layer(DSD_ENV_LAYER_HOST);
    (void)dsd_test_unsetenv("DSD_NEO_INPUT_VOLUME");
    rc |= run_start_order();
    return rc;
}

/* The helper the assertions rest on: a NaN is never near anything. */
static int
expect_near_refuses_nan(void) {
    const double nan_value = nan("");
    DSD_FPRINTF(stderr, "(two expected FAIL lines follow)\n");
    if (expect_near("nan got (expected to fail)", nan_value, 1.0) == 0
        || expect_near("nan want (expected to fail)", 1.0, nan_value) == 0) {
        DSD_FPRINTF(stderr, "FAIL: expect_near passed a NaN\n");
        return 1;
    }
    return expect_near("finite", 1.0, 1.0 + 1e-9);
}

int
main(int argc, char** argv) {
    if (argc != 2) {
        DSD_FPRINTF(stderr, "usage: %s no-process-writes|session-reset\n", argv[0]);
        return 2;
    }
    if (expect_near_refuses_nan() != 0) {
        return 1;
    }
    int rc = 2;
    if (strcmp(argv[1], "no-process-writes") == 0) {
        rc = run_no_process_writes();
    } else if (strcmp(argv[1], "session-reset") == 0) {
        rc = run_session_reset();
    }
    if (rc == 0) {
        printf("RUNTIME_ENV_OVERRIDES: OK\n");
    }
    return rc;
}
