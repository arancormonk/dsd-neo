// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Shared scan-timing display decision, independent of any frontend (issue #508).
 */

#include <assert.h>
#include <dsd-neo/app_control/scan_timing_view.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* dsd_state is far too large for the stack; the view only reads scan_timing and the
   voice-gate phase, both of which a zeroed block already answers for. */
static dsd_state*
make_state(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    assert(state != NULL);
    return state;
}

/* A scanner is running and a target is on air: the precondition every row shares. */
static void
make_opts(dsd_opts* opts) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    opts->trunk_scan_enabled = 1;
}

/* One published stay, stamped the way the decoder stamps it: an absolute deadline, or
   a negative one when nothing is counting down. */
static void
publish(dsd_state* state, uint8_t reason, uint8_t conventional, double deadline_m, uint32_t span_ms, uint32_t dwell_ms,
        uint32_t hold_ms) {
    DSD_MEMSET(&state->scan_timing, 0, sizeof(state->scan_timing));
    /* A zeroed block leaves visit_deadline_m at 0.0, which reads as a per-visit deadline
       at monotonic 0 -- long past. The decoder never publishes that: an unanchored cap is
       negative (#507), so the seed says so too. */
    state->scan_timing.visit_deadline_m = -1.0;
    state->scan_timing.reason = reason;
    state->scan_timing.conventional = conventional;
    state->scan_timing.started_m = (deadline_m >= 0.0) ? deadline_m - ((double)span_ms / 1000.0) : -1.0;
    state->scan_timing.deadline_m = deadline_m;
    state->scan_timing.span_ms = span_ms;
    state->scan_timing.dwell_ms = dwell_ms;
    state->scan_timing.hold_ms = hold_ms;
}

static void
assert_phrase(const dsd_app_scan_timing* view, const char* phrase) {
    assert(view->phrase != NULL);
    assert(strcmp(view->phrase, phrase) == 0);
}

/* The per-visit cap on top of a published stay (issue #507). Separate from publish()
   because the cap is not a property of the stay reason: the engine anchors it at parking
   and it rides whatever else happens to be holding the row. */
static void
seed_visit(dsd_state* state, uint32_t limit_ms, double visit_deadline_m) {
    state->scan_timing.visit_limit_ms = limit_ms;
    state->scan_timing.visit_deadline_m = visit_deadline_m;
}

/* A backend retune that has not resolved: nothing counts down, the idle dwell is
   disarmed until it does, and a conventional row still states its activity hold. */
static void
test_retune_pending_row(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_RETUNE_PENDING, 1U, -1.0, 0U, 3000U, 1200U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.active == 1U);
    assert(view.reason == (uint8_t)DSD_SCAN_STAY_RETUNE_PENDING);
    assert_phrase(&view, "Retune pending");
    assert(view.timer_live == 0U);
    assert(view.remaining_ms == 0U);
    assert(view.span_ms == 0U);
    assert(view.show_dwell == 1U);
    assert(view.dwell_ms == 3000U);
    assert(view.dwell_state == DSD_APP_SCAN_DWELL_SUSPENDED);
    assert(view.show_hold == 1U);
    assert(view.hold_ms == 1200U);
    assert(view.show_hang == 0U);
    assert(view.hang_ms == 0U);

    free(state);
}

/* A failed retune cooling down in place: the cooldown is the live window. */
static void
test_retune_retry_row(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_RETUNE_RETRY, 0U, 102.0, 2000U, 3000U, 0U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Retune retry");
    assert(view.timer_live == 1U);
    assert(view.remaining_ms == 2000U);
    assert(view.span_ms == 2000U);
    assert(view.show_dwell == 1U);
    assert(view.dwell_state == DSD_APP_SCAN_DWELL_SUSPENDED);
    assert(view.show_hold == 0U);

    free(state);
}

/* Hunting a control channel: the trunking state machine owns the clock, so there is
   no deadline to count down and no conventional hold to state. */
static void
test_cc_acquire_row(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_CC_ACQUIRE, 0U, -1.0, 0U, 3000U, 0U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Acquiring control");
    assert(view.timer_live == 0U);
    assert(view.show_dwell == 1U);
    assert(view.dwell_state == DSD_APP_SCAN_DWELL_SUSPENDED);
    assert(view.show_hold == 0U);
    assert(view.show_hang == 0U);

    free(state);
}

/* Following a trunked call: protocol hangtime ends the stay, so it is the budget worth
   naming beside the suspended dwell. */
static void
test_call_follow_row_shows_hangtime(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    opts.trunk_hangtime = 2.0f;
    publish(state, DSD_SCAN_STAY_CALL_FOLLOW, 0U, -1.0, 0U, 3000U, 0U);
    state->scan_timing.hang_ms = 7000U;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Following call");
    assert(view.timer_live == 0U);
    assert(view.show_dwell == 1U);
    assert(view.dwell_state == DSD_APP_SCAN_DWELL_SUSPENDED);
    assert(view.show_hold == 0U);
    assert(view.show_hang == 1U);
    assert(view.hang_ms == 7000U);

    /* A protocol override remains visible even when the configured -t is zero. */
    opts.trunk_hangtime = 0.0f;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.show_hang == 1U);
    assert(view.hang_ms == 7000U);

    state->scan_timing.hang_ms = 1250U;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.hang_ms == 1250U);

    /* An effective zero leaves nothing to state even with a positive -t. */
    opts.trunk_hangtime = 2.0f;
    state->scan_timing.hang_ms = 0U;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.show_hang == 0U);
    assert(view.hang_ms == 0U);

    free(state);
}

/* Hangtime belongs to a followed trunked call and to nothing else: no other row may
   claim -t, whatever it is set to. */
static void
test_hangtime_is_only_shown_while_following_a_call(void) {
    static const uint8_t others[] = {
        DSD_SCAN_STAY_RETUNE_PENDING, DSD_SCAN_STAY_RETUNE_RETRY, DSD_SCAN_STAY_CC_ACQUIRE, DSD_SCAN_STAY_VOICE,
        DSD_SCAN_STAY_ACTIVITY_HOLD,  DSD_SCAN_STAY_MANUAL_HOLD,  DSD_SCAN_STAY_IDLE_DWELL, DSD_SCAN_STAY_HANGTIME,
        DSD_SCAN_STAY_CARRIER,        DSD_SCAN_STAY_TONE_PENDING, DSD_SCAN_STAY_NO_LIST,
    };
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    opts.trunk_hangtime = 2.0f;
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        publish(state, others[i], 1U, -1.0, 0U, 3000U, 1200U);
        assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
        assert(view.show_hang == 0U);
        assert(view.hang_ms == 0U);
    }

    free(state);
}

/* Conventional voice on air: the hold window is the live timer, so restating it as a
   budget would print the same number twice. */
static void
test_voice_row(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_VOICE, 1U, 101.2, 2000U, 3000U, 2000U);
    state->scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_VOICE;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Voice");
    assert(view.timer_live == 1U);
    assert(view.remaining_ms == 1200U);
    assert(view.span_ms == 2000U);
    assert(view.show_dwell == 1U);
    assert(view.dwell_state == DSD_APP_SCAN_DWELL_SUSPENDED);
    assert(view.show_hold == 0U);
    assert(view.hold_ms == 2000U);

    free(state);
}

/* The activity hold reads as a voice tail only while the voice gate says the last
   voice frame has already gone by. */
static void
test_activity_hold_row_names_the_tail(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_ACTIVITY_HOLD, 1U, 100.8, 2000U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Activity hold");
    assert(view.timer_live == 1U);
    assert(view.remaining_ms == 800U);
    assert(view.show_dwell == 1U);
    assert(view.dwell_state == DSD_APP_SCAN_DWELL_SUSPENDED);
    assert(view.show_hold == 0U);

    state->scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_TAIL;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Voice tail");

    /* QUALIFY and VOICE are not a tail: only TAIL renames this row. */
    state->scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_QUALIFY;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Activity hold");

    free(state);
}

/* Issue #526: an analog row's carrier holds it. The live window is the hold (or the -Y hangtime)
   restarting from the last carrier, so the dwell reads as suspended and the hold is not restated. */
static void
test_carrier_row_suspends_the_dwell(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_CARRIER, 1U, 101.2, 2000U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.reason == DSD_SCAN_STAY_CARRIER);
    assert_phrase(&view, "Carrier");
    assert(view.timer_live == 1U);
    assert(view.remaining_ms == 1200U);
    assert(view.show_dwell == 1U);
    assert(view.dwell_state == DSD_APP_SCAN_DWELL_SUSPENDED);
    assert(view.show_hold == 0U);
    assert(view.show_hang == 0U);
    /* The voice-gate phase never renames it: the gate does not own an analog row. */
    state->scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_TAIL;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Carrier");
    /* The -Y rule has no dwell of its own to suspend. */
    publish(state, DSD_SCAN_STAY_CARRIER, 1U, 101.9, 2000U, 0U, 0U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.show_dwell == 0U && view.show_hold == 0U && view.remaining_ms == 1900U);
    /* Issue #527: traffic the tone policy rejected, kept for want of anywhere else to go, is a carrier with no window:
       nothing counts down, and the dwell it keeps from running reads as suspended. */
    publish(state, DSD_SCAN_STAY_CARRIER, 1U, -1.0, 0U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Carrier");
    assert(view.timer_live == 0U && view.remaining_ms == 0U && view.span_ms == 0U);
    assert(view.show_dwell == 1U && view.dwell_state == DSD_APP_SCAN_DWELL_SUSPENDED);

    free(state);
}

/* Issue #527: a carrier the tone policy is still checking holds the row while it lasts, for the policy's bounded
   window, under its own phrase. It is no activity: the decoder publishes no window for it, and whatever ran before it
   (the -Y hangtime, a trunk-scan hold or idle dwell) runs on beneath it unchanged, so no budget reads as suspended. */
static void
test_tone_check_row_has_no_window(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_TONE_PENDING, 1U, -1.0, 0U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.reason == DSD_SCAN_STAY_TONE_PENDING);
    assert_phrase(&view, "Tone check");
    assert(view.timer_live == 0U && view.remaining_ms == 0U && view.span_ms == 0U);
    assert(view.show_dwell == 0U && view.dwell_state == DSD_APP_SCAN_DWELL_NONE);
    assert(view.show_hold == 0U && view.show_hang == 0U);
    assert(view.dwell_ms == 3000U && view.hold_ms == 2000U);

    free(state);
}

/* Issue #697: -Y with no channel map imported stays on its frequency until one is. Nothing steps, so the decoder
   publishes no window and no budget applies. */
static void
test_no_channel_map_row_has_no_window(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    opts.trunk_scan_enabled = 0;
    opts.scanner_mode = 1;
    publish(state, DSD_SCAN_STAY_NO_LIST, 1U, -1.0, 0U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.reason == DSD_SCAN_STAY_NO_LIST);
    assert_phrase(&view, "No channel map");
    assert(view.timer_live == 0U && view.remaining_ms == 0U && view.span_ms == 0U);
    assert(view.show_dwell == 0U && view.show_hold == 0U && view.show_hang == 0U);

    free(state);
}

/* An operator hold: the dwell is paused rather than suspended, because nothing on the
   air is holding the row and nothing will release it but the operator. */
static void
test_manual_hold_row_pauses_the_dwell(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_MANUAL_HOLD, 1U, -1.0, 0U, 3000U, 1200U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Manual hold");
    assert(view.timer_live == 0U);
    assert(view.show_dwell == 1U);
    assert(view.dwell_state == DSD_APP_SCAN_DWELL_PAUSED);
    assert(view.show_hold == 1U);
    assert(view.hold_ms == 1200U);

    free(state);
}

/* The idle dwell is the live window, so the row shows it as a countdown and not also
   as a budget; the -Y qualify window is the same window under another name. */
static void
test_idle_dwell_row_and_qualify_variant(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Idle dwell");
    assert(view.timer_live == 1U);
    assert(view.remaining_ms == 1800U);
    assert(view.span_ms == 3000U);
    assert(view.show_dwell == 0U);
    assert(view.dwell_ms == 3000U);
    assert(view.dwell_state == DSD_APP_SCAN_DWELL_NONE);
    assert(view.show_hold == 1U);
    assert(view.hold_ms == 2000U);

    state->scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_QUALIFY;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Qualify");

    /* Any other phase is the plain idle dwell again. */
    state->scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_TAIL;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Idle dwell");

    // Hold release is visible immediately, before the next tick arms a dwell.
    state->scan_timing.deadline_m = -1.0;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.timer_live == 0U);
    assert(view.show_dwell == 1U && view.dwell_ms == 3000U);

    free(state);
}

/* The -Y legacy rule: the whole stay is -t since the last sync, so there is no dwell
   or hold to state beside it. */
static void
test_hangtime_row(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.scanner_mode = 1;
    opts.trunk_hangtime = 2.0f;
    publish(state, DSD_SCAN_STAY_HANGTIME, 1U, 101.4, 3000U, 0U, 0U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Hangtime");
    assert(view.timer_live == 1U);
    assert(view.remaining_ms == 1400U);
    assert(view.span_ms == 3000U);
    assert(view.show_dwell == 0U);
    assert(view.show_hold == 0U);
    assert(view.show_hang == 0U);

    /* No anchor yet (never synced): the reason still holds, the countdown does not. */
    publish(state, DSD_SCAN_STAY_HANGTIME, 1U, -1.0, 0U, 0U, 0U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.timer_live == 0U);
    assert(view.remaining_ms == 0U);
    assert(view.span_ms == 0U);

    // Valid multi-day hangtimes keep their full remaining and total values.
    publish(state, DSD_SCAN_STAY_HANGTIME, 1U, 172901.0, 172801000U, 0U, 0U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.remaining_ms == 172801000U && view.span_ms == 172801000U);
    // Beyond the millisecond contract's range, both sides saturate at the same bound.
    publish(state, DSD_SCAN_STAY_HANGTIME, 1U, 1.0e9, UINT32_MAX, 0U, 0U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.remaining_ms == UINT32_MAX && view.span_ms == UINT32_MAX);

    free(state);
}

/* A deadline the poll arrived after reads as zero, never as a wrapped unsigned age:
   the decoder decides when to move, and the UI must not imply it already has not. */
static void
test_remaining_clamps_at_zero(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 97.5, 3000U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.timer_live == 1U);
    assert(view.remaining_ms == 0U);
    assert(view.span_ms == 3000U);

    /* Exactly on the deadline is zero too, not a rounded-up millisecond. */
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 100.0, 3000U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.timer_live == 1U);
    assert(view.remaining_ms == 0U);

    free(state);
}

/* A trunked row has no conventional activity hold to state, and the coordinator
   publishes none; neither half of that rule may be the only one holding the line. */
static void
test_hold_is_conventional_only(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 0U, 101.8, 3000U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.show_hold == 0U);

    /* Conventional with nothing configured stays quiet as well. */
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 0U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.show_hold == 0U);

    free(state);
}

/* A dwell nobody configured is not a budget worth a column. */
static void
test_dwell_needs_a_value(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_MANUAL_HOLD, 1U, -1.0, 0U, 0U, 1200U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.show_dwell == 0U);
    assert(view.dwell_state == DSD_APP_SCAN_DWELL_NONE);
    assert(view.show_hold == 1U);

    free(state);
}

/* Every reason answers with a phrase; a row with none would render a bare label. */
static void
test_every_reason_has_a_phrase(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    for (uint8_t reason = (uint8_t)DSD_SCAN_STAY_RETUNE_PENDING; reason <= (uint8_t)DSD_SCAN_STAY_NO_LIST; reason++) {
        publish(state, reason, 1U, -1.0, 0U, 3000U, 1200U);
        assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
        assert(view.reason == reason);
        assert(view.phrase != NULL);
        assert(view.phrase[0] != '\0');
    }

    /* A reason from a newer decoder than this build knows is not rendered at all. */
    publish(state, (uint8_t)(DSD_SCAN_STAY_NO_LIST + 1), 1U, -1.0, 0U, 3000U, 1200U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 0);
    assert(view.active == 0U);

    free(state);
}

/* The silent-channel skip's status as the decoder publishes it beside a stay (issue #834). */
static void
publish_quiet(dsd_state* state, uint8_t status, uint8_t reason) {
    state->scan_timing.quiet_status = status;
    state->scan_timing.quiet_reason = reason;
}

static void
assert_quiet(const dsd_app_scan_timing* view, const char* phrase, uint8_t status, uint8_t reason, const char* text) {
    assert_phrase(view, phrase);
    assert(view->quiet_status == status);
    assert(view->quiet_reason == reason);
    if (text) {
        assert(view->quiet_text != NULL);
        assert(strcmp(view->quiet_text, text) == 0);
    } else {
        assert(view->quiet_text == NULL);
    }
}

/* Each published status is the phrase itself on the idle dwell and the -Y hangtime (issue #834 R7), for both owners:
   the compact reason in at most 17 characters, the full sentence beside it for a screen reader. WIDTH and NO_WIDTH
   share the phrase, not the sentence. */
static void
test_quiet_status_is_the_phrase(void) {
    static const struct {
        uint8_t status;
        uint8_t reason;
        const char* phrase;
        const char* text;
    } cases[] = {
        {DSD_SCAN_QUIET_STATUS_CHECKING, DSD_SCAN_QUIET_REASON_NONE, "Quiet check",
         "Checking whether this channel is silent. If it is, the scan moves on early."},
        {DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_INPUT, "No check: input",
         "Skip silent channels can't check channels on this input. Normal scan timing applies."},
        {DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_TUNER, "No check: tuner",
         "Skip silent channels can't check channels with this tuner as it is set up. Normal scan timing applies."},
        {DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_RATE, "No check: rate",
         "Skip silent channels can't check channels at this sample rate. Normal scan timing applies."},
        {DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_MODES, "No check: modes",
         "Skip silent channels can't check this channel with the decoders in use. Normal scan timing applies."},
        {DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_WIDTH, "No check: width",
         "Skip silent channels can't check this channel at its channel width. Normal scan timing applies."},
        {DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_NO_WIDTH, "No check: width",
         "Skip silent channels can't check this channel with no NFM channel width set. Set a width to have it checked. "
         "Normal scan timing applies."},
        /* Issue #890: a TETRA DMO row or target, whose class has no check at all. */
        {DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_UNSUPPORTED_MODE, "No check: mode",
         "Skip silent channels can't check TETRA DMO channels. Normal scan timing applies."},
    };

    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    for (int owner = 0; owner < 2; owner++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        opts.trunk_scan_enabled = owner == 0 ? 1 : 0;
        opts.scanner_mode = owner == 0 ? 0 : 1;
        const uint8_t stays[] = {DSD_SCAN_STAY_IDLE_DWELL, DSD_SCAN_STAY_HANGTIME};
        for (size_t s = 0; s < sizeof stays / sizeof stays[0]; s++) {
            for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
                publish(state, stays[s], 1U, 101.8, 3000U, 3000U, 2000U);
                publish_quiet(state, cases[i].status, cases[i].reason);
                assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
                assert_quiet(&view, cases[i].phrase, cases[i].status, cases[i].reason, cases[i].text);
                assert(strlen(view.phrase) <= 17U);
                assert(strlen(view.phrase) <= dsd_app_scan_timing_phrase_width());
                /* The variant replaces the phrase only: the stay, its countdown and its budgets are unchanged. */
                assert(view.reason == stays[s]);
                assert(view.timer_live == 1U && view.remaining_ms == 1800U && view.span_ms == 3000U);
            }
        }
    }
    free(state);
}

/* The view shows only what the decoder published (issue #834): no status is the plain phrase, a status on any other
   stay keeps that stay's phrase (what holds the row explains the visit), and a status or reason this build does not
   know, or a NO_CHECK with no reason, is no variant. */
static void
test_quiet_status_only_where_published(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_quiet(&view, "Idle dwell", DSD_SCAN_QUIET_STATUS_NONE, DSD_SCAN_QUIET_REASON_NONE, NULL);

    for (uint8_t reason = (uint8_t)DSD_SCAN_STAY_RETUNE_PENDING; reason <= (uint8_t)DSD_SCAN_STAY_NO_LIST; reason++) {
        if (reason == (uint8_t)DSD_SCAN_STAY_IDLE_DWELL || reason == (uint8_t)DSD_SCAN_STAY_HANGTIME) {
            continue;
        }
        publish(state, reason, 1U, -1.0, 0U, 3000U, 1200U);
        publish_quiet(state, DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_TUNER);
        assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
        assert(strncmp(view.phrase, "No check", 8) != 0);
        assert(view.quiet_status == DSD_SCAN_QUIET_STATUS_NONE && view.quiet_text == NULL);
        publish_quiet(state, DSD_SCAN_QUIET_STATUS_CHECKING, DSD_SCAN_QUIET_REASON_NONE);
        assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
        assert(strcmp(view.phrase, "Quiet check") != 0);
        assert(view.quiet_status == DSD_SCAN_QUIET_STATUS_NONE && view.quiet_text == NULL);
    }

    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    publish_quiet(state, DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_NONE);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_quiet(&view, "Idle dwell", DSD_SCAN_QUIET_STATUS_NONE, DSD_SCAN_QUIET_REASON_NONE, NULL);
    publish_quiet(state, DSD_SCAN_QUIET_STATUS_NO_CHECK, (uint8_t)(DSD_SCAN_QUIET_REASON_UNSUPPORTED_MODE + 1));
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_quiet(&view, "Idle dwell", DSD_SCAN_QUIET_STATUS_NONE, DSD_SCAN_QUIET_REASON_NONE, NULL);
    publish_quiet(state, (uint8_t)(DSD_SCAN_QUIET_STATUS_NO_CHECK + 1), DSD_SCAN_QUIET_REASON_TUNER);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_quiet(&view, "Idle dwell", DSD_SCAN_QUIET_STATUS_NONE, DSD_SCAN_QUIET_REASON_NONE, NULL);

    /* The -Y voice gate's qualify window is the same idle dwell: the check that may end it early names it. */
    state->scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_QUALIFY;
    publish_quiet(state, DSD_SCAN_QUIET_STATUS_NONE, DSD_SCAN_QUIET_REASON_NONE);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Qualify");
    publish_quiet(state, DSD_SCAN_QUIET_STATUS_CHECKING, DSD_SCAN_QUIET_REASON_NONE);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert_phrase(&view, "Quiet check");
    state->scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_OFF;

    /* No scan: nothing, whatever a stale publication says. */
    DSD_MEMSET(&opts, 0, sizeof(opts));
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 0);
    assert(view.quiet_status == DSD_SCAN_QUIET_STATUS_NONE && view.quiet_text == NULL);
    free(state);
}

/* The phrase column keeps room for the widest phrase, the quiet variants included: none is wider than the widest
   plain phrase, so the column, and the terminal goldens, keep their width (issue #834 R7). */
static void
test_phrase_width_holds(void) {
    assert(dsd_app_scan_timing_phrase_width() == strlen("Acquiring control"));
}

/* No scanner is running: a publication left over from an earlier -Y or --trunk-scan
   session must not put a countdown on a receiver that is not scanning. */
static void
test_inactive_without_a_scanner(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 0);
    assert(view.active == 0U);
    assert(view.phrase == NULL);
    assert(view.remaining_ms == 0U);
    assert(view.show_dwell == 0U);
    assert(view.show_hold == 0U);

    /* Either scanner is enough. */
    opts.scanner_mode = 1;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    opts.scanner_mode = 0;
    opts.trunk_scan_enabled = 1;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    /* ... while it runs: a paused trunk scan runs no timer, whatever a publication read across the pause says
       (issue #671). */
    state->trunk_scan_paused = 1U;
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 0);
    assert(view.active == 0U);

    free(state);
}

/* Issue #1093: no scan runs while MBE files play, whichever one the options configure, so a publication shows no
   countdown. */
static void
test_inactive_during_playback(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = make_state();
    dsd_app_scan_timing view;
    assert(opts != NULL);
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    for (int trunk_scan = 0; trunk_scan < 2; trunk_scan++) {
        opts->scanner_mode = !trunk_scan;
        opts->trunk_scan_enabled = trunk_scan;
        opts->playfiles = 1;
        assert(dsd_app_scan_timing_view(opts, state, 100.0, &view) == 0);
        assert(view.active == 0U && view.phrase == NULL && view.remaining_ms == 0U);
        opts->playfiles = 0;
        assert(dsd_app_scan_timing_view(opts, state, 100.0, &view) == 1);
    }
    free(state);
    free(opts);
}

/* Nothing holds the row and nothing is published: the surface renders no row at all
   rather than a phrase for reason zero. */
static void
test_inactive_when_reason_is_none(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_NONE, 1U, 101.8, 3000U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 0);
    assert(view.active == 0U);
    assert(view.phrase == NULL);

    free(state);
}

/* No cap configured: nothing to show, whatever else the row says. A stale visit
   deadline without a limit is not a cap either -- the engine only anchors one while a
   limit is in force, and a leftover stamp must not put a countdown on the row. */
static void
test_visit_cap_off_is_not_shown(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.show_visit == 0U);
    assert(view.visit_ms == 0U);
    assert(view.visit_live == 0U);
    assert(view.visit_remaining_ms == 0U);

    seed_visit(state, 0U, 118.0);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.show_visit == 0U);
    assert(view.visit_live == 0U);
    assert(view.visit_remaining_ms == 0U);

    free(state);
}

/* A cap anchored at parking counts down against the same clock the windows use, and
   floors at zero once the poll lands after it: the decoder decides when the receiver
   moves on, so the row must not imply it already should have. */
static void
test_visit_cap_counts_down(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    seed_visit(state, 20000U, 112.3);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.show_visit == 1U);
    assert(view.visit_ms == 20000U);
    assert(view.visit_live == 1U);
    assert(view.visit_remaining_ms == 12300U);

    seed_visit(state, 20000U, 97.5);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.show_visit == 1U);
    assert(view.visit_live == 1U);
    assert(view.visit_remaining_ms == 0U);

    free(state);
}

/* Suspended or not yet anchored: the cap still applies to the row, so its width is worth
   stating, but there is no countdown to report and zero would read as expiry. */
static void
test_visit_cap_suspended_is_not_live(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_MANUAL_HOLD, 1U, -1.0, 0U, 3000U, 1200U);
    seed_visit(state, 20000U, -1.0);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
    assert(view.show_visit == 1U);
    assert(view.visit_ms == 20000U);
    assert(view.visit_live == 0U);
    assert(view.visit_remaining_ms == 0U);

    free(state);
}

/* The cap is not driven by the stay reason the way the dwell, hold and hang budgets are:
   it governs the whole visit, so every reason reports it. */
static void
test_visit_cap_applies_to_every_reason(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    opts.trunk_hangtime = 2.0f;
    for (uint8_t reason = (uint8_t)DSD_SCAN_STAY_RETUNE_PENDING; reason <= (uint8_t)DSD_SCAN_STAY_NO_LIST; reason++) {
        publish(state, reason, 1U, -1.0, 0U, 3000U, 1200U);
        seed_visit(state, 45000U, 130.0);
        assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 1);
        assert(view.show_visit == 1U);
        assert(view.visit_ms == 45000U);
        assert(view.visit_live == 1U);
        assert(view.visit_remaining_ms == 30000U);
    }

    /* Nothing is rotating: a leftover cap says nothing about a receiver parked by hand. */
    DSD_MEMSET(&opts, 0, sizeof(opts));
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    seed_visit(state, 45000U, 130.0);
    assert(dsd_app_scan_timing_view(&opts, state, 100.0, &view) == 0);
    assert(view.show_visit == 0U);
    assert(view.visit_ms == 0U);
    assert(view.visit_remaining_ms == 0U);

    free(state);
}

static void
test_null_arguments_are_safe(void) {
    static dsd_opts opts;
    dsd_state* state = make_state();
    dsd_app_scan_timing view;

    make_opts(&opts);
    publish(state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);

    /* A rejected call still leaves the caller's view zeroed, so a frontend that
       ignores the status cannot render a stale row. */
    DSD_MEMSET(&view, 0xFF, sizeof(view));
    assert(dsd_app_scan_timing_view(NULL, state, 100.0, &view) == -1);
    assert(view.active == 0U);
    assert(view.phrase == NULL);

    DSD_MEMSET(&view, 0xFF, sizeof(view));
    assert(dsd_app_scan_timing_view(&opts, NULL, 100.0, &view) == -1);
    assert(view.active == 0U);

    assert(dsd_app_scan_timing_view(&opts, state, 100.0, NULL) == -1);

    free(state);
}

int
main(void) {
    test_retune_pending_row();
    test_retune_retry_row();
    test_cc_acquire_row();
    test_call_follow_row_shows_hangtime();
    test_hangtime_is_only_shown_while_following_a_call();
    test_voice_row();
    test_activity_hold_row_names_the_tail();
    test_carrier_row_suspends_the_dwell();
    test_tone_check_row_has_no_window();
    test_no_channel_map_row_has_no_window();
    test_manual_hold_row_pauses_the_dwell();
    test_idle_dwell_row_and_qualify_variant();
    test_hangtime_row();
    test_remaining_clamps_at_zero();
    test_hold_is_conventional_only();
    test_dwell_needs_a_value();
    test_every_reason_has_a_phrase();
    test_quiet_status_is_the_phrase();
    test_quiet_status_only_where_published();
    test_phrase_width_holds();
    test_visit_cap_off_is_not_shown();
    test_visit_cap_counts_down();
    test_visit_cap_suspended_is_not_live();
    test_visit_cap_applies_to_every_reason();
    test_inactive_without_a_scanner();
    test_inactive_during_playback();
    test_inactive_when_reason_is_none();
    test_null_arguments_are_safe();
    printf("APP_CONTROL_SCAN_TIMING_VIEW ok\n");
    return 0;
}
