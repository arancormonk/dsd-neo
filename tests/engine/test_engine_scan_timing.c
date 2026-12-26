// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

#include <assert.h>
#include <dsd-neo/app_control/scan_timing_view.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/scan_entry.h>
#include <dsd-neo/engine/scan_voice_gate.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/scan_row_edit.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "test_env.h"
#include "test_support.h"

static int g_typed;
static int g_pending;
static int g_stage_before_loop;
static int g_sync_calls;
static int g_tune_calls;
static uint64_t g_tune_request;
static int g_wait_polls;
static int g_pending_seen;
/* The wrapped tune fails (issue #899): a restaged row's tune the front end refuses. */
static int g_tune_fails;
/* The wrapped row preparation fails (issue #899), and how many times it failed. */
static int g_prepare_fails;
static int g_prepare_failed_calls;

// NOLINTBEGIN(misc-use-internal-linkage)
void printFrameInfo(dsd_opts* opts, dsd_state* state);
void LFSRN(const char* input, char* output, dsd_state* state);

void
printFrameInfo(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
LFSRN(const char* input, char* output, dsd_state* state) {
    (void)input;
    (void)output;
    (void)state;
}

void
processFrame(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    assert(0 && "the timing regression never supplies a synced frame");
}

// NOLINTEND(misc-use-internal-linkage)

// NOLINTBEGIN(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
dsd_trunk_tune_result __wrap_dsd_engine_scan_tune_to_freq(dsd_opts* opts, dsd_state* state, long freq, int sps,
                                                          int new_channel, uint64_t* request);
int __wrap_getFrameSync(dsd_opts* opts, dsd_state* state);
bool __wrap_SetFreq(dsd_socket_t sockfd, long freq);
int __real_dsd_scan_mode_prepare(dsd_opts* opts, dsd_state* state, dsd_scan_mode mode,
                                 const dsd_scan_option_values* row, dsd_scan_settings* out);
int __wrap_dsd_scan_mode_prepare(dsd_opts* opts, dsd_state* state, dsd_scan_mode mode,
                                 const dsd_scan_option_values* row, dsd_scan_settings* out);

/* Every decode monotonic clock read and every lookup of the -Y scan's extension (issue #899 r13t: a healthy pass's
   cost). */
static int g_mono_reads;
static int g_scan_ext_lookups;
/* What a healthy digital -Y pass of test_healthy_digital_pass_costs() makes of each. */
static const int kHealthyPassMonoReads = 1;
static const int kHealthyPassScanLookups = 1;
/* And what its -Y timing tick makes of them (the tick is handed its clock samples). */
static const int kHealthyTickMonoReads = 0;
static const int kHealthyTickScanLookups = 1;
double __real_dsd_decode_now_mono_s(void);
double __wrap_dsd_decode_now_mono_s(void);
void* __real_dsd_state_ext_get(const dsd_state* state, dsd_state_ext_id id);
void* __wrap_dsd_state_ext_get(const dsd_state* state, dsd_state_ext_id id);

/* Every call the -Y timing tick makes for the owed recovery's window (issue #899 r14t: none on a healthy row). */
static int g_owed_window_calls;
int __real_dsd_engine_channel_scan_owed_recovery_window(const dsd_state* state, double* deadline_m, double* span_s);
int __wrap_dsd_engine_channel_scan_owed_recovery_window(const dsd_state* state, double* deadline_m, double* span_s);

int
__wrap_dsd_engine_channel_scan_owed_recovery_window(const dsd_state* state, double* deadline_m, double* span_s) {
    ++g_owed_window_calls;
    return __real_dsd_engine_channel_scan_owed_recovery_window(state, deadline_m, span_s);
}

double
__wrap_dsd_decode_now_mono_s(void) {
    ++g_mono_reads;
    return __real_dsd_decode_now_mono_s();
}

void*
__wrap_dsd_state_ext_get(const dsd_state* state, dsd_state_ext_id id) {
    if (id == DSD_STATE_EXT_ENGINE_CHANNEL_SCAN) {
        ++g_scan_ext_lookups;
    }
    return __real_dsd_state_ext_get(state, id);
}

int
__wrap_dsd_scan_mode_prepare(dsd_opts* opts, dsd_state* state, dsd_scan_mode mode, const dsd_scan_option_values* row,
                             dsd_scan_settings* out) {
    if (g_prepare_fails) {
        ++g_prepare_failed_calls;
        return -1;
    }
    return __real_dsd_scan_mode_prepare(opts, state, mode, row, out);
}

bool
__wrap_SetFreq(dsd_socket_t sockfd, long freq) {
    (void)sockfd;
    assert(freq > 0);
    return true;
}

dsd_trunk_tune_result
__wrap_dsd_engine_scan_tune_to_freq(dsd_opts* opts, dsd_state* state, long freq, int sps, int new_channel,
                                    uint64_t* request) {
    (void)opts;
    (void)state;
    (void)sps;
    (void)new_channel;
    assert(freq > 0);
    ++g_tune_calls;
    *request = dsd_trunk_tuning_request_begin();
    g_tune_request = *request;
    if (g_tune_fails) {
        dsd_trunk_tuning_request_complete(*request, DSD_TRUNK_TUNE_RESULT_FAILED);
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    if (g_pending) {
        dsd_trunk_tuning_request_mark_ready(*request);
    } else {
        dsd_trunk_tuning_request_complete(*request, DSD_TRUNK_TUNE_RESULT_OK);
    }
    return g_pending ? DSD_TRUNK_TUNE_RESULT_PENDING : DSD_TRUNK_TUNE_RESULT_OK;
}

int
__wrap_getFrameSync(dsd_opts* opts, dsd_state* state) {
    ++g_sync_calls;
    assert(state->lcn_freq_roll == 1);
    assert(state->last_cc_sync_time >= dsd_decode_time() - 1);
    assert(state->scan_timing.reason == DSD_SCAN_STAY_HANGTIME);
    assert(state->scan_timing.span_ms == 3000U);
    /* The outgoing anchor was a minute old. The first snapshot on this frequency
     * must already contain the new visit's positive countdown. */
    assert(state->scan_timing.deadline_m > dsd_decode_now_mono_s());
    assert(fabs(state->scan_timing.started_m - state->last_cc_sync_time_m) < 1.1);
    if (g_typed) {
        assert(opts->frame_dmr == 1);
        assert(!dsd_engine_channel_scan_waiting(state));
        assert(g_tune_calls == 1);
    }
    dsd_exitflag_store(1);
    return DSD_SYNC_NONE;
}

// NOLINTEND(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)

static void
complete_pending_tune(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    if (!g_pending || !g_tune_request
        || dsd_trunk_tuning_request_status(g_tune_request, NULL) != DSD_TRUNK_TUNE_RESULT_PENDING) {
        return;
    }
    /* Wait until the pending phase was published. Bound the wait so a missing
     * publication fails instead of hanging the test. */
    ++g_wait_polls;
    assert(g_wait_polls < 10);
    if (state->scan_timing.reason == DSD_SCAN_STAY_RETUNE_PENDING) {
        assert(state->scan_timing.deadline_m < 0.0);
        g_pending_seen = 1;
        dsd_trunk_tuning_request_complete(g_tune_request, DSD_TRUNK_TUNE_RESULT_OK);
    }
}

static int
start_scan(dsd_opts* opts, dsd_state* state, void* context) {
    (void)context;
    opts->scanner_mode = 1;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "scan.csv"); /* an imported list */
    opts->use_rigctl = 1;
    opts->setmod_bw = 0;
    opts->trunk_hangtime = 2.0f;
    state->last_cc_sync_time = dsd_decode_time() - 60;
    state->last_cc_sync_time_m = dsd_decode_now_mono_s() - 60.0;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 0;
    *dsd_state_trunk_lcn_slot(state, 0) = 150000000;
    *dsd_state_trunk_lcn_slot(state, 1) = 151000000;
    if (g_typed) {
        assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    }
    if (g_stage_before_loop) {
        assert(dsd_engine_channel_scan_step(opts, state) == 0);
        assert(dsd_engine_channel_scan_waiting(state));
    }
    return 0;
}

static void
test_scan_retune_publication(int typed, int pending, int staged) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    initOpts(opts);
    initState(state);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", "m17udp");
    DSD_SNPRINTF(opts->audio_out_dev, sizeof(opts->audio_out_dev), "%s", "null");
    opts->audio_in_type = AUDIO_IN_NULL;
    opts->audio_out_type = 9;
    g_typed = typed;
    g_pending = pending;
    g_stage_before_loop = staged;
    g_sync_calls = g_tune_calls = 0;
    g_tune_request = 0U;
    g_wait_polls = g_pending_seen = 0;
    dsd_runtime_set_control_pump(complete_pending_tune);
    const dsd_engine_lifecycle_hooks hooks = {.start = start_scan};
    assert(dsd_engine_run_with_lifecycle(opts, state, &hooks) == 0);
    assert(g_sync_calls == 1);
    assert(g_pending_seen == pending);
    dsd_runtime_set_control_pump(NULL);
    freeState(state);
    free(state);
    free(opts);
}

/* The -Y step compares whole decode seconds against the hangtime anchor: hold the decode clock (wall and monotonic
 * alike) at @p second. */
static void
decode_clock_at_s(uint64_t second) {
    dsd_decode_clock_use_test(second * 1000000000ULL);
}

static void
test_legacy_deadline_matches_rotation(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    initOpts(opts);
    initState(state);
    opts->scanner_mode = 1;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "scan.csv"); /* an imported list */
    state->lcn_freq_count = 2;
    /* Zero-frequency rows advance the visit without needing a physical tuner. */
    *dsd_state_trunk_lcn_slot(state, 0) = 0;
    const float budgets[] = {0.0f, 0.25f, 2.0f, 2.5f};
    for (size_t i = 0; i < sizeof(budgets) / sizeof(budgets[0]); ++i) {
        opts->trunk_hangtime = budgets[i];
        state->lcn_freq_roll = 0;
        state->last_cc_sync_time = 100;
        dsd_engine_scan_y_timing_tick(opts, state, 1000.0, 100.0);
        const double deadline = state->scan_timing.deadline_m;
        assert(deadline > 1000.0);
        const uint64_t hold_s = 100U + (uint64_t)(deadline - 1000.0) - 1U;
        decode_clock_at_s(hold_s);
        noCarrier(opts, state);
        assert(state->lcn_freq_roll == 0);
        decode_clock_at_s(hold_s + 1U);
        noCarrier(opts, state);
        assert(state->lcn_freq_roll == 1);
    }
    dsd_decode_clock_use_system();
    freeState(state);
    free(state);
    free(opts);
}

/* Issue #526: an untyped -Y row on the analog monitor holds on its carrier under the hangtime rule.
 * The published "Carrier" deadline is the instant the real noCarrier() step hops, with audio output
 * off and a global --scan-voice-only on: neither the audio write nor the voice gate has a say. */
static void
test_analog_carrier_deadline_matches_rotation(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    initOpts(opts);
    initState(state);
    opts->scanner_mode = 1;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "scan.csv"); /* an imported list */
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->audio_out = 0;
    opts->scan_voice_only = 1;
    opts->trunk_hangtime = 1.0f;
    state->lcn_freq_count = 2;
    *dsd_state_trunk_lcn_slot(state, 0) = 0;
    state->analog_rx.carrier_open = 1;
    state->lcn_freq_roll = 0;
    state->last_cc_sync_time = 100;
    dsd_scan_voice_gate_note_retune(state, 999.0);
    dsd_scan_voice_gate_tick(opts, state, 1, 1000.0);
    assert(!dsd_scan_voice_gate_owns_step(opts, state));
    dsd_engine_scan_y_timing_tick(opts, state, 1000.0, 100.0);
    assert(state->scan_timing.reason == DSD_SCAN_STAY_CARRIER);
    const double deadline = state->scan_timing.deadline_m;
    assert(deadline > 1000.0);
    const uint64_t hold_s = 100U + (uint64_t)(deadline - 1000.0) - 1U;
    decode_clock_at_s(hold_s);
    noCarrier(opts, state);
    assert(state->lcn_freq_roll == 0);
    decode_clock_at_s(hold_s + 1U);
    noCarrier(opts, state);
    assert(state->lcn_freq_roll == 1);
    dsd_decode_clock_use_system();
    freeState(state);
    free(state);
    free(opts);
}

static void
test_protocol_hangtime_publication(const char* protocol, float configured_hangtime) {
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof(path), "scan-timing");
    assert(fd >= 0);
    FILE* file = dsd_test_fdopen(fd, "w");
    assert(file);
    DSD_FPRINTF(file,
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                "test,%s,851000000,,3000,,\n",
                protocol);
    assert(fclose(file) == 0);
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    initOpts(opts);
    initState(state);
    /* No sound card: initOpts() picks the PulseAudio output, which a scan opens (dsd_engine_scan_ensure_output()), and
       libpulse then makes a runtime folder in TMPDIR wherever XDG_RUNTIME_DIR is unset. */
    opts->audio_out_type = 9;
    opts->trunk_scan_enabled = 1;
    opts->use_rigctl = 1;
    opts->trunk_hangtime = configured_hangtime;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s", path);
    opts->trunk_scan_list_count = 1;
    char err[256] = {0};
    g_pending = 0;
    /* The scan's own stamps, the SM stamps below and every tick read one decode instant. */
    decode_clock_at_s(5000U);
    assert(dsd_engine_trunk_scan_init(opts, state, err, sizeof(err)) == 0);
    const double now = dsd_decode_now_mono_s();
    if (strcmp(protocol, "p25-trunk") == 0) {
        p25_sm_ctx_t* ctx = dsd_engine_trunk_scan_active_p25_ctx();
        assert(ctx && ctx->config.hangtime_s == 7.0);
        ctx->state = P25_SM_TUNED;
        ctx->cc_tune_pending = 0;
        ctx->vc_freq_hz = 852000000;
        ctx->t_tune_m = now;
        ctx->config.grant_timeout_s = 30.0;
    } else {
        dmr_sm_ctx_t* ctx = dsd_engine_trunk_scan_active_dmr_ctx();
        assert(ctx && ctx->hangtime_s == 7.0);
        ctx->state = DMR_SM_TUNED;
        ctx->cc_tune_request_id = 0U;
        ctx->t_tune_m = now;
        ctx->t_voice_m = now;
    }
    opts->trunk_is_tuned = 1;
    dsd_engine_trunk_scan_tick(opts, state);
    assert(state->scan_timing.reason == DSD_SCAN_STAY_CALL_FOLLOW);
    assert(state->scan_timing.hang_ms == 7000U);
    dsd_app_scan_timing view;
    assert(dsd_app_scan_timing_view(opts, state, now, &view) == 1);
    assert(view.show_hang && view.hang_ms == 7000U);
    if (strcmp(protocol, "p25-trunk") == 0) {
        /* The optional error hold extends the same protocol budget. */
        state->p25_p1_voice_err_hist_count = 1;
        state->p25_p1_voice_err_hist_sum = 20;
        dsd_engine_trunk_scan_tick(opts, state);
        assert(state->scan_timing.hang_ms == 8500U);
    }
    state->p25_p1_voice_err_hist_count = 0;
    state->p25_p1_voice_err_hist_sum = 0;
    const double large_hangtimes[] = {172800.0, 1.0e9};
    for (size_t i = 0; i < sizeof(large_hangtimes) / sizeof(large_hangtimes[0]); ++i) {
        if (strcmp(protocol, "p25-trunk") == 0) {
            p25_sm_ctx_t* ctx = dsd_engine_trunk_scan_active_p25_ctx();
            assert(ctx);
            ctx->config.hangtime_s = large_hangtimes[i];
        } else {
            dmr_sm_ctx_t* ctx = dsd_engine_trunk_scan_active_dmr_ctx();
            assert(ctx);
            ctx->hangtime_s = large_hangtimes[i];
        }
        dsd_engine_trunk_scan_tick(opts, state);
        assert(state->scan_timing.hang_ms == (i == 0 ? 172800000U : UINT32_MAX));
    }
    dsd_engine_trunk_scan_shutdown(opts, state);
    dsd_decode_clock_use_system();
    assert(state->scan_timing.hang_ms == 0U);
    freeState(state);
    free(state);
    free(opts);
    assert(remove(path) == 0);
}

/* A -Y list of @p count DMR rows (@p placeholder_row a zero-frequency placeholder, -1 for none), -t 2, the visit cap
 * and the voice-only scan off, at decode time 7000 s: row 0 on air, then row 1's tune lands stale (the row edited while
 * it was pending) and its restaged tune fails (issue #899). The receiver moved with no row committed on it: frames are
 * held and the gate stays closed until a row commits, and the cursor is past row 1. Returns the tune count then. */
static int
owed_scan_setup(dsd_opts* opts, dsd_state* state, int count, int placeholder_row, float hangtime) {
    initOpts(opts);
    initState(state);
    opts->audio_out_type = 9;
    opts->scanner_mode = 1;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "scan.csv"); /* an imported list */
    opts->trunk_hangtime = hangtime;
    opts->scan_max_visit_ms = 0;
    opts->scan_voice_only = 0;
    state->lcn_freq_count = count;
    for (int row = 0; row < count; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = row == placeholder_row ? 0 : 150000000 + 1000000 * row;
        assert(dsd_channel_mode_set(state, (size_t)row, DSD_SCAN_MODE_DMR) == 0);
    }
    decode_clock_at_s(7000U);
    g_tune_calls = 0;
    g_tune_fails = 0;
    g_pending = 0;
    assert(dsd_engine_channel_scan_step(opts, state) == 1); /* row 0 on air */
    g_pending = 1;
    assert(dsd_engine_channel_scan_step(opts, state) == 0 && dsd_engine_channel_scan_waiting(state));
    dsd_scan_row_edit_value value;
    DSD_MEMSET(&value, 0, sizeof value);
    value.squelch_db = -40;
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 1, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           == DSD_SCAN_ROW_EDIT_STORED);
    dsd_trunk_tuning_request_complete(g_tune_request, DSD_TRUNK_TUNE_RESULT_OK);
    g_pending = 0;
    g_tune_fails = 1;
    for (int i = 0; i < 4 && dsd_engine_channel_scan_waiting(state); i++) {
        (void)dsd_engine_channel_scan_pending(opts, state);
    }
    assert(g_tune_calls == 3 && !dsd_engine_channel_scan_waiting(state));
    assert(dsd_engine_channel_scan_service_sync(opts, state) == 0); /* the commit owed holds frames */
    assert(state->lcn_freq_roll == 2);
    (void)dsd_engine_scan_entry_take_failure(state, NULL);
    g_tune_fails = 0;
    return g_tune_calls;
}

/* While set, owed_scan_second() stamps no sync: the row's carrier has gone quiet. */
static int g_owed_scan_quiet;

/* Second @p second of a busy row whose commit the scan owes: its sync, as frame_sync_try_dmr_bs_data() stamps it (none
 * while g_owed_scan_quiet), the scan's service (which holds the frame while the commit is owed), then @p passes main
 * passes at that same decode time, each the engine's real no-carrier step, the service and the -Y timing publication.
 * Returns 1 once a row has committed (the service passes frames again). */
static int
owed_scan_second(dsd_opts* opts, dsd_state* state, uint64_t second, int passes) {
    decode_clock_at_s(second);
    if (!g_owed_scan_quiet) {
        state->last_cc_sync_time = dsd_decode_time();
        state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    }
    if (dsd_engine_channel_scan_service_sync(opts, state)) {
        return 1;
    }
    for (int pass = 0; pass < passes; pass++) {
        noCarrier(opts, state);
        if (dsd_engine_channel_scan_service_sync(opts, state)) {
            return 1;
        }
        dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), dsd_decode_now_realtime_s());
    }
    return 0;
}

/* Whether the -Y timing publication counts down the owed commit's recovery to @p deadline_m (a retune retry, -t long). */
static int
owed_scan_publishes(const dsd_state* state, double deadline_m) {
    const dsd_scan_timing_publication* t = &state->scan_timing;
    return t->reason == (uint8_t)DSD_SCAN_STAY_RETUNE_RETRY && fabs(t->deadline_m - deadline_m) < 1e-6
           && fabs(t->started_m - (deadline_m - 2.0)) < 1e-6 && t->span_ms == 2000U;
}

static void
owed_scan_teardown(dsd_opts* opts, dsd_state* state) {
    state->lcn_scan_hold = 0U;
    dsd_engine_channel_scan_leave(opts, state);
    dsd_decode_clock_use_system();
    freeState(state);
    free(state);
    free(opts);
}

/*
 * Issue #899 (targeted review of round 10): the owed commit of owed_scan_setup(). The row keeps syncing (a busy
 * carrier: each sync refreshes the hangtime anchor before the owed commit discards the frame). The engine's real
 * no-carrier step decides every pass: it recovers on a pace of its own (-t after the failure), held or not, never
 * before it, and the row it lands commits; a hold then keeps that row. Before, the refreshed anchor kept the step from
 * ever coming. Round 12: the -Y timing publication both frontends read counts down to that step (a retune retry), not
 * to a hangtime deadline each sync moves on.
 */
static void
test_owed_commit_recovers_under_continuing_sync(int held) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    const int tunes_before = owed_scan_setup(opts, state, 3, -1, 2.0f);
    if (held) {
        state->lcn_scan_hold = 1U;
    }
    int recovered_at = -1;
    double published_m = -1.0;
    int published_retry = 1;
    for (int s = 0; s <= 30; s++) {
        if (owed_scan_second(opts, state, 7000U + (uint64_t)s, 1)) {
            recovered_at = s;
            break;
        }
        if (s < 2) {
            assert(g_tune_calls == tunes_before); /* paced: no step before -t has run since the failure */
        }
        published_retry = published_retry && state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_RETUNE_RETRY;
        if (s == 0) {
            published_m = state->scan_timing.deadline_m;
        } else if (fabs(state->scan_timing.deadline_m - published_m) > 1e-6) {
            published_retry = 0; /* the countdown moved */
        }
    }
    if (recovered_at < 0 || recovered_at > 3) {
        DSD_FPRINTF(stderr, "%s scan: an owed commit under continuing sync recovered at %d s (tunes %d), want 2-3 s\n",
                    held ? "held" : "unheld", recovered_at, g_tune_calls - tunes_before);
        assert(0);
    }
    assert(g_tune_calls == tunes_before + 1);
    const double step_m = dsd_decode_now_mono_s();
    if (!published_retry || fabs(published_m - step_m) > 1e-6) {
        DSD_FPRINTF(stderr,
                    "%s scan: the timing publication counted down to %.3f (retune retry throughout: %d), but the "
                    "owed commit's recovery stepped at %.3f\n",
                    held ? "held" : "unheld", published_m, published_retry, step_m);
        assert(0);
    }
    if (held) {
        assert(state->lcn_scan_hold && dsd_engine_channel_scan_hold_keeps_row(state));
    }
    owed_scan_teardown(opts, state);
}

/*
 * Issue #899 (targeted review of round 11): the timed step that recovers an owed commit stages no tune -- it parks on
 * a zero-frequency placeholder (@p prepare_fails 0), or the row it starts is not prepared (@p prepare_fails 1) -- so
 * the commit is still owed after it. The next recovery step waits -t from that step: two passes at the step's own
 * decode time take one step, not two, and the placeholder keeps its dwell (-t 2), as does a row whose preparation keeps
 * failing (one attempt per pace). Before, the deadline stayed expired: the very next pass stepped again (the row after
 * the placeholder tuned at once; the failing row retried on every pass). The publication counts down to the next step.
 */
static void
test_owed_recovery_step_staging_no_tune(int prepare_fails) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    const int tunes_before = owed_scan_setup(opts, state, 4, prepare_fails ? -1 : 2, 2.0f);
    g_prepare_failed_calls = 0;
    g_prepare_fails = prepare_fails;
    for (uint64_t s = 0; s < 2; s++) {
        assert(!owed_scan_second(opts, state, 7000U + s, 1));
    }
    assert(g_tune_calls == tunes_before && g_prepare_failed_calls == 0);
    /* The recovery step at 7002 s, and a second pass at that same decode time. */
    const int recovered = owed_scan_second(opts, state, 7002U, 2);
    const int step_tunes = g_tune_calls - tunes_before;
    const int step_failures = g_prepare_failed_calls;
    if (recovered || step_tunes != 0 || step_failures != prepare_fails
        || state->lcn_freq_roll != (prepare_fails ? 2 : 3)) {
        DSD_FPRINTF(
            stderr,
            "%s: two passes at the recovery step's decode time: recovered %d, tunes %d, failed preparations %d, "
            "cursor %d; want one step (no tune, %d failed preparation, cursor %d)\n",
            prepare_fails ? "unprepared row" : "placeholder", recovered, step_tunes, step_failures,
            state->lcn_freq_roll, prepare_fails, prepare_fails ? 2 : 3);
        assert(0);
    }
    assert(owed_scan_publishes(state, dsd_decode_now_mono_s() + 2.0));
    assert(!owed_scan_second(opts, state, 7003U, 2));
    assert(g_tune_calls == tunes_before && g_prepare_failed_calls == prepare_fails);
    if (prepare_fails) {
        /* The row still not prepared: one more attempt, at the next pace, and the one after it waits again. */
        assert(!owed_scan_second(opts, state, 7004U, 2) && g_prepare_failed_calls == 2);
        assert(owed_scan_publishes(state, dsd_decode_now_mono_s() + 2.0));
        assert(!owed_scan_second(opts, state, 7005U, 2) && g_prepare_failed_calls == 2);
        g_prepare_fails = 0;
        assert(owed_scan_second(opts, state, 7006U, 1));
    } else {
        /* The placeholder's dwell ends at -t: the row after it tunes, lands and commits. */
        assert(owed_scan_second(opts, state, 7004U, 1));
        assert(state->lcn_freq_roll == 4);
    }
    assert(g_tune_calls == tunes_before + 1);
    owed_scan_teardown(opts, state);
}

/*
 * Issue #899 (push-gate review r13t): the recovery step of owed_scan_setup()'s commit fails its row's preparation with
 * the carrier gone quiet (its last sync at 7000 s, -t 2, cap and voice-only off). The step at 7002 arms the next for
 * 7004, and that armed recovery governs the timed step until then: the hangtime rule, run out since 7003, takes no step
 * before it (before, it retried at 7003 and on every pass after). The publication's "Retune retry" deadline is the next
 * attempt.
 */
static void
test_owed_recovery_cooldown_with_sync_stopped(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    const int tunes_before = owed_scan_setup(opts, state, 4, -1, 2.0f);
    state->last_cc_sync_time = dsd_decode_time(); /* 7000 s */
    state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    g_owed_scan_quiet = 1;
    g_prepare_failed_calls = 0;
    g_prepare_fails = 1;
    for (uint64_t s = 0; s < 2; s++) {
        assert(!owed_scan_second(opts, state, 7000U + s, 2));
    }
    assert(g_prepare_failed_calls == 0);
    assert(!owed_scan_second(opts, state, 7002U, 2) && g_prepare_failed_calls == 1);
    const double next_m = dsd_decode_now_mono_s() + 2.0;
    assert(owed_scan_publishes(state, next_m));
    const int at_7003 = (owed_scan_second(opts, state, 7003U, 2), g_prepare_failed_calls);
    if (at_7003 != 1 || !owed_scan_publishes(state, next_m)) {
        DSD_FPRINTF(stderr,
                    "quiet carrier: %d failed preparations by 7003 s, want 1 (the next attempt at the published %.3f, "
                    "publication deadline %.3f)\n",
                    at_7003, next_m, state->scan_timing.deadline_m);
        assert(0);
    }
    assert(!owed_scan_second(opts, state, 7004U, 2) && g_prepare_failed_calls == 2);
    assert(owed_scan_publishes(state, dsd_decode_now_mono_s() + 2.0));
    g_prepare_fails = 0;
    assert(!owed_scan_second(opts, state, 7005U, 2));
    assert(owed_scan_second(opts, state, 7006U, 1));
    assert(g_tune_calls == tunes_before + 1);
    g_owed_scan_quiet = 0;
    owed_scan_teardown(opts, state);
}

/*
 * Issue #899 (push-gate review r13t): the publication counts down the recovery that was armed. With -t 10 the owed
 * commit's recovery is armed at 7000 s for 7010; one second later -t is edited to 1 s (as DSD_APP_CMD_HANGTIME_SET's
 * svc_set_hangtime() writes it). The row reads 9 s left of 10, not 9 s of 1, and the step still waits for 7010.
 */
static void
test_owed_recovery_publishes_the_armed_span(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    const int tunes_before = owed_scan_setup(opts, state, 3, -1, 10.0f);
    const double armed_m = dsd_decode_now_mono_s();
    assert(!owed_scan_second(opts, state, 7000U, 1));
    decode_clock_at_s(7001U);
    opts->trunk_hangtime = 1.0f;
    assert(!owed_scan_second(opts, state, 7001U, 1));
    const dsd_scan_timing_publication* t = &state->scan_timing;
    const double left_s = t->deadline_m - dsd_decode_now_mono_s();
    if (t->reason != (uint8_t)DSD_SCAN_STAY_RETUNE_RETRY || fabs(t->deadline_m - (armed_m + 10.0)) > 1e-6
        || fabs(t->started_m - armed_m) > 1e-6 || t->span_ms != 10000U || fabs(left_s - 9.0) > 1e-6) {
        DSD_FPRINTF(stderr,
                    "after a -t edit to 1 s: the row reads %.3f s left of %u ms (started %.3f), want 9 s of 10000\n",
                    left_s, t->span_ms, t->started_m - armed_m);
        assert(0);
    }
    for (uint64_t s = 2; s < 10; s++) {
        assert(!owed_scan_second(opts, state, 7000U + s, 1));
    }
    assert(g_tune_calls == tunes_before);
    assert(owed_scan_second(opts, state, 7010U, 1));
    owed_scan_teardown(opts, state);
}

/* An -fA session on audio input behind a rigctl peer, in a -Y scan of two DMR rows, at decode time 7000 s with the
 * opening carrier up and -t run out; @p cap_ms the visit cap (0: none). The monitor has an analog call open. */
static void
opening_scan_setup(dsd_opts* opts, dsd_state* state, float hangtime, int cap_ms) {
    initOpts(opts);
    initState(state);
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    opts->audio_out_type = 9;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->use_rigctl = 1; /* a peer moves what the session hears */
    opts->setmod_bw = 0;
    opts->scanner_mode = 1;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "scan.csv"); /* an imported list */
    opts->trunk_hangtime = hangtime;
    opts->scan_max_visit_ms = cap_ms;
    state->lcn_freq_count = 2;
    for (int row = 0; row < 2; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000 + 1000000 * row;
        assert(dsd_channel_mode_set(state, (size_t)row, DSD_SCAN_MODE_DMR) == 0);
    }
    decode_clock_at_s(7000U);
    state->last_cc_sync_time = dsd_decode_time() - 60;
    state->last_cc_sync_time_m = dsd_decode_now_mono_s() - 60.0;
    state->analog_rx.carrier_open = 1;
    g_tune_calls = 0;
    g_pending = 0;
    g_tune_fails = 1;
}

/* One main pass at decode time @p second: the visit's tick, the engine's no-carrier step and the timing publication. */
static void
opening_scan_pass(dsd_opts* opts, dsd_state* state, uint64_t second) {
    decode_clock_at_s(second);
    dsd_engine_scan_visit_tick(opts, state, dsd_decode_now_mono_s());
    noCarrier(opts, state);
    dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), dsd_decode_now_realtime_s());
}

static void
opening_scan_teardown(dsd_opts* opts, dsd_state* state) {
    g_tune_fails = 0;
    g_pending = 0;
    dsd_engine_channel_scan_leave(opts, state);
    dsd_decode_clock_use_system();
    freeState(state);
    free(state);
    free(opts);
}

/* Whether the publication counts down to @p deadline_s as a retune retry, with no visit cap running beside it. */
static int
opening_scan_publishes_retry(const dsd_state* state, uint64_t deadline_s) {
    const dsd_scan_timing_publication* t = &state->scan_timing;
    return t->reason == (uint8_t)DSD_SCAN_STAY_RETUNE_RETRY && fabs(t->deadline_m - (double)deadline_s) < 1e-6
           && t->visit_deadline_m < 0.0;
}

/*
 * Issue #1195: a typed scan on an analog session whose first row's tune fails (@p late: after pending 3 s) while the
 * opening carrier plays on. That carrier does not hold the scan, so the attempts are spaced: one each -t, at least a
 * second (-t 0), from when the last one ended, and the countdown runs to the next. A visit cap (@p cap_ms) that runs out
 * meanwhile neither steps nor shows. A hold keeps the scan there and says so.
 */
static void
test_opening_retry_is_paced(int late, float hangtime, int cap_ms) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opening_scan_setup(opts, state, hangtime, cap_ms);
    g_pending = late;
    g_tune_fails = !late;
    opening_scan_pass(opts, state, 7000U);
    assert(state->scan_y_opening_stay == 1U && g_tune_calls == 1);
    uint64_t ended_s = 7000U;
    if (late) {
        assert(dsd_engine_channel_scan_waiting(state));
        ended_s = 7003U;
        decode_clock_at_s(ended_s);
        dsd_trunk_tuning_request_complete(g_tune_request, DSD_TRUNK_TUNE_RESULT_FAILED);
        (void)dsd_engine_channel_scan_pending(opts, state);
        assert(!dsd_engine_channel_scan_waiting(state));
    }
    const uint64_t span_s = hangtime >= 1.0f ? (uint64_t)hangtime : 1U;
    for (uint64_t s = 0; s < span_s; s++) {
        for (int pass = 0; pass < 3; pass++) {
            opening_scan_pass(opts, state, ended_s + s);
            assert(g_tune_calls == 1 && opening_scan_publishes_retry(state, ended_s + span_s));
        }
    }
    state->lcn_scan_hold = 1U;
    dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), dsd_decode_now_realtime_s());
    assert(state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_MANUAL_HOLD);
    state->lcn_scan_hold = 0U;

    /* The next attempt lands. With a visit cap the abandoned step reopened the ordinary windows too
       (no_carrier_rearm_abandoned_scan()), whose whole-second hangtime ends a second later. */
    g_pending = 0;
    g_tune_fails = 0;
    opening_scan_pass(opts, state, ended_s + span_s + (cap_ms ? 1U : 0U));
    assert(g_tune_calls == 2 && opts->frame_dmr == 1 && !opts->analog_only && state->scan_y_opening_stay == 0U);
    opening_scan_teardown(opts, state);
}

/* The operator's own steps count as attempts (issue #1195): one refused starts the wait over, and the timed step does
 * not follow it at the same pass. */
static void
test_opening_retry_waits_after_a_refused_manual_step(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opening_scan_setup(opts, state, 5.0f, 0);
    opening_scan_pass(opts, state, 7000U);
    assert(g_tune_calls == 1);
    decode_clock_at_s(7001U);
    (void)dsd_engine_channel_scan_step_manual_dir(opts, state, 1);
    assert(g_tune_calls == 2);
    for (uint64_t s = 7001U; s < 7006U; s++) {
        opening_scan_pass(opts, state, s);
        assert(g_tune_calls == 2 && opening_scan_publishes_retry(state, 7006U));
    }
    opening_scan_pass(opts, state, 7006U);
    assert(g_tune_calls == 3);
    opening_scan_teardown(opts, state);
}

/* The wait is the opening stay's (issue #1195): the session switched to a digital mode has no such stay, and its visit
 * cap steps it as ever. */
static void
test_opening_retry_ends_with_its_stay(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opening_scan_setup(opts, state, 20.0f, 1000);
    opening_scan_pass(opts, state, 7000U);
    assert(g_tune_calls == 1 && state->scan_y_opening_stay == 1U);
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    int stepped_at = 0;
    for (uint64_t s = 1; s <= 4 && !stepped_at; s++) {
        opening_scan_pass(opts, state, 7000U + s);
        stepped_at = g_tune_calls > 1 ? (int)s : 0;
    }
    assert(state->scan_y_opening_stay == 0U && stepped_at >= 1 && stepped_at <= 3);
    opening_scan_teardown(opts, state);
}

/* An attempt at the first row refused before the receiver moved leaves the call the monitor plays open (issue #1195);
 * once a row lands, the call ends with the move. */
static void
test_refused_opening_attempt_keeps_the_call(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opening_scan_setup(opts, state, 5.0f, 0);
    dsd_engine_channel_scan_note_opening_stay(opts, state);
    const dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                       .slot = 0U,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = 1195U,
                                       .observed_m = dsd_decode_now_mono_s()};
    assert(dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_snapshot snapshot;
    assert(dsd_call_state_get(state, 0U, &snapshot) > 0 && snapshot.phase == DSD_CALL_PHASE_ACTIVE);
    const uint64_t epoch = snapshot.epoch;
    assert(dsd_engine_channel_scan_step(opts, state) < 0 && g_tune_calls == 1);
    assert(dsd_call_state_get(state, 0U, &snapshot) > 0 && snapshot.phase == DSD_CALL_PHASE_ACTIVE
           && snapshot.epoch == epoch);
    g_tune_fails = 0;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(dsd_call_state_get(state, 0U, &snapshot) <= 0 || snapshot.phase != DSD_CALL_PHASE_ACTIVE);
    opening_scan_teardown(opts, state);
}

/*
 * Issue #899 (push-gate review r13t): a healthy digital -Y pass pays nothing for the owed-commit recovery. A typed DMR
 * row committed and syncing (no recovery owed, nothing avoided, no visit cap): the engine's real no-carrier decision
 * stays, and the decode monotonic clock reads and the -Y scan's extension lookups it makes are counted
 * (test-only wraps). The counts are this pass's own: one more clock read (a rule sampling the clock apart from the
 * forced rules' one sample) or one more lookup (a recovery check that looks the scan up unarmed) fails. The counts are
 * checked with @p counts set, by the count-only ENGINE_SCAN_TIMING_COST entry (main()'s --cost); ENGINE_SCAN_TIMING
 * runs the pass and its tick for their behaviour alone.
 */
static void
test_healthy_digital_pass_costs(int counts) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    initOpts(opts);
    initState(state);
    opts->audio_out_type = 9;
    opts->scanner_mode = 1;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "scan.csv"); /* an imported list */
    opts->trunk_hangtime = 2.0f;
    opts->scan_max_visit_ms = 0;
    opts->scan_voice_only = 0;
    state->lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000 + 1000000 * row;
        assert(dsd_channel_mode_set(state, (size_t)row, DSD_SCAN_MODE_DMR) == 0);
    }
    decode_clock_at_s(7000U);
    g_tune_calls = 0;
    g_pending = 0;
    assert(dsd_engine_channel_scan_step(opts, state) == 1); /* row 0 on air */
    decode_clock_at_s(7001U);
    state->last_cc_sync_time = dsd_decode_time();
    state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    assert(dsd_engine_channel_scan_service_sync(opts, state) == 1 && !state->lcn_owed_recovery_armed);
    g_mono_reads = 0;
    g_scan_ext_lookups = 0;
    noCarrier(opts, state);
    const int reads = g_mono_reads;
    const int lookups = g_scan_ext_lookups;
    assert(g_tune_calls == 1); /* it stayed */
    if (counts && (reads != kHealthyPassMonoReads || lookups != kHealthyPassScanLookups)) {
        DSD_FPRINTF(stderr, "a healthy digital -Y pass: %d decode clock reads and %d -Y scan lookups, want %d and %d\n",
                    reads, lookups, kHealthyPassMonoReads, kHealthyPassScanLookups);
        assert(0);
    }
    /* The pass's -Y timing publication: no call for the owed recovery's window, and its own lookups and reads. */
    g_mono_reads = 0;
    g_scan_ext_lookups = 0;
    g_owed_window_calls = 0;
    dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), dsd_decode_now_realtime_s());
    const int tick_reads = g_mono_reads - 1;
    if (counts
        && (g_owed_window_calls != 0 || tick_reads != kHealthyTickMonoReads
            || g_scan_ext_lookups != kHealthyTickScanLookups)) {
        DSD_FPRINTF(stderr,
                    "a healthy digital -Y tick: %d owed-window calls, %d decode clock reads and %d -Y scan lookups, "
                    "want 0, %d and %d\n",
                    g_owed_window_calls, tick_reads, g_scan_ext_lookups, kHealthyTickMonoReads,
                    kHealthyTickScanLookups);
        assert(0);
    }
    dsd_engine_channel_scan_leave(opts, state);
    dsd_decode_clock_use_system();
    freeState(state);
    free(state);
    free(opts);
}

/* ENGINE_SCAN_TIMING_COST: the --wrap cost counts alone (issue #899). Like every --wrap test, an LTO test build disables
   it (cmake/TestLtoWrap.cmake). */
static int
scan_timing_cost_cases(void) {
    test_healthy_digital_pass_costs(1);
    return 0;
}

int
main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--cost") == 0) {
        return scan_timing_cost_cases();
    }
    test_owed_commit_recovers_under_continuing_sync(0);
    test_owed_commit_recovers_under_continuing_sync(1);
    test_owed_recovery_step_staging_no_tune(0);
    test_owed_recovery_step_staging_no_tune(1);
    test_owed_recovery_cooldown_with_sync_stopped();
    test_owed_recovery_publishes_the_armed_span();
    test_healthy_digital_pass_costs(0);
    test_opening_retry_is_paced(0, 2.0f, 0);
    test_opening_retry_is_paced(1, 2.0f, 0);
    test_opening_retry_is_paced(0, 0.0f, 0);
    test_opening_retry_is_paced(1, 5.0f, 1000);
    test_opening_retry_is_paced(0, 5.0f, 1000);
    test_opening_retry_waits_after_a_refused_manual_step();
    test_opening_retry_ends_with_its_stay();
    test_refused_opening_attempt_keeps_the_call();
    test_legacy_deadline_matches_rotation();
    test_analog_carrier_deadline_matches_rotation();
    test_scan_retune_publication(0, 0, 0);
    test_scan_retune_publication(1, 0, 0);
    test_scan_retune_publication(1, 1, 0);
    test_scan_retune_publication(1, 1, 1);
    assert(dsd_test_setenv("DSD_NEO_DMR_HANGTIME", "7", 1) == 0);
    assert(dsd_test_setenv("DSD_NEO_P25_HANGTIME", "7", 1) == 0);
    assert(dsd_test_setenv("DSD_NEO_P25P1_ERR_HOLD_PCT", "10", 1) == 0);
    assert(dsd_test_setenv("DSD_NEO_P25P1_ERR_HOLD_S", "1.5", 1) == 0);
    dsd_neo_config_init();
    test_protocol_hangtime_publication("p25-trunk", 2.0f);
    test_protocol_hangtime_publication("dmr-trunk", 2.0f);
    test_protocol_hangtime_publication("p25-trunk", 0.0f);
    test_protocol_hangtime_publication("dmr-trunk", 0.0f);
    assert(dsd_test_unsetenv("DSD_NEO_DMR_HANGTIME") == 0);
    assert(dsd_test_unsetenv("DSD_NEO_P25_HANGTIME") == 0);
    assert(dsd_test_unsetenv("DSD_NEO_P25P1_ERR_HOLD_PCT") == 0);
    assert(dsd_test_unsetenv("DSD_NEO_P25P1_ERR_HOLD_S") == 0);
    dsd_neo_config_init();
    return 0;
}
