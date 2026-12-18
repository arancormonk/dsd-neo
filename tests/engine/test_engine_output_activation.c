// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A session's outputs open only when its run starts (issue #1023).
 *
 * The options only record the outputs they ask for; the engine opens them once per run, after the frontends' start
 * hook returned 0 with no stop requested. These runs check what that leaves untouched and what it carries between
 * sessions:
 *
 * - A start hook that creates a call, syncs it and posts a system notice, then asks the run to stop (as the Android
 *   host's does for a Stop pressed during the start) or fails: the existing event log, frame log and P25 SM log keep
 *   their bytes, no per-call folder is made and no slot recording is opened, not even one removed again. The same
 *   hook in a run that goes on writes those records when the run's outputs open (the control).
 * - Options reused with a per-call retry bit an earlier run left, and a run refused before its set-up: no slot opens.
 * - A recording journal that failed in one session: the next session's first published recording status (the Android
 *   host publishes right after its configure, before the run) is clean.
 * - A capture request (-c) of a configure that failed, exited (-h) or whose run failed is not opened by a later run.
 * - Playback (-r): the outputs open at the first file that plays, after the frontends started and before that file
 *   commits; a list in which no file plays opens none.
 * - A socket layer that cannot start: the run ends with nothing staged, so a later direct log write reaches its file
 *   at once, and the next session runs as usual (GNU-style linkers only, which can wrap the call).
 * - Outputs that cannot open (their folder is a regular file): each opener says why once, and the start posts one
 *   toast naming the first and the count; an event log there is said once per session.
 * - A stop that arrives while the outputs open (live and playback): the opening is not interrupted, every output opens
 *   and every staged record is written, and then the run ends as a stop, with no input read and no file played.
 */

#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/recording_view.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/core/wav_recording.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "engine_test_support.h"
#include "test_support.h"
#include "wav_segment_test_support.h"

static int g_failures = 0;

static void
check(const char* label, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        g_failures++;
    }
}

#ifdef DSD_NEO_TEST_SOCKET_INIT_WRAP
static int g_fail_socket_init = 0;

/* GNU ld --wrap binds these names; the C names are the test's own. */
extern int real_socket_init(void) __asm__("__real_dsd_socket_init");
extern int failing_socket_init(void) __asm__("__wrap_dsd_socket_init");

/* The socket layer's start, failing once when the test asks. */
extern int
failing_socket_init(void) {
    if (g_fail_socket_init) {
        g_fail_socket_init = 0;
        return -1;
    }
    return real_socket_init();
}
#endif

/* Every slot recording a run opens is closed through here, so a count of 0 means none was opened, not even one the
   run's end removed again as empty. */
static int g_wav_closes = 0;

static int
count_wav_close(SNDFILE* file) {
    g_wav_closes++;
    return sf_close(file);
}

static int
write_text(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    const size_t len = strlen(text);
    const int ok = fwrite(text, 1, len, fp) == len;
    return fclose(fp) == 0 && ok ? 0 : -1;
}

/* The file's text (at most @p cap - 1 bytes), or "" when it cannot be read. */
static const char*
read_text(const char* path, char* buf, size_t cap) {
    buf[0] = '\0';
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp) {
        const size_t n = fread(buf, 1, cap - 1U, fp);
        buf[n] = '\0';
        (void)fclose(fp);
    }
    return buf;
}

static int
holds_text(const char* path, const char* text) {
    char buf[4096];
    return strcmp(read_text(path, buf, sizeof buf), text) == 0;
}

static int
path_exists(const char* path) {
    dsd_stat_t st;
    return dsd_stat_path(path, &st) == 0;
}

/* A 16-bit mono WAV of @p frames silent samples at 48 kHz. */
static int
write_silent_wav(const char* path, uint32_t frames) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    const uint32_t rate = 48000U;
    const uint32_t data_bytes = frames * 2U;
    uint8_t header[44];
    DSD_MEMSET(header, 0, sizeof header);
    DSD_MEMCPY(header, "RIFF", 4);
    DSD_MEMCPY(header + 8, "WAVEfmt ", 8);
    DSD_MEMCPY(header + 36, "data", 4);
    const uint32_t riff = 36U + data_bytes;
    for (int i = 0; i < 4; i++) {
        header[4 + i] = (uint8_t)(riff >> (8 * i));
        header[16 + i] = (uint8_t)(16U >> (8 * i));
        header[24 + i] = (uint8_t)(rate >> (8 * i));
        header[28 + i] = (uint8_t)((rate * 2U) >> (8 * i));
        header[40 + i] = (uint8_t)(data_bytes >> (8 * i));
    }
    header[20] = 1U; /* PCM */
    header[22] = 1U; /* mono */
    header[32] = 2U; /* block align */
    header[34] = 16U;
    int rc = fwrite(header, 1, sizeof header, fp) == sizeof header ? 0 : -1;
    for (uint32_t i = 0; rc == 0 && i < data_bytes; i++) {
        rc = fputc(0, fp) == EOF ? -1 : 0;
    }
    if (fclose(fp) != 0) {
        rc = -1;
    }
    return rc;
}

static int
count_entry(const char* name, void* user) {
    (void)name;
    (*(int*)user)++;
    return 0;
}

static int
entries_in(const char* dir) {
    int n = 0;
    (void)dsd_dir_list(dir, count_entry, &n);
    return n;
}

static int
remove_entry(const char* name, void* user) {
    char path[DSD_TEST_PATH_MAX];
    if (dsd_test_path_join(path, sizeof path, (const char*)user, name) == 0) {
        (void)remove(path);
    }
    return 0;
}

static void
remove_folder(const char* dir) {
    char copy[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(copy, sizeof copy, "%s", dir);
    (void)dsd_dir_list(copy, remove_entry, copy);
    (void)dsd_test_rmdir(copy);
}

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
} session;

/* Both halves, or neither: callers test opts alone. */
static session
session_new(void) {
    session s;
    s.opts = (dsd_opts*)calloc(1, sizeof(*s.opts));
    s.state = (dsd_state*)calloc(1, sizeof(*s.state));
    if (s.opts == NULL || s.state == NULL) {
        free(s.opts);
        free(s.state);
        s.opts = NULL;
        s.state = NULL;
        return s;
    }
    initOpts(s.opts);
    initState(s.state);
    return s;
}

static void
session_free(session* s) {
    if (s->state != NULL) {
        freeState(s->state);
    }
    free(s->state);
    free(s->opts);
    s->state = NULL;
    s->opts = NULL;
}

/* The bootstrap of the NULL-terminated @p args (after "dsd-neo") on @p s, as the CLI and the Android host make it. */
static int
bootstrap(const session* s, const char* const* args) {
    static char storage[24][DSD_TEST_PATH_MAX];
    char* argv[25];
    int argc = 0;
    DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", "dsd-neo");
    argv[argc] = storage[argc];
    argc++;
    for (int i = 0; args[i] != NULL && argc < 24; i++) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", args[i]);
        argv[argc] = storage[argc];
        argc++;
    }
    argv[argc] = NULL;
    int exit_rc = 0;
    dsd_exitflag_store(0);
    return dsd_runtime_bootstrap(argc, argv, s->opts, s->state, NULL, &exit_rc);
}

/* A start hook's records: a voice call that goes on the air and is synced to its slot, and a system notice. */
static void
make_start_records(dsd_opts* opts, dsd_state* state) {
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P1_POS, 0, 123, 456);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.observed_m = 10;
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    dsd_event_sync_slot(opts, state, 0);
    (void)dsd_event_emit_system_notice(opts, state, 0, "notice from the start hook");
}

enum { HOOK_STOPS = 0, HOOK_FAILS = 1, HOOK_GOES_ON = 2 };

static int
start_with_records(dsd_opts* opts, dsd_state* state, void* context) {
    const int how = *(const int*)context;
    make_start_records(opts, state);
    if (how == HOOK_STOPS) {
        dsd_exitflag_store(1);
    }
    return how == HOOK_FAILS ? -1 : 0;
}

/* The run opened its outputs: end it before it reads its input. */
static void
stop_once_open(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    (*(int*)context)++;
    dsd_exitflag_store(1);
}

static const char k_event_log[] = "an earlier event\n";
static const char k_frame_log[] = "an earlier frame\n";
static const char k_sm_log[] = "an earlier sm record\n";

/* One run whose start hook makes records and then stops, fails or goes on (where the run stops once its outputs open).
 */
static void
start_hook_case(int how) {
    static const char* const names[] = {"stopped start", "failed start", "started run"};
    const char* name = names[how];
    char label[160];
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_output_activation_hook") != 0) {
        check("temp working directory", 0);
        return;
    }
    check("fixtures", write_silent_wav("in.wav", 480U) == 0 && write_text("event.log", k_event_log) == 0
                          && write_text("frame.log", k_frame_log) == 0 && write_text("sm.log", k_sm_log) == 0);
    session s = session_new();
    static const char* const args[] = {"-i",        "in.wav",       "-o",     "null", "-J", "event.log", "--frame-log",
                                       "frame.log", "--p25-sm-log", "sm.log", "-P",   "-7", "calls",     NULL};
    DSD_SNPRINTF(label, sizeof label, "%s: configure", name);
    check(label, s.opts != NULL && bootstrap(&s, args) == DSD_BOOTSTRAP_CONTINUE);
    if (s.opts == NULL) {
        (void)dsd_test_temp_cwd_leave(&cwd);
        return;
    }
    const unsigned opened_before = dsd_engine_test_outputs_activations();
    /* Static: the observer keeps the context in the engine's file scope until it is cleared below. */
    static int opened;
    opened = 0;
    g_wav_closes = 0;
    dsd_wav_test_set_io(NULL, count_wav_close);
    dsd_engine_test_set_outputs_observer(stop_once_open, &opened);
    const dsd_engine_lifecycle_hooks hooks = {.start = start_with_records, .context = &how};
    const int rc = dsd_engine_run_with_lifecycle(s.opts, s.state, &hooks);
    dsd_engine_test_set_outputs_observer(NULL, NULL);
    dsd_wav_test_set_io(NULL, NULL);
    dsd_exitflag_store(0);

    char text[4096];
    if (how != HOOK_GOES_ON) {
        DSD_SNPRINTF(label, sizeof label, "%s: the run ends as its hook says", name);
        check(label, how == HOOK_FAILS ? rc != 0 : rc == 0);
        DSD_SNPRINTF(label, sizeof label, "%s: no output opened", name);
        check(label, opened == 0 && dsd_engine_test_outputs_activations() == opened_before);
        DSD_SNPRINTF(label, sizeof label, "%s: the event log keeps its bytes", name);
        check(label, holds_text("event.log", k_event_log));
        DSD_SNPRINTF(label, sizeof label, "%s: the frame log keeps its bytes", name);
        check(label, holds_text("frame.log", k_frame_log));
        DSD_SNPRINTF(label, sizeof label, "%s: the P25 SM log keeps its bytes", name);
        check(label, holds_text("sm.log", k_sm_log));
        DSD_SNPRINTF(label, sizeof label, "%s: no per-call folder", name);
        check(label, !path_exists("calls"));
        DSD_SNPRINTF(label, sizeof label, "%s: no slot recording opened, even briefly", name);
        check(label, g_wav_closes == 0);
    } else {
        check("started run: ends cleanly", rc == 0);
        check("started run: its outputs opened once", opened == 1);
        read_text("event.log", text, sizeof text);
        check("started run: the event log keeps what it held",
              strncmp(text, k_event_log, sizeof k_event_log - 1U) == 0);
        check("started run: the hook's notice reaches the event log",
              strstr(text, "notice from the start hook") != NULL);
        read_text("frame.log", text, sizeof text);
        check("started run: the frame log gets the run's start line",
              strncmp(text, k_frame_log, sizeof k_frame_log - 1U) == 0
                  && strstr(text, "DSD-neo frame logging initialized") != NULL);
        check("started run: the per-call folder is made", path_exists("calls"));
        check("started run: the slot recordings opened and closed", g_wav_closes >= 2);
    }
    session_free(&s);
    remove_folder("calls");
    static const char* const files[] = {"in.wav", "event.log", "frame.log", "sm.log"};
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        (void)remove(files[i]);
    }
    DSD_SNPRINTF(label, sizeof label, "%s: nothing else left in the folder", name);
    check(label, dsd_test_temp_cwd_leave(&cwd) == 0);
}

static void
test_start_hook_records_wait_for_the_outputs(void) {
    start_hook_case(HOOK_STOPS);
    start_hook_case(HOOK_FAILS);
    start_hook_case(HOOK_GOES_ON);
}

/* Reused options with per-call recording, both slots' retry bits left set and a call on the air, and a run refused
   before its set-up (an output that is none): the run's end commits the call, and no slot opens for it. */
static void
test_stale_retry_bits_open_no_slot(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_output_activation_retry") != 0) {
        check("temp working directory", 0);
        return;
    }
    check("the per-call folder exists already", dsd_mkdir("calls", 0700) == 0);
    session s = session_new();
    static const char* const args[] = {"-i", "in.wav", "-o", "null", "-P", "-7", "calls", NULL};
    check("retry bits: configure", s.opts != NULL && bootstrap(&s, args) == DSD_BOOTSTRAP_CONTINUE);
    if (s.opts == NULL) {
        (void)dsd_test_temp_cwd_leave(&cwd);
        return;
    }
    DSD_SNPRINTF(s.opts->audio_out_dev, sizeof s.opts->audio_out_dev, "%s", "bogus");
    s.opts->wav_out_reopen = 3;
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P1_POS, 0, 123, 456);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.observed_m = 10;
    (void)dsd_call_state_observe(s.state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    dsd_event_sync_slot(s.opts, s.state, 0);
    g_wav_closes = 0;
    dsd_wav_test_set_io(NULL, count_wav_close);
    check("retry bits: the refused run fails", dsd_engine_run_with_lifecycle(s.opts, s.state, NULL) != 0);
    dsd_wav_test_set_io(NULL, NULL);
    dsd_exitflag_store(0);
    check("retry bits: no slot opened, even briefly", g_wav_closes == 0);
    check("retry bits: the per-call folder stays empty", entries_in("calls") == 0);
    check("retry bits: the run drops them", s.opts->wav_out_reopen == 0);
    session_free(&s);
    remove_folder("calls");
    check("retry bits: nothing else left in the folder", dsd_test_temp_cwd_leave(&cwd) == 0);
}

/* A journal that failed in session A (its name is under a regular file), then session B with none: B's first
   published recording status, which the Android host publishes before B's run starts, reads no journal and no
   failure. */
static void
test_journal_failure_stays_with_its_session(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_output_activation_journal") != 0) {
        check("temp working directory", 0);
        return;
    }
    check("fixtures", write_silent_wav("in.wav", 480U) == 0 && write_text("blocker", "a file, not a folder\n") == 0);
    session a = session_new();
    static const char* const a_args[] = {
        "-i", "in.wav", "-o", "null", "-P", "-7", "calls", "--wav-journal", "blocker/j.jsonl", NULL};
    check("journal: A configures", a.opts != NULL && bootstrap(&a, a_args) == DSD_BOOTSTRAP_CONTINUE);
    if (a.opts != NULL) {
        check("journal: A runs", dsd_engine_run_with_lifecycle(a.opts, a.state, NULL) == 0);
    }
    check("journal: A's journal failed", dsd_wav_journal_state_get() == DSD_WAV_JOURNAL_FAILED);
    (void)dsd_wav_recording_note_failure(DSD_WAV_RECORDING_ERROR_OPEN);
    session_free(&a);

    session b = session_new();
    static const char* const b_args[] = {"-i", "in.wav", "-o", "null", NULL};
    check("journal: B configures", b.opts != NULL && bootstrap(&b, b_args) == DSD_BOOTSTRAP_CONTINUE);
    if (b.opts != NULL) {
        dsd_app_frontend_runtime_start(b.opts, b.state);
        dsd_app_recording_view view;
        DSD_MEMSET(&view, 0, sizeof view);
        check("journal: B's status is published", dsd_app_recording_view_get(&view) == 1);
        check("journal: B's first status names no journal", view.journal_state == DSD_APP_RECORDING_JOURNAL_NONE);
        uint32_t failures = 0U;
        for (int kind = 0; kind < DSD_WAV_RECORDING_ERROR_KINDS; kind++) {
            failures += view.failures[kind];
        }
        check("journal: B's first status has no failure", failures == 0U);
        dsd_app_frontend_runtime_stop();
    }
    session_free(&b);
    remove_folder("calls");
    (void)remove("in.wav");
    (void)remove("blocker");
    check("journal: nothing else left in the folder", dsd_test_temp_cwd_leave(&cwd) == 0);
}

static const char k_host_capture[] = "the host's own capture\n";

/* A -c request whose configure failed or exited, or whose run failed, or whose host ended its own session with
   dsd_engine_cleanup(), is not opened by a later run on the same objects that does not ask for one. */
static void
test_capture_request_ends_with_its_session(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_output_activation_capture") != 0) {
        check("temp working directory", 0);
        return;
    }
    check("fixtures", write_silent_wav("in.wav", 480U) == 0);
    static const char* const plain[] = {"-i", "in.wav", "-o", "null", NULL};
    static const char* const refused[] = {"-i", "in.wav", "-o", "null", "-c", "cap.bin", "-H", "xyz", NULL};
    static const char* const one_shot[] = {"-i", "in.wav", "-o", "null", "-c", "cap.bin", "-h", NULL};
    const char* const* unrun[] = {refused, one_shot};
    for (size_t i = 0; i < 2; i++) {
        const char* name = i == 0 ? "a refused configure" : "a one-shot configure";
        char label[160];
        session s = session_new();
        if (s.opts == NULL) {
            check("alloc", 0);
            break;
        }
        DSD_SNPRINTF(label, sizeof label, "%s: does not continue", name);
        check(label, bootstrap(&s, unrun[i]) != DSD_BOOTSTRAP_CONTINUE);
        DSD_SNPRINTF(label, sizeof label, "%s: leaves no capture request", name);
        check(label, s.opts->symbol_out_open_at_start == 0);
        DSD_SNPRINTF(label, sizeof label, "%s: then a configure without -c", name);
        check(label, bootstrap(&s, plain) == DSD_BOOTSTRAP_CONTINUE);
        DSD_SNPRINTF(label, sizeof label, "%s: then its run", name);
        check(label, dsd_engine_run_with_lifecycle(s.opts, s.state, NULL) == 0);
        DSD_SNPRINTF(label, sizeof label, "%s: no capture was made", name);
        check(label, !path_exists("cap.bin"));
        session_free(&s);
        (void)remove("cap.bin");
    }

    /* A run that failed (its input is missing), then the same options run again on a good input. */
    session s = session_new();
    static const char* const failing[] = {"-i", "missing.wav", "-o", "null", "-c", "cap.bin", NULL};
    check("failed run: configures", s.opts != NULL && bootstrap(&s, failing) == DSD_BOOTSTRAP_CONTINUE);
    if (s.opts != NULL) {
        check("failed run: fails", dsd_engine_run_with_lifecycle(s.opts, s.state, NULL) != 0);
        check("failed run: made no capture", !path_exists("cap.bin"));
        check("failed run: leaves no capture request", s.opts->symbol_out_open_at_start == 0);
        DSD_SNPRINTF(s.opts->audio_in_dev, sizeof s.opts->audio_in_dev, "%s", "in.wav");
        check("failed run: the next run on the options", dsd_engine_run_with_lifecycle(s.opts, s.state, NULL) == 0);
        check("failed run: the next run made no capture", !path_exists("cap.bin"));
    }
    session_free(&s);
    (void)remove("cap.bin");

    /* A host that runs its own session and ends it with dsd_engine_cleanup(): the request goes with that session, so a
       later run on the same options leaves the file as the host left it. */
    s = session_new();
    static const char* const hosted[] = {"-i", "in.wav", "-o", "null", "-c", "cap.bin", NULL};
    check("host cleanup: configures", s.opts != NULL && bootstrap(&s, hosted) == DSD_BOOTSTRAP_CONTINUE);
    if (s.opts != NULL) {
        check("host cleanup: the request is pending", s.opts->symbol_out_open_at_start == 1);
        dsd_engine_cleanup(s.opts, s.state);
        check("host cleanup: drops the request", s.opts->symbol_out_open_at_start == 0);
        check("host cleanup: fixture", write_text("cap.bin", k_host_capture) == 0);
        check("host cleanup: a later run", dsd_engine_run_with_lifecycle(s.opts, s.state, NULL) == 0);
        check("host cleanup: the later run left the file as it was", holds_text("cap.bin", k_host_capture));
    }
    session_free(&s);
    (void)remove("cap.bin");
    (void)remove("in.wav");
    check("capture: nothing else left in the folder", dsd_test_temp_cwd_leave(&cwd) == 0);
}

/* What a playback run's start hook and its outputs' opening saw. */
typedef struct {
    int starts;
    int opened;
    int started_before_open; /* the frontends' start hook ran before the outputs opened */
    int processed_at_open;   /* the processed-input mark was set when they opened */
    int committed_at_open;   /* a file was the run's when they opened */
} playback_probe;

static int
playback_start(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    ((playback_probe*)context)->starts++;
    return 0;
}

static void
playback_opened(dsd_opts* opts, dsd_state* state, void* context) {
    playback_probe* probe = (playback_probe*)context;
    probe->opened++;
    probe->started_before_open = probe->starts == 1;
    probe->processed_at_open = dsd_input_processing_started();
    probe->committed_at_open = opts->mbe_in_file[0] != '\0' || state->mbe_file_type >= 0;
}

/* Playback (-r) opens its outputs at the first file that plays, before that file commits, after the frontends started
   (issue #1023): a list of files that play nothing starts the frontends and touches no output; a list whose second
   file plays opens them once, and its static WAV holds the audio of every file that played. */
static void
test_playback_opens_outputs_at_the_first_file_that_plays(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_output_activation_playback") != 0) {
        check("temp working directory", 0);
        return;
    }
    check("playback: fixtures", write_text("good.amb", ".ambAAAAAAAAAAAAAAAA") == 0
                                    && write_text("bad.amb", "junkjunk") == 0 && write_text("cookie.imb", ".imb") == 0);
    static const char* const none_play[] = {"-o",  "null", "-c",          "cap.bin", "-w",         "out.wav", "-d",
                                            "mbe", "-r",   "missing.amb", "bad.amb", "cookie.imb", NULL};
    static const char* const second_plays[] = {"-o",  "null", "-c",         "cap.bin",  "-w",       "out.wav", "-d",
                                               "mbe", "-r",   "cookie.imb", "good.amb", "good.amb", NULL};
    for (int row = 0; row < 2; row++) {
        const char* name = row == 0 ? "playback, no file plays" : "playback, the second file plays";
        char label[160];
        session s = session_new();
        DSD_SNPRINTF(label, sizeof label, "%s: configure", name);
        check(label, s.opts != NULL && bootstrap(&s, row == 0 ? none_play : second_plays) == DSD_BOOTSTRAP_CONTINUE);
        if (s.opts == NULL) {
            break;
        }
        /* Static: the observer keeps the context in the engine's file scope until it is cleared below. */
        static playback_probe probe;
        DSD_MEMSET(&probe, 0, sizeof probe);
        const unsigned opened_before = dsd_engine_test_outputs_activations();
        dsd_engine_test_set_outputs_observer(playback_opened, &probe);
        const dsd_engine_lifecycle_hooks hooks = {.start = playback_start, .context = &probe};
        const int rc = dsd_engine_run_with_lifecycle(s.opts, s.state, &hooks);
        dsd_engine_test_set_outputs_observer(NULL, NULL);
        dsd_exitflag_store(0);
        DSD_SNPRINTF(label, sizeof label, "%s: fails for its unplayable files, its frontends started", name);
        check(label, rc != 0 && probe.starts == 1);
        if (row == 0) {
            check("playback, no file plays: no output opened",
                  probe.opened == 0 && dsd_engine_test_outputs_activations() == opened_before);
            check("playback, no file plays: no capture, WAV or folder",
                  !path_exists("cap.bin") && !path_exists("out.wav") && !path_exists("mbe"));
        } else {
            check("playback, the second file plays: outputs opened once",
                  probe.opened == 1 && dsd_engine_test_outputs_activations() == opened_before + 1U);
            check("playback, the second file plays: after the start, before the file commits",
                  probe.started_before_open && !probe.processed_at_open && !probe.committed_at_open);
            check("playback, the second file plays: capture and folder made",
                  path_exists("cap.bin") && path_exists("mbe"));
            SF_INFO info;
            DSD_MEMSET(&info, 0, sizeof info);
            SNDFILE* wav = sf_open("out.wav", SFM_READ, &info);
            /* Two frames from each good.amb, 160 samples each at 8 kHz. */
            check("playback, the second file plays: the static WAV holds both files' audio",
                  wav != NULL && info.frames == (sf_count_t)4 * 160);
            if (wav != NULL) {
                (void)sf_close(wav);
            }
        }
        session_free(&s);
        remove_folder("mbe");
        (void)remove("cap.bin");
        (void)remove("out.wav");
    }
    static const char* const files[] = {"good.amb", "bad.amb", "cookie.imb"};
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        (void)remove(files[i]);
    }
    check("playback: nothing else left in the folder", dsd_test_temp_cwd_leave(&cwd) == 0);
}

/* The error lines logged since the last error_lines_clear(), through the log tap. */
static char g_error_lines[16384];
static size_t g_error_lines_len;
static int g_error_line_count;

/* While set, a log line holding this text stops the run, as a Stop pressed while that line's output opened would (an
   open that waits, as a FIFO's does for its reader): the opener's own line is the test double for the wait. */
static const char* g_stop_on;
/* How many log lines stopped the run that way. */
static int g_stops_by_line;

static void
note_error_line(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (g_stop_on != NULL && text != NULL && strstr(text, g_stop_on) != NULL) {
        g_stops_by_line++;
        dsd_exitflag_store(1);
    }
    if (level != LOG_LEVEL_ERROR || text == NULL) {
        return;
    }
    g_error_line_count++;
    const size_t n = strlen(text);
    if (n < sizeof g_error_lines - g_error_lines_len) {
        DSD_MEMCPY(g_error_lines + g_error_lines_len, text, n + 1U);
        g_error_lines_len += n;
    }
}

static void
error_lines_clear(void) {
    g_error_lines[0] = '\0';
    g_error_lines_len = 0;
    g_error_line_count = 0;
}

static int
error_lines_with(const char* needle) {
    int n = 0;
    for (const char* at = strstr(g_error_lines, needle); at != NULL; at = strstr(at + 1, needle)) {
        n++;
    }
    return n;
}

/* The toast as the run's outputs opened, and how many toasts were posted by then. */
typedef struct {
    char text[sizeof(((dsd_state*)0)->ui_msg)];
    uint32_t seq;
    int opened;
} toast_seen;

static void
note_toast_and_stop(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    toast_seen* seen = (toast_seen*)context;
    DSD_SNPRINTF(seen->text, sizeof seen->text, "%s", state->ui_msg);
    seen->seq = state->ui_msg_seq;
    seen->opened++;
    dsd_exitflag_store(1);
}

/* One session of @p args (after the input and output) up to its outputs opening; the toast it left in @p seen. */
static void
run_to_activation(const char* const* args, toast_seen* seen, uint32_t* seq_before) {
    const char* argv[24] = {"-i", "in.wav", "-o", "null"};
    size_t n = 4;
    for (size_t i = 0; args[i] != NULL && n + 1U < sizeof argv / sizeof argv[0]; i++) {
        argv[n++] = args[i];
    }
    argv[n] = NULL;
    DSD_MEMSET(seen, 0, sizeof *seen);
    session s = session_new();
    if (s.opts == NULL || bootstrap(&s, argv) != DSD_BOOTSTRAP_CONTINUE) {
        check("toast: configure", 0);
        session_free(&s);
        return;
    }
    *seq_before = s.state->ui_msg_seq;
    error_lines_clear();
    dsd_engine_test_set_outputs_observer(note_toast_and_stop, seen);
    check("toast: the run ends cleanly", dsd_engine_run_with_lifecycle(s.opts, s.state, NULL) == 0);
    dsd_engine_test_set_outputs_observer(NULL, NULL);
    dsd_exitflag_store(0);
    check("toast: the outputs opened once", seen->opened == 1);
    session_free(&s);
}

/* Outputs under a regular file: each opener's line once, nothing said again, and one toast with the first output's
   base name and the count; a long name is cut so the toast keeps its way to the log; outputs that open post none. */
static void
test_outputs_that_did_not_open_are_named_in_one_toast(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_output_activation_toast") != 0) {
        check("temp working directory", 0);
        return;
    }
    check("fixtures", write_silent_wav("in.wav", 480U) == 0 && write_text("blocker", "a file, not a folder\n") == 0);
    /* Static: the outputs observer keeps it in the engine's file scope while each run lasts. */
    static toast_seen seen;
    uint32_t seq = 0U;

    static const char* const two[] = {"-6", "blocker/raw.wav", "-c", "blocker/c.bin", NULL};
    run_to_activation(two, &seen, &seq);
    check("two: the toast names the first and the count",
          strcmp(seen.text, "Failed: 2 outputs did not open (first: raw.wav); decoding goes on without them (see log)")
              == 0);
    check("two: one toast posted", seen.seq == seq + 1U);
    check("two: the raw WAV said once", error_lines_with("could not open raw wav output file blocker/raw.wav") == 1);
    check("two: the capture said once", error_lines_with("could not open symbol capture file blocker/c.bin") == 1);
    check("two: nothing said again", g_error_line_count == 2);

    static const char* const one[] = {"-6", "blocker/raw.wav", NULL};
    run_to_activation(one, &seen, &seq);
    check("one: the toast names it",
          strcmp(seen.text, "Failed: Output open -> raw.wav; decoding goes on without it (see log)") == 0);
    check("one: said once", g_error_line_count == 1);

    static const char* const per_call[] = {"-P", "-7", "blocker/calls", "--wav-journal", "blocker/calls/j.jsonl", NULL};
    run_to_activation(per_call, &seen, &seq);
    check("per-call: folder, journal and recording counted, the folder first",
          strcmp(seen.text, "Failed: 3 outputs did not open (first: calls); decoding goes on without them (see log)")
              == 0);
    check("per-call: the folder said once, with its reason",
          error_lines_with("Error - could not create folder blocker/calls: ") == 1);
    check("per-call: the journal said once", error_lines_with("Call recording journal blocker/calls/j.jsonl") == 1);
    check("per-call: the recording said once", error_lines_with("could not open wav output file") == 1);
    check("per-call: nothing said again", g_error_line_count == 3);

    /* -d and -7 naming one folder that is a file: the folder said and counted once, the recording still counted. */
    static const char* const shared[] = {"-d", "blocker", "-P", "-7", "blocker", NULL};
    run_to_activation(shared, &seen, &seq);
    check("shared folder: the folder and the recording counted",
          strcmp(seen.text, "Failed: 2 outputs did not open (first: blocker); decoding goes on without them (see log)")
              == 0);
    check("shared folder: the folder said once",
          error_lines_with("Error - could not create folder blocker: a file of that name is in the way") == 1);
    check("shared folder: the recording said once", error_lines_with("could not open wav output file") == 1);
    check("shared folder: nothing said again", g_error_line_count == 2);

    char long_name[160];
    DSD_MEMSET(long_name, 0, sizeof long_name);
    DSD_SNPRINTF(long_name, sizeof long_name, "%s", "blocker/");
    DSD_MEMSET(long_name + 8, 'n', 120);
    DSD_MEMCPY(long_name + 128, ".wav", 4);
    const char* const longer[] = {"-6", long_name, "-c", "blocker/c.bin", NULL};
    run_to_activation(longer, &seen, &seq);
    const size_t len = strlen(seen.text);
    static const char k_way_out[] = "; decoding goes on without them (see log)";
    check("long name: the toast uses the room it has, no more", len + 1U == sizeof seen.text);
    check("long name: the toast keeps its way to the log",
          len >= sizeof k_way_out - 1U && strcmp(seen.text + len - (sizeof k_way_out - 1U), k_way_out) == 0);
    check("long name: the toast starts with the count and the name",
          strncmp(seen.text, "Failed: 2 outputs did not open (first: nnnn", 43) == 0);

    static const char* const fine[] = {"-6", "raw.wav", "-c", "c.bin", NULL};
    run_to_activation(fine, &seen, &seq);
    check("fine: no toast", seen.seq == seq && strncmp(seen.text, "Failed", 6) != 0);
    check("fine: nothing said", g_error_line_count == 0);

    static const char* const files[] = {"in.wav", "blocker", "raw.wav", "c.bin"};
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        (void)remove(files[i]);
    }
    check("toast: nothing else left in the folder", dsd_test_temp_cwd_leave(&cwd) == 0);
}

/* An event log under a regular file: said once for a session's run and the notices after it, and again by the next
   session. */
static void
test_event_log_that_cannot_open_is_said_once_a_session(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_output_activation_event_log") != 0) {
        check("temp working directory", 0);
        return;
    }
    check("fixtures", write_silent_wav("in.wav", 480U) == 0 && write_text("blocker", "a file, not a folder\n") == 0);
    static const char* const args[] = {"-i", "in.wav", "-o", "null", "-J", "blocker/events.log", NULL};
    static const char k_said[] =
        "Error - could not open event log file blocker/events.log; events are not saved to it\n";
    error_lines_clear();
    for (int round = 0; round < 2; round++) {
        session s = session_new();
        check("event log: configure", s.opts != NULL && bootstrap(&s, args) == DSD_BOOTSTRAP_CONTINUE);
        if (s.opts == NULL) {
            break;
        }
        /* Static: the observer keeps the context in the engine's file scope until it is cleared below. */
        static int opened;
        opened = 0;
        dsd_engine_test_set_outputs_observer(stop_once_open, &opened);
        check("event log: the run ends cleanly", dsd_engine_run_with_lifecycle(s.opts, s.state, NULL) == 0);
        dsd_engine_test_set_outputs_observer(NULL, NULL);
        dsd_exitflag_store(0);
        (void)dsd_event_emit_system_notice(s.opts, s.state, 0, "a notice after the run");
        (void)dsd_event_emit_system_notice(s.opts, s.state, 0, "another notice");
        check(round == 0 ? "event log: said once in the first session" : "event log: said again by the next session",
              error_lines_with(k_said) == round + 1);
        session_free(&s);
    }
    check("event log: nothing else said", g_error_line_count == 2);
    (void)remove("in.wav");
    (void)remove("blocker");
    check("event log: nothing else left in the folder", dsd_test_temp_cwd_leave(&cwd) == 0);
}

static const char k_capture[] = "an earlier capture\n";

/* What the observer saw as the run's outputs finished opening. */
typedef struct {
    int opened;
    int stopped_at_open; /* the exit flag was already raised then */
} open_seen;

static void
note_open(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    open_seen* seen = (open_seen*)context;
    seen->opened++;
    seen->stopped_at_open = dsd_exitflag_load();
}

/* One run of @p args (after "-o null") that a stop reaches at the log line holding @p stop_on, while its outputs open:
   the line came once, the stop was already raised when the opening finished (the outputs count as open once), and the
   run ends as a stop. The fixtures' state is left for the caller; *read_input is whether the run read any input. */
static int
run_stopped_while_opening(const char* name, const char* stop_on, const char* const* args, int* read_input) {
    const char* argv[24] = {"-o", "null"};
    size_t n = 2;
    for (size_t i = 0; args[i] != NULL && n + 1U < sizeof argv / sizeof argv[0]; i++) {
        argv[n++] = args[i];
    }
    argv[n] = NULL;
    char label[160];
    session s = session_new();
    DSD_SNPRINTF(label, sizeof label, "%s: configure", name);
    check(label, s.opts != NULL && bootstrap(&s, argv) == DSD_BOOTSTRAP_CONTINUE);
    if (s.opts == NULL) {
        return -1;
    }
    const unsigned opened_before = dsd_engine_test_outputs_activations();
    /* Static: the observer keeps the context in the engine's file scope until it is cleared below. */
    static open_seen seen;
    DSD_MEMSET(&seen, 0, sizeof seen);
    dsd_engine_test_set_outputs_observer(note_open, &seen);
    g_stops_by_line = 0;
    g_stop_on = stop_on;
    const int rc = dsd_engine_run_with_lifecycle(s.opts, s.state, NULL);
    g_stop_on = NULL;
    dsd_engine_test_set_outputs_observer(NULL, NULL);
    dsd_exitflag_store(0);
    *read_input = dsd_input_processing_started();
    DSD_SNPRINTF(label, sizeof label, "%s: the stop came at its line, once", name);
    check(label, g_stops_by_line == 1);
    DSD_SNPRINTF(label, sizeof label, "%s: the opening finished: the outputs counted as open once", name);
    check(label, seen.opened == 1 && dsd_engine_test_outputs_activations() == opened_before + 1U);
    DSD_SNPRINTF(label, sizeof label, "%s: the stop was raised while they opened", name);
    check(label, seen.stopped_at_open == 1);
    session_free(&s);
    return rc;
}

static int
fixtures_for_a_stop(void) {
    return write_silent_wav("in.wav", 480U) == 0 && write_text("cap.bin", k_capture) == 0
           && write_text("ev.log", k_event_log) == 0 && write_text("fl.log", k_frame_log) == 0
           && write_text("sm.log", k_sm_log) == 0 && write_text("blocker", "a file, not a folder\n") == 0
           && write_text("good.amb", ".ambAAAAAAAAAAAAAAAA") == 0;
}

static void
remove_stop_files(void) {
    static const char* const files[] = {"in.wav",   "cap.bin", "ev.log",  "fl.log",  "sm.log", "blocker",
                                        "good.amb", "raw.wav", "out.wav", "j.jsonl", NULL};
    for (size_t i = 0; files[i] != NULL; i++) {
        (void)remove(files[i]);
    }
    remove_folder("mbe");
}

static int
file_contains(const char* path, const char* text) {
    char buf[4096];
    return strstr(read_text(path, buf, sizeof buf), text) != NULL;
}

/* Opening the run's outputs is one step a stop does not interrupt (issue #1023): a stop that arrives while they open
   lets every output open and every staged record be written, then ends the run as a stop, before it reads any input or
   plays any file. Live input stopped as its folder is created, and during the logs' replay (as the event log fails to
   open, before the frame log's turn); playback stopped as its raw WAV opens. */
static void
test_stop_while_outputs_open_lets_the_opening_finish(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_output_activation_stop") != 0) {
        check("temp working directory", 0);
        return;
    }
    static const char* const live[] = {
        "-i",      "in.wav",       "-d",     "mbe", "--wav-journal", "j.jsonl",     "-6",     "raw.wav", "-c",
        "cap.bin", "--p25-sm-log", "sm.log", "-J",  "ev.log",        "--frame-log", "fl.log", NULL};
    int read_input = 0;

    check("stop at the folder: fixtures", fixtures_for_a_stop());
    check("stop at the folder: ends cleanly",
          run_stopped_while_opening("stop at the folder", "Creating directory mbe", live, &read_input) == 0);
    check("stop at the folder: every output after it opened too",
          path_exists("mbe") && path_exists("j.jsonl") && path_exists("raw.wav") && !holds_text("cap.bin", k_capture));
    check("stop at the folder: the staged records were written",
          file_contains("ev.log", "DSD-neo Started") && file_contains("fl.log", "frame logging initialized"));
    check("stop at the folder: no input was read", read_input == 0);
    remove_stop_files();

    static const char* const replay[] = {"-i", "in.wav", "-J", "blocker/ev.log", "--frame-log", "fl.log", NULL};
    check("stop in the replay: fixtures", fixtures_for_a_stop());
    check("stop in the replay: ends cleanly",
          run_stopped_while_opening("stop in the replay", "could not open event log file", replay, &read_input) == 0);
    check("stop in the replay: the frame log's records were written after it",
          file_contains("fl.log", "frame logging initialized"));
    check("stop in the replay: no input was read", read_input == 0);
    remove_stop_files();

    static const char* const playback[] = {"-w", "out.wav",  "-6",           "raw.wav", "-c", "cap.bin",
                                           "-r", "good.amb", "--p25-sm-log", "sm.log",  NULL};
    check("stop in playback: fixtures", fixtures_for_a_stop());
    (void)run_stopped_while_opening("stop in playback", "Raw audio WAV output", playback, &read_input);
    check("stop in playback: the capture after the raw WAV opened too", !holds_text("cap.bin", k_capture));
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    SNDFILE* wav = sf_open("out.wav", SFM_READ, &info);
    check("stop in playback: no file played", wav != NULL && info.frames == 0);
    if (wav != NULL) {
        (void)sf_close(wav);
    }
    remove_stop_files();
    check("stop: nothing else left in the folder", dsd_test_temp_cwd_leave(&cwd) == 0);
}

#ifdef DSD_NEO_TEST_SOCKET_INIT_WRAP
/* The socket layer does not start: the run ends before it stages anything, so a frame-log write after it goes
   straight to the file, and the next session runs and logs as usual. */
static void
test_socket_failure_leaves_logging_direct(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_output_activation_socket") != 0) {
        check("temp working directory", 0);
        return;
    }
    check("fixtures", write_silent_wav("in.wav", 480U) == 0);
    session s = session_new();
    static const char* const args[] = {"-i", "in.wav", "-o", "null", "--frame-log", "frame.log", NULL};
    check("socket failure: configure", s.opts != NULL && bootstrap(&s, args) == DSD_BOOTSTRAP_CONTINUE);
    if (s.opts != NULL) {
        g_fail_socket_init = 1;
        check("socket failure: the run fails", dsd_engine_run_with_lifecycle(s.opts, s.state, NULL) != 0);
        dsd_frame_logf(s.opts, "a direct record");
        dsd_frame_log_close(s.opts);
        char text[4096];
        check("socket failure: a later write reaches the file at once",
              strstr(read_text("frame.log", text, sizeof text), "a direct record") != NULL);
        check("socket failure: the next session runs", dsd_engine_run_with_lifecycle(s.opts, s.state, NULL) == 0);
        check("socket failure: the next session logs its start",
              strstr(read_text("frame.log", text, sizeof text), "DSD-neo frame logging initialized") != NULL);
    }
    session_free(&s);
    (void)remove("frame.log");
    (void)remove("in.wav");
    check("socket failure: nothing else left in the folder", dsd_test_temp_cwd_leave(&cwd) == 0);
}
#endif

int
main(void) {
    dsd_neo_log_set_tap(note_error_line, NULL);
    test_start_hook_records_wait_for_the_outputs();
    test_stale_retry_bits_open_no_slot();
    test_journal_failure_stays_with_its_session();
    test_capture_request_ends_with_its_session();
    test_playback_opens_outputs_at_the_first_file_that_plays();
#ifdef DSD_NEO_TEST_SOCKET_INIT_WRAP
    test_socket_failure_leaves_logging_direct();
#endif
    test_outputs_that_did_not_open_are_named_in_one_toast();
    test_event_log_that_cannot_open_is_said_once_a_session();
    test_stop_while_outputs_open_lets_the_opening_finish();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d output activation check(s) failed\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "ENGINE_OUTPUT_ACTIVATION: OK\n");
    return 0;
}
