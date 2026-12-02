// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A P25 control channel tuned at the wrong symbol rate decodes nothing, and with the modulation locked (-mq) frame sync
 * never tries the other rate. The stored control-channel type alone could therefore strand the receiver: an FDMA
 * control channel stored as TDMA was returned to and hunted at 6000 sym/s for good.
 *
 * Each control-channel tune of the state machine (its release return, its hunt and startup probes) picks its rate for
 * its destination (p25_cc_rate_pick()) and binds it to the acquisition; an acquisition timeout charges that rate at
 * that frequency, and the next visit tries the other rate. A checked block decoded on the carrier clears only the bit
 * of the phase it was decoded in. The rows never write the stored type.
 *
 * The tuner stubs record what each tune carried: its frequency, its samples per symbol, and the phase the caller named
 * for the engine (dsd_trunk_tuning_p25_cc_phase()). Frequencies and identities are made up.
 */

#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/protocol/p25/p25_block_phase.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/file_compat.h"
#include "test_env.h"
#include "test_support.h"

#define T0_NS   1000000000000000000ULL
#define CC_A_HZ 851125000L /* the system's control channel */
#define VC_HZ   851250000L /* a control-capable frequency the site grants as a voice channel */
#define CC_B_HZ 851375000L /* a backup control channel */

static dsd_opts* g_o;
static dsd_state* g_s;
static int g_fail;

/* What the tuner was asked for, last first. */
typedef struct {
    long freq;
    int sps;
    int phase;
    uint64_t request;
} tune_record;

static tune_record g_cc_tunes[32];
static int g_cc_tune_count;
static tune_record g_returns[16];
static int g_return_count;
static dsd_trunk_tune_result g_cc_script = DSD_TRUNK_TUNE_RESULT_OK;
static dsd_trunk_tune_result g_return_script = DSD_TRUNK_TUNE_RESULT_OK;

static void
check(int ok, const char* label) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        g_fail = 1;
    }
}

static void
at_ms(uint64_t ms) {
    dsd_decode_clock_test_set_ns(T0_NS + ms * 1000000ULL);
}

static p25_sm_ctx_t*
sm(void) {
    return p25_sm_get_ctx();
}

static dsd_trunk_tune_result
stub_tune_to_cc(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    if (g_cc_tune_count < (int)(sizeof g_cc_tunes / sizeof g_cc_tunes[0])) {
        g_cc_tunes[g_cc_tune_count] = (tune_record){freq, ted_sps, dsd_trunk_tuning_p25_cc_phase(), request_id};
    }
    g_cc_tune_count++;
    if (g_cc_script == DSD_TRUNK_TUNE_RESULT_OK || g_cc_script == DSD_TRUNK_TUNE_RESULT_PENDING) {
        opts->rtlsdr_center_freq = (uint32_t)freq;
        opts->rigctl_sent_freq_hz = opts->use_rigctl == 1 ? (uint32_t)freq : opts->rigctl_sent_freq_hz;
        state->trunk_cc_freq = freq;
        state->last_cc_sync_time = dsd_decode_time();
        state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    }
    return g_cc_script;
}

/* The engine's return: the control channel the state names, at the phase its caller picked. */
static dsd_trunk_tune_result
stub_return_to_cc(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    const long cc = state->p25_cc_freq != 0 ? state->p25_cc_freq : state->trunk_cc_freq;
    if (g_return_count < (int)(sizeof g_returns / sizeof g_returns[0])) {
        g_returns[g_return_count] = (tune_record){cc, 0, dsd_trunk_tuning_p25_cc_phase(), request_id};
    }
    g_return_count++;
    if (g_return_script == DSD_TRUNK_TUNE_RESULT_OK || g_return_script == DSD_TRUNK_TUNE_RESULT_PENDING) {
        opts->trunk_is_tuned = 0;
        opts->rtlsdr_center_freq = (uint32_t)cc;
        opts->rigctl_sent_freq_hz = opts->use_rigctl == 1 ? (uint32_t)cc : opts->rigctl_sent_freq_hz;
        state->p25_vc_freq[0] = state->p25_vc_freq[1] = 0;
        state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = 0;
        state->last_cc_sync_time = dsd_decode_time();
        state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    }
    return g_return_script;
}

static dsd_trunk_tune_result
stub_tune_to_freq(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)ted_sps;
    (void)request_id;
    opts->trunk_is_tuned = 1;
    opts->rtlsdr_center_freq = (uint32_t)freq;
    opts->rigctl_sent_freq_hz = opts->use_rigctl == 1 ? (uint32_t)freq : opts->rigctl_sent_freq_hz;
    state->p25_vc_freq[0] = state->trunk_vc_freq[0] = freq;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static int
sps_for(int rate) {
    return dsd_opts_compute_sps_rate(g_o, rate, dsd_opts_current_input_timing_rate(g_o));
}

/* A -ft trunking session parked on control channel A, whose stored type is @p cc_is_tdma. */
static void
setup(int cc_is_tdma) {
    dsd_state_trunk_lcn_free(g_s);
    dsd_state_ext_free_all(g_s);
    DSD_MEMSET(g_o, 0, sizeof(*g_o));
    DSD_MEMSET(g_s, 0, sizeof(*g_s));
    g_o->trunk_enable = 1;
    g_o->frame_p25p1 = 1;
    g_o->frame_p25p2 = 1;
    g_o->mod_qpsk = 1; /* -mq: frame sync never rotates the rate */
    g_o->mod_cli_lock = 1;
    g_s->p25_cc_freq = CC_A_HZ;
    g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = cc_is_tdma;
    g_s->p25_p2_active_slot = -1;
    g_cc_tune_count = 0;
    g_return_count = 0;
    g_cc_script = DSD_TRUNK_TUNE_RESULT_OK;
    g_return_script = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_trunk_tuning_requests_reset();
    at_ms(0);
    p25_sm_init_ctx(sm(), g_o, g_s);
}

/* An imported channel list: @p count rows in this order. */
static void
set_user_list(const long* rows, int count) {
    DSD_SNPRINTF(g_o->chan_in_file, sizeof(g_o->chan_in_file), "%s", "site.csv");
    for (int i = 0; i < count; i++) {
        g_s->trunk_lcn_freq[i] = rows[i];
    }
    g_s->lcn_freq_count = count;
    g_s->lcn_freq_roll = 0;
}

/* A followed call on the voice channel, ended at @p ms: the machine returns to the control channel. */
static void
follow_and_release(uint64_t ms) {
    at_ms(ms);
    p25_sm_ctx_t* ctx = sm();
    ctx->state = P25_SM_TUNED;
    ctx->vc_freq_hz = VC_HZ;
    g_o->trunk_is_tuned = 1;
    g_s->p25_vc_freq[0] = VC_HZ;
    g_s->trunk_vc_freq[0] = VC_HZ;
    p25_sm_release(ctx, g_o, g_s, "test-call-end");
}

static void
tick(uint64_t ms) {
    at_ms(ms);
    p25_sm_tick_ctx(sm(), g_o, g_s);
}

/* A checked control block decoded at @p ms in @p phase, as a TSBK (FDMA) or an LCCH (TDMA) reports it. */
static void
decode_cc(uint64_t ms, int phase) {
    at_ms(ms);
    const int outer = p25_block_phase_enter(phase);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
}

static const tune_record*
last_cc_tune(void) {
    return g_cc_tune_count > 0 ? &g_cc_tunes[g_cc_tune_count - 1] : NULL;
}

/* ------------------------------------------------------------------------------------------------------------------
 * The rows and the pick
 * ------------------------------------------------------------------------------------------------------------------ */

static void
test_pick_follows_failures_per_frequency(void) {
    setup(1);
    check(p25_cc_rate_pick(g_o, g_s, CC_A_HZ) == DSD_P25_CC_PHASE_TDMA, "pick: base is the stored type");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_TDMA, "test");
    check(p25_cc_rate_pick(g_o, g_s, CC_A_HZ) == DSD_P25_CC_PHASE_FDMA, "pick: the other rate where the base failed");
    check(p25_cc_rate_pick(g_o, g_s, CC_B_HZ) == DSD_P25_CC_PHASE_TDMA, "pick: another frequency keeps the base");
    check(g_s->p25_cc_is_tdma == 1, "pick: rows never write the stored type");

    /* A success clears only its own phase's bit. */
    p25_cc_rate_note_success(g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x02, "success: an FDMA decode keeps the failed TDMA bit");
    p25_cc_rate_note_success(g_s, CC_A_HZ, DSD_P25_CC_PHASE_TDMA);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0, "success: a TDMA decode clears it");
    check(p25_cc_rate_row_count(g_s) == 0U, "success: an empty row goes");

    /* Both failed: the channel was down, not at the wrong rate; the row clears and the base is tried again. */
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_TDMA, "test");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "test");
    check(p25_cc_rate_pick(g_o, g_s, CC_A_HZ) == DSD_P25_CC_PHASE_TDMA, "both failed: the base");
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0, "both failed: the row is cleared");
    check(g_s->p25_cc_is_tdma == 1, "both failed: the stored type stays");
}

static void
test_pick_keeps_to_enabled_phases(void) {
    setup(1);
    g_o->frame_p25p2 = 0; /* -f1 */
    check(p25_cc_rate_pick(g_o, g_s, CC_A_HZ) == DSD_P25_CC_PHASE_FDMA, "-f1: FDMA whatever the stored type");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "test");
    check(p25_cc_rate_pick(g_o, g_s, CC_A_HZ) == DSD_P25_CC_PHASE_FDMA, "-f1: never the disabled TDMA rate");

    setup(0);
    g_o->frame_p25p1 = 0; /* -f2 */
    check(p25_cc_rate_pick(g_o, g_s, CC_A_HZ) == DSD_P25_CC_PHASE_TDMA, "-f2: TDMA whatever the stored type");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_TDMA, "test");
    check(p25_cc_rate_pick(g_o, g_s, CC_A_HZ) == DSD_P25_CC_PHASE_TDMA, "-f2: never the disabled FDMA rate");
}

/* More rows than the 26 inline list slots: every frequency keeps its own row. */
static void
test_rows_grow_past_the_list_capacity(void) {
    setup(0);
    const int rows = 40;
    for (int i = 0; i < rows; i++) {
        p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ + (long)i * 12500L, DSD_P25_CC_PHASE_FDMA, "test");
    }
    check(p25_cc_rate_row_count(g_s) == (size_t)rows, "rows: one per failing frequency");
    int all_alternate = 1;
    for (int i = 0; i < rows; i++) {
        all_alternate &= p25_cc_rate_pick(g_o, g_s, CC_A_HZ + (long)i * 12500L) == DSD_P25_CC_PHASE_TDMA;
    }
    check(all_alternate, "rows: every frequency of a 40-row walk alternates");
}

/* ------------------------------------------------------------------------------------------------------------------
 * The state machine's acquisitions
 * ------------------------------------------------------------------------------------------------------------------ */

/*
 * The report: an FDMA control channel stored as TDMA, a channel list with the voice channel first, -mq. The return
 * after a call tunes 6000 sym/s and times out; that failure binds to the completed return; the hunt's next visit of the
 * control channel picks 4800, a TSBK decodes, and the next call's return picks 4800 before any network status has
 * corrected the stored type.
 */
static void
test_reporter_shape_recovers_at_4800(void) {
    setup(1);
    const long rows[2] = {VC_HZ, CC_A_HZ};
    set_user_list(rows, 2);

    follow_and_release(1000);
    check(g_return_count == 1 && g_returns[0].phase == DSD_P25_CC_PHASE_TDMA, "reporter: the return tries 6000 first");
    check(sm()->cc_rate_freq_hz == CC_A_HZ && sm()->cc_rate_phase == DSD_P25_CC_PHASE_TDMA && sm()->cc_rate_completed,
          "reporter: the completed return is bound");

    tick(1000 + 5500); /* the return's grace runs out with nothing decoded */
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x02, "reporter: 6000 is charged at the control channel");
    check(g_cc_tune_count == 1 && g_cc_tunes[0].freq == VC_HZ, "reporter: the hunt probes the first row");
    check(g_cc_tunes[0].phase == DSD_P25_CC_PHASE_TDMA && g_cc_tunes[0].sps == sps_for(6000),
          "reporter: the voice row keeps the stored type");

    tick(6500 + 2500); /* the probe's grace runs out too */
    check(p25_cc_rate_failed_phases(g_s, VC_HZ) == 0x02, "reporter: the probe's own rate is charged at its row");
    const tune_record* probe = last_cc_tune();
    check(probe && probe->freq == CC_A_HZ, "reporter: the next probe is the control channel");
    check(probe && probe->phase == DSD_P25_CC_PHASE_FDMA && probe->sps == sps_for(4800),
          "reporter: the control channel is probed at 4800");

    decode_cc(9500, DSD_P25_CC_PHASE_FDMA); /* a TSBK */
    tick(9600);
    check(sm()->state == P25_SM_ON_CC && !sm()->cc_sync_pending, "reporter: the control channel is reacquired");
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x02, "reporter: the FDMA decode keeps the failed 6000 bit");
    check(g_s->p25_cc_is_tdma == 1, "reporter: no network status has corrected the stored type yet");

    follow_and_release(12000);
    check(g_return_count == 2 && g_returns[1].phase == DSD_P25_CC_PHASE_FDMA,
          "reporter: the next return picks 4800 before any network status");
}

/* Fail closed under an explicit override of the demodulator or its timing: with DSD_NEO_CQPSK set, or with -m3's manual
   Phase 2 C4FM timing, no rate is picked, so the return and the hunt's probe tune the stored type as before (a 6000
   failure already recorded notwithstanding), nothing is bound, and a timeout charges nothing. */
static void
set_override(int which) {
    if (which == 0) {
        (void)dsd_test_setenv("DSD_NEO_CQPSK", "1", 1);
        dsd_neo_config_init();
    } else if (which == 1) {
        g_o->mod_qpsk = 0;
        g_o->mod_c4fm = 1;
        g_o->mod_p25p2_c4fm = 1; /* -m3 */
    } else {
        g_o->mod_p25p2_profile_lock = 1; /* -m2: the 6000 sym/s profile pinned, -mq's CQPSK */
    }
}

static const char*
override_name(int which) {
    return which == 0 ? "DSD_NEO_CQPSK" : (which == 1 ? "-m3" : "-m2");
}

static void
test_overrides_fail_closed(void) {
    for (int which = 0; which < 3; which++) {
        setup(1);
        set_override(which);
        const char* label = override_name(which);
        p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_TDMA, "test");
        if (p25_cc_rate_pick(g_o, g_s, CC_A_HZ) != DSD_P25_CC_PHASE_NONE) {
            DSD_FPRINTF(stderr, "FAIL: %s: a rate is picked\n", label);
            g_fail = 1;
        }
        follow_and_release(1000);
        if (g_return_count != 1 || g_returns[0].phase != DSD_P25_CC_PHASE_NONE
            || sm()->cc_rate_phase != DSD_P25_CC_PHASE_NONE) {
            DSD_FPRINTF(stderr, "FAIL: %s: the return named a rate or bound one\n", label);
            g_fail = 1;
        }
        tick(1000 + 5500);
        const tune_record* probe = last_cc_tune();
        if (!probe || probe->phase != DSD_P25_CC_PHASE_NONE || probe->sps != sps_for(6000)) {
            DSD_FPRINTF(stderr, "FAIL: %s: the hunt's probe did not take the stored type\n", label);
            g_fail = 1;
        }
        if (p25_cc_rate_row_count(g_s) != 1U || p25_cc_rate_failed_phases(g_s, CC_A_HZ) != 0x02) {
            DSD_FPRINTF(stderr, "FAIL: %s: a timeout charged a rate\n", label);
            g_fail = 1;
        }
        if (which == 0) {
            (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
            dsd_neo_config_init();
        }
    }
}

/* On rigctl a confirmed return of the machine is the receiver's carrier even with no rate picked (an override): a
   self-naming LCCH heard on A then marks A TDMA, as without the rate recovery. */
static void
test_rigctl_unpicked_return_is_the_carrier(void) {
    for (int which = 0; which < 3; which++) {
        setup(0);
        g_o->use_rigctl = 1;
        set_override(which);
        follow_and_release(1000);
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "%s: the unpicked return to A is the carrier", override_name(which));
        check(g_return_count == 1 && g_returns[0].phase == DSD_P25_CC_PHASE_NONE
                  && sm()->cc_rate_phase == DSD_P25_CC_PHASE_NONE && p25_sm_receiving_carrier_hz(g_o) == CC_A_HZ,
              label);
        DSD_SNPRINTF(label, sizeof label, "%s: A's own LCCH marks A TDMA", override_name(which));
        check(p25_sm_note_lcch_cc_tdma(g_o, g_s, CC_A_HZ, CC_A_HZ, "test") == 1 && g_s->p25_cc_is_tdma == 1, label);
        if (which == 0) {
            (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
            dsd_neo_config_init();
        }
    }
}

/* An acquisition timeout charges the landed rate once and keeps the landing as the carrier: with the next probe
   refused (the rig did not move), a checked FDMA block heard on A clears the FDMA failure just charged there. */
static void
test_charged_landing_stays_the_carrier(void) {
    setup(0);
    g_o->use_rigctl = 1;
    follow_and_release(1000);
    check(g_returns[0].phase == DSD_P25_CC_PHASE_FDMA, "charged: the return picked 4800");
    g_cc_script = DSD_TRUNK_TUNE_RESULT_FAILED;
    tick(1000 + 5500);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x01, "charged: the timeout charged 4800 at A");
    check(sm()->cc_rate_phase == DSD_P25_CC_PHASE_NONE, "charged: once");
    check(p25_sm_receiving_carrier_hz(g_o) == CC_A_HZ, "charged: A stays the carrier after a refused probe");
    decode_cc(7000, DSD_P25_CC_PHASE_FDMA);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0, "charged: a checked block on A clears the failure");
}

/* A return still in flight that then fails moved nothing: nothing is charged at its frequency. */
static void
test_pending_then_failed_return_charges_nothing(void) {
    setup(1);
    g_return_script = DSD_TRUNK_TUNE_RESULT_PENDING;
    follow_and_release(1000);
    check(g_return_count == 1, "pending: the return was asked for");
    check(sm()->cc_rate_phase == DSD_P25_CC_PHASE_TDMA && !sm()->cc_rate_completed, "pending: bound, not landed");
    check(p25_sm_cc_rate_landed_hz(sm(), g_o) == 0, "pending: a tune in flight has not landed");
    dsd_trunk_tuning_request_publish(g_returns[0].request, DSD_TRUNK_TUNE_RESULT_FAILED);
    g_cc_script = DSD_TRUNK_TUNE_RESULT_FAILED;
    tick(1500);
    check(sm()->cc_rate_phase == DSD_P25_CC_PHASE_NONE, "pending: the failed request is unbound");
    tick(1000 + 6000);
    check(p25_cc_rate_row_count(g_s) == 0U, "pending: nothing charged for a tune that failed");
}

/* A landed tune that completed before the machine polled it counts as landed; one replaced by a newer tune does not
   charge the frequency it is no longer on. */
static void
test_replaced_tune_charges_nothing(void) {
    setup(1);
    g_return_script = DSD_TRUNK_TUNE_RESULT_PENDING;
    follow_and_release(1000);
    dsd_trunk_tuning_request_publish(g_returns[0].request, DSD_TRUNK_TUNE_RESULT_OK);
    check(p25_sm_cc_rate_landed_hz(sm(), g_o) == CC_A_HZ, "replaced: completed before the machine polled is landed");
    tick(1100); /* promoted */
    check(sm()->cc_rate_completed, "replaced: promoted at completion");

    /* Another owner retunes the receiver (a manual tune): the binding no longer names where it is. */
    const uint64_t other = dsd_trunk_tuning_request_begin();
    dsd_trunk_tuning_request_complete(other, DSD_TRUNK_TUNE_RESULT_OK);
    check(p25_sm_cc_rate_landed_hz(sm(), g_o) == 0, "replaced: a newer tune unbinds the landing");
    tick(1000 + 6000);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0, "replaced: the timeout charges nothing");
}

/* A real TDMA control channel through a fade: the alternate rate is tried once, then both failed and the stored rate
   finds the channel again. */
static void
test_seeded_tdma_cc_fade_found_again_at_6000(void) {
    setup(1);
    follow_and_release(1000);
    tick(1000 + 5500);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x02, "fade: the return's 6000 is charged");
    check(g_cc_tune_count == 1 && g_cc_tunes[0].phase == DSD_P25_CC_PHASE_FDMA, "fade: the probe tries 4800");
    tick(6500 + 2500);
    check(g_cc_tune_count == 2 && g_cc_tunes[1].freq == CC_A_HZ, "fade: the control channel is probed again");
    check(g_cc_tunes[1].phase == DSD_P25_CC_PHASE_TDMA, "fade: both failed, the stored 6000 is tried again");
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0, "fade: the row starts over");
    decode_cc(9500, DSD_P25_CC_PHASE_TDMA); /* an LCCH */
    tick(9600);
    check(sm()->state == P25_SM_ON_CC && !sm()->cc_sync_pending, "fade: found again at 6000");
}

/* A failure at the primary leaves a backup's rate alone: the primary's alternate rate is scoped to its own frequency. */
static void
test_backup_keeps_its_own_rate(void) {
    setup(0);
    const long rows[1] = {CC_B_HZ};
    set_user_list(rows, 1);
    follow_and_release(1000);
    check(g_returns[0].phase == DSD_P25_CC_PHASE_FDMA, "backup: the return to A tries 4800");
    tick(1000 + 5500);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x01, "backup: 4800 is charged at A");
    check(g_cc_tune_count == 1 && g_cc_tunes[0].freq == CC_B_HZ, "backup: the hunt probes B");
    check(g_cc_tunes[0].phase == DSD_P25_CC_PHASE_FDMA, "backup: B keeps the rate it works at");
}

/* Two rows with the live control channel second: each row alternates on its own visits. */
static void
test_two_row_walk_finds_the_live_cc_second(void) {
    setup(1);
    const long rows[2] = {CC_B_HZ, CC_A_HZ};
    set_user_list(rows, 2);
    follow_and_release(1000);
    tick(1000 + 5500); /* A at 6000 fails; B at 6000 is probed */
    check(g_cc_tunes[0].freq == CC_B_HZ && g_cc_tunes[0].phase == DSD_P25_CC_PHASE_TDMA, "walk: B at 6000");
    tick(6500 + 2500); /* B at 6000 fails; A at 4800 is probed */
    check(g_cc_tunes[1].freq == CC_A_HZ && g_cc_tunes[1].phase == DSD_P25_CC_PHASE_FDMA, "walk: A at 4800");
    decode_cc(9500, DSD_P25_CC_PHASE_FDMA);
    tick(9600);
    check(sm()->state == P25_SM_ON_CC && !sm()->cc_sync_pending, "walk: the live control channel is held");
    check(p25_cc_rate_failed_phases(g_s, CC_B_HZ) == 0x02, "walk: B keeps its own failed rate");
}

/* Unlocked frame sync can find a block at the other rate than the tune asked for: the decoded phase's bit clears, the
   requested phase's does not. Both directions. */
static void
test_decoded_phase_clears_only_its_bit(void) {
    /* An FDMA control channel that faded at 4800: the next visit tries 6000, rotation finds 4800, a TSBK decodes. */
    setup(0);
    follow_and_release(1000);
    tick(1000 + 5500);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x01, "rotation: the fade charged 4800");
    check(g_cc_tunes[0].phase == DSD_P25_CC_PHASE_TDMA, "rotation: the probe asks for 6000");
    decode_cc(7000, DSD_P25_CC_PHASE_FDMA);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0, "rotation: the FDMA decode clears the 4800 bit");
    tick(7100);
    follow_and_release(9000);
    check(g_returns[1].phase == DSD_P25_CC_PHASE_FDMA, "rotation: the next return starts at 4800 again");

    /* The other direction: 6000 failed, the 4800 probe decodes an FDMA block; the 6000 bit survives. */
    setup(1);
    follow_and_release(1000);
    tick(1000 + 5500);
    decode_cc(7000, DSD_P25_CC_PHASE_FDMA);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x02, "rotation: the failed 6000 bit survives a 4800 decode");
    /* A block decoded while a voice channel is followed is not the control channel's. */
    g_o->trunk_is_tuned = 1;
    decode_cc(7100, DSD_P25_CC_PHASE_TDMA);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x02, "rotation: a followed voice channel clears nothing");
    g_o->trunk_is_tuned = 0;
}

/* A profile-neutral handoff (no rate) and a refused tune bind nothing. */
static void
test_neutral_and_refused_bind_nothing(void) {
    setup(0);
    p25_sm_bind_cc_tune_rate(sm(), DSD_TRUNK_TUNE_RESULT_OK, 0U, CC_A_HZ, DSD_P25_CC_PHASE_NONE);
    check(sm()->cc_rate_phase == DSD_P25_CC_PHASE_NONE, "neutral: nothing bound");
    p25_sm_bind_cc_tune_rate(sm(), DSD_TRUNK_TUNE_RESULT_DEFERRED, 7U, CC_A_HZ, DSD_P25_CC_PHASE_FDMA);
    check(sm()->cc_rate_phase == DSD_P25_CC_PHASE_NONE, "deferred: nothing bound");
    p25_sm_bind_cc_tune_rate(sm(), DSD_TRUNK_TUNE_RESULT_FAILED, 7U, CC_A_HZ, DSD_P25_CC_PHASE_FDMA);
    check(sm()->cc_rate_phase == DSD_P25_CC_PHASE_NONE, "refused: nothing bound");
}

/* A DDM site: one RF frequency carries Phase 1 and Phase 2 traffic, named by an FDMA-only and a TDMA-only identifier.
   Each grant tunes its own mode, and neither moves the stored type or a failure row. A control-capable frequency
   granted as a TDMA voice channel learns nothing from its traffic. */
static void
test_ddm_grants_tune_their_own_mode(void) {
    setup(0);
    g_o->trunk_tune_group_calls = 1;
    g_s->p25_iden_fdma[1].base_freq = 851000000L / 5;
    g_s->p25_iden_fdma[1].chan_spac = 100;
    g_s->p25_iden_fdma[1].chan_type = 1;
    g_s->p25_iden_fdma[1].populated = 1;
    g_s->p25_chan_tdma_explicit[1] = 0x01;
    g_s->p25_iden_tdma[2].base_freq = 851000000L / 5;
    g_s->p25_iden_tdma[2].chan_spac = 100;
    g_s->p25_iden_tdma[2].chan_type = 3;
    g_s->p25_iden_tdma[2].populated = 1;
    g_s->p25_chan_tdma_explicit[2] = 0x02;
    g_s->p2_wacn = 0xBEE00; /* a Phase 2 grant waits for the site's identity */
    g_s->p2_sysid = 0x123;
    g_s->p2_cc = 0x293;
    decode_cc(100, DSD_P25_CC_PHASE_FDMA);
    tick(200);

    at_ms(1000);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1014, VC_HZ, 101, 201, 0);
    p25_sm_event(sm(), g_o, g_s, &ev);
    check(sm()->state == P25_SM_TUNED && sm()->vc_is_tdma == 0, "ddm: the Phase 1 grant tunes FDMA");
    follow_and_release(2000);
    decode_cc(2100, DSD_P25_CC_PHASE_FDMA);
    tick(2200);

    at_ms(3000);
    ev = p25_sm_ev_group_grant(0x2028, VC_HZ, 102, 202, 0);
    p25_sm_event(sm(), g_o, g_s, &ev);
    check(sm()->state == P25_SM_TUNED && sm()->vc_is_tdma == 1, "ddm: the Phase 2 grant tunes TDMA");
    /* The voice channel is control-capable: an LCCH-classified burst naming the site's control channel and a checked
       block heard on it while it is followed learn nothing. */
    check(p25_sm_note_lcch_cc_tdma(g_o, g_s, CC_A_HZ, CC_A_HZ, "test") == 0,
          "ddm: a followed voice channel writes no type");
    decode_cc(3100, DSD_P25_CC_PHASE_TDMA);
    check(g_s->p25_cc_is_tdma == 0, "ddm: the stored type stays FDMA");
    check(p25_cc_rate_row_count(g_s) == 0U, "ddm: no failure row moves");
}

/* A checked block clears its phase's bit once per binding: later blocks of that phase on the same landing keep the
   cache (no lookup per control block) while no failure bit was set since; one set since, by any context sharing the
   rows, is cleared again by the next block. A new binding starts over. */
static void
test_decoded_phase_is_cleared_once_per_binding(void) {
    setup(0);
    follow_and_release(1000);
    check(p25_sm_cc_rate_landed_hz(sm(), g_o) == CC_A_HZ, "once: the return landed on A");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "test");
    decode_cc(1500, DSD_P25_CC_PHASE_FDMA);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0, "once: the first FDMA block clears the FDMA bit");
    const uint64_t generation = p25_cc_rate_failure_generation(g_s);
    decode_cc(1550, DSD_P25_CC_PHASE_FDMA);
    check(sm()->cc_rate_cleared_phases == 0x01 && sm()->cc_rate_cleared_generation == generation,
          "once: later FDMA blocks on the binding keep the cache");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "other-context");
    decode_cc(1600, DSD_P25_CC_PHASE_FDMA);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0, "once: a failure set since is cleared again");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_TDMA, "test");
    decode_cc(1700, DSD_P25_CC_PHASE_TDMA);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0, "once: another phase is its own first time");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "test");
    follow_and_release(3000);
    decode_cc(3500, DSD_P25_CC_PHASE_FDMA);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0, "once: a new binding clears again");
}

/* A release that will tune no control channel (none known, or trunking off) names no rate: the engine's return keeps
   the timing of the carrier it stays on, and nothing is bound. */
static void
test_release_without_destination_names_no_rate(void) {
    setup(1);
    g_s->p25_cc_freq = 0;
    g_s->trunk_cc_freq = 0;
    follow_and_release(1000);
    check(g_return_count == 1 && g_returns[0].phase == DSD_P25_CC_PHASE_NONE, "nowhere: no control channel, no rate");
    check(sm()->cc_rate_phase == DSD_P25_CC_PHASE_NONE, "nowhere: nothing bound");

    setup(1);
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_TDMA, "test");
    g_o->trunk_enable = 0;
    follow_and_release(1000);
    check(g_return_count == 1 && g_returns[0].phase == DSD_P25_CC_PHASE_NONE, "trunking off: no rate");
    check(sm()->cc_rate_phase == DSD_P25_CC_PHASE_NONE && sm()->cc_rate_freq_hz == 0 && !sm()->cc_rate_completed
              && p25_sm_cc_rate_landed_hz(sm(), g_o) == 0,
          "trunking off: nothing bound, no landing");
}

/* A channel map longer than the base retention keeps every row's failure until the walk comes back to it. */
static void
test_rows_cover_a_long_walk(void) {
    setup(1);
    const int rows = 5000;
    g_s->lcn_freq_count = rows; /* only its length is read here */
    for (int i = 0; i < rows; i++) {
        p25_cc_rate_note_failure(g_o, g_s, 851000000L + (long)i * 12500L, DSD_P25_CC_PHASE_TDMA, "test");
    }
    check(p25_cc_rate_row_count(g_s) == (size_t)rows, "walk: every row of a 5000-row map is kept");
    check(p25_cc_rate_pick(g_o, g_s, 851000000L) == DSD_P25_CC_PHASE_FDMA,
          "walk: the first row still alternates when the walk returns to it");
    /* The map shrinks to nothing: the next failure keeps the newest rows up to the floor (4096), the oldest gone. */
    g_s->lcn_freq_count = 0;
    p25_cc_rate_note_failure(g_o, g_s, 960000000L, DSD_P25_CC_PHASE_TDMA, "test");
    check(p25_cc_rate_row_count(g_s) == 4096U, "shrink: the rows past the floor go at once");
    check(p25_cc_rate_failed_phases(g_s, 851000000L + 904L * 12500L) == 0, "shrink: the oldest rows are dropped");
    check(p25_cc_rate_failed_phases(g_s, 851000000L + 905L * 12500L) == 0x02, "shrink: the newest rows are kept");
    check(p25_cc_rate_failed_phases(g_s, 960000000L) == 0x02, "shrink: the new row is held");
}

/* --p25-sm-log names every failure, every non-base pick and the release's pick. */
static void
test_log_names_failures_and_picks(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_p25_cc_rate");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "dsd_test_mkstemp failed: %s\n", strerror(errno));
        g_fail = 1;
        return;
    }
    (void)dsd_close(fd);
    setup(1);
    DSD_SNPRINTF(g_o->p25_sm_log_file, sizeof g_o->p25_sm_log_file, "%s", path);
    follow_and_release(1000);
    tick(1000 + 5500);
    follow_and_release(7000);
    dsd_p25_sm_log_close(g_o);

    char text[16384] = {0};
    FILE* f = dsd_fopen_private(path, "rb");
    if (f) {
        const size_t n = fread(text, 1, sizeof text - 1, f);
        text[n] = '\0';
        fclose(f);
    }
    (void)remove(path);
    check(strstr(text, "event=cc_rate_fail") != NULL && strstr(text, "freq=851125000 phase=tdma origin=return"),
          "log: the charged rate");
    check(strstr(text, "event=cc_rate_pick") != NULL && strstr(text, "phase=fdma base=tdma") != NULL,
          "log: the non-base pick");
    check(strstr(text, "cc_pick=tdma") != NULL && strstr(text, "cc_pick=fdma") != NULL, "log: release names its pick");
    g_o->p25_sm_log_file[0] = '\0';

    /* Under -m3 nothing is picked, but the return still tunes the stored type: the log gives that timing. */
    const int fd2 = dsd_test_mkstemp(path, sizeof path, "dsdneo_p25_cc_rate_m3");
    if (fd2 < 0) {
        g_fail = 1;
        return;
    }
    (void)dsd_close(fd2);
    setup(1);
    g_o->mod_qpsk = 0;
    g_o->mod_c4fm = 1;
    g_o->mod_p25p2_c4fm = 1; /* -m3 */
    DSD_SNPRINTF(g_o->p25_sm_log_file, sizeof g_o->p25_sm_log_file, "%s", path);
    follow_and_release(1000);
    dsd_p25_sm_log_close(g_o);
    DSD_MEMSET(text, 0, sizeof text);
    f = dsd_fopen_private(path, "rb");
    if (f) {
        const size_t n = fread(text, 1, sizeof text - 1, f);
        text[n] = '\0';
        fclose(f);
    }
    (void)remove(path);
    char want[64];
    DSD_SNPRINTF(want, sizeof want, "cc_pick=none cc_sps=%d", sps_for(6000));
    check(strstr(text, want) != NULL, "log: an unpicked return gives the stored type's timing");
    g_o->p25_sm_log_file[0] = '\0';
}

int
main(void) {
    g_o = calloc(1, sizeof(*g_o));
    g_s = calloc(1, sizeof(*g_s));
    if (!g_o || !g_s) {
        free(g_o);
        free(g_s);
        return 1;
    }
    dsd_decode_clock_use_test(T0_NS);
    dsd_trunk_tuning_hooks hooks = {0};
    hooks.tune_to_cc_request = stub_tune_to_cc;
    hooks.return_to_cc_request = stub_return_to_cc;
    hooks.tune_to_freq_request = stub_tune_to_freq;
    dsd_trunk_tuning_hooks_set(hooks);

    test_pick_follows_failures_per_frequency();
    test_pick_keeps_to_enabled_phases();
    test_rows_grow_past_the_list_capacity();
    test_reporter_shape_recovers_at_4800();
    test_overrides_fail_closed();
    test_rigctl_unpicked_return_is_the_carrier();
    test_charged_landing_stays_the_carrier();
    test_pending_then_failed_return_charges_nothing();
    test_replaced_tune_charges_nothing();
    test_seeded_tdma_cc_fade_found_again_at_6000();
    test_backup_keeps_its_own_rate();
    test_two_row_walk_finds_the_live_cc_second();
    test_decoded_phase_clears_only_its_bit();
    test_neutral_and_refused_bind_nothing();
    test_ddm_grants_tune_their_own_mode();
    test_decoded_phase_is_cleared_once_per_binding();
    test_release_without_destination_names_no_rate();
    test_rows_cover_a_long_walk();
    test_log_names_failures_and_picks();

    p25_sm_init_ctx(sm(), NULL, NULL);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_state_trunk_lcn_free(g_s);
    dsd_state_ext_free_all(g_s);
    free(g_o);
    free(g_s);
    dsd_decode_clock_use_system();
    if (g_fail) {
        return 1;
    }
    DSD_FPRINTF(stderr, "P25_CC_RATE_RECOVERY: OK\n");
    return 0;
}
