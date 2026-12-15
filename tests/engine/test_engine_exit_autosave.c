// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #1024: the exit autosave of a run (dsd_engine_run_with_lifecycle()) writes the config only when the run
 * processed its input. A start that fails (a start hook refused, an input that never plays), or a Stop honoured before
 * the first pass, leaves the config file byte for byte as it was. A run that processed its input autosaves, also when it
 * ends with a failure exit (a receiver lost after the start).
 *
 * Issue #1037 part 2: a -r playlist with a file that cannot be opened or read, or holds nothing the reader plays, ends
 * with a failure exit, and the other files still play; a Stop fails no file. Where the opener can be wrapped (glibc,
 * --wrap, no LTO), the playback file is served by a stream that fails at a chosen offset, so each read error is reached
 * at a known call: a failure sampled with the exit flag clear stays one, with it set it is a Stop.
 */
#if defined(DSD_TEST_WRAP_PLAYBACK_OPEN)
#define _GNU_SOURCE 1
#endif

#include <dsd-neo/core/file_io.h>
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
#include <dsd-neo/runtime/log.h>
#include <errno.h>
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

/* What the run logged (the log tap, installed once), and a text whose logging raises Stop (NULL: none). */
static char g_log[16384];
static size_t g_log_len;
static const char* g_stop_on;
/* A file name the logged diagnostic of a case must hold in the same line (NULL: none). */
static const char* g_logged_with;

/* Whether one line of the run's log holds both @p a and @p b. */
static int
log_line_holds(const char* a, const char* b) {
    for (const char* line = g_log; *line != '\0';) {
        const char* end = strchr(line, '\n');
        const size_t len = end != NULL ? (size_t)(end - line) : strlen(line);
        const char* hit_a = strstr(line, a);
        const char* hit_b = strstr(line, b);
        if (hit_a != NULL && hit_b != NULL && (size_t)(hit_a - line) < len && (size_t)(hit_b - line) < len) {
            return 1;
        }
        if (end == NULL) {
            break;
        }
        line = end + 1;
    }
    return 0;
}

/* -Z for the runs that follow (each payload printed to stderr). */
static int g_payload;

static void
autosave_log_tap(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    const size_t n = strlen(text);
    if (g_log_len + n < sizeof g_log) {
        DSD_MEMCPY(g_log + g_log_len, text, n);
        g_log_len += n;
        g_log[g_log_len] = '\0';
    }
    if (g_stop_on != NULL && strstr(text, g_stop_on) != NULL) {
        dsd_exitflag_store(1);
    }
}

static void
autosave_log_reset(void) {
    g_log_len = 0U;
    g_log[0] = '\0';
}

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

enum { AUTOSAVE_FILES = 3 };

/* One file of a playlist: its name (the extension picks the format) and its bytes (NULL: no file there). */
typedef struct {
    const char* name;
    const void* bytes;
    size_t len;
} autosave_file;

typedef struct {
    char dir[DSD_TEST_PATH_MAX];
    char cfg[DSD_TEST_PATH_MAX];
    char frame_log[DSD_TEST_PATH_MAX];
    char mbe[AUTOSAVE_FILES][DSD_TEST_PATH_MAX];
    char* argv[AUTOSAVE_FILES];
    int files;
    dsd_opts* opts;
    dsd_state* state;
} autosave_run;

/* The state's argv points into the run, so each run lives in static storage, not on a caller's stack. */

/* A playback run (-r) of the @p n files @p files, in order, with autosave armed on a config holding k_config and a
   frame log that counts the frames played. */
static int
autosave_run_open_files(autosave_run* run, const char* tag, const autosave_file* files, int n) {
    DSD_MEMSET(run, 0, sizeof *run);
    if (n < 1 || n > AUTOSAVE_FILES || !dsd_test_mkdtemp(run->dir, sizeof run->dir, tag)
        || dsd_test_path_join(run->cfg, sizeof run->cfg, run->dir, "cfg.ini") != 0
        || dsd_test_path_join(run->frame_log, sizeof run->frame_log, run->dir, "frames.log") != 0
        || write_bytes(run->cfg, k_config, sizeof k_config - 1U) != 0) {
        return 1;
    }
    for (int i = 0; i < n; i++) {
        if (dsd_test_path_join(run->mbe[i], sizeof run->mbe[i], run->dir, files[i].name) != 0
            || (files[i].bytes != NULL && write_bytes(run->mbe[i], files[i].bytes, files[i].len) != 0)) {
            return 1;
        }
        run->argv[i] = run->mbe[i];
        run->files = i + 1;
    }
    run->opts = (dsd_opts*)calloc(1, sizeof *run->opts);
    run->state = (dsd_state*)calloc(1, sizeof *run->state);
    if (!run->opts || !run->state) {
        return 1;
    }
    initOpts(run->opts);
    initState(run->state);
    run->opts->playfiles = 1;
    run->opts->payload = g_payload;
    run->opts->audio_in_type = AUDIO_IN_NULL;
    run->opts->audio_out_type = 9;
    DSD_SNPRINTF(run->opts->audio_out_dev, sizeof run->opts->audio_out_dev, "%s", "null");
    DSD_SNPRINTF(run->opts->frame_log_file, sizeof run->opts->frame_log_file, "%s", run->frame_log);
    run->state->optind = 0;
    run->state->cli_argc_effective = run->files;
    run->state->cli_argv = run->argv;
    run->state->config_autosave_enabled = 1;
    DSD_SNPRINTF(run->state->config_autosave_path, sizeof run->state->config_autosave_path, "%s", run->cfg);
    dsd_config_load_guard_reset();
    (void)dsd_apply_decode_mode_preset(DSDCFG_MODE_P25P1, DSD_DECODE_PRESET_PROFILE_CLI, run->opts, run->state);
    autosave_log_reset();
    return 0;
}

/* A playback run of one file, named s_mbe_name, holding @p mbe_bytes (NULL: no file there). */
static int
autosave_run_open(autosave_run* run, const char* tag, const void* mbe_bytes, size_t mbe_len) {
    const autosave_file file = {s_mbe_name, mbe_bytes, mbe_len};
    return autosave_run_open_files(run, tag, &file, 1);
}

/* The frames the run played: the FRAME lines of its frame log. */
static int
autosave_frames_played(const autosave_run* run) {
    FILE* f = dsd_fopen_existing_regular_file(run->frame_log, "rb");
    if (!f) {
        return 0;
    }
    static char text[65536];
    const size_t n = fread(text, 1U, sizeof text - 1U, f);
    (void)fclose(f);
    text[n] = '\0';
    int frames = 0;
    for (const char* p = strstr(text, "FRAME "); p != NULL; p = strstr(p + 1, "FRAME ")) {
        frames++;
    }
    return frames;
}

static void
autosave_run_close(autosave_run* run) {
    if (run->opts) {
        dsd_frame_log_close(run->opts);
    }
    /* Each pointer is freed only when set, and cleared: a run whose open failed early closes with both NULL. */
    if (run->state) {
        run->state->cli_argv = NULL;
        freeState(run->state);
        free(run->state);
        run->state = NULL;
    }
    if (run->opts) {
        free(run->opts);
        run->opts = NULL;
    }
    (void)dsd_remove_file(run->cfg);
    (void)dsd_remove_file(run->frame_log);
    for (int i = 0; i < run->files; i++) {
        (void)dsd_remove_file(run->mbe[i]);
    }
    if (run->dir[0] != '\0' && dsd_test_rmdir(run->dir) != 0) {
        DSD_FPRINTF(stderr, "FAIL: the temp dir %s was left behind\n", run->dir);
        g_cleanup_failed = 1;
    }
    dsd_exitflag_store(0);
    g_stop_on = NULL;
    g_logged_with = NULL;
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

/* The cookie and one IMBE 4400 record: an error count byte and 11 bytes of the frame. */
static const unsigned char k_imb_one_frame[16] = {'.', 'i', 'm', 'b', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const unsigned char k_imb_cookie_only[] = {'.', 'i', 'm', 'b'};
/* The cookie and five bytes of a record: no whole frame. */
static const unsigned char k_imb_part_frame[] = {'.', 'i', 'm', 'b', 0, 0, 0, 0, 0};
/* One whole record, then five bytes of the next: the last frame is cut short. */
static const unsigned char k_imb_cut_short[] = {'.', 'i', 'm', 'b', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
/* An SDRTrunk call record with one well-formed DMR (AMBE) voice frame. */
static const char k_sdrtrunk_frame[] = "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\","
                                       "\"encrypted\":\"false\",\"hex\":\"000000000000000000\"}";
/* The same record whose one voice frame is not one (too short, not hex): it plays nothing. */
static const char k_sdrtrunk_malformed[] = "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\","
                                           "\"encrypted\":\"false\",\"hex\":\"00zz\"}";
/* A record with no voice frame. */
static const char k_sdrtrunk_no_frames[] = "{\"protocol\":\"DMR\",\"frames\":[]}";
/* A frame of the length the DMR reader plays, in a record of a protocol the reader does not play. */
static const char k_sdrtrunk_unsupported[] = "{\"protocol\":\"LTR\",\"hex\":\"000000000000000000\"}";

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

/* What a playlist run must end with: its exit (failure or not), whether it autosaved, the frames it played (-1: not
   counted) and a text its log must hold (NULL: none) or must not (@c logged_not, NULL: none). */
typedef struct {
    int rc_fail;
    int saved;
    int frames;
    const char* logged;
    const char* logged_not;
} autosave_want;

static int
run_files_case(const char* tag, const autosave_file* files, int n, const dsd_engine_lifecycle_hooks* hooks,
               autosave_want want) {
    static autosave_run run;
    int rc = expect_true(tag, autosave_run_open_files(&run, "dsdneo_exit_autosave", files, n) == 0);
    if (rc == 0) {
        const int result = dsd_engine_run_with_lifecycle(run.opts, run.state, hooks);
        dsd_frame_log_close(run.opts);
        char what[200];
        DSD_SNPRINTF(what, sizeof what, "%s: run result %d", tag, result);
        rc |= expect_true(what, want.rc_fail ? result != 0 : result == 0);
        DSD_SNPRINTF(what, sizeof what, "%s: %s", tag,
                     want.saved ? "the config is autosaved" : "the config is left byte for byte");
        rc |= expect_true(what, want.saved ? config_saved_p25p1(run.cfg) : config_untouched(run.cfg));
        if (want.frames >= 0) {
            const int frames = autosave_frames_played(&run);
            DSD_SNPRINTF(what, sizeof what, "%s: %d frames played, want %d", tag, frames, want.frames);
            rc |= expect_true(what, frames == want.frames);
        }
        if (want.logged != NULL) {
            DSD_SNPRINTF(what, sizeof what, "%s: logged '%s'", tag, want.logged);
            rc |= expect_true(what, strstr(g_log, want.logged) != NULL);
            if (g_logged_with != NULL) {
                DSD_SNPRINTF(what, sizeof what, "%s: '%s' names %s", tag, want.logged, g_logged_with);
                rc |= expect_true(what, log_line_holds(want.logged, g_logged_with));
            }
        }
        if (want.logged_not != NULL) {
            DSD_SNPRINTF(what, sizeof what, "%s: did not log '%s'", tag, want.logged_not);
            rc |= expect_true(what, strstr(g_log, want.logged_not) == NULL);
        }
        if (rc != 0) {
            DSD_FPRINTF(stderr, "%s: the run logged:\n%s\n", tag, g_log);
        }
    }
    autosave_run_close(&run);
    return rc;
}

static int
run_case(const char* tag, const void* mbe, size_t mbe_len, const dsd_engine_lifecycle_hooks* hooks, int want_rc_fail,
         int want_saved) {
    const autosave_file file = {s_mbe_name, mbe, mbe_len};
    const autosave_want want = {want_rc_fail, want_saved, -1, NULL, NULL};
    return run_files_case(tag, &file, 1, hooks, want);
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

/* Raw files whose last frame is cut short play their whole frames, with a warning (C4); one with no whole frame fails;
   a missing file fails the run while the next file still plays. */
static int
test_playlist_outcomes(void) {
    int rc = 0;
    const autosave_file cut_short = {"cut.imb", k_imb_cut_short, sizeof k_imb_cut_short};
    g_logged_with = "cut.imb";
    rc |= run_files_case("cut-short last frame", &cut_short, 1, NULL,
                         (autosave_want){0, 1, 1, "is cut short (5 of 12 bytes) and is not played", NULL});
    const autosave_file part = {"part.imb", k_imb_part_frame, sizeof k_imb_part_frame};
    g_logged_with = "part.imb";
    rc |= run_files_case("cookie and a part frame", &part, 1, NULL,
                         (autosave_want){1, 0, 0, "holds no complete frame: not played", NULL});
    const autosave_file missing_then_good[] = {{"missing.imb", NULL, 0U},
                                               {"good.imb", k_imb_one_frame, sizeof k_imb_one_frame}};
    g_logged_with = "missing.imb";
    rc |= run_files_case("missing, then good", missing_then_good, 2, NULL,
                         (autosave_want){1, 1, 1, "Error: could not open", NULL});
    return rc;
}

#if defined(DSD_TEST_WRAP_PLAYBACK_OPEN)
#include <sys/types.h>

/* The playback file the opener serves from a stream of its own (its name starts with g_fault.path): @c text first, then
   spaces, up to @c fault_at (SIZE_MAX: the end of @c text, never failing), where a read fails with @c fault_errno, the
   exit flag set first when @c fault_stops. A seek fails when @c seek_fails. @c open_errno nonzero: the open itself
   fails so (the exit flag set first when @c fault_stops). What happened is counted: the offset the failing read was
   asked at, and the closes. */
/* The wrapped rows run, for the marker CI checks. */
static int g_wrapped_rows;

static struct {
    const char* path;
    const char* text;
    size_t text_len;
    size_t fault_at;
    int fault_errno;
    int fault_stops;
    int seek_fails;
    int open_errno;
    size_t hit_at;
    int hits;
    int closes;
    /* Stop raised as a read is asked for: at the stop_at_read-th read call (0: never), or by a read from
       stop_at_offset on (0: never); stop_raised says it was. */
    int stop_at_read;
    size_t stop_at_offset;
    int reads;
    int stop_raised;
    /* With fail_growth, the first realloc() after the faulted file opened that grows a block it was given (a non-NULL
       pointer: a first allocation may reach malloc() instead, as an optimizer turns realloc(NULL, n) into it) fails
       with ENOMEM, and that block is the one watched; with stop_in_free, Stop is raised as the watched block is freed,
       once: the watch ends before the block is released. */
    int fail_growth;
    int realloc_armed;
    int reallocs;
    int stop_in_free;
    void* last_block;
    /* Where a stream that never fails ends (fault_at SIZE_MAX): 0 for the end of text, else past it, in spaces. */
    size_t stream_len;
} g_fault;

typedef struct {
    size_t offset;
} fault_stream;

static ssize_t
fault_read(void* cookie, char* buf, size_t size) {
    fault_stream* fs = (fault_stream*)cookie;
    g_fault.reads++;
    if (g_fault.reads == g_fault.stop_at_read
        || (g_fault.stop_at_offset != 0U && fs->offset >= g_fault.stop_at_offset)) {
        g_fault.stop_raised = 1;
        dsd_exitflag_store(1);
    }
    const size_t clean_end = g_fault.stream_len != 0U ? g_fault.stream_len : g_fault.text_len;
    const size_t end = g_fault.fault_at == SIZE_MAX ? clean_end : g_fault.fault_at;
    if (fs->offset >= end) {
        if (g_fault.fault_at == SIZE_MAX) {
            return 0;
        }
        g_fault.hits++;
        g_fault.hit_at = fs->offset;
        if (g_fault.fault_stops) {
            dsd_exitflag_store(1);
        }
        errno = g_fault.fault_errno;
        return -1;
    }
    size_t n = end - fs->offset;
    if (n > size) {
        n = size;
    }
    for (size_t i = 0; i < n; i++) {
        const size_t at = fs->offset + i;
        buf[i] = at < g_fault.text_len ? g_fault.text[at] : ' ';
    }
    fs->offset += n;
    return (ssize_t)n;
}

static int
fault_seek(void* cookie, off64_t* pos, int whence) {
    if (g_fault.seek_fails) {
        errno = EIO;
        return -1;
    }
    fault_stream* fs = (fault_stream*)cookie;
    off64_t to = *pos;
    if (whence == SEEK_CUR) {
        to += (off64_t)fs->offset;
    } else if (whence != SEEK_SET) {
        errno = EINVAL;
        return -1;
    }
    if (to < 0) {
        errno = EINVAL;
        return -1;
    }
    fs->offset = (size_t)to;
    *pos = to;
    return 0;
}

static int
fault_close(void* cookie) {
    g_fault.closes++;
    free(cookie);
    return 0;
}

/* GNU ld --wrap binds these names; the C names are the test's own. */
extern FILE* real_fopen_existing_regular_file(const char* path,
                                              const char* mode) __asm__("__real_dsd_fopen_existing_regular_file");
extern FILE* fault_fopen_existing_regular_file(const char* path,
                                               const char* mode) __asm__("__wrap_dsd_fopen_existing_regular_file");

extern FILE*
fault_fopen_existing_regular_file(const char* path, const char* mode) {
    const char* base = path != NULL ? strrchr(path, '/') : NULL;
    base = base != NULL ? base + 1 : path;
    if (g_fault.path == NULL || base == NULL || strncmp(base, g_fault.path, strlen(g_fault.path)) != 0) {
        return real_fopen_existing_regular_file(path, mode);
    }
    if (g_fault.open_errno != 0) {
        g_fault.hits++;
        if (g_fault.fault_stops) {
            dsd_exitflag_store(1);
        }
        errno = g_fault.open_errno;
        return NULL;
    }
    fault_stream* fs = (fault_stream*)calloc(1, sizeof *fs);
    if (fs == NULL) {
        return NULL;
    }
    g_fault.realloc_armed = g_fault.fail_growth;
    cookie_io_functions_t io = {fault_read, NULL, fault_seek, fault_close};
    FILE* f = fopencookie(fs, "rb", io);
    if (f == NULL) {
        free(fs);
    }
    return f;
}

extern void* real_realloc(void* ptr, size_t size) __asm__("__real_realloc");
extern void real_free(void* ptr) __asm__("__real_free");
extern void* fault_realloc(void* ptr, size_t size) __asm__("__wrap_realloc");
extern void fault_free(void* ptr) __asm__("__wrap_free");

extern void*
fault_realloc(void* ptr, size_t size) {
    if (!g_fault.realloc_armed || ptr == NULL) {
        return real_realloc(ptr, size);
    }
    /* The growth of a block the reader holds: it fails, and the block it keeps is the one watched. */
    g_fault.reallocs++;
    g_fault.realloc_armed = 0;
    g_fault.last_block = ptr;
    errno = ENOMEM;
    return NULL;
}

extern void
fault_free(void* ptr) {
    if (g_fault.stop_in_free && ptr != NULL && ptr == g_fault.last_block) {
        g_fault.stop_in_free = 0;
        g_fault.last_block = NULL;
        g_fault.stop_raised = 1;
        dsd_exitflag_store(1);
    }
    real_free(ptr);
}

/* One read-error row: the faulted file alone (@p alone), then followed by a one-frame good file (@p then). The
   faulted file's name holds "fault"; its stream fails at @p fault_at (-1 for an open that fails). */
typedef struct {
    const char* tag;
    const char* name; /* the faulted file's name: its extension picks the reader */
    const char* text;
    size_t text_len;
    size_t fault_at;
    int stops;      /* the exit flag set as the call fails, errno EINTR (else EIO) */
    int seek_fails; /* the JSON rewind fails */
    int open_fails; /* the open itself fails */
    const char* stop_on;
    autosave_want alone;
    autosave_want then;
} fault_row;

static int
run_fault_row(const fault_row* row, int with_good) {
    char tag[200];
    DSD_SNPRINTF(tag, sizeof tag, "%s%s", row->tag, with_good ? ", then a good file" : "");
    DSD_MEMSET(&g_fault, 0, sizeof g_fault);
    g_fault.path = "fault.";
    g_fault.text = row->text;
    g_fault.text_len = row->text_len;
    g_fault.fault_at = row->fault_at;
    g_fault.fault_errno = row->stops ? EINTR : EIO;
    g_fault.fault_stops = row->stops;
    g_fault.seek_fails = row->seek_fails;
    g_fault.open_errno = row->open_fails ? (row->stops ? EINTR : EIO) : 0;
    g_stop_on = row->stop_on;
    g_logged_with = row->name;
    /* The faulted file is on disk too (empty): the stream serves it. */
    const autosave_file files[] = {{row->name, "", 0U}, {"good.imb", k_imb_one_frame, sizeof k_imb_one_frame}};
    int rc = run_files_case(tag, files, with_good ? 2 : 1, NULL, with_good ? row->then : row->alone);
    char what[240];
    DSD_SNPRINTF(what, sizeof what, "%s: the fault was reached at %zu (hits %d)", tag, g_fault.hit_at, g_fault.hits);
    const int reached =
        row->seek_fails ? g_fault.hits == 0 : g_fault.hits == 1 && (row->open_fails || g_fault.hit_at == row->fault_at);
    rc |= expect_true(what, reached);
    DSD_SNPRINTF(what, sizeof what, "%s: the stream closed once (%d)", tag, g_fault.closes);
    rc |= expect_true(what, g_fault.closes == (row->open_fails ? 0 : 1));
    DSD_MEMSET(&g_fault, 0, sizeof g_fault);
    return rc;
}

/* The 64 MiB export's text: one record whose frames hold one valid frame, then spaces to the cap. */
static const char k_json_prefix[] = "{\"protocol\":\"DMR\",\"frames\":[{\"hex\":\"000000000000000000\"}]}";

/* Issue #1037 part 2, read errors (C5, C6, C13): each failing call, with the exit flag clear (a failure: exit 1) and
   set as it fails (a Stop: no failure), alone and before a one-frame good file. */
static int
test_playback_read_errors(void) {
    const size_t json_len = sizeof k_json_prefix - 1U;
    const size_t record = sizeof k_imb_one_frame;
    const fault_row rows[] = {
        {"cookie EIO (.imb)",
         "fault.imb",
         (const char*)k_imb_one_frame,
         record,
         0U,
         0,
         0,
         0,
         NULL,
         {1, 0, 0, "Error: could not read", NULL},
         {1, 1, 1, "Error: could not read", NULL}},
        {"cookie EIO (.mbe)",
         "fault.mbe",
         k_json_prefix,
         json_len,
         0U,
         0,
         0,
         0,
         NULL,
         {1, 0, 0, "Error: could not read", NULL},
         {1, 1, 1, "Error: could not read", NULL}},
        {"EIO inside the first record",
         "fault.imb",
         (const char*)k_imb_one_frame,
         record,
         9U,
         0,
         0,
         0,
         NULL,
         {1, 0, 0, "Error: could not read", NULL},
         {1, 1, 1, "Error: could not read", NULL}},
        {"failed JSON rewind",
         "fault.mbe",
         k_json_prefix,
         json_len,
         SIZE_MAX,
         0,
         1,
         0,
         NULL,
         {1, 0, 0, "Failed to rewind SDRTrunk MBE file", NULL},
         {1, 1, 1, "Failed to rewind", NULL}},
        {"JSON EIO after a prefix holding a frame",
         "fault.mbe",
         k_json_prefix,
         json_len,
         json_len - 3U,
         0,
         0,
         0,
         NULL,
         {1, 0, 0, "Failed to read SDRTrunk MBE file", NULL},
         {1, 1, 1, "Failed to read SDRTrunk MBE file", NULL}},
        {"EIO after one whole record",
         "fault.imb",
         (const char*)k_imb_one_frame,
         record,
         record,
         0,
         0,
         0,
         NULL,
         {1, 1, 1, "failed after 1 frames", NULL},
         {1, 1, 2, "failed after 1 frames", NULL}},
        {"EIO after one whole record, Stop raised by its log line",
         "fault.imb",
         (const char*)k_imb_one_frame,
         record,
         record,
         0,
         0,
         0,
         "failed after",
         {1, 1, 1, "failed after 1 frames", NULL},
         {1, 1, 1, "failed after 1 frames", NULL}},
        {"JSON read error whose log line raises Stop",
         "fault.mbe",
         k_json_prefix,
         json_len,
         json_len - 3U,
         0,
         0,
         0,
         "Failed to read",
         {1, 0, 0, "Failed to read SDRTrunk MBE file", NULL},
         {1, 0, 0, "Failed to read SDRTrunk MBE file", NULL}},
        {"one whole record, part of another, then EIO",
         "fault.imb",
         (const char*)k_imb_one_frame,
         record,
         record + 5U,
         0,
         0,
         0,
         NULL,
         {1, 1, 1, "failed after 1 frames", "cut short"},
         {1, 1, 2, "failed after 1 frames", "cut short"}},
        {"exactly 64 MiB read, then EIO on the over-cap read",
         "fault.mbe",
         k_json_prefix,
         json_len,
         (size_t)DSD_SDRTRUNK_JSON_MAX_BYTES,
         0,
         0,
         0,
         NULL,
         {1, 0, 0, "Failed to read SDRTrunk MBE file", NULL},
         {1, 1, 1, "Failed to read SDRTrunk MBE file", NULL}},
        /* The same failing calls with the exit flag set as they fail: a Stop, no failure. */
        {"open fails (EIO)",
         "fault.imb",
         NULL,
         0U,
         0U,
         0,
         0,
         1,
         NULL,
         {1, 0, 0, "Error: could not open", NULL},
         {1, 1, 1, "Error: could not open", NULL}},
        {"open fails as Stop comes",
         "fault.imb",
         NULL,
         0U,
         0U,
         1,
         0,
         1,
         NULL,
         {0, 0, 0, NULL, "could not open"},
         {0, 0, 0, NULL, "could not open"}},
        {"cookie read fails as Stop comes",
         "fault.imb",
         (const char*)k_imb_one_frame,
         record,
         0U,
         1,
         0,
         0,
         NULL,
         {0, 0, 0, NULL, "could not read"},
         {0, 0, 0, NULL, "could not read"}},
        {"first record fails as Stop comes",
         "fault.imb",
         (const char*)k_imb_one_frame,
         record,
         9U,
         1,
         0,
         0,
         NULL,
         {0, 0, 0, NULL, "could not read"},
         {0, 0, 0, NULL, "could not read"}},
        {"a later record fails as Stop comes",
         "fault.imb",
         (const char*)k_imb_one_frame,
         record,
         record,
         1,
         0,
         0,
         NULL,
         {0, 1, 1, NULL, "failed after"},
         {0, 1, 1, NULL, "failed after"}},
        {"JSON chunk read fails as Stop comes",
         "fault.mbe",
         k_json_prefix,
         json_len,
         json_len - 3U,
         1,
         0,
         0,
         NULL,
         {0, 0, 0, NULL, "Failed to read"},
         {0, 0, 0, NULL, "Failed to read"}},
    };
    int rc = 0;
    int ran = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        rc |= run_fault_row(&rows[i], 0);
        rc |= run_fault_row(&rows[i], 1);
        ran += 2;
    }
    g_wrapped_rows += ran;
    /* #1037 line starts: under -Z the frame played before the read fails leaves its payload line open; the error
       starts a line of its own right after it, one separator. stderr goes to a file for the run. */
    int line_rows = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        if (rows[i].alone.logged == NULL || strstr(rows[i].alone.logged, "failed after") == NULL) {
            continue;
        }
        for (int with_good = 0; with_good < 2; with_good++) {
            static char err[32768];
            dsd_test_capture_stderr cap;
            if (dsd_test_capture_stderr_begin(&cap, "autosave_fault_line") != 0) {
                rc |= expect_true("line start: stderr capture", 0);
                continue;
            }
            g_payload = 1;
            rc |= run_fault_row(&rows[i], with_good);
            g_payload = 0;
            (void)dsd_test_capture_stderr_end(&cap);
            rc |= expect_true("line start: stderr read", dsd_test_capture_stderr_read(&cap, err, sizeof err) == 0);
            const char* at = strstr(err, "Error: reading ");
            char what[240];
            DSD_SNPRINTF(what, sizeof what, "%s%s: the payload, one newline, the error", rows[i].tag,
                         with_good ? ", then a good file" : "");
            const int ok = at != NULL && strstr(at + 1, "Error: reading ") == NULL && at - err >= 4
                           && strncmp(at - 3, "] \n", 3U) == 0 && strstr(err, " IMBE ") != NULL
                           && strstr(err, " IMBE ") < at;
            rc |= expect_true(what, ok);
            if (!ok) {
                DSD_FPRINTF(stderr, "%s: stderr was:\n%s\n", what, err);
            }
            line_rows++;
        }
    }
    printf("ENGINE_EXIT_AUTOSAVE: wrapped line-start rows ran (%d)\n", line_rows);
    return rc;
}

/* A Stop is told from a failure by the plan's rules (C6): a Stop that comes while the first record is read ends the
   file, whatever that read found; a cookie no reader takes is the file's content, a failure whatever Stop does; and
   a Stop raised as the over-cap probe returns a byte, or as the buffer of a failed allocation is freed, does not
   change what the read found before it: the probe's byte is no refusal once Stop came, and the allocation failure
   stays one. */
static int
test_playback_stop_classification(void) {
    static const char k_short_cookie[] = ".am";
    static const char k_junk[] = "junkjunk";
    const size_t json_len = sizeof k_json_prefix - 1U;

    static const struct {
        const char* tag;
        const char* name;
        const char* text;
        size_t text_len;
        size_t stream_len;
        size_t stop_at_offset;
        autosave_want want;
        int stop_at_read;
        int fail_growth;
    } k_rows[] = {
        {"part of a first record, then EOF as Stop comes",
         "fault.imb",
         (const char*)k_imb_part_frame,
         sizeof k_imb_part_frame,
         0U,
         0U,
         {0, 0, 0, NULL, "holds no complete frame"},
         2,
         0},
        {"a cookie alone, then EOF as Stop comes",
         "fault.imb",
         (const char*)k_imb_cookie_only,
         sizeof k_imb_cookie_only,
         0U,
         0U,
         {0, 0, 0, NULL, "holds no complete frame"},
         2,
         0},
        {"an incomplete header read as Stop comes",
         "fault.amb",
         k_short_cookie,
         sizeof k_short_cookie - 1U,
         0U,
         0U,
         {1, 0, 0, "Error - incomplete MBE file header", NULL},
         1,
         0},
        {"an unrecognised cookie read as Stop comes",
         "fault.amb",
         k_junk,
         sizeof k_junk - 1U,
         0U,
         0U,
         {1, 0, 0, "Error - unrecognized file type", NULL},
         1,
         0},
        {"the over-cap probe returns a byte as Stop comes",
         "fault.mbe",
         k_json_prefix,
         json_len,
         (size_t)DSD_SDRTRUNK_JSON_MAX_BYTES + 1U,
         (size_t)DSD_SDRTRUNK_JSON_MAX_BYTES,
         {0, 0, 0, NULL, "is larger than"},
         0,
         0},
        {"an allocation fails, Stop comes as the old buffer is freed",
         "fault.mbe",
         k_json_prefix,
         json_len,
         json_len + 0x100000U,
         0U,
         {1, 0, 0, "Failed to allocate memory to read SDRTrunk MBE file", NULL},
         0,
         1},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_rows / sizeof k_rows[0]; i++) {
        DSD_MEMSET(&g_fault, 0, sizeof g_fault);
        g_fault.path = "fault.";
        g_fault.text = k_rows[i].text;
        g_fault.text_len = k_rows[i].text_len;
        g_fault.stream_len = k_rows[i].stream_len;
        g_fault.fault_at = SIZE_MAX;
        g_fault.stop_at_read = k_rows[i].stop_at_read;
        g_fault.stop_at_offset = k_rows[i].stop_at_offset;
        g_fault.fail_growth = k_rows[i].fail_growth;
        g_fault.stop_in_free = k_rows[i].fail_growth;
        g_logged_with = k_rows[i].name;
        const autosave_file file = {k_rows[i].name, "", 0U};
        rc |= run_files_case(k_rows[i].tag, &file, 1, NULL, k_rows[i].want);
        char what[200];
        DSD_SNPRINTF(what, sizeof what, "%s: Stop was raised where it should be (reads %d, reallocs %d)", k_rows[i].tag,
                     g_fault.reads, g_fault.reallocs);
        rc |= expect_true(what, g_fault.stop_raised == 1 && g_fault.reallocs == k_rows[i].fail_growth);
        DSD_SNPRINTF(what, sizeof what, "%s: the stream closed once (%d)", k_rows[i].tag, g_fault.closes);
        rc |= expect_true(what, g_fault.closes == 1);
        DSD_MEMSET(&g_fault, 0, sizeof g_fault);
        g_wrapped_rows++;
    }
    printf("ENGINE_EXIT_AUTOSAVE: wrapped read-error rows ran (%d)\n", g_wrapped_rows);
    return rc;
}
#else
static int
test_playback_read_errors(void) {
    printf("ENGINE_EXIT_AUTOSAVE: wrapped read-error rows not built in this configuration\n");
    return 0;
}

static int
test_playback_stop_classification(void) {
    return 0;
}
#endif

int
main(void) {
    int rc = test_default_path_too_long();
    rc |= test_bootstrap_starts_a_new_session();
    const dsd_engine_lifecycle_hooks refuse = {.start = refuse_start};
    const dsd_engine_lifecycle_hooks stop = {.start = stop_at_start};
    const dsd_engine_lifecycle_hooks lost = {.start = fail_receiver_at_start};
    /* Starts that fail before the input is processed. */
    dsd_neo_log_set_tap(autosave_log_tap, NULL);
    /* A playback file that fails fails the run (issue #1037 part 2). */
    rc |= run_case("missing input file", NULL, 0U, NULL, 1, 0);
    rc |= run_case("input that opens but never plays", k_imb_cookie_only, sizeof k_imb_cookie_only, NULL, 1, 0);
    rc |= run_case("start hook refused", k_imb_one_frame, sizeof k_imb_one_frame, &refuse, 1, 0);
    rc |= run_case("stop honoured at the start", k_imb_one_frame, sizeof k_imb_one_frame, &stop, 0, 0);
    /* Runs that processed their input. */
    rc |= run_case("a frame played", k_imb_one_frame, sizeof k_imb_one_frame, NULL, 0, 1);
    rc |= run_case("a frame played, then a failure exit", k_imb_one_frame, sizeof k_imb_one_frame, &lost, 1, 1);
    /* Each run starts unprocessed: a failed start after runs that processed their input writes nothing. */
    rc |= run_case("missing input file after processed runs", NULL, 0U, NULL, 1, 0);
    /* An SDRTrunk file with no voice frame (empty) plays nothing. */
    s_mbe_name = "voice.mbe";
    rc |= run_case("empty SDRTrunk file", "", 0U, NULL, 1, 0);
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
                   sizeof k_sdrtrunk_malformed - 1U, NULL, 1, 0);
    rc |=
        run_case("SDRTrunk record with no frames", k_sdrtrunk_no_frames, sizeof k_sdrtrunk_no_frames - 1U, NULL, 1, 0);
    rc |= run_case("SDRTrunk record of a protocol the reader does not play", k_sdrtrunk_unsupported,
                   sizeof k_sdrtrunk_unsupported - 1U, NULL, 1, 0);
    s_mbe_name = "voice.imb";
    rc |= test_playlist_outcomes();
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
    rc |= test_playback_read_errors();
    rc |= test_playback_stop_classification();
    rc |= g_cleanup_failed;
    if (rc == 0) {
        printf("ENGINE_EXIT_AUTOSAVE: OK\n");
    }
    return rc;
}
