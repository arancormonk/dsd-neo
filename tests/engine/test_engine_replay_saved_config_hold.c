// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A headless I/Q replay whose saved config cannot be saved holds the exit autosave from its start (issue #1027).
 *
 * The config the run loads names a receiver's IF audio input (if_hz 12000: a 20 kHz channel) and an unused 25 kHz NFM
 * width under decode = dmr. The replay keeps that [input] for its saves, and -fA runs the analog monitor, so the config
 * the session would save cannot carry the width. The CLI runs it with --frontend none and no API: no app-control
 * command pump ever drains. The engine judges it at the run's start all the same: the hold is set before anything is
 * decoded, and the exit autosave writes nothing, so the file keeps its bytes. A config the replay can save is left
 * unheld and autosaved.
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

#ifndef DSD_NEO_TEST_IQ_FIXTURE_DIR
#error "DSD_NEO_TEST_IQ_FIXTURE_DIR must name tests/fixtures/iq"
#endif

static const char k_config_head[] = "[input]\nsource = \"ifaudio\"\nif_device = \"Receiver\"\nif_freq = \"851.375M\"\n"
                                    "if_hz = 12000\n[mode]\ndecode = \"dmr\"\n[analog]\n";

static int g_failed;

static void
check(const char* label, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        g_failed = 1;
    }
}

static int
write_text(const char* path, const char* text) {
    FILE* f = dsd_fopen_private(path, "wb");
    if (!f) {
        return -1;
    }
    const size_t n = strlen(text);
    const size_t wrote = fwrite(text, 1U, n, f);
    return (fclose(f) != 0 || wrote != n) ? -1 : 0;
}

/* Whether @p path holds exactly @p text. */
static int
file_is(const char* path, const char* text) {
    FILE* f = dsd_fopen_existing_regular_file(path, "rb");
    if (!f) {
        return 0;
    }
    char got[1024];
    const size_t n = fread(got, 1U, sizeof got, f);
    (void)fclose(f);
    return n == strlen(text) && memcmp(got, text, n) == 0;
}

/* One headless run (-fA, --frontend none) of the AM tone fixture with the config at @p cfg holding @p text: the hold
   the run's start judged, and whether the file kept its bytes. With @p rerun_nfm_hz set, the host then runs the engine
   again on the same state, with no bootstrap between (an embedder's reuse), at that NFM width: the second run's start
   judges again, unheld, and its exit autosave writes. */
static int g_embedded_input_type; /* leave audio_in_type at initOpts()'s, as an embedder may: the setup resolves it */

#ifdef DSD_TEST_WRAP_CALLOC
/* The next calloc on this thread fails, once: a judgement out of memory (issue #1027). */
static _Thread_local int t_fail_next_calloc;
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
void* __real_calloc(size_t n, size_t size);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
void* __wrap_calloc(size_t n, size_t size);

void*
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_calloc(size_t n, size_t size) {
    if (t_fail_next_calloc) {
        t_fail_next_calloc = 0;
        return NULL;
    }
    return __real_calloc(n, size);
}

/* Once the run started (its start judged it held), a judgement that runs out of memory: it leaves the verdict
   unjudged, never the one before it. */
static int g_failed_judgement_left_unjudged;

static int
judge_out_of_memory_at_start(dsd_opts* opts, dsd_state* state, void* context) {
    (void)context;
    t_fail_next_calloc = 1;
    const int change = dsd_config_composition_judge(opts, state, NULL, 0U);
    t_fail_next_calloc = 0;
    g_failed_judgement_left_unjudged = change == -1 && state->config_composition == DSD_CONFIG_COMPOSITION_UNJUDGED;
    return 0;
}

/* Set while a run's start judgement is made to fail (the calloc wrap above). */
static int g_judge_fails_at_start;
#endif

static void
run_case(const char* tag, const char* cfg, const char* text, int want_held, int rerun_nfm_hz) {
    char what[192];
    DSD_SNPRINTF(what, sizeof what, "%s: config written", tag);
    check(what, write_text(cfg, text) == 0);
    char meta[DSD_TEST_PATH_MAX];
    check("fixture path",
          dsd_test_path_join(meta, sizeof meta, DSD_NEO_TEST_IQ_FIXTURE_DIR, "am_tone_synth.iq.json") == 0);
    char arg0[] = "dsd-neo";
    char arg_config[] = "--config";
    char cfg_arg[DSD_TEST_PATH_MAX];
    char arg_frontend[] = "--frontend";
    char arg_none[] = "none";
    char arg_mode[] = "-fA";
    char arg_replay[] = "--iq-replay";
    char arg_out[] = "-o";
    char arg_null[] = "null";
    DSD_SNPRINTF(cfg_arg, sizeof cfg_arg, "%s", cfg);
    char* argv[] = {arg0,       arg_config, cfg_arg, arg_frontend, arg_none, arg_mode,
                    arg_replay, meta,       arg_out, arg_null,     NULL};
    const int argc = (int)(sizeof argv / sizeof argv[0]) - 1;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1, sizeof *state);
    if (!opts || !state) {
        check("allocation", 0);
        free(opts);
        free(state);
        return;
    }
    initOpts(opts);
    initState(state);
    int boot_rc = 1;
    const int boot = dsd_runtime_bootstrap(argc, argv, opts, state, NULL, &boot_rc);
    DSD_SNPRINTF(what, sizeof what, "%s: bootstrap continues", tag);
    check(what, boot == DSD_BOOTSTRAP_CONTINUE);
    if (boot == DSD_BOOTSTRAP_CONTINUE) {
        DSD_SNPRINTF(what, sizeof what, "%s: autosave armed on the config", tag);
        check(what, state->config_autosave_enabled == 1);
        if (g_embedded_input_type) {
            static dsd_opts fresh;
            initOpts(&fresh);
            opts->audio_in_type = fresh.audio_in_type;
        }
#ifdef DSD_TEST_WRAP_CALLOC
        const dsd_engine_lifecycle_hooks oom = {.start = judge_out_of_memory_at_start};
        const dsd_engine_lifecycle_hooks* hooks = g_judge_fails_at_start ? &oom : NULL;
#else
        const dsd_engine_lifecycle_hooks* hooks = NULL;
#endif
        const int rc = dsd_engine_run_with_lifecycle(opts, state, hooks);
#ifdef DSD_TEST_WRAP_CALLOC
        if (g_judge_fails_at_start) {
            DSD_SNPRINTF(what, sizeof what, "%s: the failed judgement left the verdict unjudged", tag);
            check(what, g_failed_judgement_left_unjudged);
        }
#endif
        DSD_SNPRINTF(what, sizeof what, "%s: the replay ran to its end", tag);
        check(what, rc == 0);
        DSD_SNPRINTF(what, sizeof what, "%s: %s", tag,
                     want_held ? "the start held the exit autosave" : "the start left it unheld");
        check(what,
              state->config_composition == (want_held ? DSD_CONFIG_COMPOSITION_HELD : DSD_CONFIG_COMPOSITION_SAVES));
        DSD_SNPRINTF(what, sizeof what, "%s: %s", tag,
                     want_held ? "the config keeps its bytes" : "the exit autosave wrote the config");
        check(what, want_held ? file_is(cfg, text) : !file_is(cfg, text));
        if (rerun_nfm_hz > 0) {
            dsd_exitflag_store(0);
            opts->analog_nfm_bandwidth_hz = rerun_nfm_hz;
            const int rerun_rc = dsd_engine_run_with_lifecycle(opts, state, NULL);
            DSD_SNPRINTF(what, sizeof what, "%s: the second run on the same state ran to its end", tag);
            check(what, rerun_rc == 0);
            DSD_SNPRINTF(what, sizeof what, "%s: the second run's start judged again, unheld", tag);
            check(what,
                  state->config_composition == DSD_CONFIG_COMPOSITION_SAVES && state->config_composition_unshown == 0);
            DSD_SNPRINTF(what, sizeof what, "%s: the second run's exit autosave wrote the config", tag);
            check(what, !file_is(cfg, text));
        }
    }
    freeState(state);
    free(state);
    free(opts);
    dsd_exitflag_store(0);
    dsd_config_load_guard_reset();
}

int
main(void) {
    char dir[DSD_TEST_PATH_MAX];
    char cfg[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_replay_saved_hold")
        || dsd_test_path_join(cfg, sizeof cfg, dir, "cfg.ini") != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not create the temp dir\n");
        return 1;
    }
    char held[512];
    char fits[512];
    DSD_SNPRINTF(held, sizeof held, "%snfm_bandwidth_hz = 25000\n", k_config_head);
    DSD_SNPRINTF(fits, sizeof fits, "%snfm_bandwidth_hz = 12500\n", k_config_head);
    run_case("unused 25 kHz width over a 12 kHz IF", cfg, held, 1, 0);
    run_case("12.5 kHz width over a 12 kHz IF", cfg, fits, 0, 0);
    run_case("held run, then a 12.5 kHz run on the same state", cfg, held, 1, 12500);
    /* An embedder that names the replay (iq_replay_requested, an iqreplay: device) but leaves the input type as
       initOpts() set it: the run's setup selects the radio input, and the start is judged after it. */
    g_embedded_input_type = 1;
    run_case("embedded replay, input type left as initialized", cfg, held, 1, 0);
    g_embedded_input_type = 0;
#ifdef DSD_TEST_WRAP_CALLOC
    /* A judgement during the run that ran out of memory leaves it unjudged; the exit autosave judges it again before it
       writes, and holds. */
    g_judge_fails_at_start = 1;
    run_case("a judgement out of memory, judged again at exit", cfg, held, 1, 0);
    g_judge_fails_at_start = 0;
#endif
    (void)dsd_remove_file(cfg);
    if (dsd_test_rmdir(dir) != 0) {
        DSD_FPRINTF(stderr, "FAIL: the temp dir %s was left behind\n", dir);
        g_failed = 1;
    }
    if (!g_failed) {
        DSD_FPRINTF(stderr, "ENGINE_REPLAY_SAVED_CONFIG_HOLD: OK\n");
    }
    return g_failed;
}
