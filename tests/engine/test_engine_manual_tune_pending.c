// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A manual tune whose RTL wait timed out, followed to its completion (issue #671, B4). Before, a late failure left the
 * decoder's tuner frequency (rtlsdr_center_freq) on the frequency asked for, with no notice: the synchronous reconcile
 * covers only a result inside the wait, the controller dropped the completion of an untagged tune, and the engine's
 * failure reconcile follows the trunk-tuning ledger only.
 *
 * The tunes run io_control_set_freq_tagged() into the real RTL controller, stood in for without a device or a
 * controller thread (rtl_stream_test_manual_tune_standin_*()): each one waits out the controller's synchronous
 * deadline and times out, and the test lands it later as the controller thread does. The completion reaches the
 * engine through the callback the engine registers (dsd_engine_trunk_tuning_hooks_install()). The orchestrator's
 * started-stream check is the one step stepped over: rtl_stream_tune_tagged() is renamed at compile time to the
 * stand-in's tune.
 */

#include <assert.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/io/control.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/io/rtl_stream_fwd.h"

#include "engine_hooks_install.h"
#include "manual_tune_pending.h"
#include "rtl_stream_test_support.h"
#include "test_support.h"

#define APPLIED_HZ 851000000U
#define ENTRY_A_HZ 853000000U
#define ENTRY_B_HZ 855000000U

/* The stream's own copy of the options, which the controller's tune writes. */
static dsd_opts* g_stream_opts;

/* rtl_stream_tune_tagged(), renamed here and in the io/control source this test compiles (see the CMake target). */
int test_rtl_stream_tune_tagged(RtlSdrContext* ctx, uint32_t center_freq_hz, uint64_t request_id);

/* The decoder's squelch gate (issue #899; channel_scan.c, not linked here): a settled record marks a write due. */
static int g_gate_writes_due;

void
dsd_engine_receiver_gate_due(void) {
    g_gate_writes_due++;
}

int
test_rtl_stream_tune_tagged(RtlSdrContext* ctx, uint32_t center_freq_hz, uint64_t request_id) {
    (void)ctx;
    return rtl_stream_test_manual_tune_standin_tune(g_stream_opts, center_freq_hz, request_id);
}

/* The P25 SM tick guard, which this test does not link (the P25 library), stood in for: how often a poll took it, and
   whether the caller is taken to hold it already. */
static int g_guard_enters;
static int g_guard_leaves;
static int g_guard_held;

void
p25_sm_tick_guard_enter(void) {
    assert(!g_guard_held); /* not re-entrant */
    g_guard_enters++;
    g_guard_held = 1;
}

void
p25_sm_tick_guard_leave(void) {
    g_guard_leaves++;
    g_guard_held = 0;
}

int
p25_sm_tick_guard_held_by_caller(void) {
    return g_guard_held;
}

/* The trunk-tuning hooks the installer sets; nothing here tunes through them. */
dsd_trunk_tune_result
dsd_engine_trunk_tune_to_freq_request(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps,
                                      uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)freq;
    (void)ted_sps;
    (void)request_id;
    return DSD_TRUNK_TUNE_RESULT_FAILED;
}

dsd_trunk_tune_result
dsd_engine_trunk_tune_to_cc_request(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)freq;
    (void)ted_sps;
    (void)request_id;
    return DSD_TRUNK_TUNE_RESULT_FAILED;
}

dsd_trunk_tune_result
dsd_engine_return_to_cc_request(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)request_id;
    return DSD_TRUNK_TUNE_RESULT_FAILED;
}

int
dsd_engine_tuner_free_for_protocol(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return 1;
}

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
} fixture;

static void
fixture_begin(fixture* f) {
    /* A record a case left goes, and its drop's reports with it. */
    dsd_engine_manual_tune_supersede(f->state);
    while (dsd_engine_manual_tune_poll(NULL, NULL) != DSD_MANUAL_TUNE_NONE) {}
    DSD_MEMSET(f->opts, 0, sizeof *f->opts);
    DSD_MEMSET(f->state, 0, sizeof *f->state);
    DSD_MEMSET(g_stream_opts, 0, sizeof *g_stream_opts);
    f->opts->audio_in_type = AUDIO_IN_RTL;
    f->opts->rtlsdr_center_freq = APPLIED_HZ;
    f->state->rtl_ctx = (RtlSdrContext*)f->state; /* never dereferenced: the stand-in takes the tune */
    assert(rtl_stream_test_manual_tune_standin_begin(APPLIED_HZ) == 0);
}

static void
fixture_end(void) {
    rtl_stream_test_manual_tune_standin_end();
}

/* A frequency entry as svc_rtl_tune_only() makes it: tune, then note what timed out. Returns the pending ID. */
static uint64_t
enter_frequency(fixture* f, uint32_t hz) {
    const uint32_t prior_hz = f->opts->rtlsdr_center_freq;
    uint64_t pending_id = 0U;
    assert(io_control_set_freq_tagged(f->opts, f->state, hz, &pending_id, NULL) == RTL_STREAM_TUNE_TIMEOUT);
    assert((pending_id & RTL_STREAM_TUNE_ID_MANUAL_BIT) != 0U);
    assert(f->opts->rtlsdr_center_freq == hz);
    dsd_engine_manual_tune_note_pending(f->state, DSD_MANUAL_TUNE_ENTRY, pending_id, hz, prior_hz, -1, 0U, 0U);
    return pending_id;
}

/* Take the queued request off the controller, as its thread does: the tag and the target it carries. */
static void
take_request(uint64_t expect_token, uint32_t expect_hz) {
    uint64_t token = 0U;
    uint32_t hz = 0U;
    assert(rtl_stream_test_manual_tune_standin_take(&token, &hz) == 0);
    assert(token == expect_token);
    assert(hz == expect_hz);
}

static int
toast_is(const dsd_state* state, const char* want) {
    if (strcmp(state->ui_msg, want) != 0) {
        DSD_FPRINTF(stderr, "toast: got \"%s\" want \"%s\"\n", state->ui_msg, want);
        return 0;
    }
    return 1;
}

/* Nothing pending: the poll returns NONE and touches nothing, whatever completion the slot holds. */
static void
test_no_record_polls_none(fixture* f) {
    fixture_begin(f);
    dsd_engine_manual_tune_completion(RTL_STREAM_TUNE_ID_MANUAL_BIT | 7U, RTL_STREAM_TUNE_FAILED);
    f->opts->rtlsdr_center_freq = ENTRY_A_HZ;
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    assert(f->opts->rtlsdr_center_freq == ENTRY_A_HZ);
    assert(f->state->ui_msg[0] == '\0');
    fixture_end();
}

/* B4: timeout, then a late failure. The cached centre goes back to the one the controller applied, and a toast names
   the frequency that failed. */
static void
test_late_failure_reverts_the_cached_centre(fixture* f) {
    fixture_begin(f);
    const uint64_t id = enter_frequency(f, ENTRY_A_HZ);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE); /* not landed yet */
    assert(f->opts->rtlsdr_center_freq == ENTRY_A_HZ);
    assert(rtl_stream_tune_outstanding() && dsd_engine_manual_tune_unlanded());

    take_request(id, ENTRY_A_HZ);
    assert(rtl_stream_tune_outstanding() && dsd_engine_manual_tune_unlanded());
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_FAILED, APPLIED_HZ) == 0);
    /* The receiver answered, and the cached centre is wrong until the poll. */
    assert(!rtl_stream_tune_outstanding() && dsd_engine_manual_tune_unlanded());
    /* Gate review: settled under the P25 SM tick guard, so the centre put back is never written over a newer watchdog
       tune's. A poll with nothing noted takes none. */
    const int enters = g_guard_enters;
    const int polled = dsd_engine_manual_tune_poll(f->opts, f->state);
    assert(g_guard_enters == enters + 1 && g_guard_leaves == g_guard_enters && !g_guard_held);
    if (polled != DSD_MANUAL_TUNE_FAILED || f->opts->rtlsdr_center_freq != APPLIED_HZ) {
        DSD_FPRINTF(stderr, "late failure: poll %d, cached centre %u Hz (want %d, %u Hz)\n", polled,
                    f->opts->rtlsdr_center_freq, DSD_MANUAL_TUNE_FAILED, APPLIED_HZ);
    }
    assert(polled == DSD_MANUAL_TUNE_FAILED);
    assert(f->opts->rtlsdr_center_freq == APPLIED_HZ);
    assert(!dsd_engine_manual_tune_unlanded());
    assert(toast_is(f->state, "Failed: frequency -> 853.000000 MHz"));

    /* Consumed: a second poll finds nothing. */
    f->state->ui_msg[0] = '\0';
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    assert(f->state->ui_msg[0] == '\0');
    assert(g_guard_enters == enters + 1);

    /* A caller that holds the guard keeps its hold: the poll takes it no second time. */
    const uint64_t id_b = enter_frequency(f, ENTRY_B_HZ);
    take_request(id_b, ENTRY_B_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_FAILED, APPLIED_HZ) == 0);
    g_guard_held = 1;
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_FAILED);
    assert(g_guard_enters == enters + 1 && g_guard_held);
    g_guard_held = 0;
    fixture_end();
}

/* Timeout, then a late success: the cached centre stays on the frequency asked for, with no toast. The tune is
   outstanding for the squelch gate until its completion is polled, which marks a gate write due (issue #899). */
static void
test_late_success_keeps_the_cached_centre(fixture* f) {
    fixture_begin(f);
    const uint64_t id = enter_frequency(f, ENTRY_A_HZ);
    take_request(id, ENTRY_A_HZ);
    assert(dsd_engine_manual_tune_awaited());
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ) == 0);
    assert(dsd_engine_manual_tune_awaited());
    /* It landed, though the poll that settles it may be a while (issue #1072). */
    assert(!dsd_engine_manual_tune_unlanded() && !rtl_stream_tune_outstanding());
    const int due_before = g_gate_writes_due;
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_LANDED);
    assert(!dsd_engine_manual_tune_awaited() && g_gate_writes_due == due_before + 1);
    assert(f->opts->rtlsdr_center_freq == ENTRY_A_HZ);
    assert(f->state->ui_msg[0] == '\0');
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    fixture_end();
}

/* Issue #1072: a tune that timed out with no record noted (a UDP retune) is the receiver's alone to tell of: outstanding while queued and while it runs, and over once answered, as is one a stop
   cancels. A second request coalesced into a queued one is one tune. */
static void
test_untracked_tune_is_outstanding(fixture* f) {
    fixture_begin(f);
    assert(!rtl_stream_tune_outstanding());
    assert(rtl_stream_test_manual_tune_standin_tune(f->opts, ENTRY_A_HZ, 0U) == RTL_STREAM_TUNE_TIMEOUT);
    assert(rtl_stream_test_manual_tune_standin_tune(f->opts, ENTRY_B_HZ, 0U) == RTL_STREAM_TUNE_TIMEOUT);
    assert(!dsd_engine_manual_tune_awaited() && rtl_stream_tune_outstanding());
    take_request(0U, ENTRY_B_HZ);
    assert(rtl_stream_tune_outstanding());
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_B_HZ) == 0);
    assert(!rtl_stream_tune_outstanding());

    assert(rtl_stream_test_manual_tune_standin_tune(f->opts, ENTRY_A_HZ, 0U) == RTL_STREAM_TUNE_TIMEOUT);
    assert(rtl_stream_tune_outstanding());
    assert(rtl_stream_test_manual_tune_standin_stop() == 1);
    assert(!rtl_stream_tune_outstanding());
    fixture_end();
}

/* Timeout A, then entry B while A is in flight: B supersedes A's record, so A's late failure changes nothing. B's own
   completion still lands. */
static void
test_newer_entry_supersedes_a_late_failure(fixture* f) {
    fixture_begin(f);
    const uint64_t id_a = enter_frequency(f, ENTRY_A_HZ);
    take_request(id_a, ENTRY_A_HZ); /* in flight on the controller */
    const uint64_t id_b = enter_frequency(f, ENTRY_B_HZ);
    assert(id_b != id_a);

    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_FAILED, APPLIED_HZ) == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    assert(f->opts->rtlsdr_center_freq == ENTRY_B_HZ);
    assert(f->state->ui_msg[0] == '\0');

    take_request(id_b, ENTRY_B_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_B_HZ) == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_LANDED);
    assert(f->opts->rtlsdr_center_freq == ENTRY_B_HZ);
    fixture_end();
}

/* Two entries back to back while the first is still queued: the second coalesces into it and times out as well (a
   manual tune's tag owns no request, so it is not deferred), and the completion comes under the second's ID. */
static void
test_second_entry_coalesces_into_a_queued_one(fixture* f) {
    fixture_begin(f);
    (void)enter_frequency(f, ENTRY_A_HZ);
    const uint64_t id_b = enter_frequency(f, ENTRY_B_HZ);
    take_request(id_b, ENTRY_B_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_FAILED, APPLIED_HZ) == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_FAILED);
    assert(f->opts->rtlsdr_center_freq == APPLIED_HZ);
    assert(toast_is(f->state, "Failed: frequency -> 855.000000 MHz"));
    fixture_end();
}

/* The controller thread's part in a failed coalesced request. It waits for the second entry to queue over the first
   (the queued request's tag is no longer the first entry's), then takes the request and fails it while that entry
   still waits. The tag is the handshake: no ordering rests on a sleep. */
typedef struct {
    uint64_t first_id;
    uint64_t taken_token;
} coalesced_failure;

static DSD_THREAD_RETURN_TYPE
fail_the_coalesced_request(void* arg) {
    coalesced_failure* c = (coalesced_failure*)arg;
    uint64_t queued = c->first_id;
    /* Bounded so a broken handshake fails the test instead of hanging it: 10 s, far past the entry's 500 ms wait. */
    for (int tries = 0; tries < 10000; tries++) {
        if (rtl_stream_test_manual_tune_standin_queued(&queued) == 1 && queued != c->first_id) {
            break;
        }
        dsd_sleep_ms(1U);
    }
    uint32_t hz = 0U;
    if (queued != c->first_id && rtl_stream_test_manual_tune_standin_take(&c->taken_token, &hz) == 0) {
        (void)rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_FAILED, APPLIED_HZ);
    }
    DSD_THREAD_RETURN;
}

/* Timeout A, then entry B coalesces into A's queued request, which fails inside B's wait: B's synchronous failure
   supersedes A's record, so it must put the cached centre back itself. A's target, which the receiver never reached,
   must not stay. */
static void
test_newer_entry_failing_in_its_wait_reverts_the_cached_centre(fixture* f) {
    fixture_begin(f);
    coalesced_failure controller_side = {0U, 0U};
    controller_side.first_id = enter_frequency(f, ENTRY_A_HZ);
    dsd_thread_t controller_thread;
    assert(dsd_thread_create(&controller_thread, fail_the_coalesced_request, &controller_side) == 0);
    uint64_t pending_id = UINT64_MAX;
    const int rc = io_control_set_freq_tagged(f->opts, f->state, ENTRY_B_HZ, &pending_id, NULL);
    assert(dsd_thread_join(controller_thread) == 0);
    assert(rc == RTL_STREAM_TUNE_FAILED);
    assert(pending_id == 0U);
    assert((controller_side.taken_token & RTL_STREAM_TUNE_ID_MANUAL_BIT) != 0U);
    assert(controller_side.taken_token != controller_side.first_id);
    /* As svc_rtl_tune_only() does with a result that reached the controller: nothing pending, the record superseded. */
    dsd_engine_manual_tune_note_pending(f->state, DSD_MANUAL_TUNE_ENTRY, pending_id, ENTRY_B_HZ, ENTRY_A_HZ, -1, 0U,
                                        0U);
    if (f->opts->rtlsdr_center_freq != APPLIED_HZ) {
        DSD_FPRINTF(stderr, "coalesced failure: cached centre %u Hz (want %u Hz)\n", f->opts->rtlsdr_center_freq,
                    APPLIED_HZ);
    }
    assert(f->opts->rtlsdr_center_freq == APPLIED_HZ);
    /* A's drop is reported once, and changes nothing: B's failure already put the centre back. */
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    assert(f->opts->rtlsdr_center_freq == APPLIED_HZ);
    fixture_end();
}

/* The stream stops with the tune queued: the stop fails it under its tag, but the session it was asked of is gone, so
   the record is dropped, and the poll reports the drop once (never a failure: no toast), with what the tune was for.
   The cached centre stays for the next stream to open on. */
static void
test_stream_stop_drops_the_record(fixture* f) {
    fixture_begin(f);
    (void)enter_frequency(f, ENTRY_A_HZ);
    assert(rtl_stream_test_manual_tune_standin_stop() == 1);
    /* The stop's failure ends a reception as any failure does; the poll then reads the session the stop moved first
       (the completion before the session), so it reports the drop, not a failed tune. */
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    dsd_manual_tune_settled settled;
    dsd_engine_manual_tune_last_settled(&settled);
    assert(settled.kind == DSD_MANUAL_TUNE_ENTRY && settled.requested_hz == ENTRY_A_HZ);
    assert(f->opts->rtlsdr_center_freq == ENTRY_A_HZ);
    assert(f->state->ui_msg[0] == '\0');
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    fixture_end();
}

/* Final review, Important 1: another tune of the receiver supersedes the noted one, and the poll reports the drop
   once, with what the tune was for (an untyped -Y step's row, a resume's), so its owner settles it; before, the record
   went silently and a resume waiting on the row waited for good. Its late completion then changes nothing. A newer
   tune noted in its place owns the receiver: the older one's drop is not reported. */
static void
test_superseded_record_reports_its_drop(fixture* f) {
    fixture_begin(f);
    const uint64_t id = enter_frequency(f, ENTRY_A_HZ);
    take_request(id, ENTRY_A_HZ);
    dsd_engine_manual_tune_supersede(f->state);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    dsd_manual_tune_settled settled;
    dsd_engine_manual_tune_last_settled(&settled);
    assert(settled.kind == DSD_MANUAL_TUNE_ENTRY && settled.requested_hz == ENTRY_A_HZ && settled.row == -1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    dsd_engine_manual_tune_supersede(f->state); /* nothing noted: nothing to drop */
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_FAILED, APPLIED_HZ) == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    assert(f->opts->rtlsdr_center_freq == ENTRY_A_HZ && f->state->ui_msg[0] == '\0');
    fixture_end();

    fixture_begin(f);
    (void)enter_frequency(f, ENTRY_A_HZ);
    const uint64_t id_b = enter_frequency(f, ENTRY_B_HZ); /* supersedes A, then is noted itself */
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    take_request(id_b, ENTRY_B_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_B_HZ) == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_LANDED);
    fixture_end();
}

/* Gate review: a tune noted over an untyped -Y step's record (a live Airspy apply under a pending resume) displaces it;
   the step's drop is still reported, first and once, with its row, since a resume may wait on it. The newer tune is
   then polled on its own. An entry displaced leaves no report: its drop settles nothing. */
static void
test_displaced_step_reports_its_drop(fixture* f) {
    fixture_begin(f);
    const uint32_t prior_hz = f->opts->rtlsdr_center_freq;
    uint64_t step_id = 0U;
    assert(io_control_set_freq_tagged(f->opts, f->state, ENTRY_A_HZ, &step_id, NULL) == RTL_STREAM_TUNE_TIMEOUT);
    dsd_engine_manual_tune_note_pending(f->state, DSD_MANUAL_TUNE_UNTYPED_STEP, step_id, ENTRY_A_HZ, prior_hz, 2, 5U,
                                        7U);
    take_request(step_id, ENTRY_A_HZ);
    const uint64_t entry_id = enter_frequency(f, ENTRY_B_HZ);
    /* The step's own late landing changes nothing: its record went with the displacement. */
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ) == 0);
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    dsd_manual_tune_settled settled;
    dsd_engine_manual_tune_last_settled(&settled);
    assert(settled.kind == DSD_MANUAL_TUNE_UNTYPED_STEP && settled.requested_hz == ENTRY_A_HZ && settled.row == 2
           && settled.scan_session == 5U && settled.list_rev == 7U);
    assert(dsd_engine_manual_tune_settled_ready() == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    take_request(entry_id, ENTRY_B_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_B_HZ) == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_LANDED);
    dsd_engine_manual_tune_last_settled(&settled);
    assert(settled.kind == DSD_MANUAL_TUNE_ENTRY && settled.requested_hz == ENTRY_B_HZ);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    fixture_end();
}

/* Final review, Important 2: the synced-frames loop ends a reception on any completion the next poll acts on -- a late
   failure of any tune, an untyped step's landing -- and on nothing else: an entry's landing changes nothing the decoder
   names. */
/* Gate review: an untagged tune (the UDP tuning control) coalesces into an entry's request still queued after its
   wait timed out. The request then runs under no tag, so the entry's own completion never comes: the controller says
   the entry was taken over, and the poll reports its drop. Before, the record waited for good (a -Y resume on it stayed
   "resuming"). */
static void
test_untagged_takeover_reports_the_drop(fixture* f) {
    fixture_begin(f);
    (void)enter_frequency(f, ENTRY_A_HZ);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    (void)rtl_stream_test_manual_tune_standin_tune(g_stream_opts, ENTRY_B_HZ, 0U);
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    take_request(0U, ENTRY_B_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_B_HZ) == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    fixture_end();
}

/* Gate review: entry A times out and is taken in flight; entry B queues behind it and times out; an untagged tune takes
   B over (B's completion: superseded), and only then does A finish. A's late completion must not hide B's: the record
   awaits B, and B never completes again. Before, the one completion slot held only the last, so B's record waited for
   good. */
static void
test_older_completion_keeps_the_awaited_one(fixture* f) {
    fixture_begin(f);
    const uint64_t id_a = enter_frequency(f, ENTRY_A_HZ);
    take_request(id_a, ENTRY_A_HZ);
    (void)enter_frequency(f, ENTRY_B_HZ);
    (void)rtl_stream_test_manual_tune_standin_tune(g_stream_opts, ENTRY_A_HZ + 12500U, 0U);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ) == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    take_request(0U, ENTRY_A_HZ + 12500U);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ + 12500U) == 0);
    fixture_end();
}

/* Issue #644: entry A times out, then lands before the decoder polls it, and @p others refused tunes complete before
   that poll (each answered, as the controller answers every tune it took), more than the completion slots hold. The
   completion the record awaits is never lost: the poll lands A. */
static void
awaited_completion_outlives_the_slots_case(fixture* f, int others) {
    fixture_begin(f);
    const uint64_t id = enter_frequency(f, ENTRY_A_HZ);
    take_request(id, ENTRY_A_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ) == 0);
    for (int i = 0; i < others; i++) {
        dsd_engine_manual_tune_completion(RTL_STREAM_TUNE_ID_MANUAL_BIT | (0x7000U + (uint64_t)i),
                                          RTL_STREAM_TUNE_FAILED);
    }
    const int polled = dsd_engine_manual_tune_poll(f->opts, f->state);
    if (polled != DSD_MANUAL_TUNE_LANDED) {
        DSD_FPRINTF(stderr, "after %d other completions the poll gave %d, want LANDED\n", others, polled);
    }
    assert(polled == DSD_MANUAL_TUNE_LANDED);
    fixture_end();
}

static void
test_awaited_completion_outlives_the_slots(fixture* f) {
    awaited_completion_outlives_the_slots_case(f, 8);
    awaited_completion_outlives_the_slots_case(f, 16);
}

/* Issue #644: entry A's tune is taken and answered, but its completion never reaches the decoder (as if lost). The
   controller holds A no more, and nothing findable says what became of it: the next poll settles it as failed, with its
   toast, and puts back the centre the controller applied, rather than wait for good. While A is still queued or in
   flight the poll waits. */
static void
test_lost_completion_settles_failed(fixture* f) {
    fixture_begin(f);
    const uint64_t id = enter_frequency(f, ENTRY_A_HZ);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE); /* queued */
    take_request(id, ENTRY_A_HZ);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE); /* in flight */
    rtl_stream_register_tune_completion_callback(NULL, NULL);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, APPLIED_HZ) == 0);
    dsd_engine_trunk_tuning_hooks_install();
    f->state->ui_msg[0] = '\0';
    const int polled = dsd_engine_manual_tune_poll(f->opts, f->state);
    if (polled != DSD_MANUAL_TUNE_FAILED) {
        DSD_FPRINTF(stderr, "a lost completion polled %d, want FAILED\n", polled);
    }
    assert(polled == DSD_MANUAL_TUNE_FAILED);
    assert(toast_is(f->state, "Failed: frequency -> 853.000000 MHz"));
    assert(f->opts->rtlsdr_center_freq == APPLIED_HZ);
    fixture_end();
}

static void
test_settled_ready_names_what_the_poll_acts_on(fixture* f) {
    fixture_begin(f);
    assert(dsd_engine_manual_tune_settled_ready() == 0);
    uint64_t id = enter_frequency(f, ENTRY_A_HZ);
    assert(dsd_engine_manual_tune_settled_ready() == 0);
    take_request(id, ENTRY_A_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_FAILED, APPLIED_HZ) == 0);
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_FAILED);
    assert(dsd_engine_manual_tune_settled_ready() == 0);

    id = enter_frequency(f, ENTRY_B_HZ);
    take_request(id, ENTRY_B_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_B_HZ) == 0);
    assert(dsd_engine_manual_tune_settled_ready() == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_LANDED);

    /* An untyped -Y step's landing commits its row. */
    const uint32_t prior_hz = f->opts->rtlsdr_center_freq;
    id = 0U;
    assert(io_control_set_freq_tagged(f->opts, f->state, ENTRY_A_HZ, &id, NULL) == RTL_STREAM_TUNE_TIMEOUT);
    dsd_engine_manual_tune_note_pending(f->state, DSD_MANUAL_TUNE_UNTYPED_STEP, id, ENTRY_A_HZ, prior_hz, 0, 1U, 1U);
    take_request(id, ENTRY_A_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ) == 0);
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_LANDED);
    fixture_end();
}

/* Issue #644 (B-2): a Next or Previous walk's tune that timed out is noted with what settles it later: the row, the
   direction (a late failure passes or retries the row by it), the walk's owner, and the scan session and list the row
   belongs to. Its landing ends a synced reception, as a step's does. A walk's drop settles nothing, so a newer tune
   noted over it leaves no report of it; one with no ID keeps the older tune. */
static void
test_walk_records_what_settles_it(fixture* f) {
    fixture_begin(f);
    f->state->lcn_scan_session = 4U;
    f->state->lcn_list_rev = 9U;
    const uint32_t prior_hz = f->opts->rtlsdr_center_freq;
    uint64_t id = 0U;
    assert(io_control_set_freq_tagged(f->opts, f->state, ENTRY_A_HZ, &id, NULL) == RTL_STREAM_TUNE_TIMEOUT);
    dsd_engine_manual_tune_note_lcn_cycle(f->state, id, ENTRY_A_HZ, prior_hz, 2, -1, 1);
    assert(dsd_engine_manual_tune_noted() == 1);
    dsd_engine_manual_tune_note_lcn_cycle(f->state, 0U, ENTRY_B_HZ, prior_hz, 1, 1, 0);
    assert(dsd_engine_manual_tune_noted() == 1); /* no ID: the walk stays noted */
    take_request(id, ENTRY_A_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ) == 0);
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_LANDED);
    dsd_manual_tune_settled settled;
    dsd_engine_manual_tune_last_settled(&settled);
    assert(settled.kind == DSD_MANUAL_TUNE_LCN_CYCLE && settled.requested_hz == ENTRY_A_HZ && settled.row == 2
           && settled.dir == -1 && settled.scan_owned == 1 && settled.scan_session == 4U && settled.list_rev == 9U);
    assert(f->state->ui_msg[0] == '\0');

    /* A walk off any scan fails late, unannounced: the walk passes the row itself. */
    id = 0U;
    assert(io_control_set_freq_tagged(f->opts, f->state, ENTRY_B_HZ, &id, NULL) == RTL_STREAM_TUNE_TIMEOUT);
    dsd_engine_manual_tune_note_lcn_cycle(f->state, id, ENTRY_B_HZ, ENTRY_A_HZ, 1, 1, 0);
    take_request(id, ENTRY_B_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_FAILED, ENTRY_A_HZ) == 0);
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_FAILED);
    dsd_engine_manual_tune_last_settled(&settled);
    assert(settled.kind == DSD_MANUAL_TUNE_LCN_CYCLE && settled.row == 1 && settled.dir == 1
           && settled.scan_owned == 0);
    assert(f->opts->rtlsdr_center_freq == ENTRY_A_HZ);
    assert(f->state->ui_msg[0] == '\0');

    /* A newer entry noted over a walk's record: the walk's drop is not reported, the entry is polled on its own. */
    id = 0U;
    assert(io_control_set_freq_tagged(f->opts, f->state, ENTRY_B_HZ, &id, NULL) == RTL_STREAM_TUNE_TIMEOUT);
    dsd_engine_manual_tune_note_lcn_cycle(f->state, id, ENTRY_B_HZ, ENTRY_A_HZ, 1, 1, 1);
    const uint64_t entry_id = enter_frequency(f, ENTRY_A_HZ + 12500U);
    assert(dsd_engine_manual_tune_settled_ready() == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_NONE);
    take_request(entry_id, ENTRY_A_HZ + 12500U);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ + 12500U) == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_LANDED);
    dsd_engine_manual_tune_last_settled(&settled);
    assert(settled.kind == DSD_MANUAL_TUNE_ENTRY && settled.dir == 0 && settled.scan_owned == 0);
    fixture_end();
}

/* A manual tune never enters the trunk-tuning ledger, so its late failure gates no frame; a ledger request's failure
   still reaches the ledger through the same callback. */
static void
test_manual_ids_stay_out_of_the_ledger(fixture* f) {
    fixture_begin(f);
    dsd_trunk_tuning_requests_reset();
    const uint64_t id = enter_frequency(f, ENTRY_A_HZ);
    take_request(id, ENTRY_A_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_FAILED, APPLIED_HZ) == 0);
    assert(dsd_trunk_tuning_frame_is_current(dsd_trunk_tuning_generation()) == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_FAILED);
    fixture_end();

    fixture_begin(f);
    const uint64_t ledger_id = dsd_trunk_tuning_request_begin();
    assert(ledger_id != 0U && (ledger_id & RTL_STREAM_TUNE_ID_MANUAL_BIT) == 0U);
    assert(rtl_stream_test_manual_tune_standin_tune(g_stream_opts, ENTRY_B_HZ, ledger_id) == RTL_STREAM_TUNE_TIMEOUT);
    take_request(ledger_id, ENTRY_B_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_FAILED, APPLIED_HZ) == 0);
    assert(dsd_trunk_tuning_request_status(ledger_id, NULL) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_trunk_tuning_frame_is_current(dsd_trunk_tuning_generation()) == 0);
    dsd_trunk_tuning_requests_reset();
    fixture_end();
}

/* Issue #803: a RadioReference import's tune that timed out, as rr_apply_report() notes it after posting its toast. */
#define RR_OWN_TOAST    "Applied: RR import (P25 Phase 1); tuning to 853.000000 MHz"
#define RR_LANDED_TEXT  "Applied: RR import (P25 Phase 1); tuned to 853.000000 MHz"
#define RR_FAILURE_TEXT "Failed: RR import -> tune to 853.000000 MHz failed; mode applied"

static uint64_t
import_tune(fixture* f) {
    const uint32_t prior_hz = f->opts->rtlsdr_center_freq;
    uint64_t pending_id = 0U;
    assert(io_control_set_freq_tagged(f->opts, f->state, ENTRY_A_HZ, &pending_id, NULL) == RTL_STREAM_TUNE_TIMEOUT);
    DSD_SNPRINTF(f->state->ui_msg, sizeof f->state->ui_msg, "%s", RR_OWN_TOAST);
    f->state->ui_msg_expire = dsd_realtime_time() + 8;
    dsd_engine_manual_tune_note_rr_import(f->state, pending_id, ENTRY_A_HZ, prior_hz, RR_FAILURE_TEXT, RR_LANDED_TEXT);
    return pending_id;
}

/* Every outcome is posted: the landing (which ends a synced reception, as an untyped step's does), the late failure
   (its text, the centre back), a drop by a newer tune and one by the stream stopping, both of which end a synced
   reception at once. A landing or a drop takes only the import's own toast while it is up, never a newer message nor a
   line already cleared (a drop polled late would come out of nowhere). */
static void
test_rr_import_reports_each_outcome(fixture* f) {
    fixture_begin(f);
    uint64_t id = import_tune(f);
    assert(dsd_engine_manual_tune_noted() == 1 && dsd_engine_manual_tune_settled_ready() == 0);
    take_request(id, ENTRY_A_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ) == 0);
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_LANDED);
    assert(toast_is(f->state, RR_LANDED_TEXT));
    assert(f->opts->rtlsdr_center_freq == ENTRY_A_HZ);
    fixture_end();

    fixture_begin(f);
    id = import_tune(f);
    take_request(id, ENTRY_A_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_FAILED, APPLIED_HZ) == 0);
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_FAILED);
    assert(toast_is(f->state, RR_FAILURE_TEXT));
    assert(f->opts->rtlsdr_center_freq == APPLIED_HZ);
    fixture_end();

    /* Superseded with the import's toast up: ready at once, and said. */
    fixture_begin(f);
    (void)import_tune(f);
    dsd_engine_manual_tune_supersede(f->state);
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    assert(toast_is(f->state, "Interrupted: RR import -> tune to 853.000000 MHz; a newer tune took over"));
    fixture_end();
    /* ... under a newer message, and once the import's toast is gone: nothing said. */
    fixture_begin(f);
    (void)import_tune(f);
    dsd_engine_manual_tune_supersede(f->state);
    DSD_SNPRINTF(f->state->ui_msg, sizeof f->state->ui_msg, "%s", "Applied: tuned -> 855.000000 MHz");
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    assert(toast_is(f->state, "Applied: tuned -> 855.000000 MHz"));
    fixture_end();
    fixture_begin(f);
    (void)import_tune(f);
    dsd_engine_manual_tune_supersede(f->state);
    f->state->ui_msg_expire = dsd_realtime_time() - 1;
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    assert(toast_is(f->state, RR_OWN_TOAST) && f->state->ui_msg_expire < dsd_realtime_time());
    fixture_end();

    /* The stream stopped (another source, a restart): ready at once, dropped, and said so. */
    fixture_begin(f);
    (void)import_tune(f);
    assert(rtl_stream_test_manual_tune_standin_stop() == 1);
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    assert(toast_is(f->state, "Interrupted: RR import -> tune to 853.000000 MHz; the radio input stopped"));
    fixture_end();

    /* A landing whose toast has expired says nothing either. */
    fixture_begin(f);
    id = import_tune(f);
    f->state->ui_msg_expire = dsd_realtime_time() - 1;
    take_request(id, ENTRY_A_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ) == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_LANDED);
    assert(toast_is(f->state, RR_OWN_TOAST));
    fixture_end();
}

/* Reviewer check (issue #803): after an import that turned trunking or a scan on, the owner's own tune (a hunt probe, a
   grant, a scan step) supersedes the import's tune as its continuation, and says nothing: no "a newer tune took over"
   after a normal import, nor a reception ended for it. If the import's tune had landed first (its completion came in
   the frame that tuned the grant), the landing is what is said. */
static void
test_rr_import_owner_continuation_is_quiet(fixture* f) {
    fixture_begin(f);
    (void)import_tune(f);
    dsd_engine_manual_tune_owner_takes_over();
    dsd_engine_manual_tune_supersede(f->state);
    assert(dsd_engine_manual_tune_settled_ready() == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    assert(toast_is(f->state, RR_OWN_TOAST));
    fixture_end();

    fixture_begin(f);
    const uint64_t id = import_tune(f);
    take_request(id, ENTRY_A_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ) == 0);
    dsd_engine_manual_tune_owner_takes_over();
    dsd_engine_manual_tune_supersede(f->state);
    assert(dsd_engine_manual_tune_settled_ready() == 1);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    assert(toast_is(f->state, RR_LANDED_TEXT));
    fixture_end();

    /* The mark is the noted import's only: a newer import's record starts unmarked. */
    fixture_begin(f);
    (void)import_tune(f);
    dsd_engine_manual_tune_owner_takes_over();
    (void)import_tune(f);
    dsd_engine_manual_tune_supersede(f->state);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_DROPPED);
    assert(toast_is(f->state, "Interrupted: RR import -> tune to 853.000000 MHz; a newer tune took over"));
    fixture_end();
}

/* A tune that was not queued has no ID: noting it notes nothing, and the older tune pending keeps the receiver (the
   plain note would have dropped it). */
static void
test_rr_import_without_id_keeps_the_older_tune(fixture* f) {
    fixture_begin(f);
    const uint64_t id = enter_frequency(f, ENTRY_A_HZ);
    dsd_engine_manual_tune_note_rr_import(f->state, 0U, ENTRY_B_HZ, ENTRY_A_HZ, RR_FAILURE_TEXT, RR_LANDED_TEXT);
    assert(dsd_engine_manual_tune_noted() == 1);
    take_request(id, ENTRY_A_HZ);
    assert(rtl_stream_test_manual_tune_standin_finish(RTL_STREAM_TUNE_OK, ENTRY_A_HZ) == 0);
    assert(dsd_engine_manual_tune_poll(f->opts, f->state) == DSD_MANUAL_TUNE_LANDED);
    dsd_manual_tune_settled settled;
    dsd_engine_manual_tune_last_settled(&settled);
    assert(settled.kind == DSD_MANUAL_TUNE_ENTRY && settled.requested_hz == ENTRY_A_HZ);
    fixture_end();
}

/* With -Z a retune is announced on one line: "Tuning to" starts it and the centre frequency continues it (#1037: the
   continuation is not a diagnostic of its own). */
static void
test_payload_retune_announcement_is_one_line(fixture* f) {
    fixture_begin(f);
    g_stream_opts->payload = 1;
    dsd_test_capture_stderr cap;
    char out[256];
    assert(dsd_test_capture_stderr_begin(&cap, "manual_tune_announce") == 0);
    assert(rtl_stream_test_manual_tune_standin_tune(g_stream_opts, ENTRY_B_HZ, 0U) == RTL_STREAM_TUNE_TIMEOUT);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(dsd_test_capture_stderr_read(&cap, out, sizeof out) == 0);
    /* The wait's timeout warning follows on a line of its own. */
    static const char kAnnouncement[] = "\nTuning to 855000000 Hz. (Center Frequency: 855000000 Hz.) \n";
    if (strncmp(out, kAnnouncement, sizeof kAnnouncement - 1U) != 0) {
        DSD_FPRINTF(stderr, "retune announcement: got \"%s\"\n", out);
        assert(0);
    }
    take_request(0U, ENTRY_B_HZ);
    g_stream_opts->payload = 0;
    fixture_end();
}

int
main(void) {
    fixture f = {calloc(1, sizeof(dsd_opts)), calloc(1, sizeof(dsd_state))};
    g_stream_opts = calloc(1, sizeof(dsd_opts));
    if (!f.opts || !f.state || !g_stream_opts) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        free(g_stream_opts);
        free(f.state);
        free(f.opts);
        return 1;
    }
    dsd_engine_trunk_tuning_hooks_install();

    test_no_record_polls_none(&f);
    test_late_failure_reverts_the_cached_centre(&f);
    test_late_success_keeps_the_cached_centre(&f);
    test_untracked_tune_is_outstanding(&f);
    test_newer_entry_supersedes_a_late_failure(&f);
    test_second_entry_coalesces_into_a_queued_one(&f);
    test_newer_entry_failing_in_its_wait_reverts_the_cached_centre(&f);
    test_stream_stop_drops_the_record(&f);
    test_superseded_record_reports_its_drop(&f);
    test_untagged_takeover_reports_the_drop(&f);
    test_older_completion_keeps_the_awaited_one(&f);
    test_awaited_completion_outlives_the_slots(&f);
    test_lost_completion_settles_failed(&f);
    test_displaced_step_reports_its_drop(&f);
    test_settled_ready_names_what_the_poll_acts_on(&f);
    test_walk_records_what_settles_it(&f);
    test_manual_ids_stay_out_of_the_ledger(&f);
    test_rr_import_reports_each_outcome(&f);
    test_rr_import_owner_continuation_is_quiet(&f);
    test_rr_import_without_id_keeps_the_older_tune(&f);
    test_payload_retune_announcement_is_one_line(&f);

    rtl_stream_register_tune_completion_callback(NULL, NULL);
    free(g_stream_opts);
    free(f.state);
    free(f.opts);
    printf("ENGINE_MANUAL_TUNE_PENDING: OK\n");
    return 0;
}
