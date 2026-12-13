// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Voice-gated scan unit tests (issue #381).
 *
 * Pins the -Y gate: off never steps, IDLE-only sync steps at qualify, voice
 * holds through the tail from the last media time even when a terminator ends
 * the call before the first gate tick, 0.10 s span debounce, policy gating
 * (blocked encrypted, private evaluator, unknown identity), DATA ignored,
 * operator hold, and visit resets. Also pins the scan timing publication the
 * Scan Timing row renders (issue #508): reason, effective windows, and a deadline
 * that agrees with dsd_scan_voice_gate_should_step() to the millisecond, and the
 * per-visit cap (issue #507): it counts the visit and nothing else, so neither a
 * refreshing sync nor unbroken voice may postpone it, while an operator hold or a
 * talkgroup hold on the call being followed suspends it outright.
 */

#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch_policy.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/scan_voice_gate.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "checked_media_test_support.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "scan_quiet.h"

static int g_failures = 0;

#define CHECK(tag, cond)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            DSD_FPRINTF(stderr, "FAIL: %s:%d: %s\n", __func__, __LINE__, (tag));                                       \
            g_failures++;                                                                                              \
        }                                                                                                              \
    } while (0)

static int
test_tune_allowed(const dsd_opts* opts, int call_type_enabled, int encrypted, int data_call) {
    if (!opts || !call_type_enabled || opts->trunk_use_allow_list) {
        return 0;
    }
    if (encrypted && opts->trunk_tune_enc_calls == 0) {
        return 0;
    }
    if (data_call && opts->trunk_tune_data_calls == 0) {
        return 0;
    }
    return 1;
}

/* The radio the stand-in radio list allows whatever the allow list says (0: none), so a case can tell which source
 * reached the evaluator. */
static uint32_t g_allowed_radio = 0U;

int
dsd_tg_policy_evaluate_group_call(const dsd_opts* opts, const dsd_state* state, uint32_t tg, uint32_t src,
                                  int encrypted, int data_call, dsd_tg_policy_decision* out) {
    (void)state;
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    out->target_id = tg;
    out->source_id = src;
    out->encrypted = encrypted;
    out->data_call = data_call;
    out->audio_allowed = 1;
    out->record_allowed = 1;
    out->stream_allowed = 1;
    out->tune_allowed = test_tune_allowed(opts, opts ? opts->trunk_tune_group_calls : 0, encrypted, data_call)
                        || (src != 0U && src == g_allowed_radio);
    return 0;
}

int
dsd_tg_policy_evaluate_private_call(const dsd_opts* opts, const dsd_state* state, uint32_t src, uint32_t dst,
                                    int encrypted, int data_call, dsd_tg_policy_decision* out) {
    (void)state;
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    out->target_id = dst;
    out->source_id = src;
    out->encrypted = encrypted;
    out->data_call = data_call;
    out->audio_allowed = 1;
    out->record_allowed = 1;
    out->stream_allowed = 1;
    out->tune_allowed = test_tune_allowed(opts, opts ? opts->trunk_tune_private_calls : 0, encrypted, data_call)
                        || (src != 0U && src == g_allowed_radio);
    return 0;
}

/* No patch table in this fixture: no supergroup is live, so the patch resolver is never asked (ENGINE_P25_PATCH_SCAN
 * runs the patched cases on the real policy). */
int
dsd_p25_patch_sg_live(const dsd_state* state, uint32_t sg) {
    (void)state;
    (void)sg;
    return 0;
}

int
dsd_p25_patch_resolve(const dsd_opts* opts, const dsd_state* state, uint32_t sg, uint32_t src, int encrypted,
                      int data_call, dsd_p25_patch_resolve_purpose purpose, dsd_p25_patch_adjust_fn adjust,
                      const void* adjust_ctx, dsd_p25_patch_resolution* out) {
    (void)opts;
    (void)state;
    (void)sg;
    (void)src;
    (void)encrypted;
    (void)data_call;
    (void)purpose;
    (void)adjust;
    (void)adjust_ctx;
    (void)out;
    g_failures++;
    return -1;
}

int
dsd_p25_patch_media_resolve(const dsd_opts* opts, const dsd_state* state, uint32_t sg, uint32_t stored, uint32_t src,
                            dsd_p25_patch_resolution* out) {
    (void)opts;
    (void)state;
    (void)sg;
    (void)stored;
    (void)src;
    (void)out;
    g_failures++;
    return -1;
}

int
dsd_p25_patch_is_current_member(const dsd_state* state, uint32_t sg, uint32_t wg) {
    (void)state;
    (void)sg;
    (void)wg;
    g_failures++;
    return 0;
}

int
dsd_p25_patch_admits_hold(const dsd_opts* opts, const dsd_state* state, uint32_t sg, uint32_t src) {
    (void)opts;
    (void)state;
    (void)sg;
    (void)src;
    g_failures++;
    return 0;
}

/* The stand-in evaluators apply the encrypted-call tuning rule themselves (test_tune_allowed()). */
int
dsd_tg_policy_encrypted_tune_denied(const dsd_opts* opts, int encrypted) {
    return encrypted && opts && opts->trunk_tune_enc_calls == 0;
}

/* The radio the stand-in radio list blocks (0: none). */
static uint32_t g_blocked_radio = 0U;

int
dsd_tg_policy_radio_blocked(const dsd_state* state, uint32_t radio_id) {
    (void)state;
    return radio_id != 0U && radio_id == g_blocked_radio;
}

/* The stand-in radio list's exact `0` row (issue #1036): it blocks a checked 0 while set; every use is counted. */
static int g_zero_row_blocks = 0;
static int g_zero_row_uses = 0;

int
dsd_tg_policy_apply_checked_zero_source(const dsd_state* state, dsd_tg_policy_decision* decision) {
    (void)state;
    g_zero_row_uses++;
    if (!decision || !g_zero_row_blocks) {
        return 0;
    }
    decision->radio_match = 1;
    decision->radio_blocked = 1;
    decision->tune_allowed = 0;
    decision->audio_allowed = 0;
    decision->record_allowed = 0;
    decision->stream_allowed = 0;
    decision->block_reasons |= DSD_TG_POLICY_BLOCK_SOURCE;
    return 1;
}

int
dsd_tg_policy_checked_zero_source_blocked(const dsd_state* state) {
    (void)state;
    g_zero_row_uses++;
    return g_zero_row_blocks;
}

/* The visit cap refuses to fire while a typed row transaction is outstanding. Only
 * scan_voice_gate.c is under test here, so the transaction is a flag the cases drive. */
static int g_scan_waiting = 0;

/* From dsp/analog_rx.c, which this fixture does not link: with no detector session there is no generation to
   compare, so the published carrier stands as it is -- exactly what the real function returns then. */
int
dsd_analog_rx_carrier_open_now(const dsd_opts* opts, const dsd_state* state) {
    return (opts && state && state->analog_rx.carrier_open) ? 1 : 0;
}

/* Issue #527, the same way: the published end of a rejected reception stands as it is while detection runs. */
int
dsd_analog_rx_rejection_ended_now(const dsd_opts* opts, const dsd_state* state) {
    return (opts && state && state->analog_rx.gate_rejected_ended && dsd_analog_tone_detection_active(opts)) ? 1 : 0;
}

/* The clock the tap sets the publication's stale deadline on: the real one unless a case sets a test clock, as a test
   build of the tap may install (0 = the real clock). */
static uint64_t g_tap_clock_ms = 0U;

/* As dsd_analog_rx_stale_now() reads it, on the tap's clock. */
int
dsd_analog_rx_stale_now(const dsd_state* state) {
    const uint64_t now = g_tap_clock_ms != 0U ? g_tap_clock_ms : dsd_realtime_mono_ms();
    return state && state->analog_rx.stale_after_ms != 0U && now > state->analog_rx.stale_after_ms;
}

int
dsd_engine_channel_scan_waiting(const dsd_state* state) {
    (void)state;
    return g_scan_waiting;
}

/* From engine/trunk_tuning.c, which this fixture does not link: when the input came back from the last retune's mute
   (0: no retune armed one, -1: still muted). */
static double g_listening_since_m = 0.0;

double
dsd_engine_scan_input_listening_since_m(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return g_listening_since_m;
}

/* From engine/channel_scan.c, which this fixture does not link: the operator hold keeps the row on air unless a case
   puts the scan on a row the operator avoided (issue #644). */
static int g_on_avoided_row = 0;

int
dsd_engine_channel_scan_hold_keeps_row(const dsd_state* state) {
    return state && state->lcn_scan_hold && !g_on_avoided_row;
}

/* From engine/channel_scan.c, which this fixture does not link: no -Y row's commit is owed here (issue #899). */
int
dsd_engine_channel_scan_owed_recovery_window(const dsd_state* state, double* deadline_m, double* span_s) {
    (void)state;
    (void)deadline_m;
    (void)span_s;
    return 0;
}

/* From engine/channel_scan.c, which this fixture does not link: with no RTL front end no row's width is refused, so the
   rows a step can land on are the usable ones of a list of the user's. */
int
dsd_engine_channel_scan_can_rotate(const dsd_opts* opts, const dsd_state* state) {
    return dsd_state_trunk_lcn_user_list_present(opts, state) && dsd_state_trunk_lcn_usable_count(state) >= 2;
}

/* From engine/channel_scan.c and engine/scan_quiet.c, which this fixture does not link: skip-silent stays off here, so
   the -Y timing writer never asks for the quiet check's status (issue #834). */
int
dsd_engine_channel_scan_on_air_row(const dsd_state* state) {
    (void)state;
    return -1;
}

int
scan_quiet_stay_shows_status(uint8_t stay_reason) {
    (void)stay_reason;
    return 0;
}

void
scan_quiet_timing_fill(const dsd_opts* opts, dsd_state* state, const scan_quiet_visit_ref* ref,
                       dsd_scan_timing_publication* report) {
    (void)opts;
    (void)state;
    (void)ref;
    (void)report;
}

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
} gate_fixture;

static dsd_opts g_opts;
static dsd_state g_state;

static int
fixture_init(gate_fixture* fix) {
    /* The avoid store is heap-backed; release it before the memset drops the pointer. */
    dsd_state_trunk_lcn_avoid_free(&g_state);
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    DSD_MEMSET(&g_state, 0, sizeof(g_state));
    g_scan_waiting = 0;
    g_on_avoided_row = 0;
    if (dsd_call_state_ensure(&g_state) <= 0) {
        return -1;
    }
    g_opts.trunk_tune_group_calls = 1;
    g_opts.trunk_tune_private_calls = 1;
    g_opts.trunk_tune_data_calls = 0;
    g_opts.trunk_tune_enc_calls = 1;
    g_opts.scanner_mode = 1;
    g_opts.scan_voice_only = 1;
    g_opts.scan_voice_qualify_ms = 1000;
    g_opts.scan_voice_hold_ms = 2000;
    g_state.lcn_freq_roll = 3;
    /* Three real rows of an imported list, so dsd_engine_channel_scan_can_rotate() sees somewhere to go and the
     * per-visit cap is free to fire; the cases that need a dead end shrink the list. */
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "scan.csv");
    g_state.lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        *dsd_state_trunk_lcn_slot(&g_state, row) = 150000000 + (12500 * (long)row);
    }
    /* initState()'s seeds, which the memset above cannot express: an unanchored visit is
     * -1.0, not monotonic 0, and the bookkeeping has already seen the row on air. */
    g_state.scan_visit_since_m = -1.0;
    g_state.scan_visit_roll_seen = g_state.lcn_freq_roll;
    fix->opts = &g_opts;
    fix->state = &g_state;
    return 0;
}

static void
fixture_free(gate_fixture* fix) {
    if (!fix || !fix->state) {
        return;
    }
    dsd_state_trunk_lcn_avoid_free(fix->state);
    dsd_state_ext_free_all(fix->state);
}

static dsd_scan_voice_probe_result
probe_voice(const gate_fixture* fix) {
    dsd_scan_voice_probe_result result;
    const int rc = dsd_scan_voice_probe(fix ? fix->opts : NULL, fix ? fix->state : NULL, &result);
    CHECK("probe succeeds", rc >= 0);
    CHECK("probe status matches retained media", rc == (result.retained_media_m >= 0.0 ? 1 : 0));
    return result;
}

/* Open a voice epoch on one slot at time t with the given identity/crypto, then
 * run media at t and t + span so the caller controls the media span. */
static void
open_voice_epoch_slot(gate_fixture* fix, uint8_t slot, double t, double span, dsd_call_kind kind, uint64_t src,
                      uint64_t dst, dsd_call_crypto_state crypto) {
    dsd_call_observation obs;
    DSD_MEMSET(&obs, 0, sizeof(obs));
    obs.protocol = 1;
    obs.slot = slot;
    obs.kind = kind;
    obs.ota_source_id = src;
    obs.ota_target_id = dst;
    obs.policy_target_id = dst;
    obs.observed_m = t;
    (void)dsd_call_state_observe(fix->state, &obs, DSD_CALL_BOUNDARY_BEGIN);
    if (crypto != DSD_CALL_CRYPTO_CLEAR && crypto != DSD_CALL_CRYPTO_UNKNOWN) {
        dsd_call_crypto_update update;
        DSD_MEMSET(&update, 0, sizeof(update));
        update.classification = crypto;
        update.observed_m = t;
        (void)dsd_call_state_update_crypto(fix->state, slot, DSD_SYNC_P25P1_NEG, &update);
    }
    (void)decoded_media(fix->state, slot, 1, t);
    (void)decoded_media(fix->state, slot, 1, t + span);
}

static void
open_voice_epoch(gate_fixture* fix, double t, double span, dsd_call_kind kind, uint64_t src, uint64_t dst,
                 dsd_call_crypto_state crypto) {
    open_voice_epoch_slot(fix, 0U, t, span, kind, src, dst, crypto);
}

static void
test_gate_off_never_steps(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_voice_only = 0;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    CHECK("phase off", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_OFF);
    CHECK("gate off abstains", dsd_scan_voice_gate_owns_step(fix.opts, fix.state) == 0);
    CHECK("no step", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 200.0) == 0);
    fixture_free(&fix);
}

static void
test_idle_only_steps_at_qualify(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    CHECK("qualify phase", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_QUALIFY);
    CHECK("synced gate owns step", dsd_scan_voice_gate_owns_step(fix.opts, fix.state) != 0);
    CHECK("no early step", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 100.9) == 0);
    CHECK("steps at qualify", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 101.0) != 0);
    const dsd_scan_voice_probe_result media = probe_voice(&fix);
    CHECK("probe idle active", media.active_media_m < 0.0);
    CHECK("probe idle retained", media.retained_media_m < 0.0);
    fixture_free(&fix);
}

static void
test_never_synced_falls_back(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 0, 100.0);
    CHECK("unsynced gate abstains", dsd_scan_voice_gate_owns_step(fix.opts, fix.state) == 0);
    CHECK("no step without sync", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 500.0) == 0);
    fixture_free(&fix);
}

static void
test_voice_holds_through_tail(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    open_voice_epoch(&fix, 100.2, 0.15, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.4);
    CHECK("voice phase", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_VOICE);
    dsd_scan_voice_probe_result media = probe_voice(&fix);
    CHECK("active probe at media", fabs(media.active_media_m - 100.35) < 1e-6);
    CHECK("retained probe at media", fabs(media.retained_media_m - 100.35) < 1e-6);
    /* Sync loss ends the epoch; the tail still runs from the last media. */
    (void)dsd_call_state_end_ex(fix.state, 0, 100.5, DSD_CALL_END_SYNC_LOSS);
    media = probe_voice(&fix);
    CHECK("active probe after end", media.active_media_m < 0.0);
    CHECK("retained probe after end", fabs(media.retained_media_m - 100.35) < 1e-6);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 0, 100.6);
    CHECK("tail phase", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_TAIL);
    CHECK("holds in tail", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 101.0) == 0);
    CHECK("steps after hold", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 102.36) != 0);
    fixture_free(&fix);
}

static void
test_terminator_before_first_tick_holds(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_voice_hold_ms = 5000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    open_voice_epoch(&fix, 100.25, 0.125, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    /* DMR BS dispatch consumes the terminator before returning to the engine's first gate tick. */
    (void)dsd_call_state_end_ex(fix.state, 0, 100.5, DSD_CALL_END_TERMINATOR);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.625);
    CHECK("ended media publishes tail", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_TAIL);
    CHECK("ended media arms last frame", fabs(fix.state->scan_voice_gate_voice_m - 100.375) < 1e-6);
    CHECK("retained media owns step", dsd_scan_voice_gate_owns_step(fix.opts, fix.state) != 0);
    CHECK("custom hold remains before boundary", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 105.374) == 0);
    CHECK("custom hold expires at boundary", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 105.375) != 0);
    fixture_free(&fix);
}

static void
test_span_debounce(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    open_voice_epoch(&fix, 100.0, 0.05, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    dsd_scan_voice_probe_result media = probe_voice(&fix);
    CHECK("short active span ignored", media.active_media_m < 0.0);
    CHECK("short retained span ignored", media.retained_media_m < 0.0);
    (void)decoded_media(fix.state, 0, 1, 100.2);
    media = probe_voice(&fix);
    CHECK("long active span counts", media.active_media_m > 0.0);
    CHECK("long retained span counts", media.retained_media_m > 0.0);
    fixture_free(&fix);
}

/* Issue #890: a call's media marks, made before each frame is decoded, are no voice to the gate: frames the vocoder
 * failed or concealed mark media past the qualify window yet never qualify the row, which steps at its qualify window
 * as a silent one does. Checked media of the same call qualifies from its first frame. */
static void
test_unchecked_media_never_qualifies(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_call_observation obs;
    DSD_MEMSET(&obs, 0, sizeof(obs));
    obs.protocol = DSD_SYNC_DSTAR_VOICE_POS;
    obs.slot = 0U;
    obs.kind = DSD_CALL_KIND_VOICE;
    obs.observed_m = 100.1;
    CHECK("unchecked: a call opens", dsd_call_state_observe(fix.state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    for (int f = 0; f <= 60; f++) {
        /* 1.2 s of failed or concealed frames: the media mark each one gets before its decode, and nothing after. */
        (void)dsd_call_state_update_media(fix.state, 0U, 1, 100.1 + (0.02 * f));
        dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.1 + (0.02 * f));
    }
    dsd_scan_voice_probe_result media = probe_voice(&fix);
    CHECK("unchecked: no active media", media.active_media_m < 0.0);
    CHECK("unchecked: no retained media", media.retained_media_m < 0.0);
    CHECK("unchecked: no voice anchor", fix.state->scan_voice_gate_voice_m < 0.0);
    CHECK("unchecked: the row steps at its qualify window",
          dsd_scan_voice_gate_should_step(fix.opts, fix.state, 101.3) != 0);
    /* Good frames of the same call: checked media, which qualifies once it spans 100 ms. */
    CHECK("checked: first frame",
          dsd_call_state_note_checked_media(fix.state, 0U, DSD_SYNC_DSTAR_VOICE_NEG, 101.32) == 1);
    CHECK("checked: next frame",
          dsd_call_state_note_checked_media(fix.state, 0U, DSD_SYNC_DSTAR_VOICE_POS, 101.44) == 1);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 101.44);
    media = probe_voice(&fix);
    CHECK("checked: active media", fabs(media.active_media_m - 101.44) < 1e-6);
    CHECK("checked: voice anchor", fabs(fix.state->scan_voice_gate_voice_m - 101.44) < 1e-6);
    CHECK("checked: another protocol's frame is not this call's",
          dsd_call_state_note_checked_media(fix.state, 0U, DSD_SYNC_YSF_POS, 101.46) == 0);
    fixture_free(&fix);
}

/* Issue #890: checked media counts only for the scan visit and carrier it was read on. A call heard before the landing
 * in force -- ended, with its last frame at the very decode time the row landed -- is no voice of the row; nor is media
 * of a frame whose read began on the visit before (a frame dispatched before the landing), nor media from before a
 * carrier boundary. Media read on the visit holds it, through a sync loss too. */
static void
test_probe_binds_media_to_its_visit(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.state->scan_landing_visit = 4U; /* row A landed */
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    open_voice_epoch(&fix, 100.1, 0.4, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    (void)dsd_call_state_end_ex(fix.state, 0U, 100.5, DSD_CALL_END_TERMINATOR);
    dsd_scan_voice_probe_result media = probe_voice(&fix);
    CHECK("visit A: its call is its voice", fabs(media.retained_media_m - 100.5) < 1e-6);

    /* Row B lands at the decode time A's last frame carried. */
    fix.state->scan_landing_visit = 5U;
    dsd_scan_voice_gate_note_retune(fix.state, 100.5);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.5);
    media = probe_voice(&fix);
    CHECK("visit B: A's ended call is no voice", media.retained_media_m < 0.0 && media.active_media_m < 0.0);
    CHECK("visit B: no voice anchor", fix.state->scan_voice_gate_voice_m < 0.0);

    /* A frame whose read began on A's visit, decoded after B landed. */
    open_voice_epoch(&fix, 100.6, 0.0, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    fix.state->frame_dispatch_active = 1;
    fix.state->frame_dispatch_carrier_seq = fix.state->carrier_seq;
    fix.state->frame_dispatch_scan_visit = 4U;
    (void)dsd_call_state_note_checked_media(fix.state, 0U, 1, 100.6);
    (void)dsd_call_state_note_checked_media(fix.state, 0U, 1, 100.8);
    fix.state->frame_dispatch_active = 0;
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.8);
    media = probe_voice(&fix);
    CHECK("visit B: a frame read on A's visit is no voice", media.retained_media_m < 0.0);

    /* B's own frames: voice, kept through a sync loss. */
    open_voice_epoch(&fix, 101.0, 0.2, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    (void)dsd_call_state_end_ex(fix.state, 0U, 101.3, DSD_CALL_END_SYNC_LOSS);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 0, 101.3);
    media = probe_voice(&fix);
    CHECK("visit B: its media past a sync loss", fabs(media.retained_media_m - 101.2) < 1e-6);
    CHECK("visit B: tail", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_TAIL);

    /* A carrier boundary: what was read before it is no longer the carrier's. The tail earned stays the gate's. */
    fix.state->carrier_seq++;
    media = probe_voice(&fix);
    CHECK("another carrier: no media", media.retained_media_m < 0.0);
    CHECK("another carrier: the earned tail stays", fabs(fix.state->scan_voice_gate_voice_m - 101.2) < 1e-6);
    fixture_free(&fix);
}

/* Issue #890: the encrypted-call tuning rule needs no talkgroup. A call known encrypted, its target not decoded yet (or
 * an M17 call, outside talkgroup policy), holds nothing under --enc-lockout; with encrypted calls allowed it holds. */
static void
test_encrypted_lockout_needs_no_target(void) {
    for (int m17 = 0; m17 <= 1; m17++) {
        for (int allowed = 0; allowed <= 1; allowed++) {
            gate_fixture fix;
            if (fixture_init(&fix) != 0) {
                DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
                g_failures++;
                return;
            }
            fix.opts->trunk_tune_enc_calls = allowed;
            dsd_call_observation obs;
            DSD_MEMSET(&obs, 0, sizeof(obs));
            obs.protocol = m17 ? DSD_SYNC_M17_STR_POS : DSD_SYNC_P25P1_POS;
            obs.slot = 0U;
            obs.kind = DSD_CALL_KIND_GROUP_VOICE;
            obs.observed_m = 100.0;
            (void)dsd_call_state_observe(fix.state, &obs, DSD_CALL_BOUNDARY_BEGIN);
            dsd_call_crypto_update update;
            DSD_MEMSET(&update, 0, sizeof(update));
            update.classification = DSD_CALL_CRYPTO_ENCRYPTED;
            update.observed_m = 100.0;
            (void)dsd_call_state_update_crypto(fix.state, 0U, obs.protocol, &update);
            (void)decoded_media(fix.state, 0U, 1, 100.0);
            (void)decoded_media(fix.state, 0U, 1, 100.2);
            const dsd_scan_voice_probe_result media = probe_voice(&fix);
            if (allowed) {
                CHECK(m17 ? "M17 encrypted, allowed: holds" : "no target, encrypted allowed: holds",
                      media.retained_media_m > 0.0);
            } else {
                CHECK(m17 ? "M17 encrypted under the lockout: nothing"
                          : "no target, encrypted under the lockout: nothing",
                      media.retained_media_m < 0.0);
            }
            fixture_free(&fix);
        }
    }
}

static void
test_reacquired_segment_reearns_span(void) {
    static const dsd_call_end_reason reasons[] = {
        DSD_CALL_END_SYNC_LOSS,
        DSD_CALL_END_UNVERIFIED_TERMINATOR,
    };
    for (size_t i = 0U; i < sizeof(reasons) / sizeof(reasons[0]); i++) {
        gate_fixture fix;
        if (fixture_init(&fix) != 0) {
            DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
            g_failures++;
            return;
        }
        dsd_scan_voice_gate_note_retune(fix.state, 100.0);
        open_voice_epoch(&fix, 100.1, 0.2, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
        (void)dsd_call_state_end_ex(fix.state, 0U, 100.35, reasons[i]);

        /* This is the vocoder's production reopen shape: identity-less BEGIN followed by one
         * media mark. It must not borrow the prior segment's span and refresh a dead channel. */
        dsd_call_observation observation;
        DSD_MEMSET(&observation, 0, sizeof(observation));
        observation.protocol = 1;
        observation.slot = 0U;
        observation.kind = DSD_CALL_KIND_VOICE;
        observation.observed_m = 100.45;
        CHECK("recoverable end reopens", dsd_call_state_observe(fix.state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
        CHECK("first reacquired media marks", decoded_media(fix.state, 0U, 1, 100.45) == 1);
        dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.45);
        dsd_scan_voice_probe_result media = probe_voice(&fix);
        CHECK("single reacquired frame is not voice", media.active_media_m < 0.0 && media.retained_media_m < 0.0);
        CHECK("single reacquired frame does not arm hold", fix.state->scan_voice_gate_voice_m < 0.0);
        CHECK("single reacquired frame stays qualify",
              fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_QUALIFY);

        CHECK("reacquired media continues", decoded_media(fix.state, 0U, 1, 100.56) == 1);
        dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.56);
        media = probe_voice(&fix);
        CHECK("reacquired span counts", fabs(media.active_media_m - 100.56) < 1e-6);
        CHECK("reacquired span arms hold", fabs(fix.state->scan_voice_gate_voice_m - 100.56) < 1e-6);
        fixture_free(&fix);
    }
}

static void
test_non_media_updates_do_not_extend_hold(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    open_voice_epoch(&fix, 100.0, 0.2, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    dsd_call_observation obs;
    DSD_MEMSET(&obs, 0, sizeof(obs));
    obs.protocol = 1;
    obs.slot = 0;
    obs.kind = DSD_CALL_KIND_GROUP_VOICE;
    obs.ota_source_id = 11;
    obs.ota_target_id = 22;
    obs.policy_target_id = 22;
    obs.observed_m = 101.0;
    (void)dsd_call_state_observe(fix.state, &obs, DSD_CALL_BOUNDARY_CONTINUE);
    dsd_call_crypto_update crypto;
    DSD_MEMSET(&crypto, 0, sizeof(crypto));
    crypto.classification = DSD_CALL_CRYPTO_CLEAR;
    crypto.observed_m = 102.0;
    (void)dsd_call_state_update_crypto(fix.state, 0, DSD_SYNC_P25P1_NEG, &crypto);
    (void)dsd_call_state_end_ex(fix.state, 0, 103.0, DSD_CALL_END_TERMINATOR);
    const dsd_scan_voice_probe_result media = probe_voice(&fix);
    CHECK("ended call is not active", media.active_media_m < 0.0);
    CHECK("metadata and end preserve media anchor", fabs(media.retained_media_m - 100.2) < 1e-6);
    fixture_free(&fix);
}

static void
test_probe_tracks_active_and_retained_slots_independently(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    open_voice_epoch_slot(&fix, 0U, 100.25, 0.25, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    (void)dsd_call_state_end_ex(fix.state, 0U, 100.625, DSD_CALL_END_TERMINATOR);
    open_voice_epoch_slot(&fix, 1U, 100.125, 0.25, DSD_CALL_KIND_GROUP_VOICE, 33, 44, DSD_CALL_CRYPTO_CLEAR);

    const dsd_scan_voice_probe_result media = probe_voice(&fix);
    CHECK("active slot reported", fabs(media.active_media_m - 100.375) < 1e-6);
    CHECK("newer ended slot retained", fabs(media.retained_media_m - 100.5) < 1e-6);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.75);
    CHECK("active slot keeps voice phase", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_VOICE);
    CHECK("newer retained slot anchors hold", fabs(fix.state->scan_voice_gate_voice_m - 100.5) < 1e-6);
    fixture_free(&fix);
}

static void
test_policy_gating(void) {
    gate_fixture enc;
    if (fixture_init(&enc) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    enc.opts->trunk_tune_enc_calls = 0;
    open_voice_epoch(&enc, 100.0, 0.15, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_ENCRYPTED);
    CHECK("blocked encrypted ignored", probe_voice(&enc).retained_media_m < 0.0);
    fixture_free(&enc);

    gate_fixture clear;
    if (fixture_init(&clear) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    open_voice_epoch(&clear, 100.0, 0.15, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_ENCRYPTED);
    CHECK("policy-allowed encrypted holds", probe_voice(&clear).retained_media_m > 0.0);
    fixture_free(&clear);

    gate_fixture unknown;
    if (fixture_init(&unknown) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    open_voice_epoch(&unknown, 100.0, 0.15, DSD_CALL_KIND_VOICE, 0, 0, DSD_CALL_CRYPTO_UNKNOWN);
    CHECK("unknown identity holds", probe_voice(&unknown).retained_media_m > 0.0);
    fixture_free(&unknown);

    gate_fixture priv;
    if (fixture_init(&priv) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    priv.opts->trunk_tune_private_calls = 0;
    open_voice_epoch(&priv, 100.0, 0.15, DSD_CALL_KIND_PRIVATE_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    CHECK("private blocked", probe_voice(&priv).retained_media_m < 0.0);
    fixture_free(&priv);

    gate_fixture data;
    if (fixture_init(&data) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_call_observation obs = dsd_call_observation_data(1, 0, 11, 22);
    obs.observed_m = 100.0;
    (void)dsd_call_state_observe(data.state, &obs, DSD_CALL_BOUNDARY_BEGIN);
    (void)decoded_media(data.state, 0, 1, 100.0);
    (void)decoded_media(data.state, 0, 1, 100.2);
    CHECK("data ignored", probe_voice(&data).retained_media_m < 0.0);
    fixture_free(&data);
}

static void
open_voice_epoch_proto(gate_fixture* fix, int protocol, double t, double span, dsd_call_kind kind, uint64_t src,
                       uint64_t dst) {
    dsd_call_observation obs;
    DSD_MEMSET(&obs, 0, sizeof(obs));
    obs.protocol = protocol;
    obs.slot = 0U;
    obs.kind = kind;
    obs.ota_source_id = src;
    obs.ota_target_id = dst;
    obs.policy_target_id = dst;
    obs.observed_m = t;
    (void)dsd_call_state_observe(fix->state, &obs, DSD_CALL_BOUNDARY_BEGIN);
    (void)decoded_media(fix->state, 0U, 1, t);
    (void)decoded_media(fix->state, 0U, 1, t + span);
}

/* M17 addresses calls by callsign, so talkgroup policy never applies: a 48-bit callsign value must not be
 * truncated into a policy lookup (issue #773). The stub evaluator refuses every call while the allow list is on.
 * Every M17 sync type is exempt, for group and private calls alike, and so is a short callsign whose value fits 32
 * bits, which the wide-ID rule alone would hand to the evaluator. */
static void
test_m17_voice_ignores_talkgroup_policy(void) {
    static const uint64_t callsign_targets[] = {0x64ULL, 0x100000064ULL, 0x2A5B6C7D8E9FULL};
    static const int m17_syncs[] = {
        DSD_SYNC_M17_STR_POS, DSD_SYNC_M17_STR_NEG, DSD_SYNC_M17_LSF_POS, DSD_SYNC_M17_LSF_NEG,
        DSD_SYNC_M17_BRT_POS, DSD_SYNC_M17_BRT_NEG, DSD_SYNC_M17_PKT_POS, DSD_SYNC_M17_PKT_NEG,
        DSD_SYNC_M17_PRE_POS, DSD_SYNC_M17_PRE_NEG, DSD_SYNC_M17_EOT_POS, DSD_SYNC_M17_EOT_NEG,
    };
    static const dsd_call_kind kinds[] = {DSD_CALL_KIND_GROUP_VOICE, DSD_CALL_KIND_PRIVATE_VOICE};
    for (size_t s = 0; s < sizeof(m17_syncs) / sizeof(m17_syncs[0]); s++) {
        CHECK("M17 sync type", DSD_SYNC_IS_M17(m17_syncs[s]));
        for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
            for (size_t i = 0; i < sizeof(callsign_targets) / sizeof(callsign_targets[0]); i++) {
                gate_fixture fix;
                if (fixture_init(&fix) != 0) {
                    DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
                    g_failures++;
                    return;
                }
                fix.opts->trunk_use_allow_list = 1;
                open_voice_epoch_proto(&fix, m17_syncs[s], 100.0, 0.15, kinds[k], 0x1234ULL, callsign_targets[i]);
                if (!(probe_voice(&fix).retained_media_m > 0.0)) {
                    DSD_FPRINTF(stderr, "FAIL: %s: M17 sync %d kind %d target %llx refused under allow list\n",
                                __func__, m17_syncs[s], (int)kinds[k], (unsigned long long)callsign_targets[i]);
                    g_failures++;
                }
                fixture_free(&fix);
            }
        }
    }
}

/* A call whose target is unknown but whose source is known still meets the radio list: a blocked radio is not held
   (radio rules act once the radio is known); an unblocked one is, and M17 stays outside policy. */
static void
test_source_only_blocked_radio_not_held(void) {
    static const struct {
        uint64_t target;
        uint64_t source;
        const char* tag;
        int protocol;
        int held;
    } cases[] = {
        {0U, 777U, "target 0 with a blocked source is not held", 1, 0},
        {0x100000064ULL, 777U, "a wide target with a blocked source is not held", 1, 0},
        {0U, 778U, "target 0 with another source holds", 1, 1},
        {0U, 0U, "target 0 without a source holds", 1, 1},
        {0U, 777U, "M17 stays outside policy", DSD_SYNC_M17_STR_POS, 1},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        gate_fixture fix;
        if (fixture_init(&fix) != 0) {
            DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
            g_failures++;
            return;
        }
        g_blocked_radio = 777U;
        open_voice_epoch_proto(&fix, cases[i].protocol, 100.0, 0.15, DSD_CALL_KIND_GROUP_VOICE, cases[i].source,
                               cases[i].target);
        CHECK(cases[i].tag, (probe_voice(&fix).retained_media_m > 0.0) == cases[i].held);
        g_blocked_radio = 0U;
        fixture_free(&fix);
    }
}

/* Outside M17, a target or source that does not fit 32 bits is unknown, not its truncated low half. */
static void
test_wide_ids_read_as_unknown(void) {
    gate_fixture wide_target;
    if (fixture_init(&wide_target) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    wide_target.opts->trunk_use_allow_list = 1;
    open_voice_epoch_proto(&wide_target, 1, 100.0, 0.15, DSD_CALL_KIND_GROUP_VOICE, 11, 0x100000064ULL);
    /* Unknown, so anonymous: under the allow list an anonymous call holds nothing (issue #890 policy table, fail
       closed), whatever its truncated low half (100) would say. */
    CHECK("wide target is unknown, anonymous under the allow list", probe_voice(&wide_target).retained_media_m < 0.0);
    wide_target.opts->trunk_use_allow_list = 0;
    CHECK("wide target is unknown and holds without the allow list", probe_voice(&wide_target).retained_media_m > 0.0);
    fixture_free(&wide_target);

    gate_fixture narrow;
    if (fixture_init(&narrow) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    narrow.opts->trunk_use_allow_list = 1;
    open_voice_epoch_proto(&narrow, 1, 100.0, 0.15, DSD_CALL_KIND_GROUP_VOICE, 11, 100);
    CHECK("known target still policy gated", probe_voice(&narrow).retained_media_m < 0.0);
    fixture_free(&narrow);

    gate_fixture wide_source;
    if (fixture_init(&wide_source) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    /* The stand-in radio list allows radio 100, the wide source's low half: only a truncated source would pass. */
    g_allowed_radio = 100U;
    wide_source.opts->trunk_use_allow_list = 1;
    open_voice_epoch_proto(&wide_source, 1, 100.0, 0.15, DSD_CALL_KIND_GROUP_VOICE, 0x100000064ULL, 22);
    CHECK("wide source leaves a known target gated", probe_voice(&wide_source).retained_media_m < 0.0);
    fixture_free(&wide_source);

    gate_fixture allowed_source;
    if (fixture_init(&allowed_source) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        g_allowed_radio = 0U;
        return;
    }
    allowed_source.opts->trunk_use_allow_list = 1;
    open_voice_epoch_proto(&allowed_source, 1, 100.0, 0.15, DSD_CALL_KIND_GROUP_VOICE, 100, 22);
    CHECK("allowed radio 100 holds", probe_voice(&allowed_source).retained_media_m > 0.0);
    fixture_free(&allowed_source);
    g_allowed_radio = 0U;
}

/* A P25 Phase 1 frame dropped behind a sync word accepted within a tolerance (its NID failed the strict check) synced
   nothing: the row's first sync, which starts the qualify window, waits for the next real one. */
static void
test_dropped_tolerant_p25_frame_is_no_sync(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    fix.state->p25_p1_sync_anchor.frame_dropped = 1U;
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.5);
    CHECK("dropped candidate starts no qualify window", fix.state->scan_voice_gate_sync_m < 0.0);
    fix.state->p25_p1_sync_anchor.frame_dropped = 0U;
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 101.0);
    CHECK("next real sync does", fabs(fix.state->scan_voice_gate_sync_m - 101.0) < 1e-9);
    fixture_free(&fix);
}

static void
test_operator_hold_and_visit_reset(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    fix.state->lcn_scan_hold = 1;
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 150.0);
    CHECK("hold wins", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 200.0) == 0);
    /* A plain hold release (no roll change: the release only calls mark_cc_sync())
     * restarts the qualify window instead of hopping on the next tick. */
    fix.state->lcn_scan_hold = 0;
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 200.0);
    CHECK("release requalifies", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 200.9) == 0);
    CHECK("release sync anchor", fabs(fix.state->scan_voice_gate_sync_m - 200.0) < 1e-9);
    CHECK("release steps at qualify", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 201.0) != 0);
    /* Voice held before the hold does not survive the release either. */
    open_voice_epoch(&fix, 200.2, 0.15, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 200.4);
    CHECK("voice armed", fix.state->scan_voice_gate_voice_m > 0.0);
    (void)dsd_call_state_end_ex(fix.state, 0, 200.5, DSD_CALL_END_SYNC_LOSS);
    fix.state->lcn_scan_hold = 1;
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 200.6);
    fix.state->lcn_scan_hold = 0;
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 200.7);
    CHECK("release drops voice anchor", fix.state->scan_voice_gate_voice_m < 0.0);
    CHECK("release restarts qualify", fabs(fix.state->scan_voice_gate_sync_m - 200.7) < 1e-9);
    /* An external roll change (avoid, `L` cycle) restarts the visit too. */
    fix.state->lcn_freq_roll = 4;
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 250.0);
    CHECK("requalified", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 250.5) == 0);
    CHECK("sync anchor reset", fabs(fix.state->scan_voice_gate_sync_m - 250.0) < 1e-9);
    CHECK("voice anchor reset", fix.state->scan_voice_gate_voice_m < 0.0);
    /* An explicit retune also resets the visit. */
    dsd_scan_voice_gate_note_retune(fix.state, 300.0);
    CHECK("retune resets sync", fix.state->scan_voice_gate_sync_m < 0.0);
    CHECK("retune resets voice", fix.state->scan_voice_gate_voice_m < 0.0);
    CHECK("retune stamps arrive", fabs(fix.state->scan_voice_gate_arrive_m - 300.0) < 1e-9);
    fixture_free(&fix);
}

static void
test_stale_epoch_cannot_rearm(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    /* Voice before the visit arrived must not arm the new visit. */
    open_voice_epoch(&fix, 50.0, 0.15, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    (void)dsd_call_state_end_ex(fix.state, 0, 50.2, DSD_CALL_END_TERMINATOR);
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.1);
    CHECK("stale voice ignored", fix.state->scan_voice_gate_voice_m < 0.0);
    CHECK("still qualify", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_QUALIFY);
    fixture_free(&fix);
}

static void
test_zero_ms_falls_back_to_defaults(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_voice_qualify_ms = 0;
    fix.opts->scan_voice_hold_ms = 0;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    CHECK("default qualify", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 101.0) != 0);
    fixture_free(&fix);
}

static void
test_tick_leaves_phase_alone_without_scanner_mode(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    /* Under --trunk-scan the coordinator owns the phase; the -Y tick must not clobber it. */
    fix.opts->scanner_mode = 0;
    fix.state->scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_TAIL;
    fix.state->scan_voice_gate_sync_m = -1.0;
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    CHECK("phase untouched", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_TAIL);
    CHECK("sync anchor untouched", fix.state->scan_voice_gate_sync_m < 0.0);
    fixture_free(&fix);
}

/* ---- Shared talkgroup-hold probe (issue #507) ------------------------------ */

/* Open one call epoch with explicit identities. The hold probe reads phase, kind and the
 * identity fields only, so these epochs deliberately carry no media. */
static void
open_call_identity(gate_fixture* fix, uint8_t slot, dsd_call_kind kind, uint64_t src, uint64_t ota_target,
                   uint64_t policy_target, double t) {
    dsd_call_observation obs;
    DSD_MEMSET(&obs, 0, sizeof(obs));
    obs.protocol = 1;
    obs.slot = slot;
    obs.kind = kind;
    obs.ota_source_id = src;
    obs.ota_target_id = ota_target;
    obs.policy_target_id = policy_target;
    obs.observed_m = t;
    (void)dsd_call_state_observe(fix->state, &obs, DSD_CALL_BOUNDARY_BEGIN);
}

/* Both scanners suspend the per-visit limit only while the held talkgroup's call is the one
 * being followed, so the probe has to be exact about which call counts. */
static void
test_tg_hold_call_active(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    CHECK("null state is not a held call", dsd_scan_tg_hold_call_active(NULL, NULL) == 0);
    fix.state->tg_hold = 22;
    CHECK("hold without any call", dsd_scan_tg_hold_call_active(fix.opts, fix.state) == 0);

    /* Slot 0: a group call to 22. */
    open_call_identity(&fix, 0U, DSD_CALL_KIND_GROUP_VOICE, 11, 22, 22, 100.0);
    fix.state->tg_hold = 0;
    CHECK("no hold", dsd_scan_tg_hold_call_active(fix.opts, fix.state) == 0);
    fix.state->tg_hold = 22;
    CHECK("held group call", dsd_scan_tg_hold_call_active(fix.opts, fix.state) == 1);
    fix.state->tg_hold = 99;
    CHECK("hold on another talkgroup", dsd_scan_tg_hold_call_active(fix.opts, fix.state) == 0);
    fix.state->tg_hold = 22;
    (void)dsd_call_state_end_ex(fix.state, 0U, 100.5, DSD_CALL_END_EXPLICIT);
    CHECK("ended call", dsd_scan_tg_hold_call_active(fix.opts, fix.state) == 0);

    /* A data call to the held talkgroup is not a call being followed. */
    open_call_identity(&fix, 0U, DSD_CALL_KIND_DATA, 11, 22, 22, 101.0);
    CHECK("data call", dsd_scan_tg_hold_call_active(fix.opts, fix.state) == 0);
    (void)dsd_call_state_end_ex(fix.state, 0U, 101.5, DSD_CALL_END_EXPLICIT);

    /* A private call is held by either end, so the held id may be the source. */
    open_call_identity(&fix, 1U, DSD_CALL_KIND_PRIVATE_VOICE, 22, 77, 77, 102.0);
    CHECK("held private call source", dsd_scan_tg_hold_call_active(fix.opts, fix.state) == 1);
    (void)dsd_call_state_end_ex(fix.state, 1U, 102.5, DSD_CALL_END_EXPLICIT);
    /* A group call's source is not an identity the hold follows. */
    open_call_identity(&fix, 1U, DSD_CALL_KIND_GROUP_VOICE, 22, 77, 77, 103.0);
    CHECK("group call source", dsd_scan_tg_hold_call_active(fix.opts, fix.state) == 0);
    (void)dsd_call_state_end_ex(fix.state, 1U, 103.5, DSD_CALL_END_EXPLICIT);

    /* The remapped policy target is the identity the hold is compared against. */
    open_call_identity(&fix, 1U, DSD_CALL_KIND_GROUP_VOICE, 11, 500, 22, 104.0);
    CHECK("held remapped target", dsd_scan_tg_hold_call_active(fix.opts, fix.state) == 1);
    fix.state->tg_hold = 500;
    CHECK("hold on the pre-remap target", dsd_scan_tg_hold_call_active(fix.opts, fix.state) == 0);
    fixture_free(&fix);
}

/* ---- Scan timing publication for the -Y row (issue #508) ------------------- */

static void
check_timing_window(const char* started_tag, const char* deadline_tag, const char* span_tag,
                    const dsd_scan_timing_publication* timing, double started_m, double deadline_m, uint32_t span_ms) {
    CHECK(started_tag, fabs(timing->started_m - started_m) < 1e-6);
    CHECK(deadline_tag, fabs(timing->deadline_m - deadline_m) < 1e-6);
    CHECK(span_tag, timing->span_ms == span_ms);
}

/* Anti-drift: the published deadline is only useful if it is the instant
 * dsd_scan_voice_gate_should_step() first says yes. A countdown that reaches 0.0 a
 * frame before or after the hop is a bug report waiting to happen. */
static void
check_deadline_matches_should_step(const gate_fixture* fix, const char* early_tag, const char* late_tag) {
    const double deadline_m = fix->state->scan_timing.deadline_m;
    CHECK(early_tag, dsd_scan_voice_gate_should_step(fix->opts, fix->state, deadline_m - 1e-3) == 0);
    CHECK(late_tag, dsd_scan_voice_gate_should_step(fix->opts, fix->state, deadline_m + 1e-3) == 1);
}

static void
test_y_timing_silent_under_trunk_scan(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    /* Under --trunk-scan the coordinator owns the publication for its parked target,
     * exactly as it owns scan_voice_gate_phase. */
    fix.opts->trunk_scan_enabled = 1;
    dsd_scan_timing_clear(fix.state);
    fix.state->scan_timing.reason = (uint8_t)DSD_SCAN_STAY_CALL_FOLLOW;
    fix.state->scan_timing.deadline_m = 142.0;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("trunk scan keeps reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_CALL_FOLLOW);
    CHECK("trunk scan keeps deadline", fabs(fix.state->scan_timing.deadline_m - 142.0) < 1e-6);
    /* No scanner running at all publishes nothing either. */
    fix.opts->trunk_scan_enabled = 0;
    fix.opts->scanner_mode = 0;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("no scanner keeps reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_CALL_FOLLOW);
    CHECK("no scanner keeps deadline", fabs(fix.state->scan_timing.deadline_m - 142.0) < 1e-6);
    fixture_free(&fix);
}

static void
test_y_timing_legacy_hangtime_window(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_voice_only = 0;
    fix.opts->trunk_hangtime = 2.0f;
    /* The step rule compares the wall-clock anchor, so that is what the countdown is
     * built from: wall 1000 with the clocks read at wall 1000.25 / monotonic 100.25. */
    fix.state->last_cc_sync_time = (time_t)1000;
    fix.state->last_cc_sync_time_m = 0.0;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.25, 1000.25);
    CHECK("hangtime reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_HANGTIME);
    CHECK("hangtime is conventional", fix.state->scan_timing.conventional == 1U);
    check_timing_window("hangtime start", "hangtime deadline", "hangtime span", &fix.state->scan_timing, 100.0, 103.0,
                        3000U);
    CHECK("hangtime has no dwell", fix.state->scan_timing.dwell_ms == 0U);
    CHECK("hangtime has no hold", fix.state->scan_timing.hold_ms == 0U);
    /* A later tick re-expresses the same wall anchor and lands on the same deadline. */
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 101.5, 1001.5);
    check_timing_window("hangtime start again", "hangtime deadline again", "hangtime span again",
                        &fix.state->scan_timing, 100.0, 103.0, 3000U);
    /* NXDN stamps the wall anchor two seconds ahead after a confirmed frame (and leaves
     * the monotonic twin alone), so the window starts in the future and the countdown
     * begins above -t rather than reaching zero two seconds before the hop. */
    fix.state->last_cc_sync_time = (time_t)1002;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.25, 1000.25);
    check_timing_window("nxdn future start", "nxdn future deadline", "nxdn future span", &fix.state->scan_timing, 102.0,
                        105.0, 3000U);
    fix.state->last_cc_sync_time = (time_t)1000;
    /* A gate that is enabled but has never synced this visit abstains, so the legacy
     * rule still owns the step -- and it has neither window to report. */
    fix.opts->scan_voice_only = 1;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 0, 100.5);
    CHECK("unsynced gate abstains", dsd_scan_voice_gate_owns_step(fix.opts, fix.state) == 0);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("unsynced gate reports hangtime", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_HANGTIME);
    CHECK("unsynced gate hides dwell", fix.state->scan_timing.dwell_ms == 0U);
    CHECK("unsynced gate hides hold", fix.state->scan_timing.hold_ms == 0U);
    /* -t takes any non-negative double, so the millisecond span saturates instead of
     * wrapping into the publication's uint32_t. */
    fix.opts->scan_voice_only = 0;
    fix.opts->trunk_hangtime = 1.0e9f;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("absurd hangtime saturates the span", fix.state->scan_timing.span_ms == UINT32_MAX);
    fixture_free(&fix);
}

/* The countdown is the step rule's own deadline: while a retune's mute still holds the input, no window runs (the rule
   does not step then), and once the input is back after the anchor the window runs -t from that return. */
static void
test_y_timing_hangtime_waits_for_the_input(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_voice_only = 0;
    fix.opts->trunk_hangtime = 2.0f;
    fix.state->last_cc_sync_time = (time_t)1000;
    fix.state->last_cc_sync_time_m = 100.0;
    g_listening_since_m = -1.0;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.25, 1000.25);
    CHECK("a muted input's hangtime is still the reason",
          fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_HANGTIME);
    CHECK("but no window runs while it is muted", fix.state->scan_timing.span_ms == 0U);
    /* Back at 101.5 s: -t 2 from then (103.5 s) is later than the wall-clock rule's 103 s, so the step waits for it. */
    g_listening_since_m = 101.5;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 101.75, 1001.75);
    check_timing_window("start at the input's return", "deadline -t after it", "a -t span", &fix.state->scan_timing,
                        101.5, 103.5, 2000U);
    /* Back at 100.6 s: -t 2 from then (102.6 s) comes before the wall-clock rule's 103 s, which decides. */
    g_listening_since_m = 100.6;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.75, 1000.75);
    check_timing_window("early return start", "early return deadline", "early return span", &fix.state->scan_timing,
                        100.0, 103.0, 3000U);
    /* Back before the anchor (traffic since): the wall-clock rule as before. */
    g_listening_since_m = 99.0;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.25, 1000.25);
    check_timing_window("anchor start", "anchor deadline", "anchor span", &fix.state->scan_timing, 100.0, 103.0, 3000U);
    g_listening_since_m = 0.0;
    fixture_free(&fix);
}

static void
test_y_timing_hangtime_without_anchor(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_voice_only = 0;
    fix.opts->trunk_hangtime = 2.0f;
    fix.state->last_cc_sync_time = (time_t)0;
    fix.state->last_cc_sync_time_m = 100.0;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("unanchored reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_HANGTIME);
    CHECK("unanchored has no start", fix.state->scan_timing.started_m < 0.0);
    CHECK("unanchored has no deadline", fix.state->scan_timing.deadline_m < 0.0);
    CHECK("unanchored has no span", fix.state->scan_timing.span_ms == 0U);
    /* Strict whole-second > still waits for the next wall tick with -t 0. */
    fix.state->last_cc_sync_time = (time_t)100;
    fix.opts->trunk_hangtime = 0.0f;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("zero hangtime reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_HANGTIME);
    CHECK("zero hangtime waits for the next second", fix.state->scan_timing.deadline_m == 101.0);
    CHECK("zero hangtime span", fix.state->scan_timing.span_ms == 1000U);
    fixture_free(&fix);
}

/* Issue #697: -Y with no channel map of the user's (the rows are channels a site announced) stays on its frequency,
 * so the publication names that and counts nothing down: neither the voice gate's qualify window, nor the hangtime,
 * nor the per-visit cap. */
static void
test_y_timing_without_a_channel_map(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->chan_in_file[0] = '\0';
    fix.opts->scan_max_visit_ms = 2000;
    fix.opts->trunk_hangtime = 2.0f;
    fix.state->last_cc_sync_time = (time_t)1000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 100.25);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.25, 1000.25);
    CHECK("no map reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_NO_LIST);
    CHECK("no map has no window", fix.state->scan_timing.started_m < 0.0 && fix.state->scan_timing.deadline_m < 0.0
                                      && fix.state->scan_timing.span_ms == 0U);
    CHECK("no map runs no visit cap", fix.state->scan_timing.visit_deadline_m < 0.0);
    fixture_free(&fix);
}

static void
test_y_timing_manual_hold_pauses_the_timer(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    fix.state->lcn_scan_hold = 1;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("manual hold reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_MANUAL_HOLD);
    CHECK("manual hold has no start", fix.state->scan_timing.started_m < 0.0);
    CHECK("manual hold has no deadline", fix.state->scan_timing.deadline_m < 0.0);
    CHECK("manual hold has no span", fix.state->scan_timing.span_ms == 0U);
    /* The row's effective windows stay visible: they are paused, not gone. */
    CHECK("manual hold keeps dwell", fix.state->scan_timing.dwell_ms == 1000U);
    CHECK("manual hold keeps hold", fix.state->scan_timing.hold_ms == 2000U);
    CHECK("manual hold never steps", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 400.0) == 0);
    fixture_free(&fix);
}

static void
test_y_timing_qualify_window(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_voice_qualify_ms = 3000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("qualify reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_IDLE_DWELL);
    CHECK("qualify is conventional", fix.state->scan_timing.conventional == 1U);
    CHECK("qualify publishes the effective dwell", fix.state->scan_timing.dwell_ms == 3000U);
    CHECK("qualify publishes the effective hold", fix.state->scan_timing.hold_ms == 2000U);
    check_timing_window("qualify start", "qualify deadline", "qualify span", &fix.state->scan_timing, 100.0, 103.0,
                        3000U);
    check_deadline_matches_should_step(&fix, "qualify holds before the deadline", "qualify steps after the deadline");
    fixture_free(&fix);
}

static void
test_y_timing_voice_and_tail_share_the_hold_window(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    open_voice_epoch(&fix, 100.2, 0.15, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.4);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("voice reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_VOICE);
    check_timing_window("voice start", "voice deadline", "voice span", &fix.state->scan_timing, 100.35, 102.35, 2000U);
    check_deadline_matches_should_step(&fix, "voice holds before the deadline", "voice steps after the deadline");
    /* The tail is the same window from the same last-media anchor; only the reason moves. */
    (void)dsd_call_state_end_ex(fix.state, 0, 100.5, DSD_CALL_END_SYNC_LOSS);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 0, 100.6);
    CHECK("tail phase", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_TAIL);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("tail reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_ACTIVITY_HOLD);
    check_timing_window("tail start", "tail deadline", "tail span", &fix.state->scan_timing, 100.35, 102.35, 2000U);
    check_deadline_matches_should_step(&fix, "tail holds before the deadline", "tail steps after the deadline");
    fixture_free(&fix);
}

static void
test_y_timing_hop_restarts_the_window(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->trunk_hangtime = 2.0f;
    fix.state->last_cc_sync_time = (time_t)100;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    check_timing_window("first visit start", "first visit deadline", "first visit span", &fix.state->scan_timing, 100.0,
                        101.0, 1000U);
    /* A hop stamps a fresh legacy anchor and re-opens the gate's visit, so the
     * countdown restarts on the new row instead of carrying the old one over. */
    fix.state->last_cc_sync_time = (time_t)200;
    dsd_scan_voice_gate_note_retune(fix.state, 200.0);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 200.0, 200.0);
    CHECK("hop falls back to hangtime", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_HANGTIME);
    check_timing_window("hop start", "hop deadline", "hop span", &fix.state->scan_timing, 200.0, 203.0, 3000U);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 200.0);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 200.0, 200.0);
    CHECK("new visit qualifies", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_IDLE_DWELL);
    check_timing_window("new visit start", "new visit deadline", "new visit span", &fix.state->scan_timing, 200.0,
                        201.0, 1000U);
    check_deadline_matches_should_step(&fix, "new visit holds", "new visit steps");
    fixture_free(&fix);
}

/* The per-visit cap rides the same publication (issue #507 extends #508). Nothing arms it
 * yet, and "off" is an explicit negative deadline: a zeroed double would render as a
 * deadline at monotonic 0, which is long past. */
static void
test_y_timing_seeds_visit_cap_off(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.state->scan_timing.visit_deadline_m = 42.0;
    fix.state->scan_timing.visit_limit_ms = 7000U;
    dsd_scan_timing_clear(fix.state);
    CHECK("clear disarms the visit cap", fix.state->scan_timing.visit_deadline_m < 0.0);
    CHECK("clear zeroes the visit limit", fix.state->scan_timing.visit_limit_ms == 0U);
    /* The gate-owned path seeds it off ... */
    fix.state->scan_timing.visit_deadline_m = 42.0;
    fix.state->scan_timing.visit_limit_ms = 7000U;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("qualify seeds no visit deadline", fix.state->scan_timing.visit_deadline_m < 0.0);
    CHECK("qualify seeds no visit limit", fix.state->scan_timing.visit_limit_ms == 0U);
    /* ... and so does the legacy hangtime path, which leaves the seed early. */
    fix.state->scan_timing.visit_deadline_m = 42.0;
    fix.state->scan_timing.visit_limit_ms = 7000U;
    fix.opts->scan_voice_only = 0;
    fix.opts->trunk_hangtime = 2.0f;
    fix.state->last_cc_sync_time = (time_t)1000;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.25, 1000.25);
    CHECK("hangtime reason still published", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_HANGTIME);
    CHECK("hangtime seeds no visit deadline", fix.state->scan_timing.visit_deadline_m < 0.0);
    CHECK("hangtime seeds no visit limit", fix.state->scan_timing.visit_limit_ms == 0U);
    fixture_free(&fix);
}

/* ---- Per-visit cap for the -Y row (issue #507) ------------------------------ */

/* Anti-drift, the cap's half of check_deadline_matches_should_step(): a published cap deadline
 * is only useful if it is the instant dsd_engine_scan_visit_expired() first says yes. */
static void
check_visit_deadline_matches_expired(const gate_fixture* fix, const char* early_tag, const char* late_tag) {
    const double deadline_m = fix->state->scan_timing.visit_deadline_m;
    CHECK(early_tag, dsd_engine_scan_visit_expired(fix->opts, fix->state, deadline_m - 1e-3) == 0);
    CHECK(late_tag, dsd_engine_scan_visit_expired(fix->opts, fix->state, deadline_m + 1e-3) == 1);
}

/* Off is the default, and it has to be inert: no deadline, no expiry, and no anchor left behind
 * so that enabling the cap later grants a full fresh limit rather than expiring at once. */
static void
test_visit_cap_disabled_never_expires(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    CHECK("the retune opens the visit", fabs(fix.state->scan_visit_since_m - 100.0) < 1e-9);
    CHECK("cap off publishes no deadline", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    CHECK("cap off never expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 1.0e6) == 0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 200.0);
    CHECK("the disabled tick drops the anchor", fix.state->scan_visit_since_m < 0.0);
    CHECK("the disabled tick tracks the row", fix.state->scan_visit_roll_seen == fix.state->lcn_freq_roll);
    /* Enabling it mid-visit counts from the first tick that sees it, not from the old park. */
    fix.opts->scan_max_visit_ms = 30000;
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 300.0);
    CHECK("enabling anchors at the tick", fabs(fix.state->scan_visit_since_m - 300.0) < 1e-9);
    CHECK("the fresh limit holds", dsd_engine_scan_visit_expired(fix.opts, fix.state, 329.999) == 0);
    CHECK("the fresh limit expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 330.001) == 1);
    /* 1..999 ms means off too: config loading is range-free by design, so those values reach
     * the engine and must not be read as a millisecond-scale visit. */
    fix.opts->scan_max_visit_ms = 999;
    CHECK("a sub-second cap is off", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    CHECK("a sub-second cap never expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 1.0e6) == 0);
    fixture_free(&fix);
}

/* The limit is measured from the instant the row was parked on, and only the -Y scanner owns it:
 * under --trunk-scan the coordinator keeps its own per-target anchor. */
static void
test_visit_cap_expires_from_the_tune_anchor(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 30000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    CHECK("deadline is the anchor plus the cap",
          fabs(dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) - 130.0) < 1e-9);
    CHECK("holds a millisecond early", dsd_engine_scan_visit_expired(fix.opts, fix.state, 129.999) == 0);
    CHECK("expires a millisecond late", dsd_engine_scan_visit_expired(fix.opts, fix.state, 130.001) == 1);
    fix.opts->trunk_scan_enabled = 1;
    CHECK("trunk scan abstains", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    fix.opts->trunk_scan_enabled = 0;
    fix.opts->scanner_mode = 0;
    CHECK("no scanner abstains", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    /* Neither of those owns the anchor, and a visit measured before the switch must not survive
     * it: the non-owner tick drops the anchor, so the owner's first tick starts a fresh limit. */
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 500.0);
    CHECK("an idle scanner drops the anchor", fix.state->scan_visit_since_m < 0.0);
    fix.opts->scanner_mode = 1;
    CHECK("the dropped anchor publishes no deadline", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 600.0);
    CHECK("the owning tick re-anchors", fabs(fix.state->scan_visit_since_m - 600.0) < 1e-9);
    fixture_free(&fix);
}

static void
test_visit_cap_completed_hop_keeps_park_anchor(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 1000;
    /* Both normal hopping paths move the roll before reporting a successful park. */
    fix.state->lcn_freq_roll++;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    CHECK("the completed hop immediately publishes its deadline",
          fabs(dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) - 101.0) < 1e-9);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 100.9);
    CHECK("acquisition does not move the park timestamp", fabs(fix.state->scan_visit_since_m - 100.0) < 1e-9);
    CHECK("the visit survives until its deadline", dsd_engine_scan_visit_expired(fix.opts, fix.state, 100.999) == 0);
    CHECK("the visit expires from the actual park", dsd_engine_scan_visit_expired(fix.opts, fix.state, 101.001) == 1);
    fixture_free(&fix);
}

/* The legacy hangtime rule's anchor moves with every sync, which is how a repeater streaming
 * IDLE parks the scan forever. The cap counts the visit, so no amount of sync may postpone it. */
static void
test_visit_cap_ignores_sync_refresh(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_voice_only = 0;
    fix.opts->trunk_hangtime = 2.0f;
    fix.opts->scan_max_visit_ms = 30000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    for (int step = 0; step <= 29; step++) {
        const double now_m = 100.0 + (double)step;
        /* Sync keeps refreshing on both clocks, exactly as a live row does. */
        const time_t sync_time = (time_t)1000 + (time_t)step;
        fix.state->last_cc_sync_time = sync_time;
        fix.state->last_cc_sync_time_m = now_m;
        dsd_engine_scan_visit_tick(fix.opts, fix.state, now_m);
        CHECK("sync refresh leaves the anchor", fabs(fix.state->scan_visit_since_m - 100.0) < 1e-9);
        CHECK("unexpired before the cap", dsd_engine_scan_visit_expired(fix.opts, fix.state, now_m) == 0);
    }
    fix.state->last_cc_sync_time = (time_t)1031;
    fix.state->last_cc_sync_time_m = 130.5;
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 130.5);
    CHECK("still the tune anchor", fabs(fix.state->scan_visit_since_m - 100.0) < 1e-9);
    CHECK("expires against a sync from this instant", dsd_engine_scan_visit_expired(fix.opts, fix.state, 130.5) == 1);
    fixture_free(&fix);
}

/* The open-microphone case the cap exists for: media keeps arriving, so the gate's hold window
 * never lapses and the gate alone would never step. The cap has to fire under it. */
static void
test_visit_cap_ignores_continuous_voice(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 30000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    /* An integer induction variable: the media stamps are derived from it, one second apart,
     * from 100.2 through 134.2. */
    for (int step = 0; step <= 34; step++) {
        const double media_m = 100.2 + (double)step;
        const double now_m = media_m + 0.2;
        open_voice_epoch(&fix, media_m, 0.15, DSD_CALL_KIND_GROUP_VOICE, 11, 22, DSD_CALL_CRYPTO_CLEAR);
        dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, now_m);
        dsd_engine_scan_visit_tick(fix.opts, fix.state, now_m);
        CHECK("voice phase", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_VOICE);
        CHECK("voice never moves the anchor", fabs(fix.state->scan_visit_since_m - 100.0) < 1e-9);
        CHECK("the gate holds through the voice", dsd_scan_voice_gate_should_step(fix.opts, fix.state, now_m) == 0);
        CHECK("the cap flips at its own deadline",
              dsd_engine_scan_visit_expired(fix.opts, fix.state, now_m) == (now_m >= 130.0 ? 1 : 0));
    }
    fixture_free(&fix);
}

/* Issue #644: an operator hold over a row the operator avoided keeps nothing, so the scan leaves it at its next step.
   The voice gate steps at its qualify window as unheld, the per-visit cap counts down and expires, and the timing view
   reports the window it leaves by, not a paused "manual hold". */
static void
test_hold_over_an_avoided_row_keeps_nothing(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 30000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    fix.state->lcn_scan_hold = 1;
    g_on_avoided_row = 1;
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.5);
    CHECK("avoided: the gate steps at qualify", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 101.0) != 0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 120.0);
    CHECK("avoided: the cap's anchor stays", fabs(fix.state->scan_visit_since_m - 100.0) < 1e-9);
    CHECK("avoided: the cap expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 130.0) != 0);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.5, 100.5);
    CHECK("avoided: no manual hold reason", fix.state->scan_timing.reason != (uint8_t)DSD_SCAN_STAY_MANUAL_HOLD);
    /* Off the avoided row the hold keeps its row again. */
    g_on_avoided_row = 0;
    CHECK("held: the gate holds", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 101.0) == 0);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.5, 100.5);
    CHECK("held: manual hold reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_MANUAL_HOLD);
    fixture_free(&fix);
}

/* The operator hold suspends the limit rather than pausing it: the anchor slides while held, so
 * the release starts a fresh full limit instead of expiring the moment the hold comes off. */
static void
test_visit_cap_manual_hold_suspends_and_release_restarts(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 30000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    fix.state->lcn_scan_hold = 1;
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 120.0);
    CHECK("the hold slides the anchor", fabs(fix.state->scan_visit_since_m - 120.0) < 1e-9);
    CHECK("the hold publishes no deadline", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    CHECK("the hold never expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 1.0e6) == 0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 400.0);
    CHECK("the hold keeps sliding", fabs(fix.state->scan_visit_since_m - 400.0) < 1e-9);
    fix.state->lcn_scan_hold = 0;
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 500.0);
    CHECK("the delayed release starts here", fabs(fix.state->scan_visit_since_m - 500.0) < 1e-9);
    CHECK("the release restarts the full limit",
          fabs(dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) - 530.0) < 1e-9);
    CHECK("the released limit holds", dsd_engine_scan_visit_expired(fix.opts, fix.state, 529.999) == 0);
    CHECK("the released limit expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 530.001) == 1);
    fixture_free(&fix);
}

/* A talkgroup hold suspends the limit only while the call being followed is the held one: cutting
 * that call short is exactly what the hold exists to prevent, and its end starts a fresh limit. */
static void
test_visit_cap_tg_hold_match_suspends(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 30000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    /* A hold with nothing on air suspends nothing. */
    fix.state->tg_hold = 22;
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 101.0);
    CHECK("a hold without a call leaves the anchor", fabs(fix.state->scan_visit_since_m - 100.0) < 1e-9);
    CHECK("a hold without a call expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 130.001) == 1);
    /* The held talkgroup's own call. */
    open_call_identity(&fix, 0U, DSD_CALL_KIND_GROUP_VOICE, 11, 22, 22, 110.0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 111.0);
    CHECK("the held call slides the anchor", fabs(fix.state->scan_visit_since_m - 111.0) < 1e-9);
    CHECK("the held call publishes no deadline", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    /* Another talkgroup's call is not the one the hold follows. */
    fix.state->tg_hold = 99;
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 112.0);
    CHECK("another talkgroup resumes the cap", fabs(fix.state->scan_visit_since_m - 112.0) < 1e-9);
    CHECK("another talkgroup keeps the deadline",
          fabs(dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) - 142.0) < 1e-9);
    /* A private call is held by either end. */
    fix.state->tg_hold = 22;
    (void)dsd_call_state_end_ex(fix.state, 0U, 112.5, DSD_CALL_END_EXPLICIT);
    open_call_identity(&fix, 1U, DSD_CALL_KIND_PRIVATE_VOICE, 22, 77, 77, 113.0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 114.0);
    CHECK("a held private source slides the anchor", fabs(fix.state->scan_visit_since_m - 114.0) < 1e-9);
    /* A data call to the held talkgroup is not a call being followed. */
    (void)dsd_call_state_end_ex(fix.state, 1U, 114.5, DSD_CALL_END_EXPLICIT);
    open_call_identity(&fix, 1U, DSD_CALL_KIND_DATA, 11, 22, 22, 115.0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 116.0);
    CHECK("a data call resumes the cap", fabs(fix.state->scan_visit_since_m - 116.0) < 1e-9);
    /* Ending an unheld data call does not restart the running cap. */
    (void)dsd_call_state_end_ex(fix.state, 1U, 116.5, DSD_CALL_END_EXPLICIT);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 117.0);
    CHECK("the ended call leaves the anchor", fabs(fix.state->scan_visit_since_m - 116.0) < 1e-9);
    CHECK("the ended call resumes the limit",
          fabs(dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) - 146.0) < 1e-9);
    fixture_free(&fix);
}

/* An untyped `L` cycle or an avoid moves lcn_freq_roll without a retune note, so the row under
 * the anchor changed: the new row gets its own full limit rather than inheriting the old one. */
static void
test_visit_cap_row_change_restarts(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 30000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 101.0);
    CHECK("a settled visit keeps its anchor", fabs(fix.state->scan_visit_since_m - 100.0) < 1e-9);
    fix.state->lcn_freq_roll = 1;
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 150.0);
    CHECK("the row change re-anchors", fabs(fix.state->scan_visit_since_m - 150.0) < 1e-9);
    CHECK("the row change is remembered", fix.state->scan_visit_roll_seen == 1);
    CHECK("the new row holds", dsd_engine_scan_visit_expired(fix.opts, fix.state, 179.999) == 0);
    CHECK("the new row expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 180.001) == 1);
    /* Between the row change and the tick that reconciles it the anchor still describes the row
     * before it, and the control pump can land an `L` in exactly that window. */
    fix.state->lcn_freq_roll = 2;
    CHECK("an unreconciled row change publishes no deadline",
          dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    CHECK("an unreconciled row change never expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 1.0e6) == 0);
    fixture_free(&fix);
}

/* With nowhere else to go the limit re-arms instead of firing: a hop back onto the same row would
 * only interrupt its audio, and a retry loop is worse than staying. Re-arming, not freezing: an
 * anchor left to age while the rotation has nowhere to go would fire the instant a second row turns
 * up, tearing down whatever is on air (requirement 5). */
static void
test_visit_cap_needs_a_second_usable_row(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 30000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    fix.state->lcn_freq_count = 1;
    CHECK("one row publishes no deadline", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    CHECK("one row never expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 1.0e6) == 0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 200.0);
    CHECK("one row re-arms the visit", fabs(fix.state->scan_visit_since_m - 200.0) < 1e-9);
    /* Two rows with one avoided is still one place to be. */
    fix.state->lcn_freq_count = 2;
    CHECK("the avoid is recorded", dsd_state_trunk_lcn_avoid_set(fix.state, 1U, 1) == 0);
    CHECK("one usable row publishes no deadline", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    CHECK("one usable row never expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 1.0e6) == 0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 300.0);
    CHECK("an avoided alternate re-arms the visit", fabs(fix.state->scan_visit_since_m - 300.0) < 1e-9);
    /* A zero-frequency placeholder is not somewhere to go either. */
    CHECK("the avoid is cleared", dsd_state_trunk_lcn_avoid_set(fix.state, 1U, 0) == 0);
    const long saved_freq = *dsd_state_trunk_lcn_slot(fix.state, 1);
    *dsd_state_trunk_lcn_slot(fix.state, 1) = 0;
    CHECK("a placeholder row publishes no deadline", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 400.0);
    CHECK("a placeholder alternate re-arms the visit", fabs(fix.state->scan_visit_since_m - 400.0) < 1e-9);
    /* Eligibility can return after input stalls longer than the cap. The first eligible tick
     * must start a fresh interval, and publication must hide the stale suspended anchor. */
    *dsd_state_trunk_lcn_slot(fix.state, 1) = saved_freq;
    CHECK("resume awaits a tick", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 500.0);
    CHECK("a second usable row arms a fresh limit",
          fabs(dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) - 530.0) < 1e-9);
    CHECK("a second usable row does not expire at once",
          dsd_engine_scan_visit_expired(fix.opts, fix.state, 500.001) == 0);
    CHECK("the fresh limit holds", dsd_engine_scan_visit_expired(fix.opts, fix.state, 529.999) == 0);
    CHECK("the fresh limit expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 530.001) == 1);
    fixture_free(&fix);
}

/* A row transaction in flight owns the receiver; firing into it would abandon a tune that is
 * already on its way. The anchor stands: the transaction re-opens the visit at its own commit. */
static void
test_visit_cap_pending_tune_does_not_fire(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 30000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    g_scan_waiting = 1;
    CHECK("a pending tune publishes no deadline", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    CHECK("a pending tune never expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 1.0e6) == 0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 200.0);
    CHECK("a pending tick leaves the anchor", fabs(fix.state->scan_visit_since_m - 100.0) < 1e-9);
    g_scan_waiting = 0;
    CHECK("a settled transaction arms the cap",
          fabs(dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) - 130.0) < 1e-9);
    CHECK("a settled transaction expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 130.001) == 1);
    fixture_free(&fix);
}

/* The cap rides beside the step timer in the same publication: the effective limit stays visible
 * and the live deadline agrees with the predicate, under the gate and under the legacy rule. */
static void
test_visit_cap_publishes_the_visit_deadline(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 45000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.0, 100.0);
    CHECK("the gate path publishes the cap", fix.state->scan_timing.visit_limit_ms == 45000U);
    CHECK("the gate path publishes the visit deadline", fabs(fix.state->scan_timing.visit_deadline_m - 145.0) < 1e-6);
    /* The cap does not become the reason: the qualify window is still what the hop would blame. */
    CHECK("the gate path keeps its own reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_IDLE_DWELL);
    check_visit_deadline_matches_expired(&fix, "gate path holds before the cap", "gate path expires after the cap");
    /* The legacy hangtime rule has neither a qualify nor a hold window, and the cap applies there
     * just the same. */
    fix.opts->scan_voice_only = 0;
    fix.opts->trunk_hangtime = 2.0f;
    fix.state->last_cc_sync_time = (time_t)1000;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.25, 1000.25);
    CHECK("the legacy path keeps its own reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_HANGTIME);
    CHECK("the legacy path publishes the cap", fix.state->scan_timing.visit_limit_ms == 45000U);
    CHECK("the legacy path publishes the visit deadline", fabs(fix.state->scan_timing.visit_deadline_m - 145.0) < 1e-6);
    CHECK("the legacy path has no dwell", fix.state->scan_timing.dwell_ms == 0U);
    CHECK("the legacy path has no hold", fix.state->scan_timing.hold_ms == 0U);
    check_visit_deadline_matches_expired(&fix, "legacy path holds before the cap", "legacy path expires after the cap");
    /* A sub-second cap publishes as off, matching how the engine reads it. */
    fix.opts->scan_max_visit_ms = 999;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.25, 1000.25);
    CHECK("a sub-second cap publishes off", fix.state->scan_timing.visit_limit_ms == 0U);
    CHECK("a sub-second cap publishes no deadline", fix.state->scan_timing.visit_deadline_m < 0.0);
    fixture_free(&fix);
}

/* Suspension shows up as a paused cap, not a vanished one: the effective limit stays on screen
 * while the countdown stops, for the operator hold and for a talkgroup hold alike. */
static void
test_visit_cap_publication_pauses_under_hold(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 45000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    fix.state->lcn_scan_hold = 1;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 120.0, 120.0);
    CHECK("manual hold reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_MANUAL_HOLD);
    CHECK("manual hold keeps the cap", fix.state->scan_timing.visit_limit_ms == 45000U);
    CHECK("manual hold pauses the cap", fix.state->scan_timing.visit_deadline_m < 0.0);
    /* A talkgroup hold on the call being followed pauses the cap while the step timer runs on. */
    fix.state->lcn_scan_hold = 0;
    fix.state->tg_hold = 22;
    open_call_identity(&fix, 0U, DSD_CALL_KIND_GROUP_VOICE, 11, 22, 22, 121.0);
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 122.0, 122.0);
    CHECK("a talkgroup hold keeps the step reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_IDLE_DWELL);
    CHECK("a talkgroup hold keeps the cap", fix.state->scan_timing.visit_limit_ms == 45000U);
    CHECK("a talkgroup hold pauses the cap", fix.state->scan_timing.visit_deadline_m < 0.0);
    fixture_free(&fix);
}

/*
 * A runtime switch out of --trunk-scan must not hand -Y an anchor the coordinator's rotation left
 * behind: while the coordinator owns the rotation the -Y tick disarms the anchor, so the first
 * tick after the switch starts a fresh full limit instead of expiring at once.
 */
static void
test_visit_cap_trunk_scan_switch_starts_fresh(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    fix.opts->scan_max_visit_ms = 30000;
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    CHECK("the -Y visit is anchored", fabs(fix.state->scan_visit_since_m - 100.0) < 1e-9);
    /* --trunk-scan takes over: the coordinator keeps its own per-target anchor. */
    fix.opts->trunk_scan_enabled = 1;
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 200.0);
    CHECK("the coordinator's tick disarms the -Y anchor", fix.state->scan_visit_since_m < 0.0);
    CHECK("the disarmed anchor tracks the row", fix.state->scan_visit_roll_seen == fix.state->lcn_freq_roll);
    /* Back to -Y, minutes later: the visit starts here, not at the park before the switch. */
    fix.opts->trunk_scan_enabled = 0;
    CHECK("the switch back publishes no stale deadline", dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) < 0.0);
    CHECK("the switch back does not expire", dsd_engine_scan_visit_expired(fix.opts, fix.state, 500.0) == 0);
    dsd_engine_scan_visit_tick(fix.opts, fix.state, 500.0);
    CHECK("the first owning tick anchors at now", fabs(fix.state->scan_visit_since_m - 500.0) < 1e-9);
    CHECK("the fresh limit is a full one", fabs(dsd_engine_scan_visit_deadline_m(fix.opts, fix.state) - 530.0) < 1e-9);
    CHECK("the fresh limit holds", dsd_engine_scan_visit_expired(fix.opts, fix.state, 529.999) == 0);
    CHECK("the fresh limit expires", dsd_engine_scan_visit_expired(fix.opts, fix.state, 530.001) == 1);
    fixture_free(&fix);
}

/* ---- Issue #526: analog rows ------------------------------------------------ */

/* The analog FM monitor on PCM input, whose carrier the received-tone tap has published open. */
static void
analog_row(gate_fixture* fix, int carrier_open) {
    fix->opts->analog_only = 1;
    fix->opts->monitor_input_audio = 1;
    fix->opts->audio_in_type = AUDIO_IN_WAV;
    fix->state->analog_rx.carrier_open = carrier_open;
}

/* The carrier probe both scanners hold analog rows on: the tap's carrier while the analog monitor
 * runs, with no digital carrier flagged, no trunking state machine owning the channel and the
 * publication not stale -- and whether audio is played has no part in it. */
static void
test_analog_carrier_probe(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    CHECK("no probe arguments", dsd_scan_analog_carrier_open(NULL, fix.state) == 0);
    analog_row(&fix, 1);
    CHECK("carrier open", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 1);
    fix.opts->audio_out = 0;
    CHECK("carrier without audio out", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 1);
    fix.state->analog_rx.carrier_open = 0;
    CHECK("carrier closed", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 0);
    fix.state->analog_rx.carrier_open = 1;
    fix.state->carrier = 1;
    CHECK("digital carrier flagged", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 0);
    fix.state->carrier = 0;
    fix.opts->trunk_enable = 1;
    CHECK("trunking owns the channel", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 0);
    fix.opts->trunk_enable = 0;
    fix.state->analog_rx.stale_after_ms = 1U;
    CHECK("stale publication", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 0);
    fix.state->analog_rx.stale_after_ms = UINT64_MAX;
    CHECK("fresh publication", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 1);
    /* The deadline is read on the clock the tap set it on, which a test build may replace: a tap clock behind the real
       one leaves a deadline the real clock has passed fresh, and one ahead of it makes a deadline still ahead of the
       real clock stale. */
    const uint64_t real_ms = dsd_realtime_mono_ms();
    g_tap_clock_ms = 1000U;
    fix.state->analog_rx.stale_after_ms = 2000U;
    CHECK("fresh on the tap's clock behind the real one", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 1);
    g_tap_clock_ms = real_ms + 7200000U;
    fix.state->analog_rx.stale_after_ms = real_ms + 3600000U;
    CHECK("stale on the tap's clock ahead of the real one", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 0);
    g_tap_clock_ms = 0U;
    fix.state->analog_rx.stale_after_ms = 0U;
    fix.opts->analog_only = 0;
    CHECK("digital row", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 0);
    /* The AM monitor (issue #524) on an RTL stream: no tone detection runs there, yet its carrier holds the row as the
       FM monitor's does, with no audio played as well. */
    analog_row(&fix, 1);
    fix.opts->audio_in_type = AUDIO_IN_RTL;
    fix.opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    fix.opts->audio_out = 0;
    CHECK("AM carrier open", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 1);
    fix.state->analog_rx.carrier_open = 0;
    CHECK("AM carrier closed", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 0);
    fix.state->analog_rx.carrier_open = 1;
    fix.opts->monitor_input_audio = 0;
    CHECK("AM without the monitor", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 0);
    fixture_free(&fix);
}

/* Issue #527: under a CTCSS/DCS receive policy the probe is only the traffic the policy passes. A carrier still being
 * checked is no activity, so it restarts no hold and leaves no tail behind it, though its PENDING verdict on the
 * carrier (dsd_scan_analog_tone_gate()) holds a row by itself while it lasts; a rejected one holds nothing. With no
 * policy, or with no carrier, nothing changes. */
static void
test_analog_carrier_probe_follows_the_tone_verdict(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    analog_row(&fix, 1);
    fix.opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    fix.opts->analog_tone_filter = DSD_TONE_FILTER_ALLOW;
    CHECK("tone list", dsd_tone_set_parse("100.0", &fix.opts->analog_tone_set, NULL, 0) == 0);

    static const struct {
        int gate;
        int activity;
    } verdicts[] = {
        {DSD_ANALOG_TONE_GATE_PENDING, 0},
        {DSD_ANALOG_TONE_GATE_ALLOWED, 1},
        {DSD_ANALOG_TONE_GATE_REJECTED, 0},
    };

    for (size_t i = 0; i < sizeof(verdicts) / sizeof(verdicts[0]); i++) {
        fix.state->analog_rx.gate = verdicts[i].gate;
        CHECK("only traffic the policy passes is activity",
              dsd_scan_analog_carrier_open(fix.opts, fix.state) == verdicts[i].activity);
        CHECK("the verdict on the carrier", dsd_scan_analog_tone_gate(fix.opts, fix.state) == verdicts[i].gate);
    }
    /* Published OFF under the list policy is no verdict of it yet, which fails closed as a check. */
    fix.state->analog_rx.gate = DSD_ANALOG_TONE_GATE_OFF;
    CHECK("no verdict yet is no activity",
          dsd_scan_analog_carrier_open(fix.opts, fix.state) == 0
              && dsd_scan_analog_tone_gate(fix.opts, fix.state) == DSD_ANALOG_TONE_GATE_PENDING);
    /* No carrier: nothing is being checked on air, and nothing holds. */
    fix.state->analog_rx.gate = DSD_ANALOG_TONE_GATE_PENDING;
    fix.state->analog_rx.carrier_open = 0;
    CHECK("no carrier, no check", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 0
                                      && dsd_scan_analog_tone_gate(fix.opts, fix.state) == DSD_ANALOG_TONE_GATE_OFF);
    /* No policy: the carrier is activity, as it was before one existed. */
    fix.state->analog_rx.carrier_open = 1;
    fix.state->analog_rx.gate = DSD_ANALOG_TONE_GATE_OFF;
    fix.opts->analog_tone_filter = DSD_TONE_FILTER_OFF;
    CHECK("no policy", dsd_scan_analog_carrier_open(fix.opts, fix.state) == 1
                           && dsd_scan_analog_tone_gate(fix.opts, fix.state) == DSD_ANALOG_TONE_GATE_OFF);
    fixture_free(&fix);
}

/* The voice gate never owns an analog row: a global --scan-voice-only publishes no gate phase
 * there, a sync the row cannot produce is ignored, and the hangtime rule decides the step. */
static void
test_voice_gate_exempts_analog_rows(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    analog_row(&fix, 1);
    dsd_scan_voice_gate_note_retune(fix.state, 100.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 100.0);
    CHECK("analog phase off", fix.state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_OFF);
    CHECK("analog gate abstains", dsd_scan_voice_gate_owns_step(fix.opts, fix.state) == 0);
    CHECK("analog gate never steps", dsd_scan_voice_gate_should_step(fix.opts, fix.state, 500.0) == 0);
    /* Back on a digital row the gate is the global one again. */
    fix.opts->analog_only = 0;
    dsd_scan_voice_gate_note_retune(fix.state, 200.0);
    dsd_scan_voice_gate_tick(fix.opts, fix.state, 1, 200.0);
    CHECK("digital gate owns", dsd_scan_voice_gate_owns_step(fix.opts, fix.state) != 0);
    fixture_free(&fix);
}

/* -Y analog rows: the stay reads "Carrier" while the carrier is open -- the hangtime window it
 * keeps restarting, with no dwell or hold of its own -- and "Hangtime" once it has dropped. */
static void
test_y_timing_carrier_on_analog_rows(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    analog_row(&fix, 1);
    fix.opts->trunk_hangtime = 1.0f;
    fix.state->last_cc_sync_time = (time_t)1000;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.25, 1000.25);
    CHECK("carrier reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_CARRIER);
    check_timing_window("carrier start", "carrier deadline", "carrier span", &fix.state->scan_timing, 100.0, 102.0,
                        2000U);
    CHECK("carrier has no dwell", fix.state->scan_timing.dwell_ms == 0U && fix.state->scan_timing.hold_ms == 0U);
    fix.state->analog_rx.carrier_open = 0;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.5, 1000.5);
    CHECK("hangtime after the carrier", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_HANGTIME);
    check_timing_window("tail start", "tail deadline", "tail span", &fix.state->scan_timing, 100.0, 102.0, 2000U);
    /* The AM monitor's carrier (issue #524) reads "Carrier" as well. */
    fix.opts->audio_in_type = AUDIO_IN_RTL;
    fix.opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    fix.state->analog_rx.carrier_open = 1;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.5, 1000.5);
    CHECK("AM carrier reason", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_CARRIER);
    fix.state->analog_rx.carrier_open = 0;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.5, 1000.5);
    CHECK("hangtime after the AM carrier", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_HANGTIME);
    /* An operator hold still wins. */
    fix.state->analog_rx.carrier_open = 1;
    fix.state->lcn_scan_hold = 1;
    dsd_engine_scan_y_timing_tick(fix.opts, fix.state, 100.5, 1000.5);
    CHECK("hold wins over carrier", fix.state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_MANUAL_HOLD);
    fixture_free(&fix);
}

static void
test_receive_admission_bounds_acquisition(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        g_failures++;
        return;
    }
    CHECK("DCC filter", dsd_receive_edit_parse(&fix.opts->receive, DSD_RECEIVE_DCC, 1, "2", "", "", NULL, 0) == 0);
    fix.state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    fix.state->dmr_color_code = 16;
    CHECK("checking gets bounded acquisition", !dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 100.9));
    CHECK("unknown code cannot renew acquisition", dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 101.1));
    fix.state->dmr_color_code = 3;
    CHECK("rejected code cannot hold", dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 101.1));
    fix.state->dmr_color_code = 2;
    CHECK("allowed service retains normal scan policy",
          !dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 101.1));
    CHECK("slot filter", dsd_receive_edit_parse(&fix.opts->receive, DSD_RECEIVE_SLOT, 1, "1", "", "", NULL, 0) == 0);
    dsd_call_observation obs = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_source_id = 11,
        .ota_target_id = 22,
        .policy_target_id = 22,
        .observed_m = 101.0,
    };
    (void)dsd_call_state_observe(fix.state, &obs, DSD_CALL_BOUNDARY_BEGIN);
    const dsd_call_crypto_update crypto = {.classification = DSD_CALL_CRYPTO_CLEAR, .audio_permitted = 1};
    (void)dsd_call_state_update_crypto(fix.state, 0, DSD_SYNC_DMR_BS_VOICE_POS, &crypto);
    (void)decoded_media(fix.state, 0, 1, 101.0);
    (void)decoded_media(fix.state, 0, 1, 101.25);
    fix.state->currentslot = 1;
    CHECK("rejected second slot cannot interrupt accepted first slot",
          !dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 101.3));
    CHECK("other slot's stale media cannot renew hold",
          dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 104.0));
    /* Whichever lane the decoder is on: an idle admitted TS1 does not keep a channel only rejected TS2 traffic holds,
       and admitted media keeps it. */
    fix.state->currentslot = 0;
    CHECK("an idle admitted lane cannot hold rejected traffic",
          dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 104.0));
    (void)decoded_media(fix.state, 0, 1, 103.9);
    CHECK("admitted media on either lane holds", !dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 104.0));
    /* Issue #637: an admitted call that ended still holds through its voice hold, for the reply, and no longer. */
    (void)dsd_call_state_end(fix.state, 0, 104.0);
    fix.opts->scan_voice_only = 1;
    CHECK("an ended admitted call holds through its voice hold",
          !dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 104.5));
    CHECK("an ended admitted call holds no longer than its voice hold",
          dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 110.0));
    fix.opts->scan_voice_only = 0;
    /* With voice-only scanning off, an admitted data call in progress keeps the channel; voice-only waits for voice. */
    dsd_call_observation data = {.protocol = DSD_SYNC_DMR_BS_DATA_POS,
                                 .slot = 0,
                                 .kind = DSD_CALL_KIND_DATA,
                                 .ota_target_id = 33,
                                 .observed_m = 109.5};
    (void)dsd_call_state_observe(fix.state, &data, DSD_CALL_BOUNDARY_BEGIN);
    fix.opts->scan_voice_only = 1;
    CHECK("voice-only scanning does not wait for data",
          dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 110.0));
    fix.opts->scan_voice_only = 0;
    CHECK("an admitted data call keeps the channel", !dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 110.0));
    /* A call whose terminator was missed stays ACTIVE: once it is no longer heard it holds nothing. */
    CHECK("a stale admitted call cannot hold rejected traffic",
          dsd_scan_receive_should_leave(fix.opts, fix.state, 100.0, 120.0));
    /* A sync loss forgets the live colour code: the call admitted by the code it was received with keeps its voice
       hold until the carrier proves the code again. */
    (void)dsd_call_state_end(fix.state, 0, 110.0);
    DSD_MEMSET(&fix.opts->receive, 0, sizeof fix.opts->receive);
    CHECK("DCC allow", dsd_receive_edit_parse(&fix.opts->receive, DSD_RECEIVE_DCC, 1, "2", "", "", NULL, 0) == 0);
    fix.state->dmr_color_code = 2;
    dsd_call_observation voice2 = obs;
    voice2.observed_m = 120.0;
    (void)dsd_call_state_observe(fix.state, &voice2, DSD_CALL_BOUNDARY_BEGIN);
    (void)dsd_call_state_update_crypto(fix.state, 0, DSD_SYNC_DMR_BS_VOICE_POS, &crypto);
    (void)decoded_media(fix.state, 0, 1, 120.0);
    (void)decoded_media(fix.state, 0, 1, 120.5);
    fix.state->dmr_color_code = 16;
    fix.opts->scan_voice_only = 1;
    CHECK("an admitted call keeps its hold while the live code is unknown",
          !dsd_scan_receive_should_leave(fix.opts, fix.state, 119.0, 121.0));
    fix.opts->scan_voice_only = 0;
    fixture_free(&fix);
}

/* ---- Issue #890: the policy table, family binding and the DMO Hold rule ---- */

/* One identity of the policy table's tests: the known bits and the values. */
static dsd_trunk_scan_activity_identity
policy_identity(uint8_t known, uint32_t target, uint32_t source, uint8_t is_private, uint8_t encrypted, uint8_t data) {
    dsd_trunk_scan_activity_identity id;
    DSD_MEMSET(&id, 0, sizeof(id));
    id.known = known;
    id.target = target;
    id.source = source;
    id.is_private = is_private;
    id.encrypted = encrypted;
    id.data_call = data;
    return id;
}

/* Issue #1036: a P25 call whose source was checked as the literal 0 is judged by the radio list's exact `0` row, as a
 * known radio by its row: under a blocking row its media holds nothing, active or ended, with its target known or not.
 * A source of 0 that was not checked stays unknown and holds, and so does a dPMR or TETRA DMO report naming source 0
 * (KNOWN_SOURCE with 0): the exact `0` row is never asked. */
static void
test_checked_zero_source_not_held(void) {
    static const struct {
        uint64_t target;
        int checked, blocks, held;
        const char* tag;
    } cases[] = {
        {100U, 1, 1, 0, "a checked 0 under a blocking 0 row is not held"},
        {0U, 1, 1, 0, "a checked 0 with no target under a blocking 0 row is not held"},
        {100U, 1, 0, 1, "a checked 0 without a blocking 0 row holds"},
        {100U, 0, 1, 1, "an unchecked 0 stays unknown and holds"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        gate_fixture fix;
        if (fixture_init(&fix) != 0) {
            DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
            g_failures++;
            return;
        }
        g_zero_row_blocks = cases[i].blocks;
        dsd_call_observation obs;
        DSD_MEMSET(&obs, 0, sizeof(obs));
        obs.protocol = DSD_SYNC_P25P1_POS;
        obs.kind = DSD_CALL_KIND_GROUP_VOICE;
        obs.ota_target_id = cases[i].target;
        obs.policy_target_id = cases[i].target;
        obs.source_zero_checked = (uint8_t)cases[i].checked;
        obs.observed_m = 100.0;
        (void)dsd_call_state_observe(fix.state, &obs, DSD_CALL_BOUNDARY_BEGIN);
        (void)decoded_media(fix.state, 0U, 1, 100.0);
        (void)decoded_media(fix.state, 0U, 1, 100.15);
        CHECK(cases[i].tag, (probe_voice(&fix).retained_media_m > 0.0) == cases[i].held);
        (void)dsd_call_state_end_ex(fix.state, 0U, 100.2, DSD_CALL_END_TERMINATOR);
        CHECK(cases[i].tag, (probe_voice(&fix).retained_media_m > 0.0) == cases[i].held);
        g_zero_row_blocks = 0;
        fixture_free(&fix);
    }

    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    g_zero_row_blocks = 1;
    g_zero_row_uses = 0;
    const uint8_t known = DSD_SCAN_ACTIVITY_KNOWN_DATA | DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED
                          | DSD_SCAN_ACTIVITY_KNOWN_PARTY | DSD_SCAN_ACTIVITY_KNOWN_SOURCE;
    const int numerics[] = {DSD_SYNC_DPMR_FS2_POS, DSD_SYNC_TETRA_SB_POS};
    for (size_t i = 0; i < sizeof numerics / sizeof numerics[0]; i++) {
        dsd_trunk_scan_activity_identity anonymous = policy_identity(known, 0U, 0U, 0U, 0U, 0U);
        CHECK("a dPMR/TETRA DMO source 0 with no target holds",
              dsd_scan_activity_policy_allows(fix.opts, fix.state, numerics[i], &anonymous) == 1);
        dsd_trunk_scan_activity_identity targeted =
            policy_identity(known | DSD_SCAN_ACTIVITY_KNOWN_TARGET, 5U, 0U, 0U, 0U, 0U);
        CHECK("a dPMR/TETRA DMO source 0 with a target holds",
              dsd_scan_activity_policy_allows(fix.opts, fix.state, numerics[i], &targeted) == 1);
    }
    CHECK("the exact 0 row is never asked for a dPMR/TETRA DMO source 0", g_zero_row_uses == 0);
    g_zero_row_blocks = 0;
    fixture_free(&fix);
}

/* The policy table, family row by family row (dsd_scan_activity_policy_allows()), on the stand-in evaluators: a callsign
   family (YSF, D-STAR, M17) takes no talkgroup policy, so neither the allow list nor a Hold stops it, while the known
   data, party and encryption restrictions do; a numeric family (dPMR, TETRA DMO) goes through the evaluators with a
   known target, and holds nothing anonymous under a Hold, the allow list or a blocked source. A restriction that
   depends on a field the report does not know holds nothing (F9). */
static void
test_policy_table_rows(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
        g_failures++;
        return;
    }
    dsd_opts* o = fix.opts;
    dsd_state* st = fix.state;
    const uint8_t all =
        DSD_SCAN_ACTIVITY_KNOWN_DATA | DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED | DSD_SCAN_ACTIVITY_KNOWN_PARTY;
    const int callsigns[] = {DSD_SYNC_YSF_POS, DSD_SYNC_DSTAR_HD_POS, DSD_SYNC_M17_LSF_POS};
    for (size_t i = 0; i < sizeof(callsigns) / sizeof(callsigns[0]); i++) {
        const int p = callsigns[i];
        dsd_trunk_scan_activity_identity voice = policy_identity(all, 0U, 0U, 0U, 0U, 0U);
        CHECK("callsign: a clear group voice call holds", dsd_scan_activity_policy_allows(o, st, p, &voice) == 1);
        /* Issue #890: one the protocol's own receive filter refused (M17's CAN filter) holds nothing. */
        dsd_trunk_scan_activity_identity refused = voice;
        refused.receive_refused = 1U;
        CHECK("callsign: a call its receive filter refused holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &refused) == 0);
        o->trunk_use_allow_list = 1;
        st->tg_hold = 55U;
        CHECK("callsign: no allow list or Hold applies", dsd_scan_activity_policy_allows(o, st, p, &voice) == 1);
        o->trunk_use_allow_list = 0;
        st->tg_hold = 0U;
        dsd_trunk_scan_activity_identity data = policy_identity(all, 0U, 0U, 0U, 0U, 1U);
        CHECK("callsign: data under --no-data-calls holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &data) == 0);
        o->trunk_tune_data_calls = 1;
        CHECK("callsign: data followed holds", dsd_scan_activity_policy_allows(o, st, p, &data) == 1);
        o->trunk_tune_data_calls = 0;
        dsd_trunk_scan_activity_identity unknown_data =
            policy_identity(DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED | DSD_SCAN_ACTIVITY_KNOWN_PARTY, 0U, 0U, 0U, 0U, 0U);
        CHECK("callsign: data unknown under --no-data-calls holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &unknown_data) == 0);
        o->trunk_tune_data_calls = 1;
        CHECK("callsign: data unknown with data followed holds",
              dsd_scan_activity_policy_allows(o, st, p, &unknown_data) == 1);
        o->trunk_tune_data_calls = 0;
        dsd_trunk_scan_activity_identity enc = policy_identity(all, 0U, 0U, 0U, 1U, 0U);
        dsd_trunk_scan_activity_identity unknown_enc =
            policy_identity(DSD_SCAN_ACTIVITY_KNOWN_DATA | DSD_SCAN_ACTIVITY_KNOWN_PARTY, 0U, 0U, 0U, 0U, 0U);
        CHECK("callsign: encrypted holds with encrypted calls followed",
              dsd_scan_activity_policy_allows(o, st, p, &enc));
        CHECK("callsign: encryption unknown holds without a lockout",
              dsd_scan_activity_policy_allows(o, st, p, &unknown_enc));
        o->trunk_tune_enc_calls = 0;
        CHECK("callsign: encrypted under --enc-lockout holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &enc) == 0);
        CHECK("callsign: encryption unknown under --enc-lockout holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &unknown_enc) == 0);
        CHECK("callsign: clear under --enc-lockout holds", dsd_scan_activity_policy_allows(o, st, p, &voice) == 1);
        o->trunk_tune_enc_calls = 1;
        dsd_trunk_scan_activity_identity priv = policy_identity(all, 0U, 0U, 1U, 0U, 0U);
        dsd_trunk_scan_activity_identity unknown_party =
            policy_identity(DSD_SCAN_ACTIVITY_KNOWN_DATA | DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED, 0U, 0U, 0U, 0U, 0U);
        o->trunk_tune_private_calls = 0;
        CHECK("callsign: a private call with private calls off holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &priv) == 0);
        CHECK("callsign: a group call with private calls off holds", dsd_scan_activity_policy_allows(o, st, p, &voice));
        CHECK("callsign: party unknown with private calls off holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &unknown_party) == 0);
        o->trunk_tune_private_calls = 1;
        o->trunk_tune_group_calls = 0;
        CHECK("callsign: a group call with group calls off holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &voice) == 0);
        CHECK("callsign: party unknown with group calls off holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &unknown_party) == 0);
        o->trunk_tune_group_calls = 1;
        CHECK("callsign: party unknown with both followed holds",
              dsd_scan_activity_policy_allows(o, st, p, &unknown_party) == 1);
    }
    const int numerics[] = {DSD_SYNC_DPMR_FS2_POS, DSD_SYNC_TETRA_SB_POS};
    const uint8_t known_ids = DSD_SCAN_ACTIVITY_KNOWN_DATA | DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED
                              | DSD_SCAN_ACTIVITY_KNOWN_TARGET | DSD_SCAN_ACTIVITY_KNOWN_SOURCE;
    for (size_t i = 0; i < sizeof(numerics) / sizeof(numerics[0]); i++) {
        const int p = numerics[i];
        dsd_trunk_scan_activity_identity anon =
            policy_identity(all & ~DSD_SCAN_ACTIVITY_KNOWN_PARTY, 0U, 0U, 0U, 0U, 0U);
        CHECK("numeric: anonymous holds without a Hold or allow list",
              dsd_scan_activity_policy_allows(o, st, p, &anon));
        dsd_trunk_scan_activity_identity anon_refused = anon;
        anon_refused.receive_refused = 1U;
        CHECK("numeric: a call its receive filter refused holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &anon_refused) == 0);
        st->tg_hold = 55U;
        CHECK("numeric: anonymous under a Hold holds nothing", dsd_scan_activity_policy_allows(o, st, p, &anon) == 0);
        st->tg_hold = 0U;
        o->trunk_use_allow_list = 1;
        CHECK("numeric: anonymous under the allow list holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &anon) == 0);
        o->trunk_use_allow_list = 0;
        dsd_trunk_scan_activity_identity anon_src = policy_identity(
            DSD_SCAN_ACTIVITY_KNOWN_DATA | DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED | DSD_SCAN_ACTIVITY_KNOWN_SOURCE, 0U, 777U,
            0U, 0U, 0U);
        g_blocked_radio = 777U;
        CHECK("numeric: anonymous from a blocked source holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &anon_src) == 0);
        g_blocked_radio = 0U;
        CHECK("numeric: anonymous from another source holds", dsd_scan_activity_policy_allows(o, st, p, &anon_src));
        /* A private call whose callee is not known yet, from the held radio, is the Hold's (the policy holds a private
           call by either party, and the audio gate plays it): it holds, unless the radio list blocks the radio. A group
           call from that radio, or a private call from another, holds nothing. */
        dsd_trunk_scan_activity_identity caller_only =
            policy_identity(DSD_SCAN_ACTIVITY_KNOWN_DATA | DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED
                                | DSD_SCAN_ACTIVITY_KNOWN_SOURCE | DSD_SCAN_ACTIVITY_KNOWN_PARTY,
                            0U, 777U, 1U, 0U, 0U);
        st->tg_hold = 777U;
        CHECK("numeric: the held caller's private call with no callee holds",
              dsd_scan_activity_policy_allows(o, st, p, &caller_only) == 1);
        g_blocked_radio = 777U;
        CHECK("numeric: ... unless the radio list blocks it",
              dsd_scan_activity_policy_allows(o, st, p, &caller_only) == 0);
        g_blocked_radio = 0U;
        dsd_trunk_scan_activity_identity group_from_held = caller_only;
        group_from_held.is_private = 0U;
        CHECK("numeric: a group call of no target from the held radio holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &group_from_held) == 0);
        st->tg_hold = 778U;
        CHECK("numeric: another radio's private call with no callee holds nothing under a Hold",
              dsd_scan_activity_policy_allows(o, st, p, &caller_only) == 0);
        st->tg_hold = 0U;
        dsd_trunk_scan_activity_identity call = policy_identity(known_ids, 100U, 200U, 0U, 0U, 0U);
        CHECK("numeric: a known target of unknown party holds", dsd_scan_activity_policy_allows(o, st, p, &call));
        o->trunk_use_allow_list = 1;
        CHECK("numeric: a known target goes through the evaluator (allow list refuses it)",
              dsd_scan_activity_policy_allows(o, st, p, &call) == 0);
        g_allowed_radio = 200U;
        CHECK("numeric: the source reaches the evaluator", dsd_scan_activity_policy_allows(o, st, p, &call) == 1);
        g_allowed_radio = 0U;
        o->trunk_use_allow_list = 0;
        dsd_trunk_scan_activity_identity priv =
            policy_identity(known_ids | DSD_SCAN_ACTIVITY_KNOWN_PARTY, 100U, 200U, 1U, 0U, 0U);
        dsd_trunk_scan_activity_identity group =
            policy_identity(known_ids | DSD_SCAN_ACTIVITY_KNOWN_PARTY, 100U, 200U, 0U, 0U, 0U);
        o->trunk_tune_private_calls = 0;
        CHECK("numeric: private evaluator for a private call", dsd_scan_activity_policy_allows(o, st, p, &priv) == 0);
        CHECK("numeric: group evaluator for a group call", dsd_scan_activity_policy_allows(o, st, p, &group) == 1);
        CHECK("numeric: party unknown with private calls off holds nothing (F9)",
              dsd_scan_activity_policy_allows(o, st, p, &call) == 0);
        o->trunk_tune_private_calls = 1;
        dsd_trunk_scan_activity_identity data = policy_identity(known_ids, 100U, 200U, 0U, 0U, 1U);
        CHECK("numeric: data under --no-data-calls holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &data) == 0);
        dsd_trunk_scan_activity_identity anon_enc = policy_identity(DSD_SCAN_ACTIVITY_KNOWN_DATA, 0U, 0U, 0U, 0U, 0U);
        o->trunk_tune_enc_calls = 0;
        CHECK("numeric: encryption unknown under --enc-lockout holds nothing",
              dsd_scan_activity_policy_allows(o, st, p, &anon_enc) == 0);
        o->trunk_tune_enc_calls = 1;
        CHECK("numeric: encryption unknown with encrypted calls followed holds",
              dsd_scan_activity_policy_allows(o, st, p, &anon_enc) == 1);
    }
    CHECK("no identity holds nothing", dsd_scan_activity_policy_allows(o, st, DSD_SYNC_YSF_POS, NULL) == 0);
    fixture_free(&fix);
}

/* A TETRA voice epoch on slot 0 whose checked speech is direct mode (@p direct) or trunked, from @p t over @p span. */
static void
open_tetra_epoch(gate_fixture* fix, int direct, double t, double span, uint64_t src, uint64_t dst) {
    dsd_call_observation obs;
    DSD_MEMSET(&obs, 0, sizeof(obs));
    obs.protocol = DSD_SYNC_TETRA_NDB_POS;
    obs.kind = DSD_CALL_KIND_GROUP_VOICE;
    obs.ota_source_id = src;
    obs.ota_target_id = dst;
    obs.policy_target_id = dst;
    obs.observed_m = t;
    (void)dsd_call_state_observe(fix->state, &obs, DSD_CALL_BOUNDARY_BEGIN);
    (void)dsd_call_state_update_media(fix->state, 0U, 1, t);
    (void)dsd_call_state_note_checked_media_tetra(fix->state, 0U, direct, t);
    (void)dsd_call_state_update_media(fix->state, 0U, 1, t + span);
    (void)dsd_call_state_note_checked_media_tetra(fix->state, 0U, direct, t + span);
}

/* The voice probe takes media only of the row's family (scan_voice_call_of_row_family()): an untyped row every
   protocol's, a typed row its class's alone, and a tetra-dmo row only direct mode speech. TMO speech on a DMO row holds
   nothing, and a span of TMO then DMO speech starts again at the DMO frame. */
static void
test_voice_probe_binds_the_row_family(void) {
    static const struct {
        dsd_scan_mode mode;
        int protocol;
        int held;
        const char* tag;
    } cases[] = {
        {DSD_SCAN_MODE_INHERIT, DSD_SYNC_DMR_BS_VOICE_POS, 1, "untyped row: DMR media"},
        {DSD_SCAN_MODE_YSF, DSD_SYNC_YSF_POS, 1, "ysf row: YSF media"},
        {DSD_SCAN_MODE_YSF, DSD_SYNC_DMR_BS_VOICE_POS, 0, "ysf row: DMR media"},
        {DSD_SCAN_MODE_DSTAR, DSD_SYNC_DSTAR_VOICE_POS, 1, "dstar row: D-STAR media"},
        {DSD_SCAN_MODE_DSTAR, DSD_SYNC_YSF_POS, 0, "dstar row: YSF media"},
        {DSD_SCAN_MODE_DPMR, DSD_SYNC_DPMR_FS2_POS, 1, "dpmr row: dPMR media"},
        {DSD_SCAN_MODE_DPMR, DSD_SYNC_NXDN_POS, 0, "dpmr row: NXDN media"},
        {DSD_SCAN_MODE_M17, DSD_SYNC_M17_STR_POS, 1, "m17 row: M17 media"},
        {DSD_SCAN_MODE_M17, DSD_SYNC_P25P1_POS, 0, "m17 row: P25 media"},
        {DSD_SCAN_MODE_NXDN48, DSD_SYNC_NXDN_POS, 1, "nxdn48 row: NXDN media"},
        {DSD_SCAN_MODE_P25, DSD_SYNC_P25P2_POS, 1, "p25 row: Phase 2 media"},
        {DSD_SCAN_MODE_TETRA_DMO, DSD_SYNC_DMR_BS_VOICE_POS, 0, "tetra-dmo row: DMR media"},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        gate_fixture fix;
        if (fixture_init(&fix) != 0) {
            DSD_FPRINTF(stderr, "FAIL: %s: fixture\n", __func__);
            g_failures++;
            return;
        }
        if (cases[i].mode != DSD_SCAN_MODE_INHERIT) {
            CHECK("scope entered", dsd_scan_mode_enter(fix.opts, fix.state, cases[i].mode) == 0);
        }
        open_voice_epoch_proto(&fix, cases[i].protocol, 100.0, 0.15, DSD_CALL_KIND_GROUP_VOICE, 0U, 0U);
        CHECK(cases[i].tag, (probe_voice(&fix).retained_media_m > 0.0) == cases[i].held);
        fixture_free(&fix);
    }
    for (int direct = 0; direct < 2; direct++) {
        for (int typed = 0; typed < 2; typed++) {
            gate_fixture fix;
            if (fixture_init(&fix) != 0) {
                g_failures++;
                return;
            }
            if (typed) {
                CHECK("tetra-dmo scope entered",
                      dsd_scan_mode_enter(fix.opts, fix.state, DSD_SCAN_MODE_TETRA_DMO) == 0);
            }
            open_tetra_epoch(&fix, direct, 100.0, 0.15, 0U, 0U);
            const int want = !typed || direct;
            CHECK(direct ? "DMO speech" : "TMO speech", (probe_voice(&fix).retained_media_m > 0.0) == want);
            fixture_free(&fix);
        }
    }
    /* TMO speech, then one DMO frame: the span starts again at it, too short to qualify on a DMO row. */
    gate_fixture mixed;
    if (fixture_init(&mixed) != 0) {
        g_failures++;
        return;
    }
    CHECK("tetra-dmo scope entered", dsd_scan_mode_enter(mixed.opts, mixed.state, DSD_SCAN_MODE_TETRA_DMO) == 0);
    open_tetra_epoch(&mixed, 0, 100.0, 0.15, 0U, 0U);
    (void)dsd_call_state_note_checked_media_tetra(mixed.state, 0U, 1, 100.2);
    dsd_call_snapshot call;
    CHECK("call read", dsd_call_state_get(mixed.state, 0U, &call) > 0);
    CHECK("the span restarted at the DMO frame",
          call.checked_media_tetra_direct == 1U && fabs(call.checked_media_started_m - 100.2) < 1e-9);
    CHECK("one DMO frame after TMO speech holds nothing", probe_voice(&mixed).retained_media_m < 0.0);
    fixture_free(&mixed);
}

/* Media the row's family decoded before the row's landing (another visit) holds nothing on a typed row either. */
static void
test_voice_probe_typed_row_takes_its_own_visit(void) {
    gate_fixture fix;
    if (fixture_init(&fix) != 0) {
        g_failures++;
        return;
    }
    CHECK("ysf scope entered", dsd_scan_mode_enter(fix.opts, fix.state, DSD_SCAN_MODE_YSF) == 0);
    fix.state->scan_landing_visit = 7U;
    open_voice_epoch_proto(&fix, DSD_SYNC_YSF_POS, 100.0, 0.15, DSD_CALL_KIND_GROUP_VOICE, 0U, 0U);
    CHECK("YSF media of the visit holds", probe_voice(&fix).retained_media_m > 0.0);
    fix.state->scan_landing_visit = 8U;
    CHECK("retained media from before the landing holds nothing", probe_voice(&fix).retained_media_m < 0.0);
    fixture_free(&fix);
}

/* F7: a talkgroup Hold suspends a typed tetra-dmo row's visit cap only for an admitted direct mode talkspurt of this
   visit: a trunked call on the Hold, or a DMO one whose speech another visit heard, does not; an untyped row keeps the
   Hold's old reading (any active call of the held target). A typed row of another class takes its own family's call. */
static void
test_tg_hold_on_a_dmo_row_needs_its_dmo_talkspurt(void) {
    for (int typed = 0; typed < 2; typed++) {
        gate_fixture fix;
        if (fixture_init(&fix) != 0) {
            g_failures++;
            return;
        }
        if (typed) {
            CHECK("tetra-dmo scope entered", dsd_scan_mode_enter(fix.opts, fix.state, DSD_SCAN_MODE_TETRA_DMO) == 0);
        }
        fix.state->scan_landing_visit = 3U;
        fix.state->tg_hold = 9001U;
        open_tetra_epoch(&fix, 0, 100.0, 0.15, 42U, 9001U);
        CHECK(typed ? "dmo row: a TMO call on the Hold does not suspend"
                    : "untyped row: a TMO call on the Hold suspends",
              dsd_scan_tg_hold_call_active(fix.opts, fix.state) == !typed);
        open_tetra_epoch(&fix, 1, 101.0, 0.15, 42U, 9001U);
        CHECK("a DMO talkspurt on the Hold suspends", dsd_scan_tg_hold_call_active(fix.opts, fix.state) == 1);
        fix.state->scan_landing_visit = 4U;
        CHECK(typed ? "dmo row: a talkspurt of another visit does not suspend"
                    : "untyped row: the active held call suspends",
              dsd_scan_tg_hold_call_active(fix.opts, fix.state) == !typed);
        fixture_free(&fix);
    }
    gate_fixture other;
    if (fixture_init(&other) != 0) {
        g_failures++;
        return;
    }
    CHECK("dpmr scope entered", dsd_scan_mode_enter(other.opts, other.state, DSD_SCAN_MODE_DPMR) == 0);
    other.state->tg_hold = 22U;
    open_voice_epoch_proto(&other, DSD_SYNC_DMR_BS_VOICE_POS, 100.0, 0.15, DSD_CALL_KIND_GROUP_VOICE, 11U, 22U);
    CHECK("dpmr row: a DMR call on the Hold does not suspend",
          dsd_scan_tg_hold_call_active(other.opts, other.state) == 0);
    fixture_free(&other);
}

/* Issue #890: a talkgroup Hold is a number, and the callsign families (YSF, D-STAR, M17) name stations by callsign: an
   M17 destination's base-40 code (the placeholder TEST, no call sign, is 1310620) can equal a held talkgroup by chance,
   one a dPMR call can name too (its 24-bit air IDs reach 16777215).
   No call of those families stands for the Hold, neither by its target nor, for a private call, by its source, so none
   suspends a visit cap; a numeric family's call on the held talkgroup (dPMR) still does. */
static void
test_tg_hold_ignores_callsign_families(void) {
    static const struct {
        uint64_t src;
        uint64_t dst;
        const char* what;
        dsd_scan_mode mode;
        int protocol;
        dsd_call_kind kind;
        int suspends;
    } cases[] = {
        {11U, 1310620U, "M17 call to TEST (1310620)", DSD_SCAN_MODE_M17, DSD_SYNC_M17_STR_POS, DSD_CALL_KIND_VOICE, 0},
        {1310620U, 12U, "M17 private call from 1310620", DSD_SCAN_MODE_M17, DSD_SYNC_M17_STR_POS,
         DSD_CALL_KIND_PRIVATE_VOICE, 0},
        {13U, 1310620U, "YSF call coded 1310620", DSD_SCAN_MODE_YSF, DSD_SYNC_YSF_POS, DSD_CALL_KIND_GROUP_VOICE, 0},
        {14U, 1310620U, "D-STAR call coded 1310620", DSD_SCAN_MODE_DSTAR, DSD_SYNC_DSTAR_VOICE_POS, DSD_CALL_KIND_VOICE,
         0},
        {15U, 1310620U, "dPMR call to 1310620", DSD_SCAN_MODE_DPMR, DSD_SYNC_DPMR_FS2_POS, DSD_CALL_KIND_VOICE, 1},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        gate_fixture fix;
        if (fixture_init(&fix) != 0) {
            g_failures++;
            return;
        }
        CHECK("row scope entered", dsd_scan_mode_enter(fix.opts, fix.state, cases[i].mode) == 0);
        fix.state->scan_landing_visit = 3U;
        fix.state->tg_hold = 1310620U;
        open_voice_epoch_proto(&fix, cases[i].protocol, 100.0, 0.15, cases[i].kind, cases[i].src, cases[i].dst);
        CHECK(cases[i].what, dsd_scan_tg_hold_call_active(fix.opts, fix.state) == cases[i].suspends);
        fixture_free(&fix);
    }
}

int
main(void) {
    test_tick_leaves_phase_alone_without_scanner_mode();
    test_gate_off_never_steps();
    test_receive_admission_bounds_acquisition();
    test_idle_only_steps_at_qualify();
    test_never_synced_falls_back();
    test_voice_holds_through_tail();
    test_terminator_before_first_tick_holds();
    test_span_debounce();
    test_unchecked_media_never_qualifies();
    test_encrypted_lockout_needs_no_target();
    test_probe_binds_media_to_its_visit();
    test_reacquired_segment_reearns_span();
    test_non_media_updates_do_not_extend_hold();
    test_probe_tracks_active_and_retained_slots_independently();
    test_policy_gating();
    test_m17_voice_ignores_talkgroup_policy();
    test_wide_ids_read_as_unknown();
    test_source_only_blocked_radio_not_held();
    test_checked_zero_source_not_held();
    test_dropped_tolerant_p25_frame_is_no_sync();
    test_operator_hold_and_visit_reset();
    test_hold_over_an_avoided_row_keeps_nothing();
    test_stale_epoch_cannot_rearm();
    test_zero_ms_falls_back_to_defaults();
    test_tg_hold_call_active();
    test_y_timing_silent_under_trunk_scan();
    test_y_timing_legacy_hangtime_window();
    test_y_timing_hangtime_waits_for_the_input();
    test_y_timing_hangtime_without_anchor();
    test_y_timing_without_a_channel_map();
    test_y_timing_manual_hold_pauses_the_timer();
    test_y_timing_qualify_window();
    test_y_timing_voice_and_tail_share_the_hold_window();
    test_y_timing_hop_restarts_the_window();
    test_y_timing_seeds_visit_cap_off();
    test_visit_cap_disabled_never_expires();
    test_visit_cap_expires_from_the_tune_anchor();
    test_visit_cap_completed_hop_keeps_park_anchor();
    test_visit_cap_trunk_scan_switch_starts_fresh();
    test_visit_cap_ignores_sync_refresh();
    test_visit_cap_ignores_continuous_voice();
    test_visit_cap_manual_hold_suspends_and_release_restarts();
    test_visit_cap_tg_hold_match_suspends();
    test_policy_table_rows();
    test_voice_probe_binds_the_row_family();
    test_voice_probe_typed_row_takes_its_own_visit();
    test_tg_hold_on_a_dmo_row_needs_its_dmo_talkspurt();
    test_tg_hold_ignores_callsign_families();
    test_visit_cap_row_change_restarts();
    test_visit_cap_needs_a_second_usable_row();
    test_visit_cap_pending_tune_does_not_fire();
    test_visit_cap_publishes_the_visit_deadline();
    test_visit_cap_publication_pauses_under_hold();
    test_analog_carrier_probe();
    test_analog_carrier_probe_follows_the_tone_verdict();
    test_voice_gate_exempts_analog_rows();
    test_y_timing_carrier_on_analog_rows();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d voice-gate check(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
