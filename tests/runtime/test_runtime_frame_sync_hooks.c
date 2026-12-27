// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(performance-no-int-to-ptr)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <stddef.h>
#include <stdint.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

static int g_try_tick_calls;
static int g_release_calls;
static int g_vc_sync_calls;
static int g_vc_no_sync_calls;
static int g_eot_calls;
static int g_no_carrier_calls;
static int g_yield_requested;
static const dsd_opts* g_last_opts;
static const dsd_state* g_last_state;

static void
reset_counters(void) {
    g_try_tick_calls = 0;
    g_release_calls = 0;
    g_vc_sync_calls = 0;
    g_vc_no_sync_calls = 0;
    g_eot_calls = 0;
    g_no_carrier_calls = 0;
    g_last_opts = NULL;
    g_last_state = NULL;
}

static void
record_args(const dsd_opts* opts, const dsd_state* state) {
    g_last_opts = opts;
    g_last_state = state;
}

static void
hook_try_tick(dsd_opts* opts, dsd_state* state) {
    g_try_tick_calls++;
    record_args(opts, state);
}

static void
hook_release(dsd_opts* opts, dsd_state* state) {
    g_release_calls++;
    record_args(opts, state);
}

static void
hook_vc_sync(dsd_opts* opts, const dsd_state* state) {
    g_vc_sync_calls++;
    record_args(opts, state);
}

static void
hook_vc_no_sync(dsd_opts* opts, const dsd_state* state) {
    g_vc_no_sync_calls++;
    record_args(opts, state);
}

static void
hook_eot(dsd_opts* opts, dsd_state* state) {
    g_eot_calls++;
    record_args(opts, state);
}

static void
hook_no_carrier(dsd_opts* opts, dsd_state* state) {
    g_no_carrier_calls++;
    record_args(opts, state);
}

static int
hook_scan_visit_should_yield(const dsd_opts* opts, dsd_state* state) {
    record_args(opts, state);
    return g_yield_requested;
}

static int
hook_p25_probe_in_flight(const dsd_opts* opts, const dsd_state* state) {
    record_args(opts, state);
    return g_yield_requested;
}

static int
hook_parked_voice_held(const dsd_opts* opts, const dsd_state* state) {
    record_args(opts, state);
    return g_yield_requested;
}

static int
hook_signal_search_probe(const dsd_opts* opts, const dsd_state* state) {
    record_args(opts, state);
    return g_yield_requested;
}

static void
test_empty_hooks_are_noops(dsd_opts* opts, dsd_state* state) {
    dsd_frame_sync_hooks_set(NULL);
    reset_counters();

    dsd_frame_sync_hook_p25_sm_try_tick(opts, state);
    dsd_frame_sync_hook_p25_sm_release(opts, state);
    dsd_frame_sync_hook_p25_sm_vc_sync(opts, state);
    dsd_frame_sync_hook_p25_sm_vc_no_sync(opts, state);
    dsd_frame_sync_hook_eot_cc(opts, state);
    dsd_frame_sync_hook_no_carrier(opts, state);

    assert(dsd_frame_sync_hook_scan_visit_should_yield(opts, state) == 0);
    assert(dsd_frame_sync_hook_p25_probe_in_flight(opts, state) == 0); // no engine: no probe
    assert(dsd_frame_sync_hook_parked_voice_held(opts, state) == 0);
    assert(dsd_frame_sync_hook_signal_search_probe(opts, state) == 0); // no engine: no search probe
    assert(g_try_tick_calls == 0);
    assert(g_release_calls == 0);
    assert(g_vc_sync_calls == 0);
    assert(g_vc_no_sync_calls == 0);
    assert(g_eot_calls == 0);
    assert(g_no_carrier_calls == 0);
    assert(g_last_opts == NULL);
    assert(g_last_state == NULL);
}

static void
test_installed_hooks_forward_args(dsd_opts* opts, dsd_state* state) {
    dsd_frame_sync_hooks hooks = {
        .p25_sm_try_tick = hook_try_tick,
        .p25_sm_release = hook_release,
        .p25_sm_vc_sync = hook_vc_sync,
        .p25_sm_vc_no_sync = hook_vc_no_sync,
        .eot_cc = hook_eot,
        .no_carrier = hook_no_carrier,
        .scan_visit_should_yield = hook_scan_visit_should_yield,
        .p25_probe_in_flight = hook_p25_probe_in_flight,
        .parked_voice_held = hook_parked_voice_held,
        .signal_search_probe = hook_signal_search_probe,
    };
    dsd_frame_sync_hooks_set(&hooks);
    /* A host replacing one slot reads the table back whole. */
    dsd_frame_sync_hooks got = {0};
    dsd_frame_sync_hooks_get(&got);
    assert(got.p25_sm_try_tick == hook_try_tick && got.signal_search_probe == hook_signal_search_probe);
    assert(got.p25_probe_in_flight == hook_p25_probe_in_flight && got.no_carrier == hook_no_carrier);
    dsd_frame_sync_hooks_get(NULL);
    reset_counters();
    g_yield_requested = 0;
    assert(dsd_frame_sync_hook_scan_visit_should_yield(opts, state) == 0);
    g_yield_requested = 1;
    assert(dsd_frame_sync_hook_scan_visit_should_yield(opts, state) == 1);
    assert(g_last_opts == opts);
    assert(g_last_state == state);
    reset_counters();
    assert(dsd_frame_sync_hook_p25_probe_in_flight(opts, state) == 1);
    assert(g_last_opts == opts && g_last_state == state);
    reset_counters();
    assert(dsd_frame_sync_hook_parked_voice_held(opts, state) == 1);
    assert(g_last_opts == opts && g_last_state == state);
    g_yield_requested = 0;
    assert(dsd_frame_sync_hook_parked_voice_held(opts, state) == 0);
    assert(dsd_frame_sync_hook_p25_probe_in_flight(opts, state) == 0);
    reset_counters();
    g_yield_requested = 1;
    assert(dsd_frame_sync_hook_signal_search_probe(opts, state) == 1);
    assert(g_last_opts == opts && g_last_state == state);
    g_yield_requested = 0;
    assert(dsd_frame_sync_hook_signal_search_probe(opts, state) == 0);

    dsd_frame_sync_hook_p25_sm_try_tick(opts, state);
    assert(g_try_tick_calls == 1);
    assert(g_last_opts == opts);
    assert(g_last_state == state);

    dsd_frame_sync_hook_p25_sm_release(opts, state);
    assert(g_release_calls == 1);
    assert(g_last_opts == opts);
    assert(g_last_state == state);

    dsd_frame_sync_hook_p25_sm_vc_sync(opts, state);
    assert(g_vc_sync_calls == 1);
    assert(g_last_opts == opts);
    assert(g_last_state == state);

    dsd_frame_sync_hook_p25_sm_vc_no_sync(opts, state);
    assert(g_vc_no_sync_calls == 1);
    assert(g_last_opts == opts);
    assert(g_last_state == state);

    dsd_frame_sync_hook_eot_cc(opts, state);
    assert(g_eot_calls == 1);
    assert(g_last_opts == opts);
    assert(g_last_state == state);

    dsd_frame_sync_hook_no_carrier(opts, state);
    assert(g_no_carrier_calls == 1);
    assert(g_last_opts == opts);
    assert(g_last_state == state);
}

static void
test_partial_reinstall_replaces_table(dsd_opts* opts, dsd_state* state) {
    dsd_frame_sync_hooks_set(&(dsd_frame_sync_hooks){
        .p25_sm_try_tick = hook_try_tick,
        .no_carrier = hook_no_carrier,
    });
    reset_counters();

    dsd_frame_sync_hook_p25_sm_try_tick(opts, state);
    dsd_frame_sync_hook_p25_sm_release(opts, state);
    dsd_frame_sync_hook_p25_sm_vc_sync(opts, state);
    dsd_frame_sync_hook_p25_sm_vc_no_sync(opts, state);
    dsd_frame_sync_hook_eot_cc(opts, state);
    dsd_frame_sync_hook_no_carrier(opts, state);

    assert(g_try_tick_calls == 1);
    assert(dsd_frame_sync_hook_scan_visit_should_yield(opts, state) == 0);
    assert(g_release_calls == 0);
    assert(g_vc_sync_calls == 0);
    assert(g_vc_no_sync_calls == 0);
    assert(g_eot_calls == 0);
    assert(g_no_carrier_calls == 1);
    assert(g_last_opts == opts);
    assert(g_last_state == state);
}

/* The table installed is a copy of the caller's, and NULL clears an installed table. */
static void
test_set_copies_and_null_clears(dsd_opts* opts, dsd_state* state) {
    dsd_frame_sync_hooks hooks = {.p25_sm_try_tick = hook_try_tick};
    dsd_frame_sync_hooks_set(&hooks);
    hooks.p25_sm_try_tick = NULL;
    reset_counters();
    dsd_frame_sync_hook_p25_sm_try_tick(opts, state);
    assert(g_try_tick_calls == 1);

    dsd_frame_sync_hooks_set(NULL);
    reset_counters();
    dsd_frame_sync_hook_p25_sm_try_tick(opts, state);
    assert(g_try_tick_calls == 0);
}

int
main(void) {
    dsd_opts* opts = (dsd_opts*)(uintptr_t)0x1234U;
    dsd_state* state = (dsd_state*)(uintptr_t)0x5678U;

    test_empty_hooks_are_noops(opts, state);
    test_installed_hooks_forward_args(opts, state);
    test_partial_reinstall_replaces_table(opts, state);
    test_set_copies_and_null_clears(opts, state);

    dsd_frame_sync_hooks_set(NULL);
    return 0;
}

// NOLINTEND(performance-no-int-to-ptr)
