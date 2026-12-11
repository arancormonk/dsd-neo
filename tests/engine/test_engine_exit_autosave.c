// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #1024: the exit autosave of a run (dsd_engine_run_with_lifecycle()) writes the config only when the run
 * processed its input. A start that fails (a start hook refused, an input that never plays), or a Stop honoured before
 * the first pass, leaves the config file byte for byte as it was. A run that processed its input autosaves, also when it
 * ends with a failure exit (a receiver lost after the start).
 */

#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_load_guard.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_env.h"
#include "test_support.h"

static const char k_config[] = "# the operator's own comment\n[input]\nsource = \"pulse\"\n";

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "%s failed\n", tag);
        return 1;
    }
    return 0;
}

static int
write_bytes(const char* path, const void* bytes, size_t n) {
    FILE* f = dsd_fopen_private(path, "wb");
    if (!f) {
        return 1;
    }
    const size_t wrote = fwrite(bytes, 1U, n, f);
    return (fclose(f) != 0 || wrote != n) ? 1 : 0;
}

/* Whether @p path holds exactly the config written before the run. */
static int
config_untouched(const char* path) {
    FILE* f = dsd_fopen_existing_regular_file(path, "rb");
    if (!f) {
        return 0;
    }
    char got[4096];
    const size_t n = fread(got, 1U, sizeof got, f);
    (void)fclose(f);
    return n == sizeof k_config - 1U && memcmp(got, k_config, n) == 0;
}

typedef struct {
    char dir[DSD_TEST_PATH_MAX];
    char cfg[DSD_TEST_PATH_MAX];
    char mbe[DSD_TEST_PATH_MAX];
    char* argv[1];
    dsd_opts* opts;
    dsd_state* state;
} autosave_run;

/* A playback run (-r) of @p mbe_bytes (NULL: no file there) with autosave armed on a config holding k_config. */
static int
autosave_run_open(autosave_run* run, const char* tag, const void* mbe_bytes, size_t mbe_len) {
    DSD_MEMSET(run, 0, sizeof *run);
    if (!dsd_test_mkdtemp(run->dir, sizeof run->dir, tag)
        || dsd_test_path_join(run->cfg, sizeof run->cfg, run->dir, "cfg.ini") != 0
        || dsd_test_path_join(run->mbe, sizeof run->mbe, run->dir, "voice.imb") != 0
        || write_bytes(run->cfg, k_config, sizeof k_config - 1U) != 0
        || (mbe_bytes && write_bytes(run->mbe, mbe_bytes, mbe_len) != 0)) {
        return 1;
    }
    run->opts = (dsd_opts*)calloc(1, sizeof *run->opts);
    run->state = (dsd_state*)calloc(1, sizeof *run->state);
    if (!run->opts || !run->state) {
        return 1;
    }
    initOpts(run->opts);
    initState(run->state);
    run->opts->playfiles = 1;
    run->opts->audio_in_type = AUDIO_IN_NULL;
    run->opts->audio_out_type = 9;
    DSD_SNPRINTF(run->opts->audio_out_dev, sizeof run->opts->audio_out_dev, "%s", "null");
    run->argv[0] = run->mbe;
    run->state->optind = 0;
    run->state->cli_argc_effective = 1;
    run->state->cli_argv = run->argv;
    run->state->config_autosave_enabled = 1;
    DSD_SNPRINTF(run->state->config_autosave_path, sizeof run->state->config_autosave_path, "%s", run->cfg);
    dsd_config_load_guard_reset();
    return 0;
}

static void
autosave_run_close(autosave_run* run) {
    if (run->state) {
        run->state->cli_argv = NULL;
        freeState(run->state);
    }
    free(run->state);
    free(run->opts);
    (void)remove(run->cfg);
    (void)remove(run->mbe);
    (void)dsd_test_rmdir(run->dir);
    dsd_exitflag_store(0);
}

static int
refuse_start(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    (void)context;
    return -1;
}

static int
stop_at_start(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    (void)context;
    dsd_exitflag_store(1);
    return 0;
}

/* A receiver lost once the run has started: the run ends with a failure exit, after it played its input. */
static int
fail_receiver_at_start(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    (void)context;
    dsd_input_failure_report(DSD_INPUT_FAILURE_DEVICE, -77);
    return 0;
}

/* One IMBE 4400 record: an error count byte and 11 bytes of the frame. */
static const unsigned char k_imb_one_frame[] = {'.', 'i', 'm', 'b', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const unsigned char k_imb_cookie_only[] = {'.', 'i', 'm', 'b'};

static int
run_case(const char* tag, const void* mbe, size_t mbe_len, const dsd_engine_lifecycle_hooks* hooks, int want_rc_fail,
         int want_saved) {
    autosave_run run;
    int rc = expect_true(tag, autosave_run_open(&run, "dsdneo_exit_autosave", mbe, mbe_len) == 0);
    if (rc == 0) {
        const int result = dsd_engine_run_with_lifecycle(run.opts, run.state, hooks);
        char what[160];
        DSD_SNPRINTF(what, sizeof what, "%s: run result", tag);
        rc |= expect_true(what, want_rc_fail ? result != 0 : result == 0);
        DSD_SNPRINTF(what, sizeof what, "%s: %s", tag,
                     want_saved ? "the config is autosaved" : "the config is left byte for byte");
        rc |= expect_true(what, want_saved ? !config_untouched(run.cfg) : config_untouched(run.cfg));
    }
    autosave_run_close(&run);
    return rc;
}

/* A default config path that does not fit is no path: a cut one names another file, which Save as default would write
   and adopt (issue #1024). First in the process: the default is read once. */
static int
test_default_path_too_long(void) {
    static char long_dir[1100];
    DSD_MEMSET(long_dir, 'd', sizeof long_dir - 1U);
    long_dir[0] = '/';
    long_dir[sizeof long_dir - 1U] = '\0';
#if defined(_WIN32)
    const char* var = "APPDATA";
#else
    const char* var = "XDG_CONFIG_HOME";
#endif
    if (dsd_test_setenv(var, long_dir, 1) != 0) {
        return expect_true("default path: environment", 0);
    }
    const char* def = dsd_user_config_default_path();
    (void)dsd_test_unsetenv(var);
    return expect_true("default path too long: none", def == NULL);
}

/* A new session on a reused state (an embedder's): the sticky autosave off and the load hold of the one before are
   gone after the bootstrap (issue #1024). */
static int
test_bootstrap_starts_a_new_session(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1, sizeof *state);
    if (!opts || !state) {
        free(opts);
        free(state);
        return expect_true("bootstrap: alloc", 0);
    }
    initOpts(opts);
    initState(state);
    state->config_autosave_off_session = 1;
    (void)dsd_config_load_guard_begin();
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    char arg0[] = "dsd-neo";
    char arg1[] = "-o";
    char arg2[] = "null";
    char* argv[] = {arg0, arg1, arg2, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    const int boot = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);
    int rc = expect_true("bootstrap: continues", boot == DSD_BOOTSTRAP_CONTINUE);
    rc |= expect_true("bootstrap: autosave off for the session is the last session's",
                      !state->config_autosave_off_session);
    rc |= expect_true("bootstrap: no load is held", !dsd_config_load_guard_held());
    freeState(state);
    free(state);
    free(opts);
    return rc;
}

int
main(void) {
    int rc = test_default_path_too_long();
    rc |= test_bootstrap_starts_a_new_session();
    const dsd_engine_lifecycle_hooks refuse = {.start = refuse_start};
    const dsd_engine_lifecycle_hooks stop = {.start = stop_at_start};
    const dsd_engine_lifecycle_hooks lost = {.start = fail_receiver_at_start};
    /* Starts that fail before the input is processed. */
    rc |= run_case("missing input file", NULL, 0U, NULL, 0, 0);
    rc |= run_case("input that opens but never plays", k_imb_cookie_only, sizeof k_imb_cookie_only, NULL, 0, 0);
    rc |= run_case("start hook refused", k_imb_one_frame, sizeof k_imb_one_frame, &refuse, 1, 0);
    rc |= run_case("stop honoured at the start", k_imb_one_frame, sizeof k_imb_one_frame, &stop, 0, 0);
    /* Runs that processed their input. */
    rc |= run_case("a frame played", k_imb_one_frame, sizeof k_imb_one_frame, NULL, 0, 1);
    rc |= run_case("a frame played, then a failure exit", k_imb_one_frame, sizeof k_imb_one_frame, &lost, 1, 1);
    /* A held config load (issue #1024): a run that processed its input still writes nothing. */
    {
        autosave_run run;
        rc |= expect_true("held load",
                          autosave_run_open(&run, "dsdneo_exit_autosave_held", k_imb_one_frame, sizeof k_imb_one_frame)
                              == 0);
        (void)dsd_config_load_guard_begin();
        (void)dsd_engine_run_with_lifecycle(run.opts, run.state, NULL);
        rc |= expect_true("held load: the config is left byte for byte", config_untouched(run.cfg));
        autosave_run_close(&run);
        dsd_config_load_guard_reset();
    }
    if (rc == 0) {
        printf("ENGINE_EXIT_AUTOSAVE: OK\n");
    }
    return rc;
}
