// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The engine commits the session's last call and publishes it before it calls the frontends' stop hooks, so a
 * frontend that records calls (the control API's event subscribers) gets the final transmission of an orderly
 * shutdown instead of losing it to the cleanup that runs after the hooks.
 *
 * A Signal search visit tag (issue #809) lasts through those final closes and is cleared after the last one, and a
 * session starts with none, whatever an earlier session left.
 *
 * A frontend with a start hook and no stop hook (Android) still gets the final commit published before the cleanup
 * (bug B1, issue #800); a session whose start hook fails gets no lifecycle publish and no stop callback, and the
 * cleanup still commits its last call. No session commits its last call twice.
 *
 * The final publish happens with the exit flag already set: the published position feed's clock sample reads the run
 * as stopped from that publish on (issue #800), even for a run that ended on its own with the flag clear, and also for
 * a run with no lifecycle hooks whose embedder attached the telemetry itself.
 *
 * A playback that ended on its own drains its output, the end alert included, after that publish and before the stop
 * hook and the close; a stopped one does not wait (issue #1093).
 */

#include <assert.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/position_view.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/telemetry.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static uint64_t g_push_at_start = 0U;
static int g_started = 0;
static int g_published_after_commit = 0;
static int g_stop_calls = 0;

static void
count_publish(const dsd_state* state) {
    if (g_started && state != NULL && state->event_history_s != NULL
        && state->event_history_s[0].push_seq > g_push_at_start) {
        g_published_after_commit = 1;
    }
}

static int
visit_tagged(uint64_t session, uint64_t hit) {
    uint64_t tag_session = 0, tag_hit = 0;
    return dsd_signal_search_visit_get(&tag_session, &tag_hit) == 1 && tag_session == session && tag_hit == hit;
}

static int
start_with_active_call(dsd_opts* opts, dsd_state* state, void* context) {
    (void)context;
    /* The tag an earlier session left is gone; this session's search visit is on the air when the session ends. */
    assert(dsd_signal_search_visit_get(NULL, NULL) == 0);
    dsd_signal_search_visit_set(7, 8);
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P1_POS, 0, 123, 456);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.observed_m = 10;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_event_sync_slot(opts, state, 0);
    g_push_at_start = state->event_history_s[0].push_seq;
    g_started = 1;
    /* Leave the decode loop at once: the call is still on air when the session ends. */
    dsd_exitflag_store(1);
    return 0;
}

/* A frontend that fails to start after the call went on air: the session never reaches its decode loop. */
static int
start_fails_with_active_call(dsd_opts* opts, dsd_state* state, void* context) {
    (void)start_with_active_call(opts, state, context);
    return -1;
}

static void
stop_sees_committed_call(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)context;
    g_stop_calls++;
    /* The last call was committed (a push on its slot) and published before the frontends were stopped. */
    assert(state->event_history_s[0].push_seq > g_push_at_start);
    assert(state->event_history_s[0].Event_History_Items[1].target_id == 456U);
    assert(g_published_after_commit == 1);
    /* Nothing cleared the tag before the final closes. */
    assert(visit_tagged(7, 8));
}

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
} session;

static session
session_open(void) {
    session s;
    s.opts = (dsd_opts*)calloc(1, sizeof(*s.opts));
    s.state = (dsd_state*)calloc(1, sizeof(*s.state));
    assert(s.opts != NULL && s.state != NULL);
    initOpts(s.opts);
    initState(s.state);
    DSD_SNPRINTF(s.opts->audio_in_dev, sizeof(s.opts->audio_in_dev), "%s", "m17udp");
    DSD_SNPRINTF(s.opts->audio_out_dev, sizeof(s.opts->audio_out_dev), "%s", "null");
    s.opts->audio_in_type = AUDIO_IN_NULL;
    s.opts->audio_out_type = 9;
    g_push_at_start = 0U;
    g_started = 0;
    g_published_after_commit = 0;
    g_stop_calls = 0;
    return s;
}

static void
session_close(session* s) {
    freeState(s->state);
    free(s->state);
    free(s->opts);
}

/* The session's last call was committed exactly once: one push since the start hook, and the row behind it is another
 * call's. */
static void
assert_committed_once(const dsd_state* state) {
    assert(state->event_history_s[0].push_seq == g_push_at_start + 1U);
    assert(state->event_history_s[0].Event_History_Items[1].target_id == 456U);
    assert(state->event_history_s[0].Event_History_Items[2].target_id != 456U);
}

static void
test_start_and_stop_hooks(void) {
    session s = session_open();
    const dsd_engine_lifecycle_hooks hooks = {.start = start_with_active_call, .stop = stop_sees_committed_call};
    dsd_signal_search_visit_set(5, 6);
    (void)dsd_engine_run_with_lifecycle(s.opts, s.state, &hooks);
    assert(g_stop_calls == 1);
    assert_committed_once(s.state);
    /* The teardown cleared the tag after the session's last recording close. */
    assert(dsd_signal_search_visit_get(NULL, NULL) == 0);
    session_close(&s);
}

static void
test_start_hook_only(void) {
    session s = session_open();
    const dsd_engine_lifecycle_hooks hooks = {.start = start_with_active_call};
    (void)dsd_engine_run_with_lifecycle(s.opts, s.state, &hooks);
    /* No stop hook to call, yet the final commit was published before the cleanup. */
    assert(g_stop_calls == 0);
    assert(g_published_after_commit == 1);
    assert_committed_once(s.state);
    assert(dsd_signal_search_visit_get(NULL, NULL) == 0);
    session_close(&s);
}

static void
test_start_failure(void) {
    session s = session_open();
    const dsd_engine_lifecycle_hooks hooks = {.start = start_fails_with_active_call, .stop = stop_sees_committed_call};
    assert(dsd_engine_run_with_lifecycle(s.opts, s.state, &hooks) != 0);
    /* The lifecycle never started: no stop callback and no lifecycle publish; the cleanup still committed the call. */
    assert(g_started == 1);
    assert(g_stop_calls == 0);
    assert(g_published_after_commit == 0);
    assert_committed_once(s.state);
    session_close(&s);
}

/* A frontend attaching as the CLI and Android do: the app-control runtime's first publish starts the run's sample. */
static int
start_app_control(dsd_opts* opts, dsd_state* state, void* context) {
    (void)context;
    g_started = 1;
    dsd_app_frontend_runtime_start(opts, state);
    dsd_app_position_cursor cursor;
    assert(dsd_app_position_copy_since(0U, 0U, NULL, 0U, &cursor) == 0);
    assert(cursor.stream_id != 0U && cursor.stream_id == dsd_position_feed_stream_id(state));
    assert(cursor.sample.stream_id == cursor.stream_id && cursor.sample.running == 1U);
    return 0;
}

/* A run that ends on its own (--playfiles with nothing to play), with the exit flag never set before the engine's own
   end: the final publish still reads the run as stopped, because the engine sets the flag before it publishes. */
static void
test_final_publish_stops_position_sample(void) {
    session s = session_open();
    s.opts->playfiles = 1;
    s.state->cli_argc_effective = 0;
    s.state->cli_argv = NULL;
    const dsd_engine_lifecycle_hooks hooks = {.start = start_app_control};
    (void)dsd_engine_run_with_lifecycle(s.opts, s.state, &hooks);
    assert(g_started == 1);
    dsd_app_position_cursor cursor;
    assert(dsd_app_position_copy_since(0U, 0U, NULL, 0U, &cursor) == 0);
    assert(cursor.stream_id != 0U && cursor.sample.stream_id == cursor.stream_id);
    assert(cursor.sample.running == 0U);
    dsd_app_frontend_runtime_stop();
    dsd_exitflag_store(0);
    session_close(&s);
}

/* An embedder that attaches app-control telemetry itself and runs with no lifecycle hooks: the run still publishes its
   final state, the last records and the stopped sample, before the cleanup frees the feed (issue #800). */
static void
test_final_publish_without_start_hook(void) {
    session s = session_open();
    s.opts->playfiles = 1;
    s.state->cli_argc_effective = 0;
    s.state->cli_argv = NULL;
    dsd_app_frontend_runtime_start(s.opts, s.state);
    (void)dsd_engine_run_with_lifecycle(s.opts, s.state, NULL);
    /* The last publish is the run's own: its feed stream, read as stopped. */
    dsd_app_position_cursor cursor;
    assert(dsd_app_position_copy_since(0U, 0U, NULL, 0U, &cursor) == 0);
    assert(cursor.stream_id != 0U && cursor.sample.stream_id == cursor.stream_id);
    assert(cursor.sample.running == 0U);
    dsd_app_frontend_runtime_stop();
    dsd_exitflag_store(0);
    session_close(&s);
}

/* The end of a playback in order: P the final publish, showing the last call ended (p: any other once the run ends), D
   the drain, S the stop hook, C the close. The build has engine.c call the three below in place of
   dsd_drain_digital_output(), closeAudioOutput() and openAudioOutput(), so <dsd-neo/core/audio.h> declares them under
   these names here. */
static char g_end[32];
static int g_stop_in_the_call;
static int g_end_site_shown; /* a publication still named the carrier of the session before */
static int g_end_file_shown; /* the frontends' start still saw its file or its protocol */

static void
end_note(char c) {
    const size_t n = strlen(g_end);
    if (n + 1U < sizeof g_end) {
        g_end[n] = c;
        g_end[n + 1U] = '\0';
    }
}

void
engine_end_drain_audio(dsd_opts* opts) {
    (void)opts;
    end_note('D');
}

void
engine_end_close_audio(dsd_opts* opts) {
    (void)opts;
    end_note('C');
}

int
engine_end_open_audio(dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return 0;
}

/* What the engine tells the managed files' lease (dsd-neo/core/managed_share.h), whose thread waits for no other program
   while it decodes: '1' and '0' for that, 'x' for the end of the session's use of files, 'c' the start hook. */
static char g_lease_steps[16];

static void
lease_note(char step) {
    const size_t n = strlen(g_lease_steps);
    if (n + 1U < sizeof g_lease_steps) { /* only one test here reads them */
        g_lease_steps[n] = step;
        g_lease_steps[n + 1U] = '\0';
    }
}

void
engine_end_session_running(int on) {
    lease_note(on ? '1' : '0');
}

void
engine_end_session_end(void) {
    lease_note('x');
}

static int
start_notes(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    lease_note('c');
    dsd_exitflag_store(1);
    return context != NULL ? -1 : 0;
}

/* From the start of decoding to the clean-up, which may wait again, nothing is waited for; the files are used until
   the clean-up is over. A start that fails never decodes. */
static void
test_managed_files_steps(void) {
    session s = session_open();
    dsd_engine_lifecycle_hooks hooks = {.start = start_notes};
    g_lease_steps[0] = '\0';
    (void)dsd_engine_run_with_lifecycle(s.opts, s.state, &hooks);
    assert(strcmp(g_lease_steps, "c10x") == 0);
    session_close(&s);
    s = session_open();
    hooks.context = &s;
    g_lease_steps[0] = '\0';
    assert(dsd_engine_run_with_lifecycle(s.opts, s.state, &hooks) != 0);
    assert(strcmp(g_lease_steps, "c0x") == 0);
    g_lease_steps[0] = '\0';
    dsd_engine_release_outputs(s.opts, s.state);
    assert(strcmp(g_lease_steps, "x") == 0);
    session_close(&s);
}

static void
end_publish(const dsd_state* state) {
    dsd_call_snapshot call;
    g_end_site_shown |= state->rx_id.cc_freq_hz != 0U;
    const int phase = dsd_call_state_get(state, 0U, &call) > 0 ? (int)call.phase : (int)DSD_CALL_PHASE_IDLE;
    if (dsd_exitflag_load() == 1) {
        end_note(phase == (int)DSD_CALL_PHASE_ENDED ? 'P' : 'p');
    } else if (g_stop_in_the_call && phase == (int)DSD_CALL_PHASE_ACTIVE) {
        dsd_exitflag_store(1);
    }
}

static int
end_start(dsd_opts* opts, dsd_state* state, void* context) {
    (void)context;
    g_end_file_shown = opts->mbe_in_file[0] != '\0' || state->synctype != DSD_SYNC_NONE;
    return 0;
}

static void
end_stop(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    (void)context;
    end_note('S');
}

/* What each output's playback does at its end. Only a sound device is drained, and only when the files ended on their
   own: a pipe's flush could wait for a reader that waits for this run to end. */
static void
test_playback_end(void) {
    static const struct {
        const char* out;
        int stopped;
        const char* want;
    } k_cases[] = {
        {"pulse", 0, "PDSC"},
        {"pulse", 1, "pPSC"}, /* the stopped file's own end, its call still open, is published too */
        {"null", 0, "PSC"},
        {"-", 0, "PSC"},
    };

    /* Encrypted under a key that is not held, so that no output is written to. */
    static const char k_json[] =
        "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"66\",\"to\":\"55\",\"encrypted\":true,"
        "\"frames\":[{\"encryption_key_id\":7,\"hex\":\"3ABF032D9ADEE4CB50\"},"
        "{\"encryption_key_id\":7,\"hex\":\"3ABF032D9ADEE4CB50\"}]}";
    char dir[DSD_TEST_PATH_MAX];
    /* The state keeps the argument list and the path in it for the length of a run, so neither is on the stack. */
    static char path[DSD_TEST_PATH_MAX * 2];
    static char* argv[2] = {"dsd-neo", path};
    assert(dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_playback_end") != NULL);
    assert(dsd_test_path_join(path, sizeof path, dir, "a.mbe") == 0);
    FILE* f = dsd_fopen_private(path, "wb");
    assert(f != NULL);
    assert(fputs(k_json, f) >= 0);
    assert(fclose(f) == 0);
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        session s = session_open();
        DSD_SNPRINTF(s.opts->audio_out_dev, sizeof s.opts->audio_out_dev, "%s", k_cases[i].out);
        s.opts->playfiles = 1;
        s.state->cli_argc_effective = 2;
        s.state->cli_argv = argv;
        s.state->optind = 1;
        g_end[0] = '\0';
        g_stop_in_the_call = k_cases[i].stopped;
        g_end_site_shown = 0;
        dsd_rxid_note_cc_freq(s.state, DSD_RXID_FAMILY_P25, 851012500U);
        DSD_SNPRINTF(s.opts->mbe_in_file, sizeof s.opts->mbe_in_file, "%s", "before.mbe");
        s.state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        assert(s.state->rx_id.cc_freq_hz == 851012500U);
        dsd_telemetry_hooks_set((dsd_telemetry_hooks){.publish_snapshot = end_publish});
        const dsd_engine_lifecycle_hooks hooks = {.start = end_start, .stop = end_stop};
        (void)dsd_engine_run_with_lifecycle(s.opts, s.state, &hooks);
        dsd_telemetry_hooks_set((dsd_telemetry_hooks){0});
        assert(!g_end_site_shown);
        assert(!g_end_file_shown);
        assert(strcmp(s.opts->mbe_in_file, path) == 0);
        if (strcmp(g_end, k_cases[i].want) != 0) {
            DSD_FPRINTF(stderr, "playback end on %s (stopped %d): got %s want %s\n", k_cases[i].out, k_cases[i].stopped,
                        g_end, k_cases[i].want);
            abort();
        }
        dsd_exitflag_store(0);
        s.state->cli_argv = NULL; /* freeState() wipes and frees the arguments it holds; these are the test's */
        s.state->cli_argc_effective = 0;
        session_close(&s);
    }
    (void)remove(path);
    (void)dsd_test_rmdir(dir);
}

int
main(void) {
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){.publish_snapshot = count_publish});
    test_managed_files_steps();
    test_start_and_stop_hooks();
    test_start_hook_only();
    test_start_failure();
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){0});
    test_final_publish_stops_position_sample();
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){0});
    test_final_publish_without_start_hook();
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){0});
    test_playback_end();
    printf("engine lifecycle finalize test passed\n");
    return 0;
}
