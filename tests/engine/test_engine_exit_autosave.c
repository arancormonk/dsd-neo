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
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_env.h"
#include "test_support.h"

/* A run's temp dir that could not be removed (a file left in it). */
static int g_cleanup_failed;

/* The playback file's name: its extension picks the format (".imb" raw IMBE, ".mbe" SDRTrunk JSON). */
static const char* s_mbe_name = "voice.imb";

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

/* Whether @p path loads as a config the exit autosave wrote for a session decoding P25 Phase 1 only (each run moves
   to it before it starts, so a write is told from an empty or a missing file). */
static int
config_saved_p25p1(const char* path) {
    static dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    return dsd_user_config_load(path, &cfg) == 0 && cfg.has_mode && cfg.decode_mode == DSDCFG_MODE_P25P1;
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

/* The state's argv points into the run, so each run lives in static storage, not on a caller's stack. */

/* A playback run (-r) of @p mbe_bytes (NULL: no file there) with autosave armed on a config holding k_config. */
static int
autosave_run_open(autosave_run* run, const char* tag, const void* mbe_bytes, size_t mbe_len) {
    DSD_MEMSET(run, 0, sizeof *run);
    if (!dsd_test_mkdtemp(run->dir, sizeof run->dir, tag)
        || dsd_test_path_join(run->cfg, sizeof run->cfg, run->dir, "cfg.ini") != 0
        || dsd_test_path_join(run->mbe, sizeof run->mbe, run->dir, s_mbe_name) != 0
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
    (void)dsd_apply_decode_mode_preset(DSDCFG_MODE_P25P1, DSD_DECODE_PRESET_PROFILE_CLI, run->opts, run->state);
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
    (void)dsd_remove_file(run->cfg);
    (void)dsd_remove_file(run->mbe);
    if (run->dir[0] != '\0' && dsd_test_rmdir(run->dir) != 0) {
        DSD_FPRINTF(stderr, "FAIL: the temp dir %s was left behind\n", run->dir);
        g_cleanup_failed = 1;
    }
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
/* An SDRTrunk call record with one well-formed DMR (AMBE) voice frame. */
static const char k_sdrtrunk_frame[] = "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\","
                                       "\"encrypted\":\"false\",\"hex\":\"000000000000000000\"}";
/* The same record whose one voice frame is not one (too short, not hex): it plays nothing. */
static const char k_sdrtrunk_malformed[] = "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\","
                                           "\"encrypted\":\"false\",\"hex\":\"00zz\"}";

/* A one-second 48 kHz mono 16-bit WAV of silence at @p path. */
static int
write_silent_wav(const char* path) {
    enum { RATE = 48000, BYTES = RATE * 2 };

    static unsigned char wav[44 + BYTES];
    DSD_MEMSET(wav, 0, sizeof wav);
    static const unsigned char header[44] = {'R', 'I', 'F',  'F',  0x24, 0x77, 0x01, 0x00, 'W',  'A',  'V',
                                             'E', 'f', 'm',  't',  ' ',  16,   0,    0,    0,    1,    0,
                                             1,   0,   0x80, 0xBB, 0,    0,    0x00, 0x77, 0x01, 0x00, 2,
                                             0,   16,  0,    'd',  'a',  't',  'a',  0x00, 0x77, 0x01, 0x00};
    DSD_MEMCPY(wav, header, sizeof header);
    return write_bytes(path, wav, sizeof wav);
}

/* The live decoder on a WAV input (-i file.wav): @p wav_exists 1 decodes it to its end, 0 names a file not there. */
/* What a live run decodes with (-fZ: the M17 stream encoder reading the WAV). */
typedef enum { LIVE_DECODER = 0, LIVE_M17_STREAM_ENCODER = 1 } live_mode;

static int run_live_wav_case_with(const char* tag, int wav_exists, int want_saved,
                                  const dsd_engine_lifecycle_hooks* hooks, live_mode mode, int want_rc_fail);

static int
run_live_wav_case(const char* tag, int wav_exists, int want_saved) {
    return run_live_wav_case_with(tag, wav_exists, want_saved, NULL, LIVE_DECODER, !wav_exists);
}

static int
run_live_wav_case_with(const char* tag, int wav_exists, int want_saved, const dsd_engine_lifecycle_hooks* hooks,
                       live_mode mode, int want_rc_fail) {
    static autosave_run run;
    int rc = expect_true(tag, autosave_run_open(&run, "dsdneo_exit_autosave_wav", NULL, 0U) == 0);
    char wav[DSD_TEST_PATH_MAX];
    wav[0] = '\0';
    if (rc == 0) {
        rc |= expect_true(tag, dsd_test_path_join(wav, sizeof wav, run.dir, "input.wav") == 0);
    }
    if (rc == 0 && wav_exists) {
        rc |= expect_true(tag, write_silent_wav(wav) == 0);
    }
    if (rc == 0) {
        static dsd_opts defaults;
        initOpts(&defaults);
        run.opts->playfiles = 0;
        run.opts->m17encoder = mode == LIVE_M17_STREAM_ENCODER ? 1 : 0;
        run.opts->audio_in_type = defaults.audio_in_type;
        DSD_SNPRINTF(run.opts->audio_in_dev, sizeof run.opts->audio_in_dev, "%s", wav);
        const int result = dsd_engine_run_with_lifecycle(run.opts, run.state, hooks);
        char what[160];
        DSD_SNPRINTF(what, sizeof what, "%s: run result", tag);
        rc |= expect_true(what, want_rc_fail ? result != 0 : result == 0);
        DSD_SNPRINTF(what, sizeof what, "%s: %s", tag,
                     want_saved ? "the config is autosaved" : "the config is left byte for byte");
        rc |= expect_true(what, want_saved ? config_saved_p25p1(run.cfg) : config_untouched(run.cfg));
    }
    if (wav[0] != '\0') {
        (void)dsd_remove_file(wav);
    }
    autosave_run_close(&run);
    return rc;
}

static int
run_case(const char* tag, const void* mbe, size_t mbe_len, const dsd_engine_lifecycle_hooks* hooks, int want_rc_fail,
         int want_saved) {
    static autosave_run run;
    int rc = expect_true(tag, autosave_run_open(&run, "dsdneo_exit_autosave", mbe, mbe_len) == 0);
    if (rc == 0) {
        const int result = dsd_engine_run_with_lifecycle(run.opts, run.state, hooks);
        char what[160];
        DSD_SNPRINTF(what, sizeof what, "%s: run result", tag);
        rc |= expect_true(what, want_rc_fail ? result != 0 : result == 0);
        DSD_SNPRINTF(what, sizeof what, "%s: %s", tag,
                     want_saved ? "the config is autosaved" : "the config is left byte for byte");
        rc |= expect_true(what, want_saved ? config_saved_p25p1(run.cfg) : config_untouched(run.cfg));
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
    int rc = expect_true("default path too long: none", def == NULL);
    /* A profile asked for with no default config to read it from stops the start (it did not with the path cut). */
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1, sizeof *state);
    if (!opts || !state) {
        free(opts);
        free(state);
        return rc | expect_true("default path: alloc", 0);
    }
    initOpts(opts);
    initState(state);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[] = "--profile";
    char arg3[] = "absent";
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};
    int argc_effective = 0;
    int exit_rc = 0;
    const int boot = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);
    rc |= expect_true("no default path: a profile asked for stops the start",
                      boot == DSD_BOOTSTRAP_ERROR && exit_rc == 1);
    freeState(state);
    free(state);
    free(opts);
    return rc;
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
    state->config_file_loaded_session = 1;
    state->config_composition = DSD_CONFIG_COMPOSITION_HELD;
    state->config_composition_unshown = 1;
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
    rc |= expect_true("bootstrap: no config file loaded yet", !state->config_file_loaded_session);
    rc |= expect_true("bootstrap: the last session's saved-config hold is gone",
                      state->config_composition == DSD_CONFIG_COMPOSITION_UNJUDGED
                          && state->config_composition_unshown == 0);
    freeState(state);
    free(state);
    free(opts);
    return rc;
}

/* The saved-config hold a run's commands left (issue #1027), set once the run started: the start judges its own. */
static int
set_composition_at_start(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    state->config_composition = *(const uint8_t*)context;
    return 0;
}

/* One run that processed its input with the saved-config hold at @p composition (issue #1027), the load guard held when
   @p load_held, and autosave on when @p autosave: whether the config was autosaved. A hold left on the state before the
   run is not the run's: its start judges afresh, so this playback run (no replay) is not held by it. */
static int
run_with_holds(const char* tag, uint8_t composition, int load_held, int autosave, int want_saved) {
    static autosave_run run;
    int rc = expect_true(
        tag, autosave_run_open(&run, "dsdneo_exit_autosave_hold", k_imb_one_frame, sizeof k_imb_one_frame) == 0);
    if (rc == 0) {
        static uint8_t during;
        during = composition;
        const dsd_engine_lifecycle_hooks hooks = {.start = set_composition_at_start, .context = &during};
        run.state->config_composition = DSD_CONFIG_COMPOSITION_HELD;
        run.state->config_composition_unshown = 1;
        run.state->config_autosave_enabled = autosave;
        if (load_held) {
            (void)dsd_config_load_guard_begin();
        }
        (void)dsd_engine_run_with_lifecycle(run.opts, run.state, &hooks);
        char what[160];
        DSD_SNPRINTF(what, sizeof what, "%s: %s", tag,
                     want_saved ? "the config is autosaved" : "the config is left byte for byte");
        rc |= expect_true(what, want_saved ? config_saved_p25p1(run.cfg) : config_untouched(run.cfg));
    }
    autosave_run_close(&run);
    dsd_config_load_guard_reset();
    return rc;
}

/* Issue #1027: while an I/Q replay's saved [input] cannot carry the session's analog monitor the exit autosave writes
   nothing, a hold of its own beside the load guard: either one holds it, both do, and lifting one leaves the other.
   With autosave off nothing is written either. A session whose saved config can be saved autosaves. */
static int
test_saved_config_hold(void) {
    int rc = run_with_holds("saved config held", DSD_CONFIG_COMPOSITION_HELD, 0, 1, 0);
    rc |= run_with_holds("saved config held beside a held load", DSD_CONFIG_COMPOSITION_HELD, 1, 1, 0);
    rc |= run_with_holds("held load, saved config fine", DSD_CONFIG_COMPOSITION_SAVES, 1, 1, 0);
    rc |= run_with_holds("saved config held, autosave off", DSD_CONFIG_COMPOSITION_HELD, 0, 0, 0);
    rc |= run_with_holds("saved config fine", DSD_CONFIG_COMPOSITION_SAVES, 0, 1, 1);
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
    /* Each run starts unprocessed: a failed start after runs that processed their input writes nothing. */
    rc |= run_case("missing input file after processed runs", NULL, 0U, NULL, 0, 0);
    /* An SDRTrunk file with no voice frame (empty) plays nothing. */
    s_mbe_name = "voice.mbe";
    rc |= run_case("empty SDRTrunk file", "", 0U, NULL, 0, 0);
    s_mbe_name = "voice.imb";
    /* The live decoder: a WAV decoded to its end autosaves; one that is not there leaves the config. */
    rc |= run_live_wav_case("WAV decoded to its end", 1, 1);
    rc |= run_live_wav_case("WAV not there", 0, 0);
    rc |= run_live_wav_case_with("WAV stopped at the start", 1, 0, &stop, LIVE_DECODER, 0);
    /* The M17 stream encoder cannot read a WAV: it fails on its first read, before it encodes anything. */
    rc |= run_live_wav_case_with("M17 encoder refusing its input", 1, 0, NULL, LIVE_M17_STREAM_ENCODER, 1);
    /* An SDRTrunk file with a voice frame plays it. */
    s_mbe_name = "voice.mbe";
    rc |= run_case("SDRTrunk voice frame", k_sdrtrunk_frame, sizeof k_sdrtrunk_frame - 1U, NULL, 0, 1);
    rc |= run_case("SDRTrunk record with a malformed voice frame only", k_sdrtrunk_malformed,
                   sizeof k_sdrtrunk_malformed - 1U, NULL, 0, 0);
    s_mbe_name = "voice.imb";
    /* A held config load (issue #1024): a run that processed its input still writes nothing. */
    {
        static autosave_run run;
        rc |= expect_true("held load",
                          autosave_run_open(&run, "dsdneo_exit_autosave_held", k_imb_one_frame, sizeof k_imb_one_frame)
                              == 0);
        (void)dsd_config_load_guard_begin();
        (void)dsd_engine_run_with_lifecycle(run.opts, run.state, NULL);
        rc |= expect_true("held load: the config is left byte for byte", config_untouched(run.cfg));
        autosave_run_close(&run);
        dsd_config_load_guard_reset();
    }
    rc |= test_saved_config_hold();
    rc |= g_cleanup_failed;
    if (rc == 0) {
        printf("ENGINE_EXIT_AUTOSAVE: OK\n");
    }
    return rc;
}
