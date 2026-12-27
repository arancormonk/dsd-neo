// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * Copyright (C) 2010 DSD Author
 * GPG Key ID: 0x3F1D7FD0 (74EF 430D F7F2 0A48 FCE6  F630 FAA2 635D 3F1D 7FD0)
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND ISC DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS.  IN NO EVENT SHALL ISC BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/dsd_time.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/frame.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_cqpsk_dibit.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/dsp/dmr_sync.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/p25p1_sync_anchor.h>
#include <dsd-neo/dsp/p25p2_sync_anchor.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/dsp/symbol_timing_debug.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <dsd-neo/dsp/sync_hamming.h>
#include <dsd-neo/dsp/tetra_training.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/shutdown.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/telemetry.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "frame_sync_internal.h"
#include "frame_sync_level.h"
#include "frame_sync_ysf_word.h"
#ifdef DSD_NEO_TEST_HOOKS
#include "frame_sync_test_support.h"
#endif

#ifdef USE_RADIO
#include <dsd-neo/core/power.h>
#endif

enum {
    FRAME_SYNC_HISTORY_CAPACITY = 128,
};

static int
frame_sync_opts_has_4800_four_level_mode(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return (opts->frame_p25p1 == 1 || opts->frame_x2tdma == 1 || opts->frame_dmr == 1 || opts->frame_nxdn96 == 1
            || opts->frame_ysf == 1 || opts->frame_m17 == 1);
}

static int frame_sync_current_demod_rate(const dsd_opts* opts, const dsd_state* state);

#ifdef USE_RADIO
static int
dmr_best_sync_hamming(const char* window, const char** out_name) {
    static const char* names[] = {"bs_data",     "bs_voice",    "ms_data",      "ms_voice",
                                  "dm_ts1_data", "dm_ts2_data", "dm_ts1_voice", "dm_ts2_voice"};
    static const char* patterns[] = {DMR_BS_DATA_SYNC,
                                     DMR_BS_VOICE_SYNC,
                                     DMR_MS_DATA_SYNC,
                                     DMR_MS_VOICE_SYNC,
                                     DMR_DIRECT_MODE_TS1_DATA_SYNC,
                                     DMR_DIRECT_MODE_TS2_DATA_SYNC,
                                     DMR_DIRECT_MODE_TS1_VOICE_SYNC,
                                     DMR_DIRECT_MODE_TS2_VOICE_SYNC};
    int best = 24;
    int best_idx = 0;

    if (!window) {
        if (out_name) {
            *out_name = "none";
        }
        return best;
    }

    for (int p = 0; p < 8; p++) {
        int ham = 0;
        for (int k = 0; k < 24; k++) {
            if (window[k] != patterns[p][k]) {
                ham++;
            }
        }
        if (ham < best) {
            best = ham;
            best_idx = p;
        }
    }
    if (out_name) {
        *out_name = names[best_idx];
    }
    return best;
}

static int
rtl_profile_for_sps_profile(const dsd_opts* opts, const dsd_state* state, const frame_sync_sps_profile* profile) {
    if (!profile) {
        return DSD_RTL_STREAM_CHANNEL_PROFILE_WIDE;
    }
    /* Shared with the operator-facing modulation control, which reaches the same
     * front end by a different route: two copies of this drift, and then the
     * filter changes under the user every time the hunt re-runs. The chain is the scan row's
     * (dsd_scan_mode_chain_rf_mod(), issue #890): frame_sync_apply_cli_mod_lock() puts a -m lock back on rf_mod at
     * every getFrameSync() entry, and a -Y -mc tetra-dmo row must keep the CQPSK chain and TETRA filter it landed. */
    return dsd_rtl_channel_profile_for(opts, profile->symbol_rate_hz, profile->levels,
                                       state ? dsd_scan_mode_chain_rf_mod(opts, state) : 0);
}

#ifdef DSD_NEO_TEST_HOOKS
int
dsd_frame_sync_test_rtl_profile_for_sps_index(const dsd_opts* opts, const dsd_state* state, int profile_index) {
    return rtl_profile_for_sps_profile(opts, state, frame_sync_sps_profile_for_index(profile_index));
}
#endif

static void
rtl_maybe_apply_demod_profile(const dsd_opts* opts, const dsd_state* state, const frame_sync_sps_profile* profile) {
    if (!opts || !state || !profile || opts->audio_in_type != AUDIO_IN_RTL || !state->rtl_ctx) {
        return;
    }
    /* The analog monitor has no symbol clock, and its front end answers for itself with the
       analog receive profile. The analog family stands the modulation vote down
       (frame_sync_maybe_auto_switch_modulation()), but the hunt has other requests, such as a
       two-level profile it re-normalises when its dwell runs out. Any symbol profile from the
       hunt would turn the stream's monitor audio into CQPSK symbols, or narrow it to a digital
       channel: the monitor, and received-tone detection with it, would go quiet until the mode
       changed. app_control/symbol_profile.c sends the analog profile instead for the same
       reason. */
    if (opts->analog_only) {
        return;
    }
    /* Timed for the output rate the decoder reads; the stream re-derives its own timing for the complex rate the
       profile lands at (issue #806), which digital_resample can leave below that rate. */
    const int ted_sps =
        dsd_opts_compute_sps_rate(opts, profile->symbol_rate_hz, frame_sync_current_demod_rate(opts, state));
    (void)dsd_rtl_stream_metrics_hook_apply_demod_profile(
        dsd_scan_mode_chain_rf_mod(opts, state) == 1, dsd_scan_mode_cqpsk_explicit(opts, state, NULL),
        profile->symbol_rate_hz, profile->levels, rtl_profile_for_sps_profile(opts, state, profile), ted_sps);
}

static void
rtl_maybe_apply_active_demod_profile(const dsd_opts* opts, const dsd_state* state) {
    rtl_maybe_apply_demod_profile(opts, state, frame_sync_sps_profile_for_index(state->sps_hunt_idx));
}
#endif

static int
frame_sync_current_demod_rate(const dsd_opts* opts, const dsd_state* state) {
    int demod_rate = dsd_opts_current_input_timing_rate(opts);
#ifdef USE_RADIO
    if (opts && state && opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx) {
        int rtl_demod_rate = (int)dsd_rtl_stream_metrics_hook_output_rate_hz();
        if (rtl_demod_rate > 0) {
            demod_rate = rtl_demod_rate;
        }
    }
#else
    UNUSED(state);
#endif
    return demod_rate;
}

static inline void
dmr_set_symbol_timing(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }

    int demod_rate = frame_sync_current_demod_rate(opts, state);
    const int sps = dsd_opts_compute_sps_rate(opts, 4800, demod_rate);
    dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), 4800);
#ifdef USE_RADIO
    rtl_maybe_apply_active_demod_profile(opts, state);
#endif
}

/* Modulation auto-detect state (file scope for reset access).
 * Vote counters and Hamming distance tracking for C4FM/QPSK/GFSK switching.
 * These are atomic because engine retune requests reset them from the tuning
 * thread while getFrameSync() reads/writes them on the DSP thread. */
static atomic_int g_vote_qpsk = 0;
static atomic_int g_vote_c4fm = 0;
static atomic_int g_vote_gfsk = 0;
static atomic_int g_ham_c4fm_recent = 24;
static atomic_int g_ham_qpsk_recent = 24;
static atomic_int g_ham_gfsk_recent = 24;
/* The decode-mono ms the current CQPSK dwell began at (qpsk_dwell_arm()), 0 while none is armed. Unsigned and full
   width: under a replay the decode clock reads capture time, far past INT_MAX ms, and the dwell checks subtract it
   unsigned (frame_sync_in_qpsk_dwell()). */
static dsd_atomic_u64 g_qpsk_dwell_enter_ms = {0};
static dsd_atomic_u64 g_frame_sync_ui_last_publish_ms = {0};

static void
qpsk_dwell_arm(void) {
    dsd_atomic_u64_store_release(&g_qpsk_dwell_enter_ms, dsd_decode_now_mono_ms());
}

static void
qpsk_dwell_disarm(void) {
    dsd_atomic_u64_store_release(&g_qpsk_dwell_enter_ms, 0U);
}

void
frame_sync_qpsk_dwell_set(int armed) {
    if (armed) {
        qpsk_dwell_arm();
    } else {
        qpsk_dwell_disarm();
    }
}

/* Inside the 2 s CQPSK dwell: on CQPSK, armed, and less than 2 s of decode time since it was armed. */
static int
frame_sync_in_qpsk_dwell(const dsd_state* state) {
    const uint64_t dwell_enter_ms = dsd_atomic_u64_load_acquire(&g_qpsk_dwell_enter_ms);
    return (state->rf_mod == 1 && dwell_enter_ms != 0U && dsd_decode_now_mono_ms() - dwell_enter_ms < 2000U) ? 1 : 0;
}

enum { DSD_FRAME_SYNC_UI_PUBLISH_INTERVAL_MS = 50 };

static void
frame_sync_publish_ui_throttled(const dsd_opts* opts, dsd_state* state) {
    if (!dsd_telemetry_is_active()) {
        return;
    }

    const uint64_t now_ms = dsd_realtime_mono_ms();
    const uint64_t last_ms = dsd_atomic_u64_load_relaxed(&g_frame_sync_ui_last_publish_ms);
    if (last_ms != 0 && (now_ms - last_ms) < DSD_FRAME_SYNC_UI_PUBLISH_INTERVAL_MS) {
        return;
    }

    dsd_atomic_u64_store_relaxed(&g_frame_sync_ui_last_publish_ms, now_ms);
    /* The dynamic squelch's state, as the stream shows it now (issue #518 follow-up), or the PCM noise squelch's
       (issue #628). */
    dsd_squelch_publish_status(opts, state);
    dsd_telemetry_publish_both_and_redraw(opts, state);
}

void
dsd_frame_sync_reset_mod_state(void) {
    /* Every caller starts an acquisition over (a tune, a scan row or target, a decode-mode switch, a symbol profile
       change): the CQPSK timing loop keeps its acquisition gains until P25 is proven again. */
    dsd_rtl_stream_metrics_hook_forget_p25_proof();
    atomic_store(&g_vote_qpsk, 0);
    atomic_store(&g_vote_c4fm, 0);
    atomic_store(&g_vote_gfsk, 0);
    atomic_store(&g_ham_c4fm_recent, 24);
    atomic_store(&g_ham_qpsk_recent, 24);
    atomic_store(&g_ham_gfsk_recent, 24);
    qpsk_dwell_disarm();
}

/*
 * P25 CQPSK handling follows OP25's frame-sync dibit maps. OP25 detects raw
 * sync variants and applies the selected map at slicer output; dsd-neo also
 * keeps a separate center estimate for RTL symbol streams, so rotated sync
 * acceptance must calibrate that center from the raw symbol window.
 */

void
printFrameSync(const dsd_opts* opts, const dsd_state* state, const char* frametype, int offset,
               const char* modulation) {
    UNUSED3(state, offset, modulation);

    char timestr[9];
    (void)dsd_format_local_datetime(dsd_decode_time(), DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);
    if (opts->verbose > 0) {
        DSD_FPRINTF(stderr, "%s ", timestr);
        DSD_FPRINTF(stderr, "Sync: %s ", frametype);
    }

    //oops, that made a nested if-if-if-if statement,
    //causing a memory leak

    // if (opts->verbose > 2)
    //DSD_FPRINTF(stderr,"o: %4i ", offset);
    // if (opts->verbose > 1)
    //DSD_FPRINTF(stderr,"mod: %s ", modulation);
    // if (opts->verbose > 2)
    //DSD_FPRINTF(stderr,"g: %f ", state->aout_gain);

    /* stack buffer; no free */
}

enum {
    FRAME_SYNC_WINDOW_8 = 1u << 0,
    FRAME_SYNC_WINDOW_10 = 1u << 1,
    FRAME_SYNC_WINDOW_12 = 1u << 2,
    FRAME_SYNC_WINDOW_16 = 1u << 3,
    FRAME_SYNC_WINDOW_20 = 1u << 4,
    FRAME_SYNC_WINDOW_24 = 1u << 5,
    FRAME_SYNC_WINDOW_32 = 1u << 6,
    FRAME_SYNC_WINDOW_48 = 1u << 7,
    FRAME_SYNC_WINDOW_79 = 1u << 8,
    FRAME_SYNC_WINDOW_119 = 1u << 9,
};

typedef struct frame_sync_runtime_ctx frame_sync_runtime_ctx;

/* The control channel's sync stamps, wall and monotonic, as getFrameSync() found them before its entry tick: a tick's
   grace during the call writes both, so either one differing at a sync accept was written during the call, even when
   the wall second it wrote repeats the old one (frame_sync_note_cc_sync()). */
typedef struct {
    time_t wall;
    double mono;
} frame_sync_cc_stamps;

static inline frame_sync_cc_stamps
frame_sync_cc_stamps_take(const dsd_state* state) {
    frame_sync_cc_stamps stamps = {0, 0.0};
    if (state) {
        stamps.wall = state->last_cc_sync_time;
        stamps.mono = state->last_cc_sync_time_m;
    }
    return stamps;
}

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    time_t now;
    double nowm;
    int synctest_pos;
    float lmax;
    float lmin;
    unsigned int ready_windows;
    /* Dibits of the history the rolling dibit buffers hold as the stream's (frame_sync_runtime_ctx::own_count). */
    int own_symbols;
    char* modulation;
    char* synctest;
    char* synctest8;
    char* synctest10;
    char* synctest12;
    char* synctest16;
    char* synctest20;
    char* synctest32;
    char* synctest48;
    char* synctest79;
    char* synctest119;
    frame_sync_runtime_ctx* history;
    /* The exact YSF matcher ran this symbol and found YSF eligible (frame_sync_try_ysf()): the tolerant YSF match tried
       after every exact matcher (frame_sync_try_tolerant_ysf()) takes its eligibility from here, so a later matcher
       that writes lastsynctype (an uncorroborated NXDN hit) does not change it. */
    int ysf_eligible;
    int ysf_named_sync; /* dsd_state::lastsynctype when the exact YSF slot ran (dsd_symbol_reread_ysf_word()) */
    /* dsd_frame_sync_history_carry::drops as matching began: a matcher that reconciled an off-thread tune, or met a
       retune, since moved it (dsd_state_forget_sync_join_histories()), and the samples behind the word are the carrier
       left's (frame_sync_ysf_reread()). */
    uint32_t history_drops;
    /* The hunt's last signs, one bit a symbol, the newest lowest (frame_sync_runtime_ctx::sign_bits). */
    uint32_t sign_bits;
    /* This symbol ends the window a D-STAR decoder expects its resynchronization word in
       (frame_sync_runtime_ctx::dstar_due, frame_sync_try_expected_dstar()). */
    int dstar_due;
} frame_sync_match_ctx;

static unsigned int
frame_sync_window_flag(int length) {
    switch (length) {
        case 8: return FRAME_SYNC_WINDOW_8;
        case 10: return FRAME_SYNC_WINDOW_10;
        case 12: return FRAME_SYNC_WINDOW_12;
        case 16: return FRAME_SYNC_WINDOW_16;
        case 20: return FRAME_SYNC_WINDOW_20;
        case 24: return FRAME_SYNC_WINDOW_24;
        case 32: return FRAME_SYNC_WINDOW_32;
        case 48: return FRAME_SYNC_WINDOW_48;
        case 79: return FRAME_SYNC_WINDOW_79;
        case 119: return FRAME_SYNC_WINDOW_119;
        default: return 0;
    }
}

static int
frame_sync_match_window_ready(const frame_sync_match_ctx* ctx, int length) {
    const unsigned int flag = frame_sync_window_flag(length);
    return ctx && flag != 0 && (ctx->ready_windows & flag) != 0;
}

/* Whether the window of @p length lies whole in dibits the rolling dibit buffers hold as the stream's: read by this
 * call, or carried from the last with the buffers still holding them (dsd_frame_sync_history_carry::own_symbols: a
 * dropped P25p1 candidate's word and NID, which the hunt and the NID read wrote there, never a no-sync exit's history,
 * which the no-carrier reset after the exit clears). A matcher whose decoder reads its burst back from those buffers
 * needs that: it would decode the rest as the cleared buffer's zeros. */
static int
frame_sync_match_window_own(const frame_sync_match_ctx* ctx, int length) {
    return frame_sync_match_window_ready(ctx, length) && ctx->own_symbols >= length;
}

static int
frame_sync_match_profile_active(const frame_sync_match_ctx* ctx, int profile_index) {
    if (!ctx || !ctx->opts || !ctx->state) {
        return 0;
    }
    /* Stored symbols cannot be revisited after an SPS hunt profile advances. */
    if (ctx->opts->audio_in_type == AUDIO_IN_SYMBOL_BIN || ctx->opts->audio_in_type == AUDIO_IN_SYMBOL_FLT) {
        return 1;
    }
    return ctx->state->sps_hunt_idx == profile_index;
}

static int
frame_sync_p25p2_profile_active(const frame_sync_match_ctx* ctx) {
    if (frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_6000_4)) {
        return 1;
    }
    if (!ctx || !ctx->opts || !ctx->state) {
        return 0;
    }
    /* -m3 deliberately retains 10-SPS C4FM timing, which otherwise maps to profile 0. */
    return ctx->opts->mod_p25p2_c4fm == 1 && ctx->opts->mod_cli_lock && ctx->opts->mod_c4fm == 1
           && ctx->opts->mod_qpsk == 0 && ctx->opts->mod_gfsk == 0 && ctx->state->rf_mod == 0;
}

/* Whether each protocol's matcher runs at all at this position (its decoder on, its profile, what stands it down), read
 * apart from whether its window is ready: each matcher's own gate, and what says whose exact words a tolerant P25 word
 * may not be the head of (frame_sync_window_ends_in_exact_head()). */
static int
frame_sync_p25p1_enabled(const frame_sync_match_ctx* ctx) {
    return ctx->opts->frame_p25p1 == 1 && frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
}

static int
frame_sync_x2tdma_enabled(const frame_sync_match_ctx* ctx) {
    return ctx->opts->frame_x2tdma == 1 && frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
}

static int
frame_sync_ysf_enabled(const frame_sync_match_ctx* ctx) {
    return ctx->opts->frame_ysf == 1 && frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_4800_4)
           && !dsd_frame_sync_suppress_p25_alt_sync(ctx->opts, ctx->state);
}

static int
frame_sync_m17_enabled(const frame_sync_match_ctx* ctx) {
    return ctx->opts->frame_m17 == 1 && frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
}

static int
frame_sync_p25p2_enabled(const frame_sync_match_ctx* ctx) {
    return ctx->opts->frame_p25p2 == 1 && frame_sync_p25p2_profile_active(ctx);
}

static int
frame_sync_dpmr_enabled(const frame_sync_match_ctx* ctx) {
    return ctx->opts->frame_dpmr == 1 && frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_2400_4);
}

static int
frame_sync_tetra_enabled(const frame_sync_match_ctx* ctx) {
    return ctx->opts->frame_tetra == 1;
}

static int
frame_sync_dmr_enabled(const frame_sync_match_ctx* ctx) {
    return ctx->opts->frame_dmr == 1 && frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
}

static int
frame_sync_provoice_enabled(const frame_sync_match_ctx* ctx) {
    return ctx->opts->frame_provoice == 1 && frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_9600_2);
}

static int
frame_sync_dstar_enabled(const frame_sync_match_ctx* ctx) {
    return ctx->opts->frame_dstar == 1 && frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_4800_2)
           && !dsd_frame_sync_suppress_p25_alt_sync(ctx->opts, ctx->state);
}

static int
frame_sync_nxdn_enabled(const frame_sync_match_ctx* ctx) {
    const dsd_opts* opts = ctx->opts;
    if (opts->audio_in_type == AUDIO_IN_SYMBOL_BIN || opts->audio_in_type == AUDIO_IN_SYMBOL_FLT) {
        /* Symbol captures carry no rate metadata, so an enabled variant must be unambiguous. */
        return (opts->frame_nxdn48 == 1) != (opts->frame_nxdn96 == 1);
    }
    /* The 2400/4 term yields to dPMR outright: that is the profile the two share, and the frame a 12-symbol FS2 opened
     * is not this matcher's to re-open (#374). */
    return (opts->frame_nxdn96 == 1 && frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_4800_4))
           || (opts->frame_nxdn48 == 1 && frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_2400_4)
               && !dsd_frame_sync_suppress_nxdn48_sync(opts, ctx->state));
}

/* The NXDN frame sync word as the matcher takes it: the five accepted readings of each polarity, positive first. */
enum { FRAME_SYNC_NXDN_PATTERNS = 5 };

static const char* const k_frame_sync_nxdn_words[] = {
    "3131331131", "3331331131", "3131331111", "3331331111", "3131311131", "1313113313",
    "1113113313", "1313113333", "1113113333", "1313133313", NULL,
};

static int frame_sync_cqpsk_4level_enabled(const dsd_opts* opts, const dsd_state* state);
static int frame_sync_profile_uses_gfsk_exclusively(const dsd_opts* opts, int profile_index);

/* Whether a burst whose frame reads @p lookback symbols back from the one its sync ends on may still hold a symbol of
   the carrier left (dsd_state_carrier_settling()): a matcher asks it for the burst it matched, before it acts on it. */
static inline int
frame_sync_burst_settling(const frame_sync_match_ctx* ctx, uint64_t lookback) {
    return dsd_state_carrier_settling(ctx->state, lookback);
}

static inline void
frame_sync_set_basic_lock(frame_sync_match_ctx* ctx) {
    dsd_state* state = ctx->state;
    state->carrier = 1;
    state->offset = ctx->synctest_pos;
    state->max = ((state->max) + ctx->lmax) / 2;
    state->min = ((state->min) + ctx->lmin) / 2;
}

/* The control channel's sync stamps a sync accept writes (after frame_sync_runtime_ctx, whose stamps it reads). */
static void frame_sync_note_cc_sync(frame_sync_match_ctx* ctx);

static void
frame_sync_set_p25_cqpsk_dibit_map(frame_sync_match_ctx* ctx, uint8_t map_idx) {
    if (!ctx || !ctx->state) {
        return;
    }
    ctx->state->p25_cqpsk_dibit_map_idx = dsd_p25_cqpsk_dibit_map_index(map_idx);
}

typedef enum {
    FRAME_SYNC_P25_CENTER_AUTO = 0,
    FRAME_SYNC_P25_CENTER_FORCE = 1,
    FRAME_SYNC_P25_CENTER_SKIP = 2,
} frame_sync_p25_center_mode_t;

static void
frame_sync_seed_p25_cqpsk_level_windows(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }

    int minmax_count = dsd_state_minmax_window_size(opts->msize);
    for (int i = 0; i < minmax_count; i++) {
        state->minbuf[i] = state->min;
        state->maxbuf[i] = state->max;
    }
    dsd_state_invalidate_minmax_sums(state);

    int symbol_count = opts->ssize;
    if (symbol_count < 0) {
        symbol_count = 0;
    }
    if (symbol_count > (int)(sizeof(state->sbuf) / sizeof(state->sbuf[0]))) {
        symbol_count = (int)(sizeof(state->sbuf) / sizeof(state->sbuf[0]));
    }
    for (int i = 0; i < symbol_count; i++) {
        state->sbuf[i] = (i & 1) ? state->max : state->min;
    }
}

static int frame_sync_p25p1_chain_step_begin(const dsd_opts* opts, dsd_state* state, int* taken);
static void frame_sync_sample_search_order(const dsd_opts* opts, dsd_state* state);
static void frame_sync_p25p1_chain_step_end(int taken);
static void frame_sync_p25p1_mod_compare_abort(const dsd_opts* opts, dsd_state* state, int restore_learned,
                                               int restore_chain);

void
dsd_frame_sync_reset_acquisition(const dsd_opts* opts, dsd_state* state, int forget_p25_modulation) {
    if (!opts || !state) {
        return;
    }
    dsd_frame_sync_reset_mod_state();
    dsd_frame_sync_sps_hunt_restart_dwell(state);
    state->sps_hunt_last_frame_verdict = 0;
    state->profile_proof_valid = 0;
    state->profile_proof_symbolcnt = 0;
    state->profile_proof_idx = 0;
    /* A comparison in flight belongs to the acquisition this ends; its verdict goes with the learned modulation. The
       caller owns the demodulator and the learned modulation from here (a trunk-scan target switch has restored the
       target's already), so neither is put back. */
    int taken = 0;
    (void)frame_sync_p25p1_chain_step_begin(opts, state, &taken);
    frame_sync_p25p1_mod_compare_abort(opts, state, 0, 0);
    if (forget_p25_modulation) {
        state->p25_p1_validated_rf_mod = -1;
        state->p25_p1_mod_compare.verdict_valid = 0;
    }
    dsd_frame_sync_p25p1_mod_compare_publish(state);
    frame_sync_p25p1_chain_step_end(taken);
    state->symbol_history_count = 0;
    state->symbol_history_head = 0;
    state->sidx = 0;
    state->midx = 0;
    state->min = -15000;
    state->max = 15000;
    state->center = 0;
    state->lmid = -9375;
    state->umid = 9375;
    state->minref = -12000;
    state->maxref = 12000;
    state->rtl_fsk_sps_num = 0;
    state->rtl_fsk_sps_den = 0;
    state->rtl_fsk_sps_accum = 0;
    state->synctype = DSD_SYNC_NONE;
    state->lastsynctype = DSD_SYNC_NONE;
    dsd_state_forget_p25p1_sync_anchor(state);
    dsd_state_forget_p25p2_sync_anchor(state);
    /* Nor do the sync join histories: an NXDN96 lock's flywheel or an FSW, or an M17 word, seen before it, and the
       frame sync's history carried from its last no-sync exit. */
    dsd_state_forget_sync_join_histories(state);
    /* Nothing decoded since says the carrier is two-slot TDMA: a decoded frame of the next acquisition does. */
    state->tdma_carrier = 0U;
    /* Nor does an X2-TDMA superframe read before it chain to the next one. */
    state->x2tdma_superframe_valid = 0U;
    state->x2tdma_corroborated = 0U;
    frame_sync_seed_p25_cqpsk_level_windows(opts, state);
    /* Every caller is a boundary a received tone must not survive: a scan row or target
       change, a decode-mode change, a scope resume (issue #522). */
    dsd_analog_rx_reset(state);
    /* A Signal search visit's tune is one of them: whether its probe identifies an Auto detection decides the order the
       hunt tries the profiles in from here (issue #804). */
    frame_sync_sample_search_order(opts, state);
}

#ifdef USE_RADIO
typedef struct {
    float center;
    float gain;
} frame_sync_p25_cqpsk_raw_fit_t;

static int
frame_sync_cqpsk_raw_level_unit(uint8_t raw_dibit) {
    static const int units[4] = {1, 3, -1, -3};
    return units[raw_dibit & 0x3u];
}

static dsd_warm_start_result_t
frame_sync_accumulate_p25_cqpsk_raw_sync(const dsd_state* state, const char* raw_window, int sync_len, float sum[4],
                                         int count[4]) {
    for (int i = 0; i < sync_len; i++) {
        char c = raw_window[i];
        if (c < '0' || c > '3') {
            return DSD_WARM_START_DEGENERATE;
        }
        int raw_dibit = c - '0';
        int back = sync_len - 1 - i;
        sum[raw_dibit] += dsd_symbol_history_get_back(state, back);
        count[raw_dibit]++;
    }
    return DSD_WARM_START_OK;
}

static dsd_warm_start_result_t
frame_sync_fit_p25_cqpsk_raw_levels(const float sum[4], const int count[4], frame_sync_p25_cqpsk_raw_fit_t* out_fit) {
    float sum_x = 0.0f;
    float sum_y = 0.0f;
    float sum_xx = 0.0f;
    float sum_xy = 0.0f;
    int n = 0;
    for (uint8_t raw = 0; raw < 4u; raw++) {
        if (count[raw] == 0) {
            continue;
        }
        float x = (float)frame_sync_cqpsk_raw_level_unit(raw);
        float y = sum[raw] / (float)count[raw];
        sum_x += x;
        sum_y += y;
        sum_xx += x * x;
        sum_xy += x * y;
        n++;
    }
    if (n < 2) {
        return DSD_WARM_START_DEGENERATE;
    }

    float denom = ((float)n * sum_xx) - (sum_x * sum_x);
    if (fabsf(denom) < 1.0e-6f) {
        return DSD_WARM_START_DEGENERATE;
    }
    float gain = (((float)n * sum_xy) - (sum_x * sum_y)) / denom;
    if (fabsf(gain) * 2.0f < DSD_WARM_START_MIN_SPAN) {
        return DSD_WARM_START_DEGENERATE;
    }
    if (!out_fit) {
        return DSD_WARM_START_NULL_STATE;
    }
    out_fit->center = (sum_y - (gain * sum_x)) / (float)n;
    out_fit->gain = gain;
    return DSD_WARM_START_OK;
}

static dsd_warm_start_result_t
frame_sync_fit_p25_cqpsk_raw_sync(const frame_sync_match_ctx* ctx, const char* raw_window, int sync_len,
                                  frame_sync_p25_cqpsk_raw_fit_t* out_fit) {
    if (!dsd_sync_warm_start_enabled()) {
        return DSD_WARM_START_DISABLED;
    }
    if (!ctx || !ctx->state || !raw_window) {
        return DSD_WARM_START_NULL_STATE;
    }
    const dsd_state* state = ctx->state;
    if (sync_len <= 1 || strlen(raw_window) < (size_t)sync_len) {
        return DSD_WARM_START_DEGENERATE;
    }
    if (state->symbol_history == NULL || dsd_symbol_history_count(state) < sync_len) {
        return DSD_WARM_START_NO_HISTORY;
    }

    float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int count[4] = {0, 0, 0, 0};
    dsd_warm_start_result_t result = frame_sync_accumulate_p25_cqpsk_raw_sync(state, raw_window, sync_len, sum, count);
    if (result != DSD_WARM_START_OK) {
        return result;
    }
    return frame_sync_fit_p25_cqpsk_raw_levels(sum, count, out_fit);
}

static void
frame_sync_apply_p25_cqpsk_raw_fit(frame_sync_match_ctx* ctx, const frame_sync_p25_cqpsk_raw_fit_t* fit) {
    if (!ctx || !ctx->state || !fit) {
        return;
    }

    dsd_state* state = ctx->state;
    float half_span = fabsf(fit->gain) * 3.0f;
    state->center = fit->center;
    state->min = fit->center - half_span;
    state->max = fit->center + half_span;
    state->umid = state->center + (state->max - state->center) * DSD_WARM_START_MID_FRACTION;
    state->lmid = state->center + (state->min - state->center) * DSD_WARM_START_MID_FRACTION;
    state->maxref = state->max * 0.80f;
    state->minref = state->min * 0.80f;
    frame_sync_seed_p25_cqpsk_level_windows(ctx->opts, state);
}

static int
frame_sync_p25_cqpsk_map_requires_center_fit(uint8_t map_idx) {
    map_idx = dsd_p25_cqpsk_dibit_map_index(map_idx);
    return map_idx == DSD_P25_CQPSK_DIBIT_MAP_N1200 || map_idx == DSD_P25_CQPSK_DIBIT_MAP_P1200;
}

static int
frame_sync_cqpsk_window_matches_map(const char* raw_window, const char* expected, uint8_t map_idx) {
    if (!raw_window || !expected) {
        return 0;
    }

    size_t expected_len = strlen(expected);
    for (size_t i = 0; i < expected_len; i++) {
        if (raw_window[i] < '0' || raw_window[i] > '3') {
            return 0;
        }
        uint8_t raw_dibit = (uint8_t)(raw_window[i] - '0');
        uint8_t corrected = dsd_p25_cqpsk_correct_dibit(map_idx, raw_dibit);
        if ((char)('0' + corrected) != expected[i]) {
            return 0;
        }
    }
    return raw_window[expected_len] == '\0';
}

static int
frame_sync_find_rotated_p25_cqpsk_map(const char* raw_window, const char* expected, uint8_t* out_map_idx) {
    static const uint8_t rotation_maps[] = {
        DSD_P25_CQPSK_DIBIT_MAP_X2400,
        DSD_P25_CQPSK_DIBIT_MAP_N1200,
        DSD_P25_CQPSK_DIBIT_MAP_P1200,
    };
    for (size_t i = 0; i < sizeof(rotation_maps) / sizeof(rotation_maps[0]); i++) {
        if (frame_sync_cqpsk_window_matches_map(raw_window, expected, rotation_maps[i])) {
            if (out_map_idx) {
                *out_map_idx = rotation_maps[i];
            }
            return 1;
        }
    }
    return 0;
}
#endif

/* The frame sync moves the decoder's modulation to @p rf_mod. A move puts another chain on the front end, which the
   P25 proof given on the old one does not speak for (dsd_rtl_stream_metrics_hook_forget_p25_proof()). */
static inline void
frame_sync_move_rf_mod(dsd_state* state, int rf_mod) {
    if (state->rf_mod != rf_mod) {
        dsd_rtl_stream_metrics_hook_forget_p25_proof();
    }
    state->rf_mod = rf_mod;
}

void
dsd_frame_sync_note_chain_change(dsd_frame_sync_chain before, dsd_frame_sync_chain after) {
    if (after.rf_mod != before.rf_mod || after.sps_hunt_idx != before.sps_hunt_idx
        || after.front_end_cqpsk != before.front_end_cqpsk) {
        dsd_rtl_stream_metrics_hook_forget_p25_proof();
    }
}

/* Whether a tune in flight, or a live request the demodulator has not taken yet, may land another chain than the one that
   runs now. Whoever asked for it set the decoder for it. Asked before the chain that runs is read: a request is settled
   only after the stream published what it did, so a chain read after a settled answer is the request's. */
static int
frame_sync_chain_unsettled(void) {
    return dsd_trunk_tuning_pending_request() != 0U || dsd_rtl_stream_metrics_hook_receive_requests_pending();
}

/* Whether the decoder is on CQPSK for a chain still queued: a live change to it, which a hold to the discriminator does
   not take back at a vote or a Phase 2 sync. The frame sync's other requests leave the decoder free. */
static int
frame_sync_cqpsk_queued(const dsd_opts* opts, const dsd_state* state) {
    return state->rf_mod == 1 && frame_sync_hold_applies(opts, state, state->sps_hunt_idx)
           && frame_sync_chain_unsettled();
}

static inline void
frame_sync_maybe_force_dmr_gfsk(const dsd_opts* opts, dsd_state* state) {
    if (!opts->mod_cli_lock || opts->mod_gfsk) {
        frame_sync_move_rf_mod(state, 2);
    }
}

void
frame_sync_p25p1_c4fm_warm_start(const dsd_opts* opts, dsd_state* state) {
    state->p25_p1_c4fm_sync_levels =
        dsd_sync_warm_start_thresholds_outer_only(opts, state, 24) == DSD_WARM_START_OK ? 1U : 0U;
}

/* Open the span the P25p1 frame a sync opens owns, or close any span still standing, according to which chain carried
 * the sync. Only CQPSK closes it: there the NID is sliced by the QPSK chain and the NXDN matcher's blend is the wideband
 * level tracker that chain leans on. GFSK opens it like C4FM does, because a P25p1 sync arriving under rf_mod 2 means
 * the modulation votes have flapped off a C4FM signal -- which the loose NXDN window is itself what does here -- and
 * that is precisely when the frame behind the sync most needs the profile to itself (#388). */
static void
frame_sync_p25p1_mark_frame_span(dsd_state* state) {
    if (state->rf_mod == 1) {
        state->p25_p1_c4fm_frame_valid = 0;
    } else {
        state->p25_p1_c4fm_frame_symbolcnt = state->symbolcnt;
        state->p25_p1_c4fm_frame_valid = 1;
    }
}

/* A P25p1 sync word accepted within a tolerance (dsd_p25p1_sync_kind): at the anchor's expected position
   (dsd_p25p1_sync_anchor), whose NAC the frame's NID must name, or hunt-wide on the C4FM chain (-1 for the NAC); and
   what the word was off by (bits on the CQPSK chain, signs on the C4FM chain). */
typedef struct {
    dsd_p25p1_sync_kind kind;
    int nac;
    int errors;
} frame_sync_p25p1_tolerance;

/* @p tolerance is NULL for an exact (normal, inverted or rotated) match. On the C4FM chain a tolerant try holds what
   it and this accept write before the NID speaks (frame_sync_p25p1_candidate_hold()), which goes back if the NID
   fails. */
static void
frame_sync_accept_p25p1(frame_sync_match_ctx* ctx, int synctype, const char* label,
                        frame_sync_p25_center_mode_t center_mode, const frame_sync_p25p1_tolerance* tolerance) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
#ifdef USE_RADIO
    /* Hold the CQPSK chain the way P25p2 does, without claiming it: a P25p1 sync word is the
     * same on both modulations, so it can only re-assert a decision already made, never make
     * one. Re-pushing on every sync corrects front-end drift left by an engine retune. */
    if (!opts->mod_cli_lock && state->rf_mod == 1) {
        rtl_maybe_apply_active_demod_profile(opts, state);
    }
#endif
    frame_sync_set_basic_lock(ctx);
    frame_sync_p25p1_mark_frame_span(state);
    state->dmrburstR = 17;
    state->payload_algidR = 0;
    state->dmr_stereo = 1;
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "P25 Phase 1");
    if (opts->errorbars == 1) {
        printFrameSync(opts, state, label, ctx->synctest_pos + 1, ctx->modulation);
    }
    state->lastsynctype = synctype;
    /* A tolerant word keeps no control channel alive before its frame validates: a decoded TSBK notes the activity
       itself (p25_sm_note_cc_activity()). */
    if (tolerance == NULL) {
        frame_sync_note_cc_sync(ctx);
    }
    state->p25_p1_c4fm_sync_levels = 0;
    if (center_mode != FRAME_SYNC_P25_CENTER_SKIP
        && (center_mode == FRAME_SYNC_P25_CENTER_FORCE || state->rf_mod == 1)) {
        dsd_sync_warm_start_center_outer_only(state, 24);
    } else if (state->rf_mod != 1) {
        /* GFSK reads the same FSK discriminator output as C4FM, and a P25p1 word under it is a C4FM signal the votes
           flapped off: the frame is read on the levels its word sets, as on C4FM. Nothing else sets levels there
           (the hunt keeps its starting ones), and those are a guess at the outer level, not the carrier's. */
        frame_sync_p25p1_c4fm_warm_start(opts, state);
    }
    frame_sync_p25p1_anchor_note_sync(state, synctype, tolerance ? (int)tolerance->kind : (int)DSD_P25P1_SYNC_EXACT,
                                      tolerance ? tolerance->nac : -1, tolerance ? tolerance->errors : 0);
}

static void
frame_sync_report_p25p2_params(dsd_opts* opts, dsd_state* state) {
    if (state->p2_wacn != 0 && state->p2_cc != 0 && state->p2_sysid != 0) {
        printFrameInfo(opts, state);
    } else {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, " P2 Missing Parameters            ");
        DSD_FPRINTF(stderr, "%s", KNRM);
    }
}

/* A P25p2 sync word accepted within the tolerance at the anchor's expected position (dsd_p25p2_sync_anchor): the
   superframe timeslot the window behind it must start at, and the bits the word was off by. */
typedef struct {
    int start;
    int bit_errors;
} frame_sync_p25p2_tolerance;

/* @p tolerance is NULL for an exact (normal, inverted or rotated) match. A tolerant accept writes no modulation (the
   anchor's context holds rf_mod 1) and notes no channel activity: processP2() notes it once the window's verdict
   passes (dsd_frame_sync_p25p2_note_sync_activity()). */
static void
frame_sync_accept_p25p2(frame_sync_match_ctx* ctx, int synctype, int inverted, const char* label,
                        int set_last_before_info, frame_sync_p25_center_mode_t center_mode,
                        const frame_sync_p25p2_tolerance* tolerance) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (!opts->mod_cli_lock && tolerance == NULL) {
        const int queued = frame_sync_cqpsk_queued(opts, state);
        if (frame_sync_held_chain(opts, state, state->sps_hunt_idx) == 0) {
            /* The discriminator is what the stream stays on: nothing to ask it for, and the landing's filter stands. */
            if (!queued) {
                frame_sync_move_rf_mod(state, 0);
            }
        } else {
            frame_sync_move_rf_mod(state, 1);
#ifdef USE_RADIO
            rtl_maybe_apply_active_demod_profile(opts, state);
#endif
        }
    }
    frame_sync_set_basic_lock(ctx);
    opts->inverted_p2 = inverted;
    if (set_last_before_info) {
        state->lastsynctype = synctype;
    }
    if (opts->errorbars == 1) {
        printFrameSync(opts, state, label, ctx->synctest_pos + 1, ctx->modulation);
    }
    frame_sync_report_p25p2_params(opts, state);
    if (!set_last_before_info) {
        state->lastsynctype = synctype;
    }
    if (tolerance == NULL) {
        dsd_frame_sync_p25p2_note_sync_activity(opts, state);
    }
    if (center_mode != FRAME_SYNC_P25_CENTER_SKIP
        && (center_mode == FRAME_SYNC_P25_CENTER_FORCE || state->rf_mod == 1)) {
        dsd_sync_warm_start_center_outer_only(state, 20);
    }
    frame_sync_p25p2_anchor_note_sync(state, synctype, tolerance ? tolerance->start : -1,
                                      tolerance ? tolerance->bit_errors : 0, dsd_frame_sync_off_thread_tune_pending());
}

#ifdef USE_RADIO
static int
frame_sync_try_rotated_p25(frame_sync_match_ctx* ctx, const char* symbols, const char* pattern, int pattern_len,
                           int synctype, int inverted, const char* label, int phase2, int set_last_before_info) {
    const dsd_opts* opts = ctx->opts;
    const dsd_state* state = ctx->state;
    uint8_t map_idx = DSD_P25_CQPSK_DIBIT_MAP_IDENTITY;
    if (!frame_sync_cqpsk_4level_enabled(opts, state)
        || !frame_sync_find_rotated_p25_cqpsk_map(symbols, pattern, &map_idx)) {
        return DSD_SYNC_NONE;
    }

    frame_sync_p25_cqpsk_raw_fit_t fit = {0.0f, 0.0f};
    dsd_warm_start_result_t center_result = frame_sync_fit_p25_cqpsk_raw_sync(ctx, symbols, pattern_len, &fit);
    if (frame_sync_p25_cqpsk_map_requires_center_fit(map_idx) && center_result != DSD_WARM_START_OK) {
        return DSD_SYNC_NONE;
    }

    frame_sync_set_p25_cqpsk_dibit_map(ctx, map_idx);
    if (phase2) {
        frame_sync_accept_p25p2(ctx, synctype, inverted, label, set_last_before_info, FRAME_SYNC_P25_CENTER_SKIP, NULL);
    } else {
        frame_sync_accept_p25p1(ctx, synctype, label, FRAME_SYNC_P25_CENTER_SKIP, NULL);
    }
    if (center_result == DSD_WARM_START_OK) {
        frame_sync_apply_p25_cqpsk_raw_fit(ctx, &fit);
    }
    return synctype;
}
#endif

static int frame_sync_window_ends_in_exact_head(const frame_sync_match_ctx* ctx, const char* window, int dibits,
                                                int span);

/* What the window at the anchor's expected position is off the word by, read the way its chain's hunt reads it, and the
   most it may be: on the RTL CQPSK 4800/4 path Gray-coded bits under the anchor's dibit map and polarity
   (DSD_P25P1_TOLERANT_SYNC_MAX_BIT_ERRORS), on the C4FM chain signs under its polarity
   (DSD_P25P1_C4FM_ANCHORED_MAX_SIGN_ERRORS; that hunt slices nothing but the sign). 0 for a chain with no anchored
   tolerance (GFSK, and CQPSK off the RTL path). */
static int
frame_sync_p25p1_anchored_errors(const frame_sync_match_ctx* ctx, uint8_t map_idx, int inverted, int* out_errors,
                                 int* out_max) {
    if (ctx->state->rf_mod == 0) {
        *out_errors = dsd_p25p1_sync_sign_distance(ctx->synctest, inverted);
        *out_max = DSD_P25P1_C4FM_ANCHORED_MAX_SIGN_ERRORS;
        return 1;
    }
    if (frame_sync_cqpsk_4level_enabled(ctx->opts, ctx->state)) {
        *out_errors = dsd_p25p1_sync_bit_distance(ctx->synctest, map_idx, inverted);
        *out_max = DSD_P25P1_TOLERANT_SYNC_MAX_BIT_ERRORS;
        return 1;
    }
    return 0;
}

/* After every exact matcher of every protocol failed at this position (frame_sync_try_protocol_matches()): the window at
 * the anchor's expected position within the tolerance of the word (dsd_p25p1_sync_anchor,
 * frame_sync_p25p1_anchored_errors()). A window a few bits off the word can hold another protocol's exact word (one 3
 * bits off can end in an inverted NXDN FSW), which is that protocol's to take. The first window to reach that position
 * spends the anchor, so no other window is scored. The accept skips the acceptance-time centre refit (CENTER_SKIP: a
 * word with symbols off is no reference to refit on, and a candidate writes no centre before it validates; on the CQPSK
 * path the next symbol read replaces the centre either way, on the C4FM chain the threshold warm start the NID is read
 * on is held and put back if it fails) and keeps no control channel alive; whether its frame decodes is the NID's to
 * say, past the dispatcher's strict check. */
static int
frame_sync_try_tolerant_p25p1(frame_sync_match_ctx* ctx) {
    dsd_state* state = ctx->state;
    uint8_t map_idx = DSD_P25_CQPSK_DIBIT_MAP_IDENTITY;
    int inverted = 0;
    int nac = 0;
    int errors = 0;
    int max_errors = 0;
    if (ctx->opts->frame_p25p1 != 1 || !frame_sync_p25p1_anchor_take(state, &map_idx, &inverted, &nac)
        || !frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_4800_4)
        || !frame_sync_match_window_ready(ctx, 24) || dsd_state_carrier_settling(state, 24U)
        || !frame_sync_p25p1_anchored_errors(ctx, map_idx, inverted, &errors, &max_errors)) {
        return DSD_SYNC_NONE;
    }
    if (errors > max_errors
        || frame_sync_window_ends_in_exact_head(ctx, ctx->synctest, 24, DSD_P25P1_TOLERANT_SYNC_NO_STEAL_SHIFTS)) {
        return DSD_SYNC_NONE;
    }
    const int synctype = inverted ? DSD_SYNC_P25P1_NEG : DSD_SYNC_P25P1_POS;
    const frame_sync_p25p1_tolerance tolerance = {DSD_P25P1_SYNC_ANCHORED, nac, errors};
    frame_sync_p25p1_candidate_hold(state, ctx->synctest_pos);
    frame_sync_set_p25_cqpsk_dibit_map(ctx, map_idx);
    frame_sync_accept_p25p1(ctx, synctype, inverted ? "-P25p1 " : "+P25p1", FRAME_SYNC_P25_CENTER_SKIP, &tolerance);
    state->p25_p1_sync_anchor.tolerant_syncs++;
    return synctype;
}

/* Whether the last 1 to @p span - DSD_P25P1_TOLERANT_SYNC_NO_STEAL_SHIFTS symbols of the 24-symbol C4FM window
   @p window are the first of the P25p1 word of its polarity (@p inverted): a word starting 14 to @p span symbols after
   the window's first would overlap it (DSD_P25P1_ACQUISITION_NO_STEAL_SHIFTS). The guard covers the shorter shifts. */
static int
frame_sync_window_ends_in_own_word_head(const char* window, int inverted, int span) {
    const char* word = inverted ? INV_P25P1_SYNC : P25P1_SYNC;
    for (int head = 1; head <= span - DSD_P25P1_TOLERANT_SYNC_NO_STEAL_SHIFTS && head < 24; head++) {
        if (memcmp(window + 24 - head, word, (size_t)head) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The sign errors between the C4FM window and the P25p1 word of the polarity it is nearer (*@p out_inverted), once it
   lies within DSD_P25P1_ACQUISITION_MAX_SIGN_ERRORS of one; -1 as soon as it cannot (both counts past it, which a
   window of noise reaches within a few symbols). Every symbol counts against exactly one polarity's word. */
static int
frame_sync_p25p1_acquisition_errors(const char* window, int* out_inverted) {
    int off_normal = 0;
    int off_inverted = 0;
    for (int i = 0; i < 24; i++) {
        if (window[i] == P25P1_SYNC[i]) {
            off_inverted++;
        } else if (window[i] == INV_P25P1_SYNC[i]) {
            off_normal++;
        } else {
            return -1;
        }
        if (off_normal > DSD_P25P1_ACQUISITION_MAX_SIGN_ERRORS
            && off_inverted > DSD_P25P1_ACQUISITION_MAX_SIGN_ERRORS) {
            return -1;
        }
    }
    *out_inverted = off_normal > DSD_P25P1_ACQUISITION_MAX_SIGN_ERRORS;
    return *out_inverted ? off_inverted : off_normal;
}

/* After every exact matcher of every protocol and the anchor's try failed at this position: on the C4FM chain's 4800/4
 * hunt, anywhere, with no anchor waiting (one that waits scores its own position, and its first window spends it), a
 * window within DSD_P25P1_ACQUISITION_MAX_SIGN_ERRORS sign of either polarity's word
 * (an acquisition candidate, DSD_P25P1_SYNC_ACQUISITION): a carrier's first frame, or the first after a fade, whose
 * word came through a symbol off. Neither the head of another exact word a slip of 1 to 13 symbols would put there
 * (frame_sync_window_ends_in_exact_head()), nor the head of its own polarity's word any later overlap would
 * (DSD_P25P1_ACQUISITION_NO_STEAL_SHIFTS). Accepted as the anchored try accepts (CENTER_SKIP, the accept held until the
 * NID speaks); its frame decodes only behind a strict NID, whatever NAC it names. */
static int
frame_sync_try_acquisition_p25p1(frame_sync_match_ctx* ctx) {
    dsd_state* state = ctx->state;
    int inverted = 0;
    if (state->rf_mod != 0 || state->p25_p1_sync_anchor.valid || !frame_sync_p25p1_enabled(ctx)
        || !frame_sync_match_window_ready(ctx, 24) || dsd_state_carrier_settling(state, 24U)) {
        return DSD_SYNC_NONE;
    }
    const int errors = frame_sync_p25p1_acquisition_errors(ctx->synctest, &inverted);
    if (errors < 0
        || frame_sync_window_ends_in_exact_head(ctx, ctx->synctest, 24, DSD_P25P1_TOLERANT_SYNC_NO_STEAL_SHIFTS)
        || frame_sync_window_ends_in_own_word_head(ctx->synctest, inverted, DSD_P25P1_ACQUISITION_NO_STEAL_SHIFTS)) {
        return DSD_SYNC_NONE;
    }
    const int synctype = inverted ? DSD_SYNC_P25P1_NEG : DSD_SYNC_P25P1_POS;
    const frame_sync_p25p1_tolerance tolerance = {DSD_P25P1_SYNC_ACQUISITION, -1, errors};
    frame_sync_p25p1_candidate_hold(state, ctx->synctest_pos);
    frame_sync_set_p25_cqpsk_dibit_map(ctx, DSD_P25_CQPSK_DIBIT_MAP_IDENTITY);
    frame_sync_accept_p25p1(ctx, synctype, inverted ? "-P25p1 " : "+P25p1", FRAME_SYNC_P25_CENTER_SKIP, &tolerance);
    state->p25_p1_sync_anchor.acquisition_syncs++;
    return synctype;
}

static int
frame_sync_try_p25p1(frame_sync_match_ctx* ctx) {
    if (!frame_sync_p25p1_enabled(ctx) || !frame_sync_match_window_ready(ctx, 24)) {
        return DSD_SYNC_NONE;
    }

    if (strcmp(ctx->synctest, P25P1_SYNC) == 0) {
        frame_sync_set_p25_cqpsk_dibit_map(ctx, DSD_P25_CQPSK_DIBIT_MAP_IDENTITY);
        frame_sync_accept_p25p1(ctx, DSD_SYNC_P25P1_POS, "+P25p1", FRAME_SYNC_P25_CENTER_AUTO, NULL);
        return DSD_SYNC_P25P1_POS;
    }

    if (strcmp(ctx->synctest, INV_P25P1_SYNC) == 0) {
        frame_sync_set_p25_cqpsk_dibit_map(ctx, DSD_P25_CQPSK_DIBIT_MAP_IDENTITY);
        frame_sync_accept_p25p1(ctx, DSD_SYNC_P25P1_NEG, "-P25p1 ", FRAME_SYNC_P25_CENTER_AUTO, NULL);
        return DSD_SYNC_P25P1_NEG;
    }

#ifdef USE_RADIO
    const int sync_type =
        frame_sync_try_rotated_p25(ctx, ctx->synctest, P25P1_SYNC, 24, DSD_SYNC_P25P1_POS, 0, "+P25p1", 0, 0);
    if (sync_type != DSD_SYNC_NONE) {
        return sync_type;
    }
    return frame_sync_try_rotated_p25(ctx, ctx->synctest, INV_P25P1_SYNC, 24, DSD_SYNC_P25P1_NEG, 0, "-P25p1 ", 0, 0);
#else
    return DSD_SYNC_NONE;
#endif
}

static int frame_sync_symbols_read(const frame_sync_match_ctx* ctx);

/* The X2-TDMA re-read (dsd_x2tdma_reread) at an accept whose call's newest @p own reads (the sync word's 24 among
 * them) the hunt wrote into dibit_buf as signs only (frame_sync_symbols_read(); 0 when the sync word set no
 * thresholds: none re-read, the record stamped for this accept all the same): as many of the newest of the @p span
 * dibits before the sync word as those, sliced again from the symbol history on the thresholds the sync word set, at
 * the polarity received (dmr_resample_before_sync()), each with its own symbol's soft metric for its new dibit on them
 * (dsd_dibit_soft_from_symbol()), whatever the input. A four-level decision the CQPSK hunt stored stays dibit_buf's. */
static void
frame_sync_x2tdma_reread(dsd_state* state, int own, int span) {
    dsd_x2tdma_reread* reread = &state->x2tdma_reread;
    reread->count = 0U;
    reread->clock = state->symbol_clock;
    reread->epoch = state->symbol_clock_epoch;
    const int history = state->symbol_history != NULL ? state->symbol_history_count - DMR_SYNC_SYMBOLS : 0;
    int count = own - DMR_SYNC_SYMBOLS;
    if (count > span) {
        count = span;
    }
    if (count > history) {
        count = history;
    }
    if (count <= 0 || count > DSD_X2TDMA_REREAD_MAX) {
        return;
    }
    int dibits[DSD_X2TDMA_REREAD_MAX];
    if (dmr_resample_before_sync(state, 0, count, dibits) != 0) {
        return;
    }
    for (int i = 0; i < count; i++) {
        const int d = dibits[i] & 3;
        reread->dibit[i] = (uint8_t)d;
        dsd_dibit_soft_from_symbol(state, dsd_symbol_history_get_back(state, DMR_SYNC_SYMBOLS + count - 1 - i), d,
                                   DSD_DIBIT_SLICER_ADAPTIVE, &reread->soft[i]);
    }
    reread->count = (uint16_t)count;
}

static int
frame_sync_accept_x2tdma(frame_sync_match_ctx* ctx, int synctype, const char* label, int marks_first_frame) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    /* A voice burst's decoder reads 144 dibits back from dibit_buf_p, a data burst's 90. noCarrier() clears the buffer
       (DSD_ROLLING_DIBIT_FLOOR), and what of them was not written since is the clear's zeros; a stream flush leaves the
       buffer as it was, and what of them was read before the epoch began is not the stream's either
       (dsd_state_readback_before_epoch()), whether the re-read below covers it or not (it never does: it takes only
       the call's reads in the epoch). The decoder decodes and publishes nothing from the larger of the two
       (dsd_state_note_sync_readback()). */
    const int voice = synctype == DSD_SYNC_X2TDMA_VOICE_POS || synctype == DSD_SYNC_X2TDMA_VOICE_NEG;
    const uint64_t lookback = voice ? 144U : 90U;
    if (frame_sync_burst_settling(ctx, lookback)) {
        return DSD_SYNC_NONE;
    }
    const long written = dsd_state_rolling_dibits(state->dibit_buf, state->dibit_buf_p);
    const long invalid = written < (long)lookback ? (long)lookback - written : 0;
    const long before_epoch = dsd_state_readback_before_epoch(state, (long)lookback);
    dsd_state_note_sync_readback(state, before_epoch > invalid ? before_epoch : invalid);
    frame_sync_set_basic_lock(ctx);
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "X2-TDMA");
    if (opts->errorbars == 1) {
        printFrameSync(opts, state, label, ctx->synctest_pos + 1, ctx->modulation);
    }
    if (marks_first_frame && state->lastsynctype != synctype) {
        state->firstframe = 1;
    }
    state->lastsynctype = synctype;
    const dsd_warm_start_result_t warm = dsd_sync_warm_start_thresholds_outer_only(opts, state, 24);
    /* What of the read-back before the sync word this call read itself and stored as signs only: sliced again, but
       only on the thresholds the sync word set. A warm start that set none (degenerate levels, no history, or off by
       runtime policy, when the tracker's are refreshed only after this call returns) leaves the transmission
       before's, which can turn a right sign the hunt stored, the CACH's slot bit among them: then nothing is re-read
       and the decoders take dibit_buf as the hunt wrote it. */
    const int thresholds_in_force = warm == DSD_WARM_START_OK;
    frame_sync_x2tdma_reread(state, thresholds_in_force ? frame_sync_symbols_read(ctx) : 0,
                             (int)lookback - DMR_SYNC_SYMBOLS);
    return synctype;
}

static int
frame_sync_try_x2tdma(frame_sync_match_ctx* ctx) {
    const dsd_opts* opts = ctx->opts;
    /* The burst is decoded back from dibit_buf_p (frame_sync_accept_x2tdma()). */
    if (!frame_sync_x2tdma_enabled(ctx) || !frame_sync_match_window_own(ctx, 24)) {
        return DSD_SYNC_NONE;
    }

    if ((strcmp(ctx->synctest, X2TDMA_BS_DATA_SYNC) == 0) || (strcmp(ctx->synctest, X2TDMA_MS_DATA_SYNC) == 0)) {
        if (opts->inverted_x2tdma == 0) {
            return frame_sync_accept_x2tdma(ctx, DSD_SYNC_X2TDMA_DATA_POS, "+X2-TDMA ", 0);
        }
        return frame_sync_accept_x2tdma(ctx, DSD_SYNC_X2TDMA_VOICE_NEG, "-X2-TDMA ", 1);
    }

    if ((strcmp(ctx->synctest, X2TDMA_BS_VOICE_SYNC) == 0) || (strcmp(ctx->synctest, X2TDMA_MS_VOICE_SYNC) == 0)) {
        if (opts->inverted_x2tdma == 0) {
            return frame_sync_accept_x2tdma(ctx, DSD_SYNC_X2TDMA_VOICE_POS, "+X2-TDMA ", 1);
        }
        return frame_sync_accept_x2tdma(ctx, DSD_SYNC_X2TDMA_DATA_NEG, "-X2-TDMA ", 0);
    }

    return DSD_SYNC_NONE;
}

/* The hunt's reading of the YSF word that just ended: the last 20 symbols in the history, oldest first. */
static void
frame_sync_ysf_hunt_reading(const dsd_state* state, float* out) {
    for (int i = 0; i < DSD_YSF_WORD_SYMBOLS; i++) {
        out[i] = dsd_symbol_history_get_back(state, DSD_YSF_WORD_SYMBOLS - 1 - i);
    }
}

/* The re-read of the YSF word the hunt just read (dsd_symbol_reread_ysf_word()), refused while a tune is still to land
   (a trunk request pending, or a tune made off the decoder thread that this one has not reconciled yet: a completed
   request leaves the pending call before the clock epoch moves) and once one landed since matching began (a matcher
   that reconciled an off-thread tune: the flushed stream moves the epoch only at the next read). The samples ahead of
   either are another stream's. */
static int
frame_sync_ysf_reread(const frame_sync_match_ctx* ctx, int named_sync, const char* dibits, int stop_on_sign,
                      float* out) {
    if (dsd_trunk_tuning_pending_request() != 0U || dsd_frame_sync_off_thread_tune_pending()
        || ctx->state->frame_sync_carry.drops != ctx->history_drops) {
        return DSD_YSF_REREAD_NONE;
    }
    return dsd_symbol_reread_ysf_word(ctx->opts, ctx->state, named_sync, dibits, stop_on_sign, out);
}

/* Warm the slicer from a re-read of the word (dsd_symbol_reread_ysf_word()): the levels its 19 symbols from the second
   fit. Returns whether it did. */
static int
frame_sync_ysf_warm_from_reread(const dsd_opts* opts, dsd_state* state, const char* dibits, const float* reread) {
    dsd_ysf_word_fit fit;
    if (!dsd_ysf_word_fit_levels(dibits, reread, 1, &fit)) {
        return 0;
    }
    float mean_neg = 0.0f;
    float mean_pos = 0.0f;
    dsd_ysf_word_outer_levels(&fit, &mean_neg, &mean_pos);
    return dsd_sync_warm_start_apply_levels(opts, state, mean_neg, mean_pos) == DSD_WARM_START_OK;
}

/* @p tolerant: the word was accepted through the #1056 tolerant match, which places no YSF instant (issue #1035). */
static int
frame_sync_accept_ysf(frame_sync_match_ctx* ctx, int inverted, int tolerant) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    printFrameSync(opts, state, inverted ? "-YSF " : "+YSF ", ctx->synctest_pos + 1, ctx->modulation);
    frame_sync_set_basic_lock(ctx);
    opts->inverted_ysf = inverted;
    state->lastsynctype = inverted ? DSD_SYNC_YSF_NEG : DSD_SYNC_YSF_POS;
    dsd_symbol_ysf_note_accept(state, tolerant);
    return state->lastsynctype;
}

/* An exact word's warm start (issue #1056). The word that acquires a transmission is read while the crossing loop still
   walks the grid onto it, up to half a symbol off, and its reading can be too distorted to place the levels: the
   header frame behind such a word was read against rails fitted to it and lost its callsigns. The re-read on the raw
   history then calibrates instead, under dsd_ysf_word_reread_calibrates()'s conditions; otherwise, and for every word
   read into a recording, the hunt's reading as before. */
static void
frame_sync_warm_start_ysf_exact(const frame_sync_match_ctx* ctx, const char* dibits) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    float reread[DSD_YSF_WORD_SYMBOLS];
    /* Only a word that acquires calibrates here: naming no sync leaves a word read into a recording out before the
       re-read does any work (dsd_symbol_reread_ysf_word()). */
    if (frame_sync_ysf_reread(ctx, DSD_SYNC_NONE, dibits, 1, reread) == DSD_YSF_REREAD_ACQUIRING) {
        float hunt[DSD_YSF_WORD_SYMBOLS];
        frame_sync_ysf_hunt_reading(state, hunt);
        if (dsd_ysf_word_reread_calibrates(dibits, hunt, reread)
            && frame_sync_ysf_warm_from_reread(opts, state, dibits, reread)) {
            return;
        }
    }
    dsd_sync_warm_start_thresholds_from_dibits(opts, state, dibits, DSD_YSF_WORD_SYMBOLS);
}

static int
frame_sync_try_ysf(frame_sync_match_ctx* ctx) {
    if (!frame_sync_ysf_enabled(ctx) || !frame_sync_match_window_ready(ctx, DSD_YSF_WORD_SYMBOLS)) {
        return DSD_SYNC_NONE;
    }
    ctx->ysf_eligible = 1;
    ctx->ysf_named_sync = ctx->state->lastsynctype;
    for (int inverted = 0; inverted <= 1; inverted++) {
        if (strcmp(ctx->synctest20, inverted ? INV_FUSION_SYNC : FUSION_SYNC) == 0) {
            const int sync_type = frame_sync_accept_ysf(ctx, inverted, 0);
            frame_sync_warm_start_ysf_exact(ctx, inverted ? INV_FUSION_SYNC_DIBITS : FUSION_SYNC_DIBITS);
            return sync_type;
        }
    }
    return DSD_SYNC_NONE;
}

/*
 * Issue #1056. A YSF word the hunt read a few signs off, tried after every exact matcher of every protocol (an exact
 * word always wins) and outside the symbol-timing diagnostic, as P25's tolerant words are. The word that opens a
 * transmission has no preamble before it: the grid enters it up to half a symbol off and the crossing loop walks it in
 * a sample a symbol, so a symbol read on the slope beside it can come out with the wrong sign and the header is lost. The word is read
 * again on the raw history where the grid should have read it (dsd_symbol_reread_ysf_word(): the word that acquires,
 * or the one read into the recording the frame before it armed) and accepted only if that reading is the word in all
 * four levels (dsd_ysf_word_matches()): noise that passes the signs fails the levels.
 */
static int
frame_sync_try_tolerant_ysf(frame_sync_match_ctx* ctx) {
    /* The near miss (one to three signs off the word, frame_sync_ysf_near_miss()) is decided before the call; the
       re-read's own domain (C4FM at 10 samples a symbol) and the window here. */
    if (ctx->state->rf_mod != 0 || ctx->state->samplesPerSymbol != DSD_YSF_REREAD_SPS
        || !frame_sync_match_window_ready(ctx, DSD_YSF_WORD_SYMBOLS)) {
        return DSD_SYNC_NONE;
    }
    const int inverted = dsd_ysf_word_near_miss(ctx->sign_bits) < 0;
    const char* dibits = inverted ? INV_FUSION_SYNC_DIBITS : FUSION_SYNC_DIBITS;
    float reread[DSD_YSF_WORD_SYMBOLS];
    if (frame_sync_ysf_reread(ctx, ctx->ysf_named_sync, dibits, 1, reread) == DSD_YSF_REREAD_NONE
        || !dsd_ysf_word_matches(dibits, reread)) {
        return DSD_SYNC_NONE;
    }
    const int sync_type = frame_sync_accept_ysf(ctx, inverted, 1);
    /* A non-P25 accept, as frame_sync_try_protocol_matches_inner() does for an exact one. */
    dsd_rtl_stream_metrics_hook_forget_p25_proof();
    /* The hunt's reading has a wrong sign: the levels come from the re-read. */
    (void)frame_sync_ysf_warm_from_reread(ctx->opts, ctx->state, dibits, reread);
    return sync_type;
}

/* Whether the tolerant YSF match is worth trying this symbol: YSF eligible at its exact slot and the hunt's last 20
   signs one to three off the word. Once a hunted symbol, so a few bit operations on the rolling sign register. */
static inline int
frame_sync_ysf_near_miss(const frame_sync_match_ctx* ctx) {
    return ctx->ysf_eligible && dsd_ysf_word_near_miss(ctx->sign_bits) != 0;
}

static int
frame_sync_try_p25p2(frame_sync_match_ctx* ctx) {
    if (!frame_sync_p25p2_enabled(ctx) || !frame_sync_match_window_ready(ctx, 20)) {
        return DSD_SYNC_NONE;
    }

    if (strcmp(ctx->synctest20, P25P2_SYNC) == 0) {
        frame_sync_set_p25_cqpsk_dibit_map(ctx, DSD_P25_CQPSK_DIBIT_MAP_IDENTITY);
        frame_sync_accept_p25p2(ctx, DSD_SYNC_P25P2_POS, 0, "+P25p2", 1, FRAME_SYNC_P25_CENTER_AUTO, NULL);
        return DSD_SYNC_P25P2_POS;
    }

    if (strcmp(ctx->synctest20, INV_P25P2_SYNC) == 0) {
        frame_sync_set_p25_cqpsk_dibit_map(ctx, DSD_P25_CQPSK_DIBIT_MAP_IDENTITY);
        frame_sync_accept_p25p2(ctx, DSD_SYNC_P25P2_NEG, 1, "-P25p2", 0, FRAME_SYNC_P25_CENTER_AUTO, NULL);
        return DSD_SYNC_P25P2_NEG;
    }

#ifdef USE_RADIO
    int sync_type =
        frame_sync_try_rotated_p25(ctx, ctx->synctest20, P25P2_SYNC, 20, DSD_SYNC_P25P2_POS, 0, "+P25p2", 1, 1);
    if (sync_type != DSD_SYNC_NONE) {
        return sync_type;
    }
    return frame_sync_try_rotated_p25(ctx, ctx->synctest20, INV_P25P2_SYNC, 20, DSD_SYNC_P25P2_NEG, 1, "-P25p2", 1, 0);
#else
    return DSD_SYNC_NONE;
#endif
}

#ifdef USE_RADIO
/* After every exact matcher of every protocol failed at this position: the window at the anchor's expected position,
 * read under the anchor's dibit map and polarity, within DSD_P25P2_TOLERANT_SYNC_MAX_BIT_ERRORS bits of the word
 * (dsd_p25p2_sync_anchor), on the RTL CQPSK 6000/4 path. The first window to reach that position spends the anchor, so
 * no other window is scored. The accept skips the acceptance-time centre refit (CENTER_SKIP: a word with symbols off is
 * no reference to refit on), writes no modulation and notes no channel activity; whether the window behind it
 * dispatches is its verdict's to say (processP2()). */
static int
frame_sync_try_tolerant_p25p2(frame_sync_match_ctx* ctx) {
    dsd_state* state = ctx->state;
    uint8_t map_idx = DSD_P25_CQPSK_DIBIT_MAP_IDENTITY;
    int inverted = 0;
    int start = 0;
    if (ctx->opts->frame_p25p2 != 1 || !frame_sync_p25p2_anchor_take(state, &map_idx, &inverted, &start)
        || dsd_frame_sync_off_thread_tune_pending() || !frame_sync_match_window_ready(ctx, 20)
        || dsd_state_carrier_settling(state, 20U) || !frame_sync_cqpsk_4level_enabled(ctx->opts, state)) {
        return DSD_SYNC_NONE;
    }
    const int bit_errors = dsd_p25p2_sync_bit_distance(ctx->synctest20, map_idx, inverted);
    if (bit_errors > DSD_P25P2_TOLERANT_SYNC_MAX_BIT_ERRORS
        || frame_sync_window_ends_in_exact_head(ctx, ctx->synctest20, 20, DSD_P25P2_TOLERANT_SYNC_NO_STEAL_SHIFTS)) {
        return DSD_SYNC_NONE;
    }
    const int synctype = inverted ? DSD_SYNC_P25P2_NEG : DSD_SYNC_P25P2_POS;
    const frame_sync_p25p2_tolerance tolerance = {start, bit_errors};
    frame_sync_p25p2_candidate_hold(ctx->opts, state);
    frame_sync_set_p25_cqpsk_dibit_map(ctx, map_idx);
    frame_sync_accept_p25p2(ctx, synctype, inverted, inverted ? "-P25p2~" : "+P25p2~", !inverted,
                            FRAME_SYNC_P25_CENTER_SKIP, &tolerance);
    state->p25_p2_sync_anchor.tolerant_syncs++;
    return synctype;
}
#endif

/**
 * @brief Record that an FS2 sync just opened a dPMR frame on the 2400/4 profile.
 *
 * The stamp is what dsd_frame_sync_suppress_nxdn48_sync() measures the frame's span from, so it
 * is taken on every accepted FS2 -- including one arriving inside the previous frame's span,
 * which re-arms the window rather than extending it indefinitely.
 */
static void
frame_sync_note_dpmr_fs2_frame(dsd_state* state) {
    state->dpmr_fs2_frame_symbolcnt = state->symbolcnt;
    state->dpmr_fs2_frame_valid = 1;
}

/* A dPMR header or end frame that passed its check (frame_sync_dpmr_candidate_complete()), accepted on its last
 * symbol: the hunt read the whole frame, so its handler reads nothing, and no warm start follows (the window is the
 * frame's payload, not its word; the frame was sliced on its word's levels). */
static int
frame_sync_accept_dpmr_checked(frame_sync_match_ctx* ctx, int synctype) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    frame_sync_set_basic_lock(ctx);
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "dPMR ");
    if (opts->errorbars == 1) {
        printFrameSync(opts, state, opts->inverted_dpmr == 1 ? "-dPMR " : "+dPMR ", ctx->synctest_pos + 1,
                       ctx->modulation);
    }
    state->lastsynctype = synctype;
    return synctype;
}

/* dPMR (ETSI TS 102 658 6.1): FS2 opens a voice frame and is accepted on its word; FS1 (a header) and FS3 (an end
 * frame, only where one can be) mark a candidate whose frame the hunt reads on, every matcher with it, and are accepted
 * once their frame passed its check (src/dsp/frame_sync_dpmr.c). The configured polarity alone, as for FS2: the other
 * polarity's FS1 is FS4 (6.1.4 NOTE). */
static int
frame_sync_try_dpmr(frame_sync_match_ctx* ctx) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (!frame_sync_dpmr_enabled(ctx)) {
        return DSD_SYNC_NONE;
    }
    /* A candidate's frame is read back from the soft history, not from the windows: it completes on its last symbol
       even when this call's windows are not filled yet (another protocol's frame read some of it). */
    const int checked = frame_sync_dpmr_candidate_complete(opts, state);
    if (checked != DSD_SYNC_NONE) {
        return frame_sync_accept_dpmr_checked(ctx, checked);
    }
    if (!frame_sync_match_window_ready(ctx, 12)) {
        return DSD_SYNC_NONE;
    }
    /* FS1's own 24-symbol window, all of it the carrier's. An FS1 while a candidate is read is kept beside it, read on
       if the older candidate fails (frame_sync_dpmr_arm_header()). */
    if (frame_sync_match_window_ready(ctx, 24) && !frame_sync_burst_settling(ctx, 24)
        && frame_sync_dpmr_arm_header(opts, state, ctx->synctest)) {
        return DSD_SYNC_NONE;
    }
    /* No FS2 or FS3 inside a header or end frame being read: a sync word there is its payload's. */
    if (frame_sync_dpmr_candidate_reading(state)) {
        return DSD_SYNC_NONE;
    }
    if (frame_sync_dpmr_arm_end(opts, state, ctx->synctest12)) {
        return DSD_SYNC_NONE;
    }

    if (opts->inverted_dpmr == 0 && strcmp(ctx->synctest12, DPMR_FRAME_SYNC_2) == 0) {
        frame_sync_set_basic_lock(ctx);
        frame_sync_note_dpmr_fs2_frame(state);
        frame_sync_dpmr_note_fs2(opts, state);
        DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "dPMR ");
        if (opts->errorbars == 1) {
            printFrameSync(opts, state, "+dPMR ", ctx->synctest_pos + 1, ctx->modulation);
        }
        state->lastsynctype = DSD_SYNC_DPMR_FS2_POS;
        dsd_sync_warm_start_thresholds_outer_only(opts, state, 12);
        return DSD_SYNC_DPMR_FS2_POS;
    }

    if (opts->inverted_dpmr == 1 && strcmp(ctx->synctest12, INV_DPMR_FRAME_SYNC_2) == 0) {
        frame_sync_set_basic_lock(ctx);
        frame_sync_note_dpmr_fs2_frame(state);
        frame_sync_dpmr_note_fs2(opts, state);
        DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "dPMR ");
        if (opts->errorbars == 1) {
            printFrameSync(opts, state, "-dPMR ", ctx->synctest_pos + 1, ctx->modulation);
        }
        state->lastsynctype = DSD_SYNC_DPMR_FS2_NEG;
        dsd_sync_warm_start_thresholds_outer_only(opts, state, 12);
        return DSD_SYNC_DPMR_FS2_NEG;
    }

    return DSD_SYNC_NONE;
}

static void
frame_sync_capture_tetra_dibits(const char* src, uint8_t* dst, int count) {
    for (int i = 0; i < count; i++) {
        dst[i] = (uint8_t)((src[i] - '0') & 0x3);
    }
}

/* Capture the analog decisions which correspond to the payload prefix of a
 * sync window. The newest history entry is the last sync symbol, so the first
 * payload symbol is (window_len - 1) entries back. */
/* Block 1 ends 7 dibits before the normal training sequence. Those 7 dibits
 * are AACH half 1, not speech. newest_age is the age of the newest dibit to
 * keep (0 = most recently consumed symbol). Defined below, once the sync
 * history struct is complete. */
static int frame_sync_capture_tetra_dibits_aged(const frame_sync_runtime_ctx* rt, uint8_t* dst, int count,
                                                int newest_age);

static int
frame_sync_capture_tetra_soft_aged(const dsd_state* state, float* dst, int count, int newest_age) {
    int oldest_age;
    if (!state || !dst || count <= 0 || newest_age < 0 || state->symbol_history == NULL) {
        return 0;
    }
    oldest_age = newest_age + count - 1;
    if (dsd_symbol_history_count(state) <= oldest_age) {
        return 0;
    }
    for (int i = 0; i < count; i++) {
        dst[i] = dsd_symbol_history_get_back(state, oldest_age - i);
    }
    return 1;
}

static int
frame_sync_capture_tetra_soft(const dsd_state* state, float* dst, int payload_len, int sync_len) {
    int window_len = payload_len + sync_len;
    if (!state || !dst || payload_len <= 0 || sync_len <= 0 || state->symbol_history == NULL
        || dsd_symbol_history_count(state) < window_len) {
        return 0;
    }
    for (int i = 0; i < payload_len; i++) {
        dst[i] = dsd_symbol_history_get_back(state, window_len - 1 - i);
    }
    return 1;
}

#ifdef DSD_NEO_TEST_HOOKS
int
dsd_frame_sync_test_capture_tetra_soft(const dsd_state* state, float* dst, int payload_len, int sync_len) {
    return frame_sync_capture_tetra_soft(state, dst, payload_len, sync_len);
}
#endif

/* The part of a TETRA lock every burst kind shares, before its blocks are captured. Only a normal burst on the uplink
 * has read into its block 2 when it locks. */
static void
frame_sync_tetra_begin(frame_sync_match_ctx* ctx, int phase_rot) {
    frame_sync_set_basic_lock(ctx);
    DSD_SNPRINTF(ctx->state->ftype, sizeof(ctx->state->ftype), "TETRA");
    /* phase_rot undoes a Costas 90 degree step before the payload is sliced. */
    ctx->state->tetra_sync.phase_rot = (uint8_t)(phase_rot & 3);
    ctx->state->tetra_sync.b2_lead_count = 0;
    ctx->state->tetra_sync.b2_lead_soft_valid = 0;
}

/* The rest of a TETRA lock: the sync line, the sync type dispatch reads and the slicer's warm start on the
 * @p training_dibits of the training sequence. */
static int
frame_sync_tetra_finish(frame_sync_match_ctx* ctx, const char* label, int synctype, int training_dibits) {
    if (ctx->opts->errorbars == 1) {
        printFrameSync(ctx->opts, ctx->state, label, ctx->synctest_pos + 1, ctx->modulation);
    }
    ctx->state->lastsynctype = synctype;
    dsd_sync_warm_start_thresholds_outer_only(ctx->opts, ctx->state, training_dibits);
    return synctype;
}

/* Block 1 of a normal or control burst: @p count dibits, hard and soft, the newest @p age symbols old. */
static void
frame_sync_tetra_capture_block1(frame_sync_match_ctx* ctx, int count, int age) {
    dsd_state* state = ctx->state;
    if (frame_sync_capture_tetra_dibits_aged(ctx->history, state->tetra_sync.b1_dibuf, count, age)) {
        state->tetra_sync.b1_soft_valid =
            (uint8_t)frame_sync_capture_tetra_soft_aged(state, state->tetra_sync.b1_soft, count, age);
        state->tetra_sync.b1_valid = 1;
    } else {
        state->tetra_sync.b1_soft_valid = 0;
        state->tetra_sync.b1_valid = 0;
    }
}

/* Dibits of block 2 an uplink normal burst has read when it locks (dsd_tetra_sync_capture::b2_lead_count). */
enum { FRAME_SYNC_TETRA_UPLINK_LEAD = 2 };

/* The @p lead newest dibits, the first of block 2, hard and soft. */
static void
frame_sync_tetra_capture_lead(frame_sync_match_ctx* ctx, int lead) {
    dsd_tetra_sync_capture* const sync = &ctx->state->tetra_sync;
    if (lead <= 0) {
        return;
    }
    frame_sync_capture_tetra_dibits(ctx->synctest119 + 119 - lead, sync->b2_lead_dibits, lead);
    sync->b2_lead_soft_valid = (uint8_t)frame_sync_capture_tetra_soft_aged(ctx->state, sync->b2_lead_soft, lead, 0);
    sync->b2_lead_count = (uint8_t)lead;
}

/* Normal burst: the 11-dibit training sequence NTS1, or NTS2, which is NTS1 inverted. On the uplink NTS1 is also the
 * middle of the control burst's extended training sequence (EN 300 392-2 clause 9.4.4.3.3 holds the normal training
 * sequence 1 of clause 9.4.4.3.2 two symbols before its end), so there the training is matched two symbols back, once
 * those two symbols showed it ends no control burst (frame_sync_try_tetra() tries that first), and they are block 2's
 * first two dibits. */
static int
frame_sync_try_tetra_ndb(frame_sync_match_ctx* ctx) {
    if (!frame_sync_match_window_ready(ctx, 119)) {
        return DSD_SYNC_NONE;
    }
    const int uplink = ctx->opts->tetra_uplink != 0;
    const int lead = uplink ? FRAME_SYNC_TETRA_UPLINK_LEAD : 0;
    int phase_rot = 0;
    int inverted = 0;
    if (!tetra_training_derotation(ctx->synctest119 + 108 - lead, TETRA_NDB_NTS_SYNC, INV_TETRA_NDB_NTS_SYNC, 11,
                                   &phase_rot, &inverted)) {
        return DSD_SYNC_NONE;
    }
    dsd_state* state = ctx->state;
    /* Training occupies ages lead..lead + 10. TMO downlink: AACH half 1 is ages 11..17 and block 1 is the 108 dibits
     * at ages 18..125. DMO and the TMO normal uplink burst have no AACH, so block 1 sits right behind the training:
     * ages 11..118 in direct mode, 13..120 on the uplink. */
    const int follows = uplink || state->tetra_sync.block1_follows_training;
    const uint64_t block1_back = (follows ? 11U : 18U) + (uint64_t)lead + 108U;
    if (frame_sync_burst_settling(ctx, block1_back)) {
        return DSD_SYNC_NONE;
    }
    frame_sync_tetra_begin(ctx, phase_rot);
    /* NTS2 aliases inverted NTS1: keep the carrier's polarity, which a synchronisation burst the decoder accepted set,
     * and only record which training matched. */
    state->tetra_sync.nts2 = (uint8_t)(inverted ^ (state->tetra_sync.polarity ? 1 : 0));
    state->tetra_sync.cb = 0;
    frame_sync_tetra_capture_block1(ctx, 108, (follows ? 11 : 18) + lead);
    state->tetra_sync.aach1_valid =
        (uint8_t)(!follows
                  && frame_sync_capture_tetra_dibits_aged(ctx->history, state->tetra_sync.aach1_dibuf, 7, 11 + lead));
    frame_sync_tetra_capture_lead(ctx, lead);
    return frame_sync_tetra_finish(ctx, inverted ? "-TETRA NDB" : "+TETRA NDB",
                                   inverted ? DSD_SYNC_TETRA_NDB_NEG : DSD_SYNC_TETRA_NDB_POS, 11 + lead);
}

/* Synchronisation burst: the 19-dibit training sequence, which is no other training sequence inverted, so it tells the
 * burst's polarity. That polarity is the burst's alone (tetra_sync.sb_polarity): the decoder reads the burst with it
 * and makes it the carrier's once the burst's BSCH, or a DSB's SCH/S, passed its CRC and the burst was taken on. A
 * false match, or a burst of another polarity that fails or is not taken on, leaves the carrier's polarity the normal
 * bursts are classified with (frame_sync_try_tetra_ndb()). */
static int
frame_sync_try_tetra_sb(frame_sync_match_ctx* ctx) {
    if (!frame_sync_match_window_ready(ctx, 79)) {
        return DSD_SYNC_NONE;
    }
    int phase_rot = 0;
    int inverted = 0;
    if (!tetra_training_derotation(ctx->synctest79 + 60, TETRA_SB_SSB_SYNC, INV_TETRA_SB_SSB_SYNC, 19, &phase_rot,
                                   &inverted)
        || frame_sync_burst_settling(ctx, 79U)) { /* its BSCH block and training: the 79 symbols back */
        return DSD_SYNC_NONE;
    }
    dsd_state* state = ctx->state;
    frame_sync_tetra_begin(ctx, phase_rot);
    state->tetra_sync.sb_polarity = (uint8_t)inverted;
    state->tetra_sync.cb = 0;
    frame_sync_capture_tetra_dibits(ctx->synctest79, state->tetra_sync.sb1_dibuf, 60);
    state->tetra_sync.sb1_soft_valid =
        (uint8_t)frame_sync_capture_tetra_soft(state, state->tetra_sync.sb1_soft, 60, 19);
    state->tetra_sync.sb1_valid = 1;
    return frame_sync_tetra_finish(ctx, inverted ? "-TETRA SB" : "+TETRA SB",
                                   inverted ? DSD_SYNC_TETRA_SB_NEG : DSD_SYNC_TETRA_SB_POS, 19);
}

/* Control uplink burst. Only searched in uplink mode: a 15-dibit word is short enough that running it against a
 * downlink carrier is not worth the false locks, and a downlink session never sets --tetra-uplink. Its extended
 * training sequence is no other training sequence inverted, so the sign of the synctype is the burst's polarity; the
 * decoder makes it the carrier's once the burst's SCH/HU passed its CRC (tetra_uplink_process_cb()). */
static int
frame_sync_try_tetra_cb(frame_sync_match_ctx* ctx) {
    if (!ctx->opts->tetra_uplink || !frame_sync_match_window_ready(ctx, 79)) {
        return DSD_SYNC_NONE;
    }
    int phase_rot = 0;
    int inverted = 0;
    if (!tetra_training_derotation(ctx->synctest79 + 64, TETRA_CB_SYNC, INV_TETRA_CB_SYNC, 15, &phase_rot, &inverted)
        || frame_sync_burst_settling(ctx, 57U)) { /* its 42 data dibits and 15 of training */
        return DSD_SYNC_NONE;
    }
    frame_sync_tetra_begin(ctx, phase_rot);
    ctx->state->tetra_sync.cb = 1;
    /* Training occupies ages 0..14; the 42 data dibits are ages 15..56. */
    frame_sync_tetra_capture_block1(ctx, 42, 15);
    /* The NDB sync type takes it to processTetraFrame(), which branches on tetra_sync.cb. */
    return frame_sync_tetra_finish(ctx, inverted ? "-TETRA CB" : "+TETRA CB",
                                   inverted ? DSD_SYNC_TETRA_NDB_NEG : DSD_SYNC_TETRA_NDB_POS, 15);
}

/* The control burst goes first: on the uplink a normal burst's training is matched two symbols back, where it can be
 * the middle of a control burst's extended training sequence that ends here. Off the uplink it never matches. */
static int
frame_sync_try_tetra(frame_sync_match_ctx* ctx) {
    if (!frame_sync_tetra_enabled(ctx)) {
        return DSD_SYNC_NONE;
    }
    int synctype = frame_sync_try_tetra_cb(ctx);
    if (synctype == DSD_SYNC_NONE) {
        synctype = frame_sync_try_tetra_ndb(ctx);
    }
    if (synctype == DSD_SYNC_NONE) {
        synctype = frame_sync_try_tetra_sb(ctx);
    }
    return synctype;
}

/**
 * @brief Latch an M17 preamble as a candidate rather than accepting it as a sync.
 *
 * M17's preamble is `31313131` -- a pure alternating run with no structure to check. Any signal
 * that alternates at 4800 baud presents one: D-STAR's bit sync does, and so does noise on an
 * open squelch. Accepting it as a sync therefore said nothing about the signal, while demanding
 * more of it -- an exact marker, or two exact markers in a row -- did not discriminate either,
 * because doubling an alternating run leaves an alternating run. What that rule did do was
 * reject real M17, whose markers arrive with the odd symbol error, and M17 has no other way into
 * its sync chain: everything downstream is gated on `lastsynctype` (issue #399).
 *
 * So a preamble is treated as what it is -- a hint that a sync word may be about to arrive --
 * and the decision waits for the LSF or BERT word behind it, which is eight symbols of real
 * structure. Nothing is printed, no lock is taken and no thresholds move here; a signal that
 * never produces the sync word costs a lapsed candidate and nothing else.
 */
static void
frame_sync_note_m17_pre_candidate(frame_sync_match_ctx* ctx, int ham_pre, int ham_piv) {
    dsd_state* state = ctx->state;

    if (ham_pre > 1 && ham_piv > 1) {
        state->m17_pre_run = 0;
        return;
    }

    /* One matching window is not a preamble. A preamble is 192 symbols of alternating outer
     * rails, so every window across it matches -- at one polarity or the other, since the run
     * reads as its own inversion one symbol over -- and a real transmission has some 180 of
     * them to spare. Noise supplies a single window at this tolerance often enough to matter,
     * and, the window being sign-sliced, runs of a few windows too: eight in a row turned up a
     * few times a second at 4800 symbols/s (the noise_floor fixture opened 27 M17 frames in 10 s
     * under -fz). DSD_FRAME_SYNC_M17_PRE_RUN_SYMBOLS asks for 32, a sixth of a preamble, which
     * noise has not supplied once. A transmission the receiver lands in mid-stream has no
     * preamble left at all; it joins on the same sync word three frames running
     * (frame_sync_try_m17_join()), not on a run its payload happens to supply. Counting the run
     * is what separates a preamble from noise without asking any single window to be cleaner
     * than real M17 delivers (#399). */
    if (state->m17_pre_run < DSD_FRAME_SYNC_M17_PRE_RUN_SYMBOLS) {
        state->m17_pre_run++;
    }
    if (state->m17_pre_run < DSD_FRAME_SYNC_M17_PRE_RUN_SYMBOLS) {
        return;
    }

    /* The other half of what the old accept did here, and the half worth keeping: a run of
     * symbols alternating between the outer rails is the best level reference M17 ever offers,
     * and the sync word behind it cannot be sliced without it. Carrier is deliberately not
     * raised and nothing is printed -- an alternating run is not yet a lock. */
    state->offset = ctx->synctest_pos;
    state->max = ((state->max) + ctx->lmax) / 2;
    state->min = ((state->min) + ctx->lmin) / 2;
    dsd_sync_warm_start_thresholds_outer_only(ctx->opts, state, 8);

    state->m17_pre_candidate = (ham_pre <= 1) ? 1 : 2;
    state->m17_pre_candidate_ttl = DSD_FRAME_SYNC_M17_CANDIDATE_TTL;
    /* The grid records the run while it lasts, so the sync word that spends the candidate can measure where the
       symbols really sit before the matched filter switches on behind it (frame_sync_consume_m17_pre_candidate()). */
    dsd_symbol_hold_sync_anchor(state);
}

/** @brief Age a latched candidate by one evaluation, dropping it when it lapses. */
static void
frame_sync_age_m17_pre_candidate(dsd_state* state) {
    if (state->m17_pre_candidate == 0) {
        return;
    }
    if (state->m17_pre_candidate_ttl > 0) {
        state->m17_pre_candidate_ttl--;
    }
    if (state->m17_pre_candidate_ttl == 0) {
        state->m17_pre_candidate = 0;
    }
}

/**
 * @brief Whether the M17 chain in progress has produced anything that checked out.
 *
 * Frame sync reads the protocol layer's evidence rather than re-deriving any of it. A chain that
 * has proved nothing is not allowed to keep extending itself frame after frame, which is how a
 * single false sync used to occupy the profile for the rest of a capture (#399).
 *
 * A pending weak streak counts, not just full confirmation: a real stream whose LSF arrived too
 * damaged to clear its CRC rebuilds the link setup from the LICH carried by six consecutive
 * stream frames, and demanding confirmation before the second of them would stop the chain that
 * produces it. One clean LICH is enough to earn the next frame; noise does not supply even that.
 */
static int
frame_sync_m17_chain_has_evidence(const dsd_state* state) {
    return state->m17_confirmed != 0 || state->m17_confirm_weak_streak != 0;
}

static int
frame_sync_m17_eot_allowed_after(int lastsynctype) {
    return lastsynctype == DSD_SYNC_M17_LSF_POS || lastsynctype == DSD_SYNC_M17_LSF_NEG
           || lastsynctype == DSD_SYNC_M17_STR_POS || lastsynctype == DSD_SYNC_M17_STR_NEG
           || lastsynctype == DSD_SYNC_M17_PKT_POS || lastsynctype == DSD_SYNC_M17_PKT_NEG
           || lastsynctype == DSD_SYNC_M17_BRT_POS || lastsynctype == DSD_SYNC_M17_BRT_NEG;
}

/* Take the end of transmission: the marker's DSD_FRAME_SYNC_M17_EOT_WORDS words were heard in a row. */
static int
frame_sync_accept_m17_eot(frame_sync_match_ctx* ctx, int inverted) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (inverted) {
        printFrameSync(opts, state, "-M17 EOT", ctx->synctest_pos + 1, ctx->modulation);
        state->lastsynctype = DSD_SYNC_M17_EOT_NEG;
    } else {
        printFrameSync(opts, state, "+M17 EOT", ctx->synctest_pos + 1, ctx->modulation);
        state->lastsynctype = DSD_SYNC_M17_EOT_POS;
    }
    frame_sync_set_basic_lock(ctx);
    state->m17_polarity = 0;
    DSD_FPRINTF(stderr, "\n");
    return state->lastsynctype;
}

/*
 * The M17 end-of-transmission marker: 0x555D repeated for 192 symbols, +3 six times, -3, +3 (M17 spec 2.0.11, End of
 * Transmission Marker). Taken only behind a frame of a transmission that has shown evidence, and only on
 * DSD_FRAME_SYNC_M17_EOT_WORDS words in a row (dsd_frame_sync_m17_eot_word()), the later ones exactly a word after the
 * one before: a single window within one symbol of a word is any flat run, which a fade after real traffic supplies,
 * and it used to end the call there and skip the frame behind it. While the later words are read the hunt goes on: any
 * sync it takes meanwhile drops the marker in the reading (frame_sync_try_protocol_matches()), and a window that is not
 * the next word drops it and may start one afresh. A window the hunt did not evaluate at a word's end (a gate skipped
 * it) is a word not heard.
 */
static int
frame_sync_try_m17_eot(frame_sync_match_ctx* ctx, int is_inverted) {
    dsd_state* state = ctx->state;
    if (!frame_sync_m17_eot_allowed_after(state->lastsynctype) || !frame_sync_m17_chain_has_evidence(state)) {
        state->m17_eot_pending = 0U;
        return DSD_SYNC_NONE;
    }
    const uint32_t now = (uint32_t)state->symbolcnt;
    if (state->m17_eot_pending != 0U) {
        const uint32_t since = now - state->m17_eot_symbolcnt;
        const uint32_t next_end = DSD_FRAME_SYNC_M17_EOT_WORD_SYMBOLS * (uint32_t)state->m17_eot_words;
        if (since < next_end) {
            return DSD_SYNC_NONE; /* inside the next word */
        }
        const int inverted = state->m17_eot_pending == 2U;
        if (since == next_end && dsd_frame_sync_m17_eot_word(ctx->synctest8, inverted)) {
            state->m17_eot_words++;
            if (state->m17_eot_words < DSD_FRAME_SYNC_M17_EOT_WORDS) {
                return DSD_SYNC_NONE;
            }
            state->m17_eot_pending = 0U;
            return frame_sync_accept_m17_eot(ctx, inverted);
        }
        state->m17_eot_pending = 0U;
    }
    if (dsd_frame_sync_m17_eot_word(ctx->synctest8, is_inverted)) {
        state->m17_eot_pending = (uint8_t)(is_inverted ? 2U : 1U);
        state->m17_eot_words = 1U;
        state->m17_eot_symbolcnt = now;
    }
    return DSD_SYNC_NONE;
}

/*
 * Whether a packet frame can follow the sync before it. The M17 specification (Part I, the air interface) has a link
 * setup frame name its transmission's mode in bit 0 of its TYPE field, the packet/stream indicator: a stream-mode LSF
 * (1) is followed by stream frames, and packet frames follow only a packet-mode one. A packet sync word right after an
 * LSF whose CRC passed and declared stream mode is therefore never the transmission's: the hunt met one within a
 * single error inside the m17-fme sample's repeated LSF, which cost the stream its first four frames and, read as a
 * packet that ended, sent AUTO's hunt off the transmission (issue #834). An LSF that failed its CRC says nothing, and
 * every new LSF is read afresh (processM17LSF()), so a packet transmission behind its own preamble and LSF is taken.
 */
static int
frame_sync_m17_packet_can_follow(const dsd_state* state, int lsf_type, int pkt_type) {
    if (state->lastsynctype == lsf_type) {
        return state->m17_lsf_stream_mode == 0U;
    }
    return state->lastsynctype == pkt_type && frame_sync_m17_chain_has_evidence(state);
}

static int
frame_sync_try_m17_packet(frame_sync_match_ctx* ctx, int ham_pkt, int ham_brt, int is_inverted) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;

    if (ham_pkt <= 1 && !is_inverted) {
        if (!frame_sync_m17_packet_can_follow(state, DSD_SYNC_M17_LSF_POS, DSD_SYNC_M17_PKT_POS)) {
            return DSD_SYNC_NONE;
        }
        printFrameSync(opts, state, "+M17 PKT", ctx->synctest_pos + 1, ctx->modulation);
        frame_sync_set_basic_lock(ctx);
        state->lastsynctype = DSD_SYNC_M17_PKT_POS;
        dsd_sync_warm_start_thresholds_outer_only(opts, state, 8);
        return DSD_SYNC_M17_PKT_POS;
    }

    if (ham_brt <= 1 && is_inverted) {
        if (!frame_sync_m17_packet_can_follow(state, DSD_SYNC_M17_LSF_NEG, DSD_SYNC_M17_PKT_NEG)) {
            return DSD_SYNC_NONE;
        }
        printFrameSync(opts, state, "-M17 PKT", ctx->synctest_pos + 1, ctx->modulation);
        frame_sync_set_basic_lock(ctx);
        state->lastsynctype = DSD_SYNC_M17_PKT_NEG;
        dsd_sync_warm_start_thresholds_outer_only(opts, state, 8);
        return DSD_SYNC_M17_PKT_NEG;
    }

    return DSD_SYNC_NONE;
}

static int
frame_sync_try_m17_stream(frame_sync_match_ctx* ctx, int ham_str, int ham_lsf, int is_inverted) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;

    if (ham_str <= 1 && !is_inverted) {
        if (state->lastsynctype != DSD_SYNC_M17_LSF_POS
            && !(state->lastsynctype == DSD_SYNC_M17_STR_POS && frame_sync_m17_chain_has_evidence(state))) {
            return DSD_SYNC_NONE;
        }
        printFrameSync(opts, state, "+M17 STR", ctx->synctest_pos + 1, ctx->modulation);
        frame_sync_set_basic_lock(ctx);
        state->lastsynctype = DSD_SYNC_M17_STR_POS;
        dsd_sync_warm_start_thresholds_outer_only(opts, state, 8);
        return DSD_SYNC_M17_STR_POS;
    }

    if (ham_lsf <= 1 && is_inverted) {
        if (state->lastsynctype != DSD_SYNC_M17_LSF_NEG
            && !(state->lastsynctype == DSD_SYNC_M17_STR_NEG && frame_sync_m17_chain_has_evidence(state))) {
            return DSD_SYNC_NONE;
        }
        printFrameSync(opts, state, "-M17 STR", ctx->synctest_pos + 1, ctx->modulation);
        frame_sync_set_basic_lock(ctx);
        state->lastsynctype = DSD_SYNC_M17_STR_NEG;
        dsd_sync_warm_start_thresholds_outer_only(opts, state, 8);
        return DSD_SYNC_M17_STR_NEG;
    }

    return DSD_SYNC_NONE;
}

static int
frame_sync_accept_m17(frame_sync_match_ctx* ctx, const char* label, int synctype) {
    printFrameSync(ctx->opts, ctx->state, label, ctx->synctest_pos + 1, ctx->modulation);
    frame_sync_set_basic_lock(ctx);
    ctx->state->lastsynctype = synctype;
    dsd_sync_warm_start_thresholds_outer_only(ctx->opts, ctx->state, 8);
    return synctype;
}

/* The last 16 preamble symbols ahead of an LSF or BERT sync word, then the word: what the grid just read, at the
   transmitter's polarity (the measurement takes the sign from the data). */
#define M17_PRE_TAIL_LSF M17_PIV M17_PIV M17_LSF
#define M17_PRE_TAIL_BRT M17_PRE M17_PRE M17_BRT

/**
 * @brief Spend a candidate on the sync word that confirmed it, at the polarity that word named.
 *
 * The preamble's tail and the word, @p run_and_word, are named to the symbol grid: the hunt set its phase on the
 * preamble's crossings and can sit up to two samples off the symbols' centres there, which the matched filter that
 * switches on behind this word does not read through. The grid measures them before the switch and moves by what
 * they ask (issue #834).
 */
static void
frame_sync_consume_m17_pre_candidate(dsd_state* state, int polarity, const char* run_and_word) {
    dsd_symbol_note_sync_anchor(state, run_and_word, (int)strlen(run_and_word));
    state->m17_polarity = (uint8_t)polarity;
    state->m17_pre_candidate = 0;
    state->m17_pre_candidate_ttl = 0;
}

static int
frame_sync_after_m17_bert(const dsd_state* state, int is_inverted) {
    /* A BERT frame carries no CRC and its sync word is eight symbols, so one accepted on noise
     * used to hand the next frame the same permission and the chain sustained itself for the
     * rest of the capture, crowding out every other protocol on the profile. Continuing it
     * costs a PRBS9 lock -- the one thing a real bit-error-rate test has and noise does not.
     * The session's first frame still arrives on a preamble candidate (#399). */
    if (state->m17_bert_locked == 0) {
        return 0;
    }
    return (!is_inverted && state->lastsynctype == DSD_SYNC_M17_BRT_POS)
           || (is_inverted && state->lastsynctype == DSD_SYNC_M17_BRT_NEG);
}

static int
frame_sync_try_m17_bert_after_context(frame_sync_match_ctx* ctx, int ham_brt, int ham_pkt, int is_inverted) {
    const int hamming = is_inverted ? ham_pkt : ham_brt;
    if (hamming > 1) {
        return DSD_SYNC_NONE;
    }

    return is_inverted ? frame_sync_accept_m17(ctx, "-M17 BRT", DSD_SYNC_M17_BRT_NEG)
                       : frame_sync_accept_m17(ctx, "+M17 BRT", DSD_SYNC_M17_BRT_POS);
}

/*
 * A tolerance for an LSF sent twice. The M17 specification sends one LSF synchronization burst per transmission, but
 * m17-fme sends two, from its stream and its packet encoder alike (m17_str_encoder.c, m17_pkt_encoder.c), and its
 * sample recording does. No preamble precedes the second, so it was not taken, and the hunt ran on through its
 * payload, where words within one error of the packet, stream and EOT words turned up and cost the stream its first
 * four frames (issue #834). Only straight after an LSF of the same polarity (the inverted LSF word reads as the stream
 * word). The packet sync word is within two errors of the LSF word, so behind an LSF that did not declare stream mode,
 * where a conformant packet frame follows, the repeat is declined whenever the packet word matches at least as well:
 * a packet's first frame read with one error would otherwise be taken as a second LSF.
 */
static int
frame_sync_try_m17_lsf_again(frame_sync_match_ctx* ctx, int ham_lsf, int ham_str, int ham_pkt, int ham_brt,
                             int is_inverted) {
    const dsd_state* state = ctx->state;
    const int last = state->lastsynctype;
    const int packet_may_follow = state->m17_lsf_stream_mode == 0U;
    if (!is_inverted && last == DSD_SYNC_M17_LSF_POS && ham_lsf <= 1 && !(packet_may_follow && ham_pkt <= ham_lsf)) {
        return frame_sync_accept_m17(ctx, "+M17 LSF", DSD_SYNC_M17_LSF_POS);
    }
    if (is_inverted && last == DSD_SYNC_M17_LSF_NEG && ham_str <= 1 && !(packet_may_follow && ham_brt <= ham_str)) {
        return frame_sync_accept_m17(ctx, "-M17 LSF", DSD_SYNC_M17_LSF_NEG);
    }
    return DSD_SYNC_NONE;
}

/* The LSF or BERT word that spends a preamble candidate. */
static int
frame_sync_try_m17_from_candidate(frame_sync_match_ctx* ctx, int ham_lsf, int ham_str, int ham_brt, int ham_pkt) {
    dsd_state* state = ctx->state;
    if (state->m17_pre_candidate == 0) {
        return DSD_SYNC_NONE;
    }
    /* An alternating run is symmetric: read one symbol later, the marker is its own
     * inversion, so a preamble can never say which polarity the transmission has -- the old
     * code's answer was whichever phase it happened to accept on. The sync word behind it
     * can say, because M17_LSF and M17_STR are not shifts of each other. Try both readings
     * and let the one that matches name the polarity the rest of the chain locks to. */
    for (int pass = 0; pass < 2; pass++) {
        const int inverted = (ctx->opts->inverted_m17 == 0) ? pass : !pass;
        if ((inverted ? ham_str : ham_lsf) <= 1) {
            frame_sync_consume_m17_pre_candidate(state, inverted ? 2 : 1, M17_PRE_TAIL_LSF);
            return inverted ? frame_sync_accept_m17(ctx, "-M17 LSF", DSD_SYNC_M17_LSF_NEG)
                            : frame_sync_accept_m17(ctx, "+M17 LSF", DSD_SYNC_M17_LSF_POS);
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        const int inverted = (ctx->opts->inverted_m17 == 0) ? pass : !pass;
        if ((inverted ? ham_pkt : ham_brt) <= 1) {
            frame_sync_consume_m17_pre_candidate(state, inverted ? 2 : 1, M17_PRE_TAIL_BRT);
            return inverted ? frame_sync_accept_m17(ctx, "-M17 BRT", DSD_SYNC_M17_BRT_NEG)
                            : frame_sync_accept_m17(ctx, "+M17 BRT", DSD_SYNC_M17_BRT_POS);
        }
    }
    return DSD_SYNC_NONE;
}

static int
frame_sync_try_m17_lsf_or_bert(frame_sync_match_ctx* ctx, int ham_lsf, int ham_str, int ham_brt, int ham_pkt,
                               int is_inverted) {
    const dsd_state* state = ctx->state;

    const int from_candidate = frame_sync_try_m17_from_candidate(ctx, ham_lsf, ham_str, ham_brt, ham_pkt);
    if (from_candidate != DSD_SYNC_NONE) {
        return from_candidate;
    }

    const int again = frame_sync_try_m17_lsf_again(ctx, ham_lsf, ham_str, ham_pkt, ham_brt, is_inverted);
    if (again != DSD_SYNC_NONE) {
        return again;
    }

    /* A BERT session repeats its own sync word without a fresh preamble between frames. */
    if (frame_sync_after_m17_bert(state, is_inverted)) {
        return frame_sync_try_m17_bert_after_context(ctx, ham_brt, ham_pkt, is_inverted);
    }

    return DSD_SYNC_NONE;
}

static int
frame_sync_hit_history_holds(const dsd_sync_hit_history* history, uint32_t symbolcnt, uint8_t kind) {
    for (int i = 0; i < DSD_SYNC_HIT_HISTORY_LEN; i++) {
        if (history->kind[i] == kind && history->symbolcnt[i] == symbolcnt) {
            return 1;
        }
    }
    return 0;
}

static void
frame_sync_hit_history_note(dsd_sync_hit_history* history, uint32_t symbolcnt, uint8_t kind) {
    const uint8_t slot = (uint8_t)(history->next % DSD_SYNC_HIT_HISTORY_LEN);
    history->symbolcnt[slot] = symbolcnt;
    history->kind[slot] = kind;
    history->next = (uint8_t)((slot + 1U) % DSD_SYNC_HIT_HISTORY_LEN);
}

/* The M17 sync word a window holds exactly (1 stream, 2 LSF, 3 packet, 4 BERT), 0 for none. */
static uint8_t
frame_sync_m17_exact_word(int ham_str, int ham_lsf, int ham_pkt, int ham_brt) {
    return ham_str == 0 ? 1U : (ham_lsf == 0 ? 2U : (ham_pkt == 0 ? 3U : (ham_brt == 0 ? 4U : 0U)));
}

/**
 * @brief Join an M17 transmission in progress on the same sync word exactly one and two frames back.
 *
 * Every M17 frame is a 16-bit sync burst and 368 bits of payload, 192 symbols (M17 spec, Frame), and stream and BERT
 * frames follow each other back to back, so a transmission the receiver lands in mid-stream presents its frame's sync
 * word again every 192 symbols. Noise does not: three exact eight-symbol words a frame apart are some twenty-four bits
 * of chance against the single window within one error, behind any alternating run, that used to be the only way in --
 * receiver noise opened a few M17 frames a second that way, and a transmission joined mid-stream got in only when its
 * payload happened to supply a run. Each window that holds a stream, LSF, packet or BERT word exactly is remembered
 * (dsd_sync_hit_history: the payload matches some word a few times a frame, and none of those may hide the real one);
 * the same word one and two frames earlier makes this window that frame, unless something else already took it. Three
 * frames, not two: with every hit remembered, the same word one frame back is what a random window offers once in 256
 * hits, and dead channels offer hits at that rate all day -- LowVHF's dead time opened 115 M17 frames under -fz on two
 * -- while a transmission pays one frame more (40 ms) to join.
 *
 * Which frame a word names: the stream word is a stream; the LSF word repeats only as an inverted stream, since a
 * transmission sends one LSF; the BERT word is BERT, and so is the packet word under an inverted session, since each is
 * the other's inversion. A packet is never joined: a packet transmission is its LSF and up to 33 packet frames carrying
 * one packet whose CRC covers them all, so one joined after its LSF can never be read, and the packet word turns up
 * exactly, 192 symbols apart, in the LICH of NXDN96 data frames.
 *
 * A join opens that one frame. The history is cleared when it is taken, so the next frame continues only on M17's own
 * evidence -- the stream's LICH (frame_sync_m17_chain_has_evidence()) or a BERT PRBS lock -- and a frame without it
 * waits two frames more for three fresh hits: a transmission the decoder cannot read, or another protocol's frames
 * that hold an M17 word, cannot extend themselves frame after frame (#399).
 */
static int
frame_sync_try_m17_join(frame_sync_match_ctx* ctx, int sync_type, uint8_t word, int is_inverted) {
    dsd_state* state = ctx->state;
    if (word == 0U) {
        return sync_type;
    }
    /* A tune another thread made since: the history before it is the carrier left's. */
    if (dsd_frame_sync_off_thread_tune_pending()) {
        (void)dsd_frame_sync_apply_off_thread_tunes(ctx->opts, state);
    }
    const uint32_t now = (uint32_t)state->symbolcnt;
    const int chained =
        sync_type == DSD_SYNC_NONE
        && frame_sync_hit_history_holds(&state->m17_join_hits, now - DSD_FRAME_SYNC_M17_FRAME_SYMBOLS, word)
        && frame_sync_hit_history_holds(&state->m17_join_hits, now - (2U * DSD_FRAME_SYNC_M17_FRAME_SYMBOLS), word);
    frame_sync_hit_history_note(&state->m17_join_hits, now, word);
    if (!chained) {
        return sync_type;
    }
    switch (word) {
        case 1U:
            dsd_sync_hit_history_clear(&state->m17_join_hits);
            state->m17_polarity = 1U;
            return frame_sync_accept_m17(ctx, "+M17 STR", DSD_SYNC_M17_STR_POS);
        case 2U:
            dsd_sync_hit_history_clear(&state->m17_join_hits);
            state->m17_polarity = 2U;
            return frame_sync_accept_m17(ctx, "-M17 STR", DSD_SYNC_M17_STR_NEG);
        case 3U:
            if (!is_inverted) {
                return sync_type;
            }
            dsd_sync_hit_history_clear(&state->m17_join_hits);
            return frame_sync_accept_m17(ctx, "-M17 BRT", DSD_SYNC_M17_BRT_NEG);
        default:
            if (is_inverted) {
                return sync_type;
            }
            dsd_sync_hit_history_clear(&state->m17_join_hits);
            return frame_sync_accept_m17(ctx, "+M17 BRT", DSD_SYNC_M17_BRT_POS);
    }
}

static int
frame_sync_try_m17(frame_sync_match_ctx* ctx) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (!frame_sync_m17_enabled(ctx) || !frame_sync_match_window_ready(ctx, 8)) {
        return DSD_SYNC_NONE;
    }

    /* The frame an accepted P25p1 sync opened is not this matcher's to read either. An M17
     * preamble is an alternating run, which P25 payload supplies readily, and the candidate it
     * latches is spendable on any sync word within one error -- so the run is dropped and a
     * candidate already in hand is aged out rather than left to spend the moment the span
     * lapses. Unlike the NXDN window below, this one stands down completely: what it would
     * contribute is not a blend but a hard rewrite of every threshold from eight symbols of
     * whatever is in hand, which is worth having from a real preamble and worth nothing from
     * P25 payload (#388).
     *
     * A transmission the hunt has just stepped away from supplies the same thing: 2400-baud
     * payload sliced at 4800 is as ready a source of alternating runs as P25's is, and it is
     * still on air (#445). */
    if (dsd_frame_sync_suppress_4800_4_for_p25p1_frame(opts, state)
        || dsd_frame_sync_suppress_4800_4_for_2400_4_transmission(opts, state)) {
        state->m17_pre_run = 0;
        frame_sync_age_m17_pre_candidate(state);
        return DSD_SYNC_NONE;
    }

    int ham_pre = dsd_sync_hamming_distance(ctx->synctest8, M17_PRE, 8);
    int ham_piv = dsd_sync_hamming_distance(ctx->synctest8, M17_PIV, 8);
    int ham_lsf = dsd_sync_hamming_distance(ctx->synctest8, M17_LSF, 8);
    int ham_str = dsd_sync_hamming_distance(ctx->synctest8, M17_STR, 8);
    int ham_pkt = dsd_sync_hamming_distance(ctx->synctest8, M17_PKT, 8);
    int ham_brt = dsd_sync_hamming_distance(ctx->synctest8, M17_BRT, 8);
    int is_inverted = opts->inverted_m17;
    if (!opts->inverted_m17) {
        /* Before any frame has been accepted the polarity of the run in hand is all there is to
         * go on, so a pending candidate speaks for it. */
        const int polarity = state->m17_polarity != 0 ? state->m17_polarity : state->m17_pre_candidate;
        if (polarity == 2) {
            is_inverted = 1;
        }
    }

    frame_sync_age_m17_pre_candidate(state);
    frame_sync_note_m17_pre_candidate(ctx, ham_pre, ham_piv);

    int sync_type = frame_sync_try_m17_eot(ctx, is_inverted);
    if (sync_type != DSD_SYNC_NONE) {
        return sync_type;
    }
    /* Every exact word is remembered, whichever path takes the window, so a BERT run that loses its PRBS lock, or a
     * stream after its LSF, has the frames behind it to rejoin on. */
    const uint8_t word = frame_sync_m17_exact_word(ham_str, ham_lsf, ham_pkt, ham_brt);
    sync_type = frame_sync_try_m17_lsf_or_bert(ctx, ham_lsf, ham_str, ham_brt, ham_pkt, is_inverted);
    if (sync_type == DSD_SYNC_NONE) {
        sync_type = frame_sync_try_m17_stream(ctx, ham_str, ham_lsf, is_inverted);
    }
    if (sync_type == DSD_SYNC_NONE) {
        sync_type = frame_sync_try_m17_packet(ctx, ham_pkt, ham_brt, is_inverted);
    }
    return frame_sync_try_m17_join(ctx, sync_type, word, is_inverted);
}

/* The soft metrics of the 66 dibits before the sync word that dmr_resample_cach() just re-sliced from the symbol
 * history on the thresholds the sync word set (frame_sync_dmr_resample_on_sync()), @p readback (the 90 read back) from
 * dmr_payload_p: every one of them gets its own symbol's metric for its new dibit on those thresholds, both LLRs and
 * their lower magnitude, as digitize() gives the dibits it slices (dsd_dibit_soft_from_symbol()), whatever the input,
 * so a decision and its confidence come from the same slice. The sync word's entries and anything older are not
 * touched. */
static void
frame_sync_dmr_refresh_readback_soft(dsd_state* state, int readback) {
    if (state->dmr_soft_buf == NULL || state->dmr_soft_p == NULL
        || state->dmr_soft_p - state->dmr_soft_buf != state->dmr_payload_p - state->dmr_payload_buf
        || state->dmr_payload_p - state->dmr_payload_buf < readback || state->symbol_history == NULL
        || state->symbol_history_count < readback) {
        return;
    }
    const int* dibits = state->dmr_payload_p - readback;
    dsd_dibit_soft_t* soft = state->dmr_soft_p - readback;
    for (int i = 0; i < DMR_RESAMPLE_SYMBOLS; i++) {
        /* dmr_resample_cach() re-slices them on the adaptive thresholds, at the polarity received, whatever the
           modulation. */
        dsd_dibit_soft_from_symbol(state, dsd_symbol_history_get_back(state, readback - 1 - i), dibits[i] & 3,
                                   DSD_DIBIT_SLICER_ADAPTIVE, &soft[i]);
    }
}

#ifdef DSD_NEO_TEST_HOOKS
void
dsd_frame_sync_test_dmr_refresh_readback_soft(dsd_state* state, int readback) {
    frame_sync_dmr_refresh_readback_soft(state, readback);
}
#endif

/* dmr_resample_on_sync(), and what of the 90 dibits the burst is decoded back from dmr_payload_p (its CACH, the first
 * half of its payload, its slot type's first half or EMB, and the sync) is the stream's, for its decoder
 * (dsd_state_note_sync_readback()). noCarrier() clears the buffer (DSD_ROLLING_DIBIT_FLOOR), and the clear's zeros pass
 * Golay and Hamming as codewords. The dibits written since are the stream's; so are the 66 before the sync that
 * dmr_resample_cach() re-reads from the soft symbol history, which the clear leaves, when it holds them. All 66 re-read
 * dibits get their soft metrics from the same symbols on the same thresholds (frame_sync_dmr_refresh_readback_soft()).
 * What is neither (a cold start, an acquisition reset) stays as it is, and its decoder decodes nothing from it. Nor
 * from what was read before the epoch began (dsd_state_readback_before_epoch()): a stream flush leaves the buffer and
 * the symbol history as they were, and neither is the stream's from before it, re-read or not. */
static void
frame_sync_dmr_resample_on_sync(dsd_opts* opts, dsd_state* state) {
    enum { READBACK = DMR_SYNC_SYMBOLS + DMR_RESAMPLE_SYMBOLS };

    const long written = dsd_state_rolling_dibits(state->dmr_payload_buf, state->dmr_payload_p);
    const int resampled = dmr_resample_on_sync(opts, state) == 0 && state->symbol_history != NULL
                          && state->symbol_history_count >= READBACK && state->dmr_payload_buf != NULL
                          && state->dmr_payload_p != NULL;
    long invalid = 0;
    if (written < READBACK) {
        invalid = (resampled && written >= DMR_SYNC_SYMBOLS) ? 0 : READBACK - written;
    }
    const long before_epoch = dsd_state_readback_before_epoch(state, READBACK);
    dsd_state_note_sync_readback(state, before_epoch > invalid ? before_epoch : invalid);
    if (resampled) {
        /* The 66 dibits dmr_resample_cach() just re-sliced: their soft metrics go with their new decisions. */
        frame_sync_dmr_refresh_readback_soft(state, READBACK);
    }
}

static inline void
frame_sync_prepare_dmr_sync(frame_sync_match_ctx* ctx) {
    ctx->state->dmr_dm_sync_slot = 0U;
    frame_sync_set_basic_lock(ctx);
    frame_sync_maybe_force_dmr_gfsk(ctx->opts, ctx->state);
    dmr_set_symbol_timing(ctx->opts, ctx->state);
}

static int
frame_sync_try_dmr_ms_data(frame_sync_match_ctx* ctx) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (strcmp(ctx->synctest, DMR_MS_DATA_SYNC) != 0) {
        return DSD_SYNC_NONE;
    }

    frame_sync_prepare_dmr_sync(ctx);
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DMR MS");
    if (opts->inverted_dmr == 0) {
        state->lastsynctype = DSD_SYNC_DMR_MS_DATA;
        frame_sync_dmr_resample_on_sync(opts, state);
        return DSD_SYNC_DMR_MS_DATA;
    }

    state->lastsynctype = DSD_SYNC_DMR_MS_VOICE;
    frame_sync_dmr_resample_on_sync(opts, state);
    return DSD_SYNC_DMR_MS_VOICE;
}

static int
frame_sync_try_dmr_ms_voice(frame_sync_match_ctx* ctx) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (strcmp(ctx->synctest, DMR_MS_VOICE_SYNC) != 0) {
        return DSD_SYNC_NONE;
    }

    frame_sync_prepare_dmr_sync(ctx);
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DMR MS");
    if (opts->inverted_dmr == 0) {
        state->lastsynctype = DSD_SYNC_DMR_MS_VOICE;
        frame_sync_dmr_resample_on_sync(opts, state);
        return DSD_SYNC_DMR_MS_VOICE;
    }

    state->lastsynctype = DSD_SYNC_DMR_MS_DATA;
    frame_sync_dmr_resample_on_sync(opts, state);
    return DSD_SYNC_DMR_MS_DATA;
}

static int
frame_sync_try_dmr_bs_data(frame_sync_match_ctx* ctx) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (strcmp(ctx->synctest, DMR_BS_DATA_SYNC) != 0) {
        return DSD_SYNC_NONE;
    }

    frame_sync_prepare_dmr_sync(ctx);
    state->directmode = 0;
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DMR ");
    if (opts->inverted_dmr == 0) {
        if (opts->errorbars == 1) {
            printFrameSync(opts, state, "+DMR ", ctx->synctest_pos + 1, ctx->modulation);
        }
        state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
        dsd_mark_cc_sync(state);
        frame_sync_dmr_resample_on_sync(opts, state);
        return DSD_SYNC_DMR_BS_DATA_POS;
    }

    if (state->lastsynctype != DSD_SYNC_DMR_BS_VOICE_NEG) {
        state->firstframe = 1;
    }
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_NEG;
    dsd_mark_cc_sync(state);
    frame_sync_dmr_resample_on_sync(opts, state);
    return DSD_SYNC_DMR_BS_VOICE_NEG;
}

static int
frame_sync_try_dmr_dm_ts1_data(frame_sync_match_ctx* ctx) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (strcmp(ctx->synctest, DMR_DIRECT_MODE_TS1_DATA_SYNC) != 0) {
        return DSD_SYNC_NONE;
    }

    frame_sync_prepare_dmr_sync(ctx);
    state->dmr_dm_sync_slot = 1U; /* The direct-mode sync word names the slot. */
    state->directmode = 1;
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DMR ");
    if (opts->inverted_dmr == 0) {
        state->lastsynctype = DSD_SYNC_DMR_MS_DATA;
        dsd_mark_cc_sync(state);
        frame_sync_dmr_resample_on_sync(opts, state);
        return DSD_SYNC_DMR_MS_DATA;
    }

    if (state->lastsynctype != DSD_SYNC_DMR_BS_VOICE_NEG) {
        state->firstframe = 1;
    }
    state->lastsynctype = DSD_SYNC_DMR_MS_VOICE;
    dsd_mark_cc_sync(state);
    frame_sync_dmr_resample_on_sync(opts, state);
    return DSD_SYNC_DMR_MS_VOICE;
}

static int
frame_sync_try_dmr_dm_ts2_data(frame_sync_match_ctx* ctx) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (strcmp(ctx->synctest, DMR_DIRECT_MODE_TS2_DATA_SYNC) != 0) {
        return DSD_SYNC_NONE;
    }

    frame_sync_prepare_dmr_sync(ctx);
    state->dmr_dm_sync_slot = 2U; /* The direct-mode sync word names the slot. */
    state->directmode = 1;
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DMR ");
    if (opts->inverted_dmr == 0) {
        state->lastsynctype = DSD_SYNC_DMR_MS_DATA;
        dsd_mark_cc_sync(state);
        frame_sync_dmr_resample_on_sync(opts, state);
        return DSD_SYNC_DMR_MS_DATA;
    }

    if (state->lastsynctype != DSD_SYNC_DMR_BS_VOICE_NEG) {
        state->firstframe = 1;
    }
    state->lastsynctype = DSD_SYNC_DMR_MS_VOICE;
    dsd_mark_cc_sync(state);
    frame_sync_dmr_resample_on_sync(opts, state);
    return DSD_SYNC_DMR_MS_VOICE;
}

static int
frame_sync_try_dmr_bs_voice(frame_sync_match_ctx* ctx) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (strcmp(ctx->synctest, DMR_BS_VOICE_SYNC) != 0) {
        return DSD_SYNC_NONE;
    }

    frame_sync_prepare_dmr_sync(ctx);
    state->directmode = 0;
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DMR ");
    if (opts->inverted_dmr == 0) {
        if (state->lastsynctype != DSD_SYNC_DMR_BS_VOICE_POS) {
            state->firstframe = 1;
        }
        state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
        dsd_mark_cc_sync(state);
        frame_sync_dmr_resample_on_sync(opts, state);
        return DSD_SYNC_DMR_BS_VOICE_POS;
    }

    if (opts->errorbars == 1) {
        printFrameSync(opts, state, "-DMR ", ctx->synctest_pos + 1, ctx->modulation);
    }
    state->lastsynctype = DSD_SYNC_DMR_BS_DATA_NEG;
    dsd_mark_cc_sync(state);
    frame_sync_dmr_resample_on_sync(opts, state);
    return DSD_SYNC_DMR_BS_DATA_NEG;
}

static int
frame_sync_try_dmr_dm_ts1_voice(frame_sync_match_ctx* ctx) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (strcmp(ctx->synctest, DMR_DIRECT_MODE_TS1_VOICE_SYNC) != 0) {
        return DSD_SYNC_NONE;
    }

    frame_sync_prepare_dmr_sync(ctx);
    state->dmr_dm_sync_slot = 1U; /* The direct-mode sync word names the slot. */
    state->directmode = 1;
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DMR ");
    if (opts->inverted_dmr == 0) {
        if (state->lastsynctype != DSD_SYNC_DMR_BS_VOICE_POS) {
            state->firstframe = 1;
        }
        state->lastsynctype = DSD_SYNC_DMR_MS_VOICE;
        dsd_mark_cc_sync(state);
        frame_sync_dmr_resample_on_sync(opts, state);
        return DSD_SYNC_DMR_MS_VOICE;
    }

    state->lastsynctype = DSD_SYNC_DMR_MS_DATA;
    frame_sync_dmr_resample_on_sync(opts, state);
    return DSD_SYNC_DMR_MS_DATA;
}

static int
frame_sync_try_dmr_dm_ts2_voice(frame_sync_match_ctx* ctx) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (strcmp(ctx->synctest, DMR_DIRECT_MODE_TS2_VOICE_SYNC) != 0) {
        return DSD_SYNC_NONE;
    }

    frame_sync_prepare_dmr_sync(ctx);
    state->dmr_dm_sync_slot = 2U; /* The direct-mode sync word names the slot. */
    state->directmode = 1;
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DMR ");
    if (opts->inverted_dmr == 0) {
        if (state->lastsynctype != DSD_SYNC_DMR_BS_VOICE_POS) {
            state->firstframe = 1;
        }
        state->lastsynctype = DSD_SYNC_DMR_MS_VOICE;
        dsd_mark_cc_sync(state);
        frame_sync_dmr_resample_on_sync(opts, state);
        return DSD_SYNC_DMR_MS_VOICE;
    }

    state->lastsynctype = DSD_SYNC_DMR_MS_DATA;
    dsd_mark_cc_sync(state);
    frame_sync_dmr_resample_on_sync(opts, state);
    return DSD_SYNC_DMR_MS_DATA;
}

static int
frame_sync_try_dmr_rc_data(frame_sync_match_ctx* ctx) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    /* The RC sync has no voice/data complement partner: its symbol-wise
     * complement is the ETSI-reserved pattern, so it maps to RC only when the
     * input polarity is inverted and is never claimed at normal polarity. */
    const char* pattern = (opts->inverted_dmr == 0) ? DMR_MS_RC_SYNC : DMR_MS_RC_SYNC_INV;
    if (strcmp(ctx->synctest, pattern) != 0) {
        return DSD_SYNC_NONE;
    }

    frame_sync_prepare_dmr_sync(ctx);
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DMR RC");
    state->lastsynctype = DSD_SYNC_DMR_RC_DATA;
    frame_sync_dmr_resample_on_sync(opts, state);
    return DSD_SYNC_DMR_RC_DATA;
}

static int
frame_sync_try_dmr(frame_sync_match_ctx* ctx) {
    /* The burst is decoded back from dmr_payload_p (90 dibits, the sync's included). */
    if (!frame_sync_dmr_enabled(ctx) || !frame_sync_match_window_own(ctx, 24)) {
        return DSD_SYNC_NONE;
    }

    int sync_type = frame_sync_try_dmr_ms_data(ctx);
    if (sync_type != DSD_SYNC_NONE) {
        return sync_type;
    }
    sync_type = frame_sync_try_dmr_ms_voice(ctx);
    if (sync_type != DSD_SYNC_NONE) {
        return sync_type;
    }
    sync_type = frame_sync_try_dmr_bs_data(ctx);
    if (sync_type != DSD_SYNC_NONE) {
        return sync_type;
    }
    sync_type = frame_sync_try_dmr_dm_ts1_data(ctx);
    if (sync_type != DSD_SYNC_NONE) {
        return sync_type;
    }
    sync_type = frame_sync_try_dmr_dm_ts2_data(ctx);
    if (sync_type != DSD_SYNC_NONE) {
        return sync_type;
    }
    sync_type = frame_sync_try_dmr_bs_voice(ctx);
    if (sync_type != DSD_SYNC_NONE) {
        return sync_type;
    }
    sync_type = frame_sync_try_dmr_dm_ts1_voice(ctx);
    if (sync_type != DSD_SYNC_NONE) {
        return sync_type;
    }
    sync_type = frame_sync_try_dmr_dm_ts2_voice(ctx);
    if (sync_type != DSD_SYNC_NONE) {
        return sync_type;
    }
    return frame_sync_try_dmr_rc_data(ctx);
}

static int
frame_sync_symbols_match_either(const char* symbols, const char* pattern_a, const char* pattern_b) {
    return strcmp(symbols, pattern_a) == 0 || strcmp(symbols, pattern_b) == 0;
}

static int
frame_sync_accept_provoice(frame_sync_match_ctx* ctx, int synctype, const char* label, int always_print) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    frame_sync_note_cc_sync(ctx);
    frame_sync_set_basic_lock(ctx);
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "ProVoice ");
    if (always_print || opts->errorbars == 1) {
        printFrameSync(opts, state, label, ctx->synctest_pos + 1, ctx->modulation);
    }
    state->lastsynctype = synctype;
    dsd_sync_warm_start_thresholds_outer_only(opts, state, 32);
    return synctype;
}

static int
frame_sync_accept_edacs(frame_sync_match_ctx* ctx, int synctype, const char* label) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    dsd_mark_cc_sync(state);
    frame_sync_set_basic_lock(ctx);
    printFrameSync(opts, state, label, ctx->synctest_pos + 1, ctx->modulation);
    state->lastsynctype = synctype;
    dsd_sync_warm_start_thresholds_outer_only(opts, state, 48);
    return synctype;
}

static void
frame_sync_handle_edacs_dotting(frame_sync_match_ctx* ctx) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (opts->trunk_enable == 1 && opts->trunk_is_tuned == 1) {
        printFrameSync(opts, state, " EDACS  DOTTING SEQUENCE: ", ctx->synctest_pos + 1, ctx->modulation);
        dsd_frame_sync_hook_eot_cc(opts, state);
    }
}

static int
frame_sync_try_provoice(frame_sync_match_ctx* ctx) {
    if (!frame_sync_provoice_enabled(ctx)) {
        return DSD_SYNC_NONE;
    }

    if (frame_sync_match_window_ready(ctx, 32)) {
        if (frame_sync_symbols_match_either(ctx->synctest32, PROVOICE_SYNC, PROVOICE_EA_SYNC)) {
            return frame_sync_accept_provoice(ctx, DSD_SYNC_PROVOICE_POS, "+PV   ", 0);
        }
        if (frame_sync_symbols_match_either(ctx->synctest32, INV_PROVOICE_SYNC, INV_PROVOICE_EA_SYNC)) {
            return frame_sync_accept_provoice(ctx, DSD_SYNC_PROVOICE_NEG, "-PV   ", 1);
        }
    }

    /* EDACS's 48-symbol sync and dotting: what its frame reads back. */
    if (frame_sync_match_window_ready(ctx, 48) && !frame_sync_burst_settling(ctx, 48U)) {
        if (strcmp(ctx->synctest48, EDACS_SYNC) == 0) {
            return frame_sync_accept_edacs(ctx, DSD_SYNC_EDACS_NEG, "-EDACS");
        }
        if (strcmp(ctx->synctest48, INV_EDACS_SYNC) == 0) {
            return frame_sync_accept_edacs(ctx, DSD_SYNC_EDACS_POS, "+EDACS");
        }
        if (frame_sync_symbols_match_either(ctx->synctest48, DOTTING_SEQUENCE_A, DOTTING_SEQUENCE_B)) {
            frame_sync_handle_edacs_dotting(ctx);
        }
    }

    return DSD_SYNC_NONE;
}

/* An exact D-STAR word, a header's included: how the frame behind it was entered (dsd_state::dstar_resync_kind). */
static void
frame_sync_dstar_note_exact(dsd_state* state) {
    state->dstar_resync_kind = (uint8_t)DSD_DSTAR_RESYNC_EXACT;
    state->dstar_resync_bit_errors = 0U;
}

static int
frame_sync_try_dstar(frame_sync_match_ctx* ctx) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (!frame_sync_dstar_enabled(ctx) || !frame_sync_match_window_ready(ctx, 24)) {
        return DSD_SYNC_NONE;
    }

    if (strcmp(ctx->synctest, DSTAR_SYNC) == 0) {
        frame_sync_set_basic_lock(ctx);
        DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DSTAR ");
        if (opts->errorbars == 1) {
            printFrameSync(opts, state, "+DSTAR VOICE ", ctx->synctest_pos + 1, ctx->modulation);
        }
        state->lastsynctype = DSD_SYNC_DSTAR_VOICE_POS;
        frame_sync_dstar_note_exact(state);
        dsd_sync_warm_start_thresholds_outer_only(opts, state, 24);
        return DSD_SYNC_DSTAR_VOICE_POS;
    }

    if (strcmp(ctx->synctest, INV_DSTAR_SYNC) == 0) {
        frame_sync_set_basic_lock(ctx);
        DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DSTAR ");
        if (opts->errorbars == 1) {
            printFrameSync(opts, state, "-DSTAR VOICE ", ctx->synctest_pos + 1, ctx->modulation);
        }
        state->lastsynctype = DSD_SYNC_DSTAR_VOICE_NEG;
        frame_sync_dstar_note_exact(state);
        dsd_sync_warm_start_thresholds_outer_only(opts, state, 24);
        return DSD_SYNC_DSTAR_VOICE_NEG;
    }

    if (strcmp(ctx->synctest, DSTAR_HD) == 0) {
        frame_sync_set_basic_lock(ctx);
        DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DSTAR_HD ");
        if (opts->errorbars == 1) {
            printFrameSync(opts, state, "+DSTAR HEADER", ctx->synctest_pos + 1, ctx->modulation);
        }
        state->lastsynctype = DSD_SYNC_DSTAR_HD_POS;
        frame_sync_dstar_note_exact(state);
        dsd_sync_warm_start_thresholds_outer_only(opts, state, 24);
        return DSD_SYNC_DSTAR_HD_POS;
    }

    if (strcmp(ctx->synctest, INV_DSTAR_HD) == 0) {
        frame_sync_set_basic_lock(ctx);
        DSD_SNPRINTF(state->ftype, sizeof(state->ftype), " DSTAR_HD");
        if (opts->errorbars == 1) {
            printFrameSync(opts, state, "-DSTAR HEADER", ctx->synctest_pos + 1, ctx->modulation);
        }
        state->lastsynctype = DSD_SYNC_DSTAR_HD_NEG;
        frame_sync_dstar_note_exact(state);
        dsd_sync_warm_start_thresholds_outer_only(opts, state, 24);
        return DSD_SYNC_DSTAR_HD_NEG;
    }

    return DSD_SYNC_NONE;
}

static int
frame_sync_nxdn_sync_type(const char* symbols) {
    for (size_t i = 0; i < FRAME_SYNC_NXDN_PATTERNS; i++) {
        if (strcmp(symbols, k_frame_sync_nxdn_words[i]) == 0) {
            return DSD_SYNC_NXDN_POS;
        }
        if (strcmp(symbols, k_frame_sync_nxdn_words[FRAME_SYNC_NXDN_PATTERNS + i]) == 0) {
            return DSD_SYNC_NXDN_NEG;
        }
    }
    return DSD_SYNC_NONE;
}

/* Whether the NXDN matcher is reading NXDN96 here: the 4800/4 profile, or a symbol capture with NXDN96 alone on. */
static int
frame_sync_nxdn96_window(const frame_sync_match_ctx* ctx) {
    const dsd_opts* opts = ctx->opts;
    if (opts->audio_in_type == AUDIO_IN_SYMBOL_BIN || opts->audio_in_type == AUDIO_IN_SYMBOL_FLT) {
        return opts->frame_nxdn96 == 1 && opts->frame_nxdn48 != 1;
    }
    return opts->frame_nxdn96 == 1 && ctx->state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
}

static int frame_sync_nxdn96_fsw_bit_errors(const frame_sync_match_ctx* ctx, int synctype);

/* Whether a hit sits one frame (DSD_FRAME_SYNC_NXDN_FRAME_SYMBOLS times @p frames) from @p since, within the timing
 * tolerance. */
static int
frame_sync_nxdn96_frames_apart(uint32_t since, uint32_t frames) {
    const uint32_t at = frames * DSD_FRAME_SYNC_NXDN_FRAME_SYMBOLS;
    return since + DSD_FRAME_SYNC_NXDN96_TIMING_TOLERANCE >= at && since <= at + DSD_FRAME_SYNC_NXDN96_TIMING_TOLERANCE;
}

/**
 * @brief Whether an NXDN96 frame sync word hit counts, by the receiver rules of NXDN TS 1-A 5.3.
 *
 * The word is ten symbols in five variants per polarity, sliced on sign, so an arbitrary window matches about one time
 * in a hundred, and two hits at any distance were what receiver noise offered: the noise_floor fixture opened 20 NXDN96
 * frames in 10 s under -fn. An NXDN frame is 384 bits, 192 symbols at 9600 bps (TS 1-A 4.4: a frame per 40 ms), every
 * one opening with the FSW, so a transmission's FSWs repeat a frame apart. The receiver rules (5.3.1, 5.3.2, Table
 * 5.9-3) are what a hit has to meet:
 *
 * - acquisition: an FSW of the same polarity one frame before, within the timing tolerance (N1 = N5 = 2);
 * - once a hit counts, the lock it sets accepts the FSWs that follow at whole frames from it, the timing tolerance
 *   either way, for up to N7 = 5 missed in a row.
 *
 * Every hit is remembered (dsd_sync_hit_history): before a lock the payload is read too and matches the word several
 * times a frame, and none of those may hide the FSW a frame back.
 *
 * N6 -- one FSW counts alone behind the preamble or the RCCH post field, which the specification allows ("can") -- is
 * not used. Acquiring on the FSW right after a preamble left a weak call's slicer timing and thresholds in a state that
 * read one FSW symbol wrong on every frame and failed every SACCH for the rest of the call: on nxdn96 with complex
 * Gaussian noise at 6-8 dB (wideband), 9 of 48 calls fell under 30 RAN frames of 36 with it and none without it, which
 * also decodes no fewer than the matcher before these rules did. What it bought is the first frame of a clean call.
 */
static int
frame_sync_nxdn96_accepts(const frame_sync_match_ctx* ctx, int synctype) {
    /* A tune another thread made since: the lock and the hits before it are the carrier left's. */
    if (dsd_frame_sync_off_thread_tune_pending()) {
        (void)dsd_frame_sync_apply_off_thread_tunes(ctx->opts, ctx->state);
    }
    dsd_nxdn96_sync* sync = &ctx->state->nxdn96_sync;
    const uint32_t now = (uint32_t)ctx->state->symbolcnt;
    const uint8_t kind = (uint8_t)synctype;
    /* What acquisition counts is the FSW the specification detects: its 20 bits within two bit errors (Table 5.9-3).
     * The window here is sliced on sign, ten bits that one arbitrary window in a hundred matches; read on four levels
     * the same window matches about one in five thousand. A hit that passes is remembered as such. */
    const uint8_t clear_kind = (uint8_t)(kind | DSD_FRAME_SYNC_NXDN96_CLEAR_HIT);
    const int clear = frame_sync_nxdn96_fsw_bit_errors(ctx, synctype) <= 2;
    int accepts = 0;
    if (sync->lock_type == kind) {
        /* The next frame's FSW is held to the sign match; one after missed frames, which noise is as likely to
         * supply as the transmission, to the two-bit allowance N7 states as well. */
        const uint32_t since = now - sync->lock_symbolcnt;
        for (uint32_t k = 1U; k <= DSD_FRAME_SYNC_NXDN96_FLYWHEEL_FRAMES && !accepts; k++) {
            accepts = frame_sync_nxdn96_frames_apart(since, k) && (k == 1U || clear);
        }
    }
    for (uint32_t d = 0U; d <= 2U * DSD_FRAME_SYNC_NXDN96_TIMING_TOLERANCE && clear && !accepts; d++) {
        const uint32_t back = DSD_FRAME_SYNC_NXDN_FRAME_SYMBOLS - DSD_FRAME_SYNC_NXDN96_TIMING_TOLERANCE + d;
        accepts = frame_sync_hit_history_holds(&sync->hits, now - back, clear_kind);
    }
    frame_sync_hit_history_note(&sync->hits, now, clear ? clear_kind : kind);
    if (accepts) {
        /* The lock moves only once this frame's LICH holds (dsd_nxdn96_sync_note_lich()). */
        sync->pending_symbolcnt = now;
        sync->pending_type = kind;
    }
    return accepts;
}

/* The slicer from the FSW just accepted, at its own levels: the word was sent as the FSW whichever variant matched its
   signs. The word was read on the hunt's grid: when its raw-history measurement moved the grid, the frame sets the
   slicer again from its LICH, read on the moved grid (nxdn_settle_fsw_anchor(), issue #1055). */
static void
frame_sync_warm_start_nxdn(const dsd_opts* opts, dsd_state* state, int synctype) {
    const char* fsw = synctype == DSD_SYNC_NXDN_POS ? NXDN_FSW_DIBITS : INV_NXDN_FSW_DIBITS;
    (void)dsd_sync_warm_start_thresholds_from_dibits(opts, state, fsw, 10);
}

/* An NXDN48 sign hit of @p synctype at the window's end: whether the hit before it, of its polarity, was one frame
 * (DSD_FRAME_SYNC_NXDN_FRAME_SYMBOLS, within DSD_FRAME_SYNC_NXDN96_TIMING_TOLERANCE) before it, as a transmission's
 * frame sync words are, is what an accept on it says about the frame (dsd_state::nxdn48_accept_corroborated). */
static void
frame_sync_nxdn48_note_hit(dsd_state* state, int synctype) {
    const uint32_t since = (uint32_t)state->symbolcnt - state->nxdn48_hit_symbol;
    const uint32_t frame = (uint32_t)DSD_FRAME_SYNC_NXDN_FRAME_SYMBOLS;
    const uint32_t slip = (uint32_t)DSD_FRAME_SYNC_NXDN96_TIMING_TOLERANCE;
    state->nxdn48_accept_corroborated =
        (uint8_t)(state->nxdn48_hit_type == synctype && since + slip >= frame && since <= frame + slip);
    state->nxdn48_hit_symbol = (uint32_t)state->symbolcnt;
    state->nxdn48_hit_type = synctype;
}

static int
frame_sync_try_nxdn(frame_sync_match_ctx* ctx) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (!frame_sync_nxdn_enabled(ctx) || !frame_sync_match_window_ready(ctx, 10)) {
        return DSD_SYNC_NONE;
    }

    const int synctype = frame_sync_nxdn_sync_type(ctx->synctest10);
    if (synctype == DSD_SYNC_NONE) {
        return DSD_SYNC_NONE;
    }

    state->max = ((state->max) + ctx->lmax) / 2;
    state->min = ((state->min) + ctx->lmin) / 2;

    /* 4800/4 is the one profile where this matcher cannot simply stand down inside the frame it
     * is intruding on. The blend above is the wideband level estimate the other protocols there
     * lean on -- withdraw it for the span and the CQPSK voice capture stops decoding its HDU
     * altogether -- so what the span withholds is the sync, not the levels. Refusing here rather
     * than at the profile gate keeps the estimate flowing while denying the accept everything it
     * costs P25p1: the symbols the handler would read, a slicer warm-started from P25 payload,
     * and the lastsynctype that keeps use_symbol()'s C4FM threshold tracker engaged between one
     * P25p1 sync and the next (#388). The offset is left alone for the same reason -- inside this
     * span it belongs to the frame P25p1 opened.
     *
     * The second span withholds it for a transmission proved on 2400/4 that the hunt has since
     * stepped off, which this matcher would otherwise read at twice its rate and accept as
     * NXDN96 (#445). The profile term above is what keeps that guard off the NXDN48 arm on
     * 2400/4: the transmission it protects is the one it must never mute. */
    if (frame_sync_match_profile_active(ctx, DSD_FRAME_SYNC_SPS_PROFILE_4800_4)
        && (dsd_frame_sync_suppress_4800_4_for_p25p1_frame(opts, state)
            || dsd_frame_sync_suppress_4800_4_for_2400_4_transmission(opts, state))) {
        return DSD_SYNC_NONE;
    }

    state->offset = ctx->synctest_pos;
    /* NXDN48 on 2400/4 keeps two hits at any distance; NXDN96 follows the receiver rules
     * (frame_sync_nxdn96_accepts()). */
    const int nxdn96 = frame_sync_nxdn96_window(ctx);
    const int accepts = nxdn96 ? frame_sync_nxdn96_accepts(ctx, synctype) : state->lastsynctype == synctype;
    if (!nxdn96) {
        frame_sync_nxdn48_note_hit(state, synctype);
    }
    /* An NXDN96 accept does not need lastsynctype to match, so it sets it: the frame's notices and
     * nxdn_finalize_sync_reject() read the protocol from it, and a payload hit or a reset may have left another. */
    state->lastsynctype = synctype;
    if (accepts) {
        /* No sync clock here: a ten-symbol word and a one-parity-bit LICH are what receiver noise clears (#398), so the
           clock a -Y scan holds on and the trunking state machines read waits for a frame the transmission's CRCs
           confirmed (nxdn_mark_carrier_sync_active()). */
        frame_sync_warm_start_nxdn(opts, state, synctype);
        return synctype;
    }
    return DSD_SYNC_NONE;
}

#ifdef PVCONVENTIONAL
static void
frame_sync_pvconv_decode_addrs(const frame_sync_match_ctx* ctx, char one_symbol, uint8_t* tx_addr, uint8_t* rx_addr) {
    *tx_addr = 0;
    *rx_addr = 0;
    for (int bit = 0; bit < 8; bit++) {
        *tx_addr = (uint8_t)(*tx_addr << 1);
        *rx_addr = (uint8_t)(*rx_addr << 1);
        if (ctx->synctest16[bit] == one_symbol) {
            *tx_addr = (uint8_t)(*tx_addr + 1);
        }
        if (ctx->synctest16[8 + bit] == one_symbol) {
            *rx_addr = (uint8_t)(*rx_addr + 1);
        }
    }
}

static int
frame_sync_try_provoice_conventional(frame_sync_match_ctx* ctx) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (!frame_sync_provoice_enabled(ctx) || !frame_sync_match_window_ready(ctx, 32)) {
        return DSD_SYNC_NONE;
    }

    if (strncmp(ctx->synctest32, INV_PROVOICE_CONV_SHORT, 16) == 0) {
        if (state->lastsynctype == DSD_SYNC_PROVOICE_NEG) {
            frame_sync_set_basic_lock(ctx);
            DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "ProVoice ");
            uint8_t pvc_txa = 0;
            uint8_t pvc_rxa = 0;
            frame_sync_pvconv_decode_addrs(ctx, '1', &pvc_txa, &pvc_rxa);
            printFrameSync(opts, state, "-PV_C ", ctx->synctest_pos + 1, ctx->modulation);
            DSD_FPRINTF(stderr, "TX: %d ", pvc_txa);
            DSD_FPRINTF(stderr, "RX: %d ", pvc_rxa);
            if (pvc_txa == 172) {
                DSD_FPRINTF(stderr, "ALL CALL ");
            }
            state->lastsynctype = DSD_SYNC_PROVOICE_NEG;
            dsd_sync_warm_start_thresholds_outer_only(opts, state, 16);
            return DSD_SYNC_PROVOICE_NEG;
        }
        state->lastsynctype = DSD_SYNC_PROVOICE_NEG;
        return DSD_SYNC_NONE;
    }

    if (strncmp(ctx->synctest32, PROVOICE_CONV_SHORT, 16) == 0) {
        if (state->lastsynctype == DSD_SYNC_PROVOICE_POS) {
            frame_sync_set_basic_lock(ctx);
            DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "ProVoice ");
            uint8_t pvc_txa = 0;
            uint8_t pvc_rxa = 0;
            frame_sync_pvconv_decode_addrs(ctx, '3', &pvc_txa, &pvc_rxa);
            printFrameSync(opts, state, "+PV_C ", ctx->synctest_pos + 1, ctx->modulation);
            DSD_FPRINTF(stderr, "TX: %d ", pvc_txa);
            DSD_FPRINTF(stderr, "RX: %d ", pvc_rxa);
            if (pvc_txa == 172) {
                DSD_FPRINTF(stderr, "ALL CALL ");
            }
            state->lastsynctype = DSD_SYNC_PROVOICE_POS;
            dsd_sync_warm_start_thresholds_outer_only(opts, state, 16);
            return DSD_SYNC_PROVOICE_POS;
        }
        state->lastsynctype = DSD_SYNC_PROVOICE_POS;
    }

    return DSD_SYNC_NONE;
}
#else
static int
frame_sync_try_provoice_conventional(frame_sync_match_ctx* ctx) {
    UNUSED(ctx);
    return DSD_SYNC_NONE;
}
#endif

/* Each protocol's matcher, in the order the hunt tries them, with the fewest symbols any frame it matches reads back
   from the symbol its sync ends on: the window its matcher reads (the sync word, which also warms the slicer up) and
   what its decoder takes from the hunt's history or a rolling buffer before the sync. After a carrier boundary or a
   trunk-scan target switch (dsd_state_carrier_settling()) a matcher is not tried until that much is the new carrier's,
   and one whose bursts read back further asks again for the burst it matched, before acting on it
   (frame_sync_burst_settling()): an X2-TDMA data burst 90 dibits back from dibit_buf_p and a voice burst 144, a TETRA
   control uplink burst 57, a synchronisation burst 79 and a normal burst its block 1, AACH half and training (126 on
   the downlink), an EDACS sync 48 against ProVoice's 32. DMR reads 90 for every burst (the 66 before its sync and the
   sync, from dmr_payload_p); the other protocols read their frames forward from the sync. A frame whose sync the hunt
   found after the change but which began on the carrier left would decode, and note identity, from the carrier left's
   dibits, past every decoder's own carrier check, which starts at dispatch; one that reads nothing before its sync is
   taken at once. */
typedef int (*frame_sync_try_fn)(frame_sync_match_ctx* ctx);
typedef int (*frame_sync_enabled_fn)(const frame_sync_match_ctx* ctx);

/* How a matcher reads its exact words off the window: as received; under the identity and the rotated CQPSK maps
   (frame_sync_find_rotated_p25_cqpsk_map()); or under the four quarter-turn derotations (tetra_training_derotation()). */
typedef enum {
    FRAME_SYNC_WORDS_PLAIN = 0,
    FRAME_SYNC_WORDS_P25_MAPS = 1,
    FRAME_SYNC_WORDS_TETRA_ROTATIONS = 2,
} frame_sync_words_reading;

static const struct {
    frame_sync_try_fn try_match;
    uint64_t lookback;
} k_frame_sync_tries[] = {
    {frame_sync_try_p25p1, 24U}, {frame_sync_try_x2tdma, 24U}, {frame_sync_try_ysf, 20U},
    {frame_sync_try_m17, 8U},    {frame_sync_try_p25p2, 20U},  {frame_sync_try_dpmr, 12U},
    {frame_sync_try_tetra, 57U}, {frame_sync_try_dmr, 90U},    {frame_sync_try_provoice, 32U},
    {frame_sync_try_dstar, 24U}, {frame_sync_try_nxdn, 10U},   {frame_sync_try_provoice_conventional, 32U},
};

/* Each matcher's exact sync words, every one it may accept whichever polarity or variant its options pick (a '.' is a
   symbol it does not read). M17's are within a symbol, the rest exact. */
static const char* const k_frame_sync_p25p1_words[] = {
    P25P1_SYNC,
    INV_P25P1_SYNC,
    NULL,
};
static const char* const k_frame_sync_x2tdma_words[] = {
    X2TDMA_BS_DATA_SYNC, X2TDMA_MS_DATA_SYNC, X2TDMA_BS_VOICE_SYNC, X2TDMA_MS_VOICE_SYNC, NULL,
};
static const char* const k_frame_sync_ysf_words[] = {
    FUSION_SYNC,
    INV_FUSION_SYNC,
    NULL,
};
static const char* const k_frame_sync_m17_words[] = {
    M17_PRE, M17_PIV, M17_LSF, M17_STR, M17_PKT, M17_BRT, M17_EOT, M17_EOT_INV, NULL,
};
static const char* const k_frame_sync_p25p2_words[] = {
    P25P2_SYNC,
    INV_P25P2_SYNC,
    NULL,
};
static const char* const k_frame_sync_dpmr_words[] = {
    DPMR_FRAME_SYNC_2,
    INV_DPMR_FRAME_SYNC_2,
    DPMR_FRAME_SYNC_1,
    INV_DPMR_FRAME_SYNC_1,
    DPMR_FRAME_SYNC_3,
    INV_DPMR_FRAME_SYNC_3,
    NULL,
};
static const char* const k_frame_sync_tetra_words[] = {
    TETRA_NDB_NTS_SYNC,
    INV_TETRA_NDB_NTS_SYNC,
    TETRA_SB_SSB_SYNC,
    INV_TETRA_SB_SSB_SYNC,
    TETRA_CB_SYNC,
    INV_TETRA_CB_SYNC,
    NULL,
};
static const char* const k_frame_sync_dmr_words[] = {
    DMR_MS_DATA_SYNC,
    DMR_MS_VOICE_SYNC,
    DMR_BS_DATA_SYNC,
    DMR_DIRECT_MODE_TS1_DATA_SYNC,
    DMR_DIRECT_MODE_TS2_DATA_SYNC,
    DMR_BS_VOICE_SYNC,
    DMR_DIRECT_MODE_TS1_VOICE_SYNC,
    DMR_DIRECT_MODE_TS2_VOICE_SYNC,
    DMR_MS_RC_SYNC,
    DMR_MS_RC_SYNC_INV,
    NULL,
};
static const char* const k_frame_sync_provoice_words[] = {
    PROVOICE_SYNC, PROVOICE_EA_SYNC, INV_PROVOICE_SYNC, INV_PROVOICE_EA_SYNC, EDACS_SYNC, INV_EDACS_SYNC, NULL,
};
static const char* const k_frame_sync_dstar_words[] = {
    DSTAR_SYNC, INV_DSTAR_SYNC, DSTAR_HD, INV_DSTAR_HD, NULL,
};
static const char* const k_frame_sync_provoice_conventional_words[] = {
    PROVOICE_CONV_SHORT "................",
    INV_PROVOICE_CONV_SHORT "................",
    NULL,
};

/* What each matcher in k_frame_sync_tries takes, for the tolerant P25 tries (frame_sync_window_ends_in_exact_head()):
   its enable predicate (the one its gate calls), its exact words and how it reads them. FRAME_SYNC_P25_ANCHOR fails
   for a matcher in the try table without a declaration here. */
static const struct {
    frame_sync_try_fn try_match;
    frame_sync_enabled_fn enabled;
    const char* const* words;
    frame_sync_words_reading reading;
} k_frame_sync_exact_words[] = {
    {frame_sync_try_p25p1, frame_sync_p25p1_enabled, k_frame_sync_p25p1_words, FRAME_SYNC_WORDS_P25_MAPS},
    {frame_sync_try_x2tdma, frame_sync_x2tdma_enabled, k_frame_sync_x2tdma_words, FRAME_SYNC_WORDS_PLAIN},
    {frame_sync_try_ysf, frame_sync_ysf_enabled, k_frame_sync_ysf_words, FRAME_SYNC_WORDS_PLAIN},
    {frame_sync_try_m17, frame_sync_m17_enabled, k_frame_sync_m17_words, FRAME_SYNC_WORDS_PLAIN},
    {frame_sync_try_p25p2, frame_sync_p25p2_enabled, k_frame_sync_p25p2_words, FRAME_SYNC_WORDS_P25_MAPS},
    {frame_sync_try_dpmr, frame_sync_dpmr_enabled, k_frame_sync_dpmr_words, FRAME_SYNC_WORDS_PLAIN},
    {frame_sync_try_tetra, frame_sync_tetra_enabled, k_frame_sync_tetra_words, FRAME_SYNC_WORDS_TETRA_ROTATIONS},
    {frame_sync_try_dmr, frame_sync_dmr_enabled, k_frame_sync_dmr_words, FRAME_SYNC_WORDS_PLAIN},
    {frame_sync_try_provoice, frame_sync_provoice_enabled, k_frame_sync_provoice_words, FRAME_SYNC_WORDS_PLAIN},
    {frame_sync_try_dstar, frame_sync_dstar_enabled, k_frame_sync_dstar_words, FRAME_SYNC_WORDS_PLAIN},
    {frame_sync_try_nxdn, frame_sync_nxdn_enabled, k_frame_sync_nxdn_words, FRAME_SYNC_WORDS_PLAIN},
    {
        frame_sync_try_provoice_conventional,
        frame_sync_provoice_enabled,
        k_frame_sync_provoice_conventional_words,
        FRAME_SYNC_WORDS_PLAIN,
    },
};

/* The declaration of try-table matcher @p index in k_frame_sync_exact_words, or -1 for none. */
static int
frame_sync_exact_words_of(size_t index) {
    if (index >= sizeof(k_frame_sync_tries) / sizeof(k_frame_sync_tries[0])) {
        return -1;
    }
    for (size_t d = 0U; d < sizeof(k_frame_sync_exact_words) / sizeof(k_frame_sync_exact_words[0]); d++) {
        if (k_frame_sync_exact_words[d].try_match == k_frame_sync_tries[index].try_match) {
            return (int)d;
        }
    }
    return -1;
}

/* @p raw, a window dibit '0'..'3', as @p reading's @p variant reads it. */
static int
frame_sync_read_word_dibit(char raw, frame_sync_words_reading reading, int variant) {
    static const uint8_t maps[] = {
        DSD_P25_CQPSK_DIBIT_MAP_IDENTITY,
        DSD_P25_CQPSK_DIBIT_MAP_X2400,
        DSD_P25_CQPSK_DIBIT_MAP_N1200,
        DSD_P25_CQPSK_DIBIT_MAP_P1200,
    };
    switch (reading) {
        case FRAME_SYNC_WORDS_P25_MAPS: return dsd_p25_cqpsk_correct_dibit(maps[variant], (uint8_t)(raw - '0'));
        case FRAME_SYNC_WORDS_TETRA_ROTATIONS: return tetra_dibit_derotate((unsigned char)raw, variant);
        default: return raw - '0';
    }
}

/* Whether the last @p head of the @p dibits dibits of @p window, read as @p reading's @p variant reads them, are the
   first @p head of @p word. */
static int
frame_sync_window_tail_is_head(const char* window, int dibits, const char* word, int head,
                               frame_sync_words_reading reading, int variant) {
    for (int i = 0; i < head; i++) {
        const char c = window[dibits - head + i];
        if (word[i] != '.' && frame_sync_read_word_dibit(c, reading, variant) != word[i] - '0') {
            return 0;
        }
    }
    return 1;
}

/* Whether @p window (@p dibits dibits, '0'..'3', the latest last) ends in the head of an exact sync word a matcher that
   runs here takes when its word starts 1 to @p span symbols after the window's first: a tolerant P25 word at the expected
   position must not be that head, or accepting it would consume the exact word. Every try-table matcher, by its
   declaration in k_frame_sync_exact_words, under its own enable predicate. A word no longer than the window covers every such
   start; none that runs where a tolerant word is scored is longer. */
static int
frame_sync_window_ends_in_exact_head(const frame_sync_match_ctx* ctx, const char* window, int dibits, int span) {
    if (memchr(window, '\0', (size_t)dibits) != NULL) {
        return 0;
    }
    for (size_t t = 0U; t < sizeof(k_frame_sync_tries) / sizeof(k_frame_sync_tries[0]); t++) {
        const int d = frame_sync_exact_words_of(t);
        if (d < 0 || !k_frame_sync_exact_words[d].enabled(ctx)) {
            continue;
        }
        const frame_sync_words_reading reading = k_frame_sync_exact_words[d].reading;
        const int variants = reading == FRAME_SYNC_WORDS_PLAIN ? 1 : 4;
        for (const char* const* word = k_frame_sync_exact_words[d].words; *word != NULL; word++) {
            const int length = (int)strlen(*word);
            for (int head = dibits - span > 1 ? dibits - span : 1; head < dibits && head < length; head++) {
                for (int v = 0; v < variants; v++) {
                    if (frame_sync_window_tail_is_head(window, dibits, *word, head, reading, v)) {
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

#ifdef DSD_NEO_TEST_HOOKS
size_t
dsd_frame_sync_test_try_count(void) {
    return sizeof(k_frame_sync_tries) / sizeof(k_frame_sync_tries[0]);
}

const char* const*
dsd_frame_sync_test_try_words(size_t index, int* out_has_enabled, int* out_reading) {
    const int d = frame_sync_exact_words_of(index);
    if (d < 0) {
        return NULL;
    }
    if (out_has_enabled != NULL) {
        *out_has_enabled = k_frame_sync_exact_words[d].enabled != NULL;
    }
    if (out_reading != NULL) {
        *out_reading = (int)k_frame_sync_exact_words[d].reading;
    }
    return k_frame_sync_exact_words[d].words;
}

int
dsd_frame_sync_test_try_enabled(dsd_opts* opts, dsd_state* state, size_t index) {
    const int d = frame_sync_exact_words_of(index);
    if (d < 0 || k_frame_sync_exact_words[d].enabled == NULL) {
        return 0;
    }
    const frame_sync_match_ctx ctx = {.opts = opts, .state = state};
    return k_frame_sync_exact_words[d].enabled(&ctx);
}
#endif

/* The window the D-STAR decoder expects its next resynchronization word in (frame_sync_try_expected_dstar(), after
   frame_sync_runtime_ctx). */
static int frame_sync_try_expected_dstar(frame_sync_match_ctx* ctx);

/* Whether a matcher other than @p own runs at this position (each by its enable predicate): a window a protocol's
   tolerance takes must be no other protocol's to read. */
static int
frame_sync_other_matcher_enabled(const frame_sync_match_ctx* ctx, frame_sync_try_fn own) {
    for (size_t d = 0U; d < sizeof(k_frame_sync_exact_words) / sizeof(k_frame_sync_exact_words[0]); d++) {
        if (k_frame_sync_exact_words[d].try_match != own && k_frame_sync_exact_words[d].enabled(ctx)) {
            return 1;
        }
    }
    return 0;
}

static int
frame_sync_try_protocol_matches_inner(frame_sync_match_ctx* ctx) {
    for (size_t i = 0U; i < sizeof(k_frame_sync_tries) / sizeof(k_frame_sync_tries[0]); i++) {
        if (dsd_state_carrier_settling(ctx->state, k_frame_sync_tries[i].lookback)) {
            continue;
        }
        const int sync_type = k_frame_sync_tries[i].try_match(ctx);
        if (sync_type != DSD_SYNC_NONE) {
            frame_sync_p25p1_anchor_note_accept(ctx->state, sync_type);
            frame_sync_p25p2_anchor_note_accept(ctx->state, sync_type);
            /* Another protocol took the hunt: the P25 proof is not its own, also where the accept moved neither the
               modulation nor the profile (X2-TDMA on a P25 control channel's 4800/4 CQPSK chain under -fa -mq). A P25
               sync keeps it: on the CQPSK chain Phase 1 and Phase 2 run on profiles of their own, and the step between
               them withdraws it (frame_sync_apply_sps_hunt_profile()). */
            if (!DSD_SYNC_IS_P25(sync_type)) {
                dsd_rtl_stream_metrics_hook_forget_p25_proof();
            }
            return sync_type;
        }
    }
    return DSD_SYNC_NONE;
}

/* The P25 words taken within a tolerance, in their order: the Phase 1 anchor's, the C4FM hunt-wide one, and (on the RTL
   path) the Phase 2 anchor's. */
static int
frame_sync_try_tolerant_p25(frame_sync_match_ctx* ctx) {
    int tolerant = frame_sync_try_tolerant_p25p1(ctx);
    if (tolerant == DSD_SYNC_NONE) {
        tolerant = frame_sync_try_acquisition_p25p1(ctx);
    }
#ifdef USE_RADIO
    if (tolerant == DSD_SYNC_NONE) {
        tolerant = frame_sync_try_tolerant_p25p2(ctx);
    }
#endif
    return tolerant;
}

/* Every accept the sync hunt makes passes through here, which is where the symbol-timing
 * diagnostic measures the phase the grid settled on. The template is the trailing
 * DSD_SYMBOL_TIMING_TEMPLATE_SYMS decided dibits rather than the matched sync word: those
 * are inside the sync word whatever matched -- no protocol's word is shorter -- so no
 * per-protocol window table has to be kept in step with the matchers above.
 *
 * In-frame resyncs a protocol handler does privately do not come through here, and neither are a dPMR header or end
 * frame measured: they are accepted on their frame's last symbol (src/dsp/frame_sync_dpmr.c), 132 or 36 symbols after
 * the word, so the trailing dibits are payload, no template. */
static int
frame_sync_try_protocol_matches_any(frame_sync_match_ctx* ctx) {
    const int sync_type = frame_sync_try_protocol_matches_inner(ctx);
    const int accepted_after_frame = sync_type == DSD_SYNC_DPMR_FS1_POS || sync_type == DSD_SYNC_DPMR_FS1_NEG
                                     || sync_type == DSD_SYNC_DPMR_FS3_POS || sync_type == DSD_SYNC_DPMR_FS3_NEG;
    if (sync_type != DSD_SYNC_NONE && !accepted_after_frame
        && frame_sync_match_window_ready(ctx, DSD_SYMBOL_TIMING_TEMPLATE_SYMS)) {
        dsd_symbol_timing_report_sync(ctx->state, sync_type, ctx->synctest8);
    }
    /* The P25 anchors' words are tried last, once no matcher of any protocol matched exactly: an exact word never loses
       to a tolerant one. The two anchors score on different profiles (4800/4 and 6000/4), so at most one is live here.
       A word with symbols off is no timing reference, so the symbol-timing diagnostic does not measure it. The P25p1
       anchor, and after it the C4FM hunt-wide try, score on the C4FM chain whatever the input (live radio, I/Q replay,
       discriminator PCM, symbol captures) and in every build; the CQPSK chain and the P25p2 anchor are the RTL path's. */
    if (sync_type == DSD_SYNC_NONE) {
        int tolerant = frame_sync_try_tolerant_p25(ctx);
        if (tolerant == DSD_SYNC_NONE && frame_sync_ysf_near_miss(ctx)) {
            tolerant = frame_sync_try_tolerant_ysf(ctx);
        }
        /* The window a D-STAR decoder expects its next resynchronization word in (issue #1124): one integer test a
           symbol while none is due. */
        if (tolerant == DSD_SYNC_NONE && ctx->dstar_due) {
            tolerant = frame_sync_try_expected_dstar(ctx);
        }
        if (tolerant != DSD_SYNC_NONE) {
            frame_sync_p25p1_anchor_note_accept(ctx->state, tolerant);
            frame_sync_p25p2_anchor_note_accept(ctx->state, tolerant);
        }
        return tolerant;
    }
    return sync_type;
}

static int
frame_sync_try_protocol_matches(frame_sync_match_ctx* ctx) {
    const int sync_type = frame_sync_try_protocol_matches_any(ctx);
    if (sync_type != DSD_SYNC_NONE) {
        /* Whatever was taken, the M17 marker words in the reading are not a marker the hunt goes on reading. */
        ctx->state->m17_eot_pending = 0U;
    }
    return sync_type;
}

static time_t g_p25_trunk_tick_last_tick = 0;
static time_t g_p25_trunk_tick_last_p25_seen = 0;

int
frame_sync_maybe_tick_p25_trunk_sm(dsd_opts* opts, dsd_state* state, time_t now) {
    if (now == g_p25_trunk_tick_last_tick) {
        return 0;
    }

    int p25_by_sync = DSD_SYNC_IS_P25(state->lastsynctype) ? 1 : 0;
    if (p25_by_sync) {
        g_p25_trunk_tick_last_p25_seen = now;
    }
    int p25_recent = (g_p25_trunk_tick_last_p25_seen != 0 && (now - g_p25_trunk_tick_last_p25_seen) <= 3) ? 1 : 0;
    int p25_active = p25_by_sync || p25_recent || (state->p25_p2_active_slot != -1);
    const int ticks = opts->trunk_enable == 1 && p25_active;
    if (ticks) {
        dsd_frame_sync_hook_p25_sm_try_tick(opts, state);
    }
    g_p25_trunk_tick_last_tick = now;
    return ticks;
}

#ifdef DSD_NEO_TEST_HOOKS
void
dsd_frame_sync_test_reset_p25_trunk_tick_state(void) {
    g_p25_trunk_tick_last_tick = 0;
    g_p25_trunk_tick_last_p25_seen = 0;
}

#endif

/* The modulation the decoder runs on the hunt profile it is on now: the -m lock's, or without a lock the one it has,
   except where DSD_NEO_CQPSK holds it to the stream's chain (frame_sync_held_chain()). GFSK stays: it reads the same
   discriminator C4FM does, and the DMR matchers of a mixed set put a -mg decoder back on it at every burst. */
static int
frame_sync_modulation_in_force(const dsd_opts* opts, const dsd_state* state) {
    const int own = !opts->mod_cli_lock ? state->rf_mod : (opts->mod_qpsk ? 1 : (opts->mod_gfsk ? 2 : 0));
    if (own == 2 || !frame_sync_hold_applies(opts, state, state->sps_hunt_idx)) {
        return own;
    }
    if (frame_sync_chain_unsettled()) {
        return state->rf_mod;
    }
    const int held = frame_sync_held_chain(opts, state, state->sps_hunt_idx);
    return held >= 0 ? held : own;
}

static inline void
frame_sync_apply_cli_mod_lock(const dsd_opts* opts, dsd_state* state) {
    if (!opts->mod_cli_lock) {
        /* A Phase 2 grant on the same carrier names CQPSK without a tune. The filter stays the landing's. */
        frame_sync_move_rf_mod(state, frame_sync_modulation_in_force(opts, state));
    }
    if (opts->mod_cli_lock) {
        /* A lock applied live (a config's demod, the modulation chip, a scan row's modulation) owns the demodulator
           from here: a CQPSK probe or a chain comparison still in flight ends, so neither the trial's handback nor a
           pass switches the chain against it. A chain step, under the tick guard. */
        if (state->p25_p1_mod_probe_active || state->p25_p1_mod_compare.phase != 0) {
            int taken = 0;
            (void)frame_sync_p25p1_chain_step_begin(opts, state, &taken);
            frame_sync_p25p1_mod_compare_abort(opts, state, 1, 0);
            state->p25_p1_mod_probe_active = 0;
            frame_sync_p25p1_chain_step_end(taken);
        }
        /* The front end goes with the decoder: a lock that moves the modulation moves the demodulator profile too
           (a notice reconciled, or a step, before the lock may have left the other chain on the front end). */
        const int forced = frame_sync_modulation_in_force(opts, state);
#ifdef USE_RADIO
        const int moved = state->rf_mod != forced;
#endif
        frame_sync_move_rf_mod(state, forced);
#ifdef USE_RADIO
        if (moved) {
            rtl_maybe_apply_active_demod_profile(opts, state);
        }
#endif
    }
}

static int
frame_sync_select_t_max(const dsd_opts* opts, const dsd_state* state) {
    switch (state->sps_hunt_idx) {
        /* The TETRA synchronisation burst's 19-dibit training sequence is the longest TETRA sync word. */
        case DSD_FRAME_SYNC_SPS_PROFILE_18000_4: return 19;
        case DSD_FRAME_SYNC_SPS_PROFILE_2400_4: return 12;
        case DSD_FRAME_SYNC_SPS_PROFILE_6000_4:
            if (state->rf_mod == 1 && opts->frame_p25p2 == 1) {
                return 19;
            }
            return 24;
        case DSD_FRAME_SYNC_SPS_PROFILE_4800_4:
            if (DSD_SYNC_IS_YSF(state->lastsynctype)) {
                return 20;
            }
            return 24;
        default: return 24;
    }
}

static inline void
frame_sync_update_symbol_ring(const dsd_opts* opts, dsd_state* state, float symbol, float* lbuf, int* lidx,
                              int* level_count, int t_max) {
    lbuf[*lidx] = symbol;
    if (*level_count < t_max) {
        (*level_count)++;
    }
    state->sbuf[state->sidx] = symbol;
    if (*lidx == (t_max - 1)) {
        *lidx = 0;
    } else {
        (*lidx)++;
    }
    if (state->sidx == (opts->ssize - 1)) {
        state->sidx = 0;
    } else {
        state->sidx++;
    }
}

#ifdef USE_RADIO
static int
frame_sync_should_bypass_c4fm_qpsk_snr_bias(const dsd_opts* opts, const dsd_state* state, int want_mod) {
    return want_mod == 2 && frame_sync_profile_uses_gfsk_exclusively(opts, state->sps_hunt_idx);
}
#endif

static int
frame_sync_bias_want_mod_with_snr(const dsd_opts* opts, const dsd_state* state, int want_mod) {
#ifdef USE_RADIO
    if (frame_sync_should_bypass_c4fm_qpsk_snr_bias(opts, state, want_mod)) {
        return want_mod;
    }
    double snr_c = dsd_rtl_stream_metrics_hook_snr_c4fm_db();
    double snr_q = dsd_rtl_stream_metrics_hook_snr_cqpsk_db();
    if (snr_c <= -50.0) {
        snr_c = dsd_rtl_stream_metrics_hook_snr_c4fm_eye_db();
    }
    if (snr_q <= -50.0) {
        snr_q = dsd_rtl_stream_metrics_hook_snr_qpsk_const_db();
    }
    if (snr_c <= -50.0) {
        if (snr_q <= -50.0) {
            return want_mod;
        }
        if (state->rf_mod == 1) {
            return 1;
        }
        return want_mod;
    }
    if (snr_q <= -50.0) {
        return want_mod;
    }

    const double kQpskOffsetDb = 6.0;
    double normalized_delta = (snr_q - kQpskOffsetDb) - snr_c;
    int in_qpsk_dwell = frame_sync_in_qpsk_dwell(state);
    if (normalized_delta >= 2.0) {
        return 1;
    }
    if (normalized_delta <= -3.0 && !in_qpsk_dwell) {
        return 0;
    }
    if (state->rf_mod == 1) {
        return 1;
    }
#else
    UNUSED(opts);
    UNUSED(state);
#endif
    return want_mod;
}

static int
frame_sync_decay_recent_ham(atomic_int* ham_counter) {
    int ham = atomic_load(ham_counter);
    if (ham < 24) {
        ham++;
        atomic_store(ham_counter, ham);
    }
    return ham;
}

static int
frame_sync_ham_for_mod(int mod, int ham_c4fm, int ham_qpsk, int ham_gfsk) {
    if (mod == 1) {
        return ham_qpsk;
    }
    if (mod == 2) {
        return ham_gfsk;
    }
    return ham_c4fm;
}

static int
frame_sync_c4fm_ham_candidate_enabled(const dsd_opts* opts, const dsd_state* state) {
    return state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4 && opts->frame_p25p1 == 1;
}

static int
frame_sync_qpsk_ham_candidate_enabled(const dsd_opts* opts, const dsd_state* state) {
    return (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4 && opts->frame_p25p1 == 1)
           || (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4 && opts->frame_p25p2 == 1);
}

static int
frame_sync_gfsk_ham_candidate_enabled(const dsd_opts* opts, const dsd_state* state) {
    return (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4
            && (opts->frame_dmr == 1 || opts->frame_nxdn96 == 1))
           || (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_2400_4
               && (opts->frame_nxdn48 == 1 || opts->frame_dpmr == 1))
           || frame_sync_sps_profile_for_index(state->sps_hunt_idx)->levels == 2;
}

static int
frame_sync_override_want_mod_with_hamming(const dsd_opts* opts, const dsd_state* state, int want_mod) {
    int ham_c4fm = frame_sync_decay_recent_ham(&g_ham_c4fm_recent);
    int ham_qpsk = frame_sync_decay_recent_ham(&g_ham_qpsk_recent);
    int ham_gfsk = frame_sync_decay_recent_ham(&g_ham_gfsk_recent);

    int best_mod = want_mod;
    int best_ham = frame_sync_ham_for_mod(want_mod, ham_c4fm, ham_qpsk, ham_gfsk);
    if (frame_sync_c4fm_ham_candidate_enabled(opts, state) && ham_c4fm < best_ham) {
        best_ham = ham_c4fm;
        best_mod = 0;
    }
    if (frame_sync_qpsk_ham_candidate_enabled(opts, state) && ham_qpsk < best_ham) {
        best_ham = ham_qpsk;
        best_mod = 1;
    }
    if (frame_sync_gfsk_ham_candidate_enabled(opts, state) && ham_gfsk < best_ham) {
        best_ham = ham_gfsk;
        best_mod = 2;
    }

    if (best_ham <= 3) {
        return best_mod;
    }
    if (best_ham >= 24) {
        return want_mod;
    }
    int current_ham = frame_sync_ham_for_mod(want_mod, ham_c4fm, ham_qpsk, ham_gfsk);
    if (current_ham >= 24 || best_ham + 4 <= current_ham) {
        return best_mod;
    }
    return want_mod;
}

/**
 * @brief Keep the CQPSK chain while it is the one decoding P25p1 frames.
 *
 * Both inputs to the modulation vote are indirect: the SNR bias compares an estimate the
 * inactive chain cannot make honestly, and the sync-hamming candidates score patterns a strong
 * signal matches on more than one modulation. A P25p1 frame whose 63-bit NID BCH decoded is
 * direct evidence instead -- it says this demodulator is working right now -- so while such
 * frames keep arriving the guesses do not get to move off it.
 *
 * This matters because CQPSK is the side that cannot defend itself. C4FM is the profile
 * default and what every rotation falls back to, whereas entering GFSK costs a single vote, so
 * without a hold the chain is taken back within a few dozen symbols and an LSM control channel
 * never gets to keep the demodulator that decodes it. The hold lapses as soon as the frames
 * stop, so it can never strand a profile on a modulation that has gone quiet.
 */
static int
frame_sync_hold_validated_p25p1_modulation(const dsd_opts* opts, const dsd_state* state, int want_mod) {
    if (opts->frame_p25p1 != 1 || state->sps_hunt_idx != DSD_FRAME_SYNC_SPS_PROFILE_4800_4) {
        return want_mod;
    }
    /* A trial the votes can revoke before it has decoded a single frame is not a trial, so the
     * probe's own dwell is protected whichever chain it selected. */
    if (state->p25_p1_mod_probe_active && (state->rf_mod == 0 || state->rf_mod == 1)) {
        return state->rf_mod;
    }
    if (state->rf_mod != 1 || state->p25_p1_validated_rf_mod != 1) {
        return want_mod;
    }
    if ((uint32_t)(state->symbolcnt - state->p25_p1_validated_symbolcnt)
        >= DSD_FRAME_SYNC_P25P1_VALIDATED_HOLD_SYMBOLS) {
        return want_mod;
    }
    return 1;
}

static void
frame_sync_update_mod_votes(int want_mod) {
    if (want_mod == 1) {
        atomic_fetch_add(&g_vote_qpsk, 1);
        atomic_store(&g_vote_c4fm, 0);
        atomic_store(&g_vote_gfsk, 0);
    } else if (want_mod == 2) {
        atomic_fetch_add(&g_vote_gfsk, 1);
        atomic_store(&g_vote_qpsk, 0);
        atomic_store(&g_vote_c4fm, 0);
    } else {
        atomic_fetch_add(&g_vote_c4fm, 1);
        atomic_store(&g_vote_qpsk, 0);
        atomic_store(&g_vote_gfsk, 0);
    }
}

static int
frame_sync_decide_mod_switch(const dsd_state* state, int want_mod) {
    int req_c4_votes = (state->rf_mod == 1) ? (frame_sync_in_qpsk_dwell(state) ? 5 : 3) : 2;
    int vote_qpsk = atomic_load(&g_vote_qpsk);
    int vote_gfsk = atomic_load(&g_vote_gfsk);
    int vote_c4fm = atomic_load(&g_vote_c4fm);
    if (want_mod == 1 && vote_qpsk >= 2 && state->rf_mod != 1) {
        return 1;
    }
    if (want_mod == 2 && vote_gfsk >= 1 && state->rf_mod != 2) {
        return 2;
    }
    if (want_mod == 0 && vote_c4fm >= req_c4_votes && state->rf_mod != 0) {
        return 0;
    }
    return -1;
}

static void
frame_sync_apply_mod_switch(const dsd_opts* opts, dsd_state* state, int do_switch) {
    if (do_switch < 0) {
        return;
    }
    if (do_switch == 1) {
        qpsk_dwell_arm();
    } else if (state->rf_mod == 1) {
        qpsk_dwell_disarm();
    }
    frame_sync_move_rf_mod(state, do_switch);
#ifdef USE_RADIO
    rtl_maybe_apply_active_demod_profile(opts, state);
#else
    UNUSED(opts);
#endif
    atomic_store(&g_ham_c4fm_recent, 24);
    atomic_store(&g_ham_qpsk_recent, 24);
    atomic_store(&g_ham_gfsk_recent, 24);
}

void
frame_sync_maybe_auto_switch_modulation(const dsd_opts* opts, dsd_state* state, int t_max, int* lastt) {
    /* TETRA is pi/4-DQPSK only: there is no other modulation to vote for. */
    if (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_18000_4) {
        frame_sync_move_rf_mod(state, 1);
        return;
    }
    if (*lastt < t_max) {
        (*lastt)++;
    }
    if (*lastt < t_max) {
        return;
    }

    *lastt = 0;
    /* A lock has made the choice already. The analog family has no digital modulation to choose: its RTL front end
     * runs the monitor path, and a vote there (a carrier near 0 Hz votes CQPSK) would apply that modulation's demod
     * profile and replace monitor audio with symbols. */
    if (opts->mod_cli_lock || dsd_opts_is_analog_family(opts)) {
        return;
    }

    int want_mod = frame_sync_active_profile_modulation(opts, state);
    want_mod = frame_sync_bias_want_mod_with_snr(opts, state, want_mod);
    want_mod = frame_sync_override_want_mod_with_hamming(opts, state, want_mod);
    want_mod = frame_sync_hold_validated_p25p1_modulation(opts, state, want_mod);
    const int queued = frame_sync_cqpsk_queued(opts, state);
    if (frame_sync_held_chain(opts, state, state->sps_hunt_idx) == 0) {
        if (queued) {
            return;
        }
        want_mod = want_mod == 1 ? 0 : want_mod;
    }
    frame_sync_update_mod_votes(want_mod);
    frame_sync_apply_mod_switch(opts, state, frame_sync_decide_mod_switch(state, want_mod));
}

#ifdef DSD_NEO_TEST_HOOKS
void
dsd_frame_sync_test_set_recent_hamming(int ham_c4fm, int ham_qpsk, int ham_gfsk) {
    atomic_store(&g_ham_c4fm_recent, ham_c4fm);
    atomic_store(&g_ham_qpsk_recent, ham_qpsk);
    atomic_store(&g_ham_gfsk_recent, ham_gfsk);
}

void
dsd_frame_sync_test_apply_cli_mod_lock(const dsd_opts* opts, dsd_state* state) {
    frame_sync_apply_cli_mod_lock(opts, state);
}

int
dsd_frame_sync_test_qpsk_dwell_armed(void) {
    return dsd_atomic_u64_load_acquire(&g_qpsk_dwell_enter_ms) != 0U;
}

void
dsd_frame_sync_test_get_mod_votes(int* out_c4fm, int* out_qpsk, int* out_gfsk) {
    if (out_c4fm) {
        *out_c4fm = atomic_load(&g_vote_c4fm);
    }
    if (out_qpsk) {
        *out_qpsk = atomic_load(&g_vote_qpsk);
    }
    if (out_gfsk) {
        *out_gfsk = atomic_load(&g_vote_gfsk);
    }
}

#endif

static void
frame_sync_debug_symbol_stats(float symbol) {
#ifdef USE_RADIO
    const dsdneoRuntimeConfig* cfg_dbg = dsd_neo_get_config();
    if (!cfg_dbg) {
        dsd_neo_config_init();
        cfg_dbg = dsd_neo_get_config();
    }
    if (cfg_dbg && cfg_dbg->debug_sync_enable) {
        static int sym_count = 0;
        static int pos_count = 0, neg_count = 0;
        static float sym_min = 1e9f, sym_max = -1e9f, sym_sum = 0.0f;
        if (symbol < sym_min) {
            sym_min = symbol;
        }
        if (symbol > sym_max) {
            sym_max = symbol;
        }
        sym_sum += symbol;
        if (symbol > 0) {
            pos_count++;
        } else {
            neg_count++;
        }
        if (++sym_count >= 4800) {
            float dc = sym_sum / (float)sym_count;
            DSD_FPRINTF(stderr, "[SYNC] range:[%.1f,%.1f] dc:%.2f ratio(1:3)=%d:%d\n", sym_min, sym_max, dc, pos_count,
                        neg_count);
            sym_min = 1e9f;
            sym_max = -1e9f;
            sym_sum = 0.0f;
            pos_count = neg_count = 0;
            sym_count = 0;
        }
    }
#else
    UNUSED(symbol);
#endif
}

static int
frame_sync_cqpsk_4level_enabled(const dsd_opts* opts, const dsd_state* state) {
    if (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_18000_4 && state->rf_mod == 1) {
        return 1;
    }
#ifdef USE_RADIO
    if (state->rf_mod == 1 && opts->audio_in_type == AUDIO_IN_RTL
        && (opts->frame_p25p1 == 1 || opts->frame_p25p2 == 1)) {
        int dsp_cqpsk = 0;
        int dsp_timing = 0;
        dsd_rtl_stream_metrics_hook_cqpsk_status(&dsp_cqpsk, &dsp_timing);
        if (dsp_cqpsk && dsp_timing) {
            return 1;
        }
    }
#else
    UNUSED2(opts, state);
#endif
    return 0;
}

/* Whether the CQPSK hunt reads TETRA's quadrant levels: the 18000/4 profile on QPSK. */
static int
frame_sync_cqpsk_tetra_levels(const dsd_state* state) {
    return state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_18000_4 && state->rf_mod == 1;
}

/* The level the hunt slices CQPSK symbols about. TETRA's (the 18000/4 profile, a candidate only when TETRA is the
 * decode mode) are arg(z) * 4/pi of the differential phasor, cut at the quadrant edges 0 and +-2 as digitize() cuts
 * their payload, both on QPSK only (rf_mod 1, the test dsd_tetra_quadrant_levels() makes for digitize()): the
 * adaptive centre, the midpoint of the averaged extremes, does not enter. P25's CQPSK hunt keeps it. */
static float
frame_sync_cqpsk_slice_center(const dsd_state* state) {
    return frame_sync_cqpsk_tetra_levels(state) ? 0.0f : state->center;
}

/* The slicer frame_sync_store_dmr_payload_symbol() cuts with, whose coordinates the dibit's reliability is measured in:
 * the CQPSK hunt's fixed levels about the centre frame_sync_cqpsk_slice_center() names, else the adaptive thresholds
 * (a QPSK session's float symbol file or PCM input among them). */
static dsd_dibit_slicer
frame_sync_payload_slicer(const dsd_state* state, int cqpsk_4level) {
    if (!cqpsk_4level) {
        return DSD_DIBIT_SLICER_ADAPTIVE;
    }
    return frame_sync_cqpsk_tetra_levels(state) ? DSD_DIBIT_SLICER_TETRA_QUADRANT : DSD_DIBIT_SLICER_CQPSK_PHASE;
}

static int
frame_sync_slice_cqpsk_dibit(const dsd_state* state, float symbol) {
    float sym = symbol - frame_sync_cqpsk_slice_center(state);
    int d = 0;
    if (sym >= 2.0f) {
        d = 1;
    } else if (sym >= 0.0f) {
        d = 0;
    } else if (sym >= -2.0f) {
        d = 2;
    } else {
        d = 3;
    }

#ifdef USE_RADIO
    const dsdneoRuntimeConfig* cfg_dbg = dsd_neo_get_config();
    if (!cfg_dbg) {
        dsd_neo_config_init();
        cfg_dbg = dsd_neo_get_config();
    }
    if (cfg_dbg && cfg_dbg->debug_cqpsk_enable) {
        static int sample_count = 0;
        static int hist[4] = {0, 0, 0, 0};
        static float sym_sum = 0.0f;
        static float sym_min = 1000.0f, sym_max = -1000.0f;
        hist[d]++;
        sym_sum += sym;
        if (sym < sym_min) {
            sym_min = sym;
        }
        if (sym > sym_max) {
            sym_max = sym;
        }
        if (++sample_count >= 4800) {
            float sym_avg = sym_sum / sample_count;
            DSD_FPRINTF(stderr, "[SLICER] d0:%.1f%% d1:%.1f%% d2:%.1f%% d3:%.1f%% avg:%.2f range:[%.2f,%.2f] (n=%d)\n",
                        100.0f * hist[0] / sample_count, 100.0f * hist[1] / sample_count,
                        100.0f * hist[2] / sample_count, 100.0f * hist[3] / sample_count, sym_avg, sym_min, sym_max,
                        sample_count);
            hist[0] = hist[1] = hist[2] = hist[3] = 0;
            sample_count = 0;
            sym_sum = 0.0f;
            sym_min = 1000.0f;
            sym_max = -1000.0f;
        }
    }
#endif
    return d;
}

static int
frame_sync_symbol_to_dibit(dsd_state* state, float symbol, int cqpsk_4level) {
    if (cqpsk_4level) {
        int d = frame_sync_slice_cqpsk_dibit(state, symbol);
        *state->dibit_buf_p = d;
        state->dibit_buf_p++;
        return '0' + d;
    }

    if (symbol > 0) {
        *state->dibit_buf_p = 1;
        state->dibit_buf_p++;
        return '1';
    }
    *state->dibit_buf_p = 3;
    state->dibit_buf_p++;
    return '3';
}

static void
frame_sync_capture_symbol(dsd_opts* opts, dsd_state* state, int dibit, float symbol, int cqpsk_4level) {
    if (!opts->symbol_out_f || dibit == 0) {
        return;
    }
#ifndef USE_RADIO
    UNUSED(cqpsk_4level);
#endif
    int csymbol = 0;
#ifdef USE_RADIO
    if (cqpsk_4level) {
        csymbol = dibit - '0';
    } else
#endif
        if (dibit == '1') {
        csymbol = 1;
    } else if (dibit == '3') {
        csymbol = 3;
    }
    write_symbol_capture_record(opts, state, csymbol, symbol, NULL);
}

static void
frame_sync_reset_dmr_payload_ptrs(dsd_state* state) {
    if (state->dmr_payload_p > state->dmr_payload_buf + 900000) {
        state->dmr_payload_p = state->dmr_payload_buf + 200;
    }
    if (state->dmr_soft_p && state->dmr_soft_p > state->dmr_soft_buf + 900000) {
        state->dmr_soft_p = state->dmr_soft_buf + 200;
    }
}

static void
frame_sync_store_dmr_payload_symbol(dsd_state* state, float symbol, int cqpsk_4level) {
    int d = 0;
    if (cqpsk_4level) {
        float sym = symbol - frame_sync_cqpsk_slice_center(state);
        if (sym >= 2.0f) {
            d = 1;
        } else if (sym >= 0.0f) {
            d = 0;
        } else if (sym >= -2.0f) {
            d = 2;
        } else {
            d = 3;
        }
    } else if (symbol > state->center) {
        d = (symbol > state->umid) ? 1 : 0;
    } else {
        d = (symbol < state->lmid) ? 3 : 2;
    }

    *state->dmr_payload_p = d;
    uint8_t rel = dmr_compute_reliability(state, symbol, frame_sync_payload_slicer(state, cqpsk_4level));
    if (state->dmr_soft_p) {
        state->dmr_soft_p->reliability = rel;
        state->dmr_soft_p->llr[0] = (int16_t)(((d >> 1) & 1) ? rel : -(int)rel);
        state->dmr_soft_p->llr[1] = (int16_t)((d & 1) ? rel : -(int)rel);
        state->dmr_soft_p++;
    }
    state->dmr_payload_p++;
}

/* Stores @p symbol's dibit in dibit_buf and the DMR payload buffers; *@p four_level is 1 when dibit_buf took a
 * four-level decision (the CQPSK hunt's), 0 when it took a sign. */
static int
frame_sync_process_dibit_and_payload(dsd_opts* opts, dsd_state* state, float symbol, int* four_level) {
    if (state->dibit_buf_p > state->dibit_buf + 900000) {
        state->dibit_buf_p = state->dibit_buf + 200;
    }
    frame_sync_debug_symbol_stats(symbol);
    int cqpsk_4level = frame_sync_cqpsk_4level_enabled(opts, state);
    int dibit = frame_sync_symbol_to_dibit(state, symbol, cqpsk_4level);
    frame_sync_capture_symbol(opts, state, dibit, symbol, cqpsk_4level);
    frame_sync_reset_dmr_payload_ptrs(state);
    frame_sync_store_dmr_payload_symbol(state, symbol, cqpsk_4level);
    *four_level = cqpsk_4level;
    return dibit;
}

#ifdef DSD_NEO_TEST_HOOKS
int
dsd_frame_sync_test_process_dibit_and_payload(dsd_opts* opts, dsd_state* state, float symbol) {
    int four_level = 0;
    return frame_sync_process_dibit_and_payload(opts, state, symbol, &four_level);
}
#endif

typedef struct frame_sync_runtime_ctx {
    int t;
    int dibit;
    int synctest_pos;
    int lastt;
    int lidx;
    int level_count;
    int t_max;
    int history_head;
    int history_count;
    /* Dibits of the history the rolling dibit buffers hold as the stream's, up to the capacity: those this call read
       itself, after any a dropped P25p1 candidate's carry brought that the buffers still hold
       (frame_sync_history_resume()); the rest were carried from the last call. */
    int own_count;
    /* The symbol clock before the first symbol of the trailing run this call read in the current epoch and the hunt
       wrote into dibit_buf as signs (frame_sync_symbols_read()). A taken-up history's are not among them; a read that
       met an epoch change starts them over from its own symbol (frame_sync_history_confirm()), and one the CQPSK hunt
       stored as a four-level decision from the next (frame_sync_note_hunt_store()). */
    uint64_t read_from_clock;
    /* 1 for a test's sign-only window, which has no levels to read (dsd_frame_sync_test_try_protocol_matches()). */
    int sign_only;
    /* The SPS hunt profile and modulation the history was read under (the window's build): an exit that steps either
       leaves a history the next call cannot use (frame_sync_history_keep()). */
    int history_sps_idx;
    int history_rf_mod;
    /* dsd_frame_sync_history_carry::drops and the trunk tuning generation when the history began: a drop or a completed
       tune since then (a release's tune in the no-sync hooks, say) leaves a history that is not kept. */
    uint32_t history_drops;
    uint64_t history_tune_gen;
    /* The control channel's sync stamps when the call began: either one that differs at a sync accept was written
       during the call (a tick's grace after a tune), and the wall stamp is kept (frame_sync_note_cc_sync()). */
    frame_sync_cc_stamps cc_stamp_at_entry;
    /* A history taken up from the last call, until the first symbol read confirms the stream went on unbroken: the
       read is where an RTL reader finds a flush (the clock's epoch) or a tune completes. */
    int resumed;
    /* The taken-up history's last window is scored before the first read (dsd_frame_sync_history_carry). */
    int score_on_resume;
    /* The D-STAR resynchronization word the taken-up history came with (dsd_frame_sync_hand_back_dstar_slot()):
       dstar_reads_left symbols to read until the one its window ends on (0: none expected), where dstar_due stands
       for that symbol's evaluation alone (frame_sync_dstar_expected_step()). A dropped window ends it. */
    int dstar_reads_left;
    int dstar_due;
    int dstar_inverted;
    int dstar_coast;
    uint32_t dstar_tx_seq;
    uint64_t dstar_word_clock;
    uint64_t resume_clock;
    uint32_t resume_epoch;
    /* The symbol clock's epoch the window was read on: a read that moves it (a stream flush, a CQPSK reacquisition,
       an input switch) leaves nothing before it worth matching (frame_sync_history_confirm()). */
    uint32_t window_epoch;
    uint32_t resume_carrier_seq;
    /* The 79- and 119-symbol TETRA burst windows are only built when TETRA is enabled. */
    int tetra_windows;
    unsigned int ready_windows;
    float symbol;
    float lmin;
    float lmax;
    char synctest[25];
    char synctest12[13];
    char synctest10[11];
    char synctest32[33];
    char synctest20[21];
    char synctest48[49];
    char synctest79[80];
    char synctest119[120];
    char synctest8[9];
    char synctest16[17];
    char modulation[8];
    char symbol_history[FRAME_SYNC_HISTORY_CAPACITY];
    /* The history's signs, one bit a symbol (1 positive: '0' and '1'), the newest lowest: the YSF near-miss test reads
       its low 20 bits (issue #1056). A dropped window refills them before it is ready again; a resumed history rebuilds
       them (frame_sync_history_resume()). */
    uint32_t sign_bits;
    /* The last scan quiet answer said a check is under way (issue #834 follow-up): the hunt asks the check's event
       service before each symbol. */
    int quiet_live;
    /* The level window, t_max levels; a carried history brings its levels (dsd_frame_sync_history_carry::levels). */
    float lbuf[DSD_FRAME_SYNC_HISTORY_CARRY_LEVELS];
} frame_sync_runtime_ctx;

/* The control channel's sync stamps a sync accept writes, from the call's decode times, each by its own clock's rule. The
   monotonic stamp only moves forward: a tick inside the call (the grace after a tune) may already have stamped a later
   one. The wall stamp follows the wall clock, set back included, so a stale-carrier or hangtime check never reads a
   negative age; only one a tick wrote during this call (its grace, stamped as the tick saw the clock, while the hunt's
   time is the call's start) is kept. A grace writes both stamps, so either one moved since the call began marks it.
   The stamps the call began with are read through the call's history, only here, at an accept. */
static void
frame_sync_note_cc_sync(frame_sync_match_ctx* ctx) {
    dsd_state* state = ctx->state;
    /* Every accept's context carries the call's history; one with none has no stamps of its own to keep. */
    const frame_sync_cc_stamps* entry = ctx->history != NULL ? &ctx->history->cc_stamp_at_entry : NULL;
    const int written_in_call =
        entry != NULL
        && (state->last_cc_sync_time != entry->wall || fabs(state->last_cc_sync_time_m - entry->mono) > 1e-9);
    if (ctx->nowm > state->last_cc_sync_time_m) {
        state->last_cc_sync_time_m = ctx->nowm;
    }
    if (!written_in_call) {
        state->last_cc_sync_time = ctx->now;
    }
}

/* Bit errors between the window's last ten symbols, read on four levels, and the NXDN frame sync word of @p synctype's
 * polarity, counted on the 20 bits the dibits carry (+3 01, +1 00, -1 10, -3 11; TS 1-A 4.2). The levels are the
 * window's level ring, which live input and symbol captures alike fill (a capture at its dibits' levels), and which a
 * carried history brings its levels into (frame_sync_history_resume()). A window with fewer than ten levels to read is
 * not read clear: all 20 bits count as errors. Only a test's sign-only window, which has no levels at all, keeps the
 * sign match. */
/* A level read on four levels: +3, +1, -1 or -3 against the window's centre and its two mid thresholds. */
static inline int
frame_sync_four_level_slice(float x, float center, float umid, float lmid) {
    return x >= umid ? 3 : (x >= center ? 1 : (x >= lmid ? -1 : -3));
}

/* A four-level symbol's dibit: the first bit is the sign (1 negative), the second the magnitude (1 outer). */
static inline int
frame_sync_four_level_dibit_bits(int level) {
    return (level < 0 ? 2 : 0) | ((level == 3 || level == -3) ? 1 : 0);
}

static int
frame_sync_nxdn96_fsw_bit_errors(const frame_sync_match_ctx* ctx, int synctype) {
    static const int fsw_levels[10] = {-3, 1, -3, 3, -3, -3, 3, 3, -1, 3};
    const frame_sync_runtime_ctx* rt = ctx->history;
    if (rt && rt->sign_only) {
        return 0;
    }
    if (!rt || rt->level_count < 10 || rt->t_max < 10) {
        return 20;
    }
    if (ctx->lmax - ctx->lmin < 1e-6f) {
        return 0;
    }
    const float center = (ctx->lmax + ctx->lmin) * 0.5f;
    const float umid = center + (ctx->lmax - center) * DSD_WARM_START_MID_FRACTION;
    const float lmid = center + (ctx->lmin - center) * DSD_WARM_START_MID_FRACTION;
    const int sign = synctype == DSD_SYNC_NXDN_POS ? 1 : -1;
    int errors = 0;
    for (int i = 0; i < 10; i++) {
        const int slot = (rt->lidx - 10 + i + 2 * rt->t_max) % rt->t_max;
        const int got = frame_sync_four_level_slice(rt->lbuf[slot], center, umid, lmid);
        const int want = sign * fsw_levels[i];
        const int diff = frame_sync_four_level_dibit_bits(got) ^ frame_sync_four_level_dibit_bits(want);
        errors += (diff & 1) + ((diff >> 1) & 1);
    }
    return errors;
}

static void
frame_sync_runtime_init(frame_sync_runtime_ctx* rt, const dsd_opts* opts, const dsd_state* state) {
    DSD_MEMSET(rt, 0, sizeof(*rt));
    rt->t_max = frame_sync_select_t_max(opts, state);
    if (rt->t_max < 1 || rt->t_max > (int)(sizeof(rt->lbuf) / sizeof(rt->lbuf[0]))) {
        rt->t_max = 24;
    }
    rt->lmin = state->min;
    rt->lmax = state->max;
    rt->tetra_windows = opts->frame_tetra == 1;
    rt->history_sps_idx = state->sps_hunt_idx;
    rt->history_rf_mod = state->rf_mod;
    rt->history_drops = state->frame_sync_carry.drops;
    rt->history_tune_gen = dsd_trunk_tuning_generation();
    rt->cc_stamp_at_entry = frame_sync_cc_stamps_take(state);
    rt->window_epoch = state->symbol_clock_epoch;
    rt->read_from_clock = state->symbol_clock;
    rt->synctest[24] = 0;
    rt->synctest12[12] = 0;
    rt->synctest10[10] = 0;
    rt->synctest32[32] = 0;
    rt->synctest20[20] = 0;
    rt->synctest48[48] = 0;
    rt->synctest79[79] = 0;
    rt->synctest119[119] = 0;
    rt->synctest8[8] = 0;
    rt->synctest16[16] = 0;
    rt->modulation[7] = 0;
}

/* The window's context started over within the call (a CQPSK trial's pass end, a hunt-chain handback, a P25p1 word
   hint): what the call began with stays, the control channel's wall stamp as getFrameSync() found it before its entry
   tick (frame_sync_note_cc_sync()). */
static void
frame_sync_runtime_restart(frame_sync_runtime_ctx* rt, const dsd_opts* opts, const dsd_state* state) {
    const frame_sync_cc_stamps cc_stamp_at_entry = rt->cc_stamp_at_entry;
    const int quiet_live = rt->quiet_live;
    const uint64_t read_from_clock = rt->read_from_clock;
    const uint32_t read_epoch = rt->window_epoch;
    frame_sync_runtime_init(rt, opts, state);
    rt->cc_stamp_at_entry = cc_stamp_at_entry;
    rt->quiet_live = quiet_live;
    /* The call's reads count on in the epoch they were read in; one that moved since (a tune reconciled at a handback)
       starts them over from here (frame_sync_runtime_init()). */
    if (read_epoch == state->symbol_clock_epoch) {
        rt->read_from_clock = read_from_clock;
    }
}

static int
frame_sync_capture_tetra_dibits_aged(const frame_sync_runtime_ctx* rt, uint8_t* dst, int count, int newest_age) {
    int oldest_age;
    if (!rt || !dst || count <= 0 || newest_age < 0) {
        return 0;
    }
    oldest_age = newest_age + count - 1;
    if (rt->history_count <= oldest_age) {
        return 0;
    }
    for (int i = 0; i < count; i++) {
        int age = oldest_age - i;
        int idx = rt->history_head - 1 - age;
        while (idx < 0) {
            idx += FRAME_SYNC_HISTORY_CAPACITY;
        }
        dst[i] = (uint8_t)((rt->symbol_history[idx] - '0') & 0x3);
    }
    return 1;
}

_Static_assert(DSD_FRAME_SYNC_HISTORY_CARRY_DIBITS == FRAME_SYNC_HISTORY_CAPACITY,
               "the carried history is the whole history ring");

/* The level window's levels, oldest first, into @p out (DSD_FRAME_SYNC_HISTORY_CARRY_LEVELS); returns how many. */
static int
frame_sync_levels_unwrap(const frame_sync_runtime_ctx* rt, float* out) {
    int n = rt->level_count;
    if (rt->t_max < 1 || rt->t_max > DSD_FRAME_SYNC_HISTORY_CARRY_LEVELS || n < 0) {
        return 0;
    }
    if (n > rt->t_max) {
        n = rt->t_max;
    }
    for (int i = 0; i < n; i++) {
        out[i] = rt->lbuf[(rt->lidx - n + i + rt->t_max) % rt->t_max];
    }
    return n;
}

/* The last of @p count levels (oldest first) into the level window, as many as it holds: the next call's window can be
 * another size than the last's (frame_sync_select_t_max()). */
static void
frame_sync_levels_rewrap(frame_sync_runtime_ctx* rt, const float* levels, int count) {
    if (rt->t_max < 1) {
        rt->level_count = 0;
        rt->lidx = 0;
        return;
    }
    int n = count < rt->t_max ? count : rt->t_max;
    if (n < 0) {
        n = 0;
    }
    for (int i = 0; i < n; i++) {
        rt->lbuf[i] = levels[count - n + i];
    }
    rt->level_count = n;
    rt->lidx = n % rt->t_max;
}

/* A no-sync exit: keep the history for the next call, with where the stream is (dsd_frame_sync_history_carry). Not when
 * the history was dropped or a tune completed since it began: the exit's own hooks run first, and a P25 release there
 * returns to the control channel, so the history is the carrier left's. */
static void
frame_sync_history_keep(const frame_sync_runtime_ctx* rt, dsd_state* state) {
    dsd_frame_sync_history_carry* carry = &state->frame_sync_carry;
    if (carry->drops != rt->history_drops || dsd_trunk_tuning_generation() != rt->history_tune_gen) {
        carry->valid = 0;
        return;
    }
    DSD_MEMCPY(carry->dibits, rt->symbol_history, sizeof(carry->dibits));
    carry->head = rt->history_head;
    carry->count = rt->history_count;
    /* The levels the window was read on go with it: a matcher that reads them (the NXDN96 FSW) reads them whole. */
    carry->level_count = frame_sync_levels_unwrap(rt, carry->levels);
    carry->symbol_clock = state->symbol_clock;
    carry->symbol_clock_epoch = state->symbol_clock_epoch;
    carry->symbol_clock_input = state->symbol_clock_input;
    carry->carrier_seq = state->carrier_seq;
    /* The profile the history was read under: when the exit stepped the hunt or the modulation, the next call's
       profile differs and frame_sync_history_resume() drops it. */
    carry->sps_hunt_idx = rt->history_sps_idx;
    carry->rf_mod = rt->history_rf_mod;
    carry->tune_generation = rt->history_tune_gen;
    /* The exit ended the pass: the next call starts a new one. */
    carry->pass_symbols = 0;
    /* The no-carrier reset after the exit clears the rolling dibit buffers: none of the history is in them. */
    carry->own_symbols = 0;
    carry->score_on_resume = 0;
    carry->dstar_expected = 0U;
    carry->valid = 1;
}

char
dsd_frame_sync_symbol_sign_back(const dsd_state* state, int back) {
    /* The C4FM hunt's slicing (frame_sync_symbol_to_dibit()), as frame_sync_history_carry_symbols() reads it back. */
    return dsd_symbol_history_get_back(state, back) > 0.0f ? '1' : '3';
}

void
frame_sync_history_carry_symbols(dsd_state* state, int symbols, int pass_symbols) {
    dsd_frame_sync_history_carry* carry = &state->frame_sync_carry;
    int count = symbols < FRAME_SYNC_HISTORY_CAPACITY ? symbols : FRAME_SYNC_HISTORY_CAPACITY;
    if (count > dsd_symbol_history_count(state)) {
        count = dsd_symbol_history_count(state);
    }
    if (count <= 0 || dsd_frame_sync_off_thread_tune_pending()) {
        carry->valid = 0;
        return;
    }
    /* The C4FM hunt's window dibits, oldest first (frame_sync_symbol_to_dibit()): the sign of each symbol as read. */
    for (int i = 0; i < count; i++) {
        carry->dibits[i] = dsd_symbol_history_get_back(state, count - 1 - i) > 0.0f ? '1' : '3';
    }
    carry->head = count % FRAME_SYNC_HISTORY_CAPACITY;
    carry->count = count;
    const int levels = count < DSD_FRAME_SYNC_HISTORY_CARRY_LEVELS ? count : DSD_FRAME_SYNC_HISTORY_CARRY_LEVELS;
    for (int i = 0; i < levels; i++) {
        carry->levels[i] = dsd_symbol_history_get_back(state, levels - 1 - i);
    }
    carry->level_count = levels;
    carry->symbol_clock = state->symbol_clock;
    carry->symbol_clock_epoch = state->symbol_clock_epoch;
    carry->symbol_clock_input = state->symbol_clock_input;
    carry->carrier_seq = state->carrier_seq;
    carry->sps_hunt_idx = state->sps_hunt_idx;
    carry->rf_mod = state->rf_mod;
    carry->tune_generation = dsd_trunk_tuning_generation();
    carry->pass_symbols = pass_symbols;
    /* Every symbol carried wrote its dibit to the rolling dibit buffers as it was read, the hunt's and the NID read's
       alike: the next call may decode a burst back from them (frame_sync_match_window_own()), as far as the buffers
       still hold the stream when it starts (frame_sync_history_resume(): a clear since, or one before the word's first
       symbols were read, leaves fewer). */
    carry->own_symbols = count;
    carry->score_on_resume = 0;
    carry->dstar_expected = 0U;
    carry->valid = 1;
}

void
dsd_frame_sync_hand_back_symbols(dsd_state* state, int symbols) {
    if (state == NULL || symbols <= 0) {
        return;
    }
    /* A new pass: the decoder's frame was a sync's. */
    frame_sync_history_carry_symbols(state, symbols, 0);
    /* The decoder's slicer wrote its own dibits for them, and no DMR payload: nothing decodes a burst back from them. */
    state->frame_sync_carry.own_symbols = 0;
}

void
dsd_frame_sync_hand_back_dstar_slot(dsd_state* state, int symbols, int word_ends_in, int inverted, int coast) {
    if (state == NULL || symbols <= 0) {
        return;
    }
    dsd_frame_sync_hand_back_symbols(state, symbols);
    dsd_frame_sync_history_carry* carry = &state->frame_sync_carry;
    /* Nothing handed back expects nothing; nor a word that ends on a symbol already read or past its data frame. */
    if (!carry->valid || word_ends_in < 1 || word_ends_in > 23) {
        return;
    }
    carry->dstar_word_clock = state->symbol_clock + (uint64_t)word_ends_in;
    carry->dstar_tx_seq = state->dstar_tx_seq;
    carry->dstar_inverted = inverted ? 1U : 0U;
    carry->dstar_coast = coast ? 1U : 0U;
    carry->dstar_expected = 1U;
}

void
dsd_frame_sync_hand_back_word(dsd_state* state, int symbols) {
    /* The symbol hand-back's own guards: nothing handed back marks no window, least of all one an earlier exit kept. */
    if (state == NULL || symbols <= 0) {
        return;
    }
    dsd_frame_sync_hand_back_symbols(state, symbols);
    /* The handed-back word may be a whole sync word itself (a co-channel stream right after a shortened M17 marker):
       its window is scored where it ends, before the next symbol is read. */
    state->frame_sync_carry.score_on_resume = state->frame_sync_carry.valid;
}

/* Any other exit: the next call starts with no history. */
static void
frame_sync_history_drop(dsd_state* state) {
    state->frame_sync_carry.valid = 0;
}

/* A hunt read that left (dsd_state::input_interrupted) and committed no symbol: a carrier change inside it (a P25
   tick's retune at one of its service points) marked the symbol it was reading as split, one past the clock, but no
   such symbol was read. The boundary is the clock, so the next symbol read is the new carrier's first and a sync word
   that starts there is whole (dsd_state_note_carrier_change()). A read that did commit its symbol moved the clock onto
   the mark. The history goes, as on every such exit. Only on the exit, so the symbol path pays nothing. */
static void
frame_sync_read_left(dsd_state* state) {
    if (state->carrier_change_seen != 0U && state->carrier_change_symbol_clock == state->symbol_clock + 1U) {
        state->carrier_change_symbol_clock--;
    }
    frame_sync_history_drop(state);
}

/* Whether the carried ring's head and counts lie within its buffers. */
static int
frame_sync_history_carry_in_range(const dsd_frame_sync_history_carry* carry) {
    return carry->head >= 0 && carry->head < FRAME_SYNC_HISTORY_CAPACITY && carry->count >= 0
           && carry->count <= FRAME_SYNC_HISTORY_CAPACITY && carry->level_count >= 0
           && carry->level_count <= DSD_FRAME_SYNC_HISTORY_CARRY_LEVELS;
}

/* The sign register from a taken-up history's last 32 symbols, oldest first, as frame_sync_history_push() would have
   built it. */
static void
frame_sync_history_rebuild_sign_bits(frame_sync_runtime_ctx* rt) {
    rt->sign_bits = 0U;
    for (int back = (rt->history_count < 32 ? rt->history_count : 32); back > 0; back--) {
        int idx = rt->history_head - back;
        if (idx < 0) {
            idx += FRAME_SYNC_HISTORY_CAPACITY;
        }
        rt->sign_bits = (rt->sign_bits << 1) | dsd_ysf_word_sign_bits(&rt->symbol_history[idx], 1);
    }
}

/* The D-STAR word a taken-up history was handed back with (@p expected, dsd_frame_sync_hand_back_dstar_slot()): so
   many symbols on as the clock says, 1 to 23. */
static void
frame_sync_dstar_expected_take_up(frame_sync_runtime_ctx* rt, const dsd_state* state,
                                  const dsd_frame_sync_history_carry* carry, int expected) {
    if (!expected || carry->dstar_word_clock <= state->symbol_clock
        || carry->dstar_word_clock - state->symbol_clock >= 24U) {
        return;
    }
    rt->dstar_reads_left = (int)(carry->dstar_word_clock - state->symbol_clock);
    rt->dstar_word_clock = carry->dstar_word_clock;
    rt->dstar_tx_seq = carry->dstar_tx_seq;
    rt->dstar_inverted = carry->dstar_inverted;
    rt->dstar_coast = carry->dstar_coast;
}

/* A call's start: take up the history the last call kept when the stream went on from there unbroken, and drop it
 * either way, so it is taken up once. An off-thread tune noted after this call applied the pending ones
 * (dsd_frame_sync_apply_off_thread_tunes()) and not applied yet counts as a retune too. */
static void
frame_sync_history_resume(frame_sync_runtime_ctx* rt, dsd_state* state) {
    dsd_frame_sync_history_carry* carry = &state->frame_sync_carry;
    const int unbroken = carry->valid && carry->symbol_clock == state->symbol_clock
                         && carry->symbol_clock_epoch == state->symbol_clock_epoch
                         && carry->symbol_clock_input == state->symbol_clock_input
                         && carry->carrier_seq == state->carrier_seq && carry->sps_hunt_idx == state->sps_hunt_idx
                         && carry->rf_mod == state->rf_mod && carry->tune_generation == rt->history_tune_gen
                         && !dsd_frame_sync_off_thread_tune_pending() && frame_sync_history_carry_in_range(carry);
    carry->valid = 0;
    const uint8_t score = carry->score_on_resume;
    carry->score_on_resume = 0;
    const uint8_t dstar_expected = carry->dstar_expected;
    carry->dstar_expected = 0U;
    if (!unbroken) {
        return;
    }
    rt->score_on_resume = score;
    frame_sync_dstar_expected_take_up(rt, state, carry, dstar_expected);
    DSD_MEMCPY(rt->symbol_history, carry->dibits, sizeof(rt->symbol_history));
    rt->history_head = carry->head;
    rt->history_count = carry->count;
    frame_sync_history_rebuild_sign_bits(rt);
    frame_sync_levels_rewrap(rt, carry->levels, carry->level_count);
    rt->synctest_pos = carry->pass_symbols;
    /* The carried dibits the rolling dibit buffers still hold as the stream's: no more than were written since their
       last clear (a noCarrier() between the calls) or wrap. */
    long own = carry->own_symbols < carry->count ? carry->own_symbols : carry->count;
    const long dibits = dsd_state_rolling_dibits(state->dibit_buf, state->dibit_buf_p);
    const long payload = dsd_state_rolling_dibits(state->dmr_payload_buf, state->dmr_payload_p);
    own = own < dibits ? own : dibits;
    own = own < payload ? own : payload;
    rt->own_count = own > 0 ? (int)own : 0;
    rt->resumed = 1;
    rt->resume_clock = state->symbol_clock;
    rt->resume_epoch = state->symbol_clock_epoch;
    rt->resume_carrier_seq = state->carrier_seq;
}

/* The first symbol a call that took up a history reads: it must follow the history on the same stream (one symbol on
 * the clock, the same epoch and carrier count, no tune completed or noted off the decoder thread, nothing dropped), or
 * the history goes and the call starts from this symbol, with all the history brought: the levels and the pass
 * position (a dropped P25p1 candidate's carry goes on with the pass it interrupted), so the call hunts a whole pass of
 * the new stream, as one that began after the break would. */
static void
frame_sync_history_window_drop(frame_sync_runtime_ctx* rt) {
    rt->history_head = 0;
    rt->history_count = 0;
    rt->lidx = 0;
    rt->level_count = 0;
    rt->synctest_pos = 0;
    rt->own_count = 0;
    /* Nor is a D-STAR word expected in a window that is not the one handed back. */
    rt->dstar_reads_left = 0;
    rt->dstar_due = 0;
}

static void
frame_sync_history_confirm(frame_sync_runtime_ctx* rt, const dsd_state* state) {
    if (!rt->resumed) {
        /* A read that met a stream flush moved the epoch: the window read before it goes, whatever moved nothing the
           hunt compares (a CQPSK reacquisition's flush of the RTL output, say). One compare a symbol. */
        if (state->symbol_clock_epoch != rt->window_epoch) {
            rt->window_epoch = state->symbol_clock_epoch;
            frame_sync_history_window_drop(rt);
            rt->read_from_clock = state->symbol_clock - 1U;
        }
        return;
    }
    rt->resumed = 0;
    rt->window_epoch = state->symbol_clock_epoch;
    const int unbroken =
        state->symbol_clock == rt->resume_clock + 1U && state->symbol_clock_epoch == rt->resume_epoch
        && state->carrier_seq == rt->resume_carrier_seq && state->frame_sync_carry.drops == rt->history_drops
        && dsd_trunk_tuning_generation() == rt->history_tune_gen && !dsd_frame_sync_off_thread_tune_pending();
    if (!unbroken) {
        frame_sync_history_window_drop(rt);
        rt->read_from_clock = state->symbol_clock - 1U;
    }
}

static void
frame_sync_history_push(frame_sync_runtime_ctx* rt, char symbol) {
    rt->symbol_history[rt->history_head] = symbol;
    rt->sign_bits = (rt->sign_bits << 1) | (uint32_t)((((unsigned)(unsigned char)symbol - (unsigned)'0') & 2U) == 0U);
    rt->history_head = (rt->history_head + 1) % FRAME_SYNC_HISTORY_CAPACITY;
    if (rt->history_count < FRAME_SYNC_HISTORY_CAPACITY) {
        rt->history_count++;
    }
    if (rt->own_count < FRAME_SYNC_HISTORY_CAPACITY) {
        rt->own_count++;
    }
}

/* One symbol pushed: the expected D-STAR word's window ends on this one (dstar_due, for this symbol's evaluation
   alone, whether a gate skips it or not) or is one symbol nearer. One integer test a symbol while none is expected. */
static inline void
frame_sync_dstar_expected_step(frame_sync_runtime_ctx* rt) {
    if ((rt->dstar_reads_left | rt->dstar_due) == 0) {
        return;
    }
    rt->dstar_due = 0;
    if (rt->dstar_reads_left > 0) {
        rt->dstar_reads_left--;
        rt->dstar_due = rt->dstar_reads_left == 0;
    }
}

/*
 * Issue #1124. The one window a D-STAR decoder expects its next resynchronization word in
 * (dsd_frame_sync_hand_back_dstar_slot()), scored once every exact matcher of every protocol failed on it: within
 * DSD_DSTAR_RESYNC_MAX_BIT_ERRORS of the word it is the word; else, where the decoder allowed a coast and the window
 * is within DSD_DSTAR_RESYNC_COAST_MAX_BIT_ERRORS of the word, the voice sync is returned for a superframe read on the
 * grid behind a word too damaged to count. Under the conditions the header
 * lists, each of which leaves the window to the exact hunt: the transmission and the stream are the ones the
 * expectation was set on, every symbol since the hand-back committed; demodulated input; D-STAR alone on a two-level
 * hunt; and no exact D-STAR word starting in the window (frame_sync_window_ends_in_exact_head(): a head of 8 symbols or
 * more; a window within the tolerance cannot hold one of 10 or more). The accept writes no level: a word with wrong
 * symbols, or no word, is no reference (as the P25 tolerant accepts skip their refit), so neither the warm start nor
 * frame_sync_set_basic_lock()'s blend of the extremes runs. Outside the symbol-timing diagnostic for the same reason.
 */
/* The stream and the transmission are the ones the expectation was set on, every symbol since the hand-back
   committed: the clock stands on the word's last symbol, the transmission has not moved, the input still runs. */
static int
frame_sync_dstar_expected_stream_holds(const frame_sync_match_ctx* ctx, const frame_sync_runtime_ctx* rt) {
    const dsd_state* state = ctx->state;
    return rt->dstar_due && state->symbol_clock == rt->dstar_word_clock && state->dstar_tx_seq == rt->dstar_tx_seq
           && !state->input_fallback_pending && frame_sync_match_window_ready(ctx, 24)
           && !dsd_state_carrier_settling(state, 24U) && !dsd_frame_sync_off_thread_tune_pending();
}

/* Demodulated input (a symbol capture is matched exactly, as before) with D-STAR the only protocol whose matcher runs at
   the symbol. */
static int
frame_sync_dstar_expected_input_holds(const frame_sync_match_ctx* ctx) {
    const dsd_opts* opts = ctx->opts;
    return opts->audio_in_type != AUDIO_IN_SYMBOL_BIN && opts->audio_in_type != AUDIO_IN_SYMBOL_FLT
           && frame_sync_dstar_enabled(ctx) && !frame_sync_other_matcher_enabled(ctx, frame_sync_try_dstar);
}

/* The window is the two-level hunt's signs (the CQPSK hunt's four-level decisions are none) and does not end in the
   start of an exact D-STAR word. */
static int
frame_sync_dstar_expected_window_holds(const frame_sync_match_ctx* ctx) {
    for (int i = 0; i < 24; i++) {
        if (ctx->synctest[i] != '1' && ctx->synctest[i] != '3') {
            return 0;
        }
    }
    return !frame_sync_window_ends_in_exact_head(ctx, ctx->synctest, 24, DSD_DSTAR_RESYNC_NO_STEAL_SHIFTS);
}

static int
frame_sync_try_expected_dstar(frame_sync_match_ctx* ctx) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    const frame_sync_runtime_ctx* rt = ctx->history;
    if (rt == NULL || !frame_sync_dstar_expected_stream_holds(ctx, rt) || !frame_sync_dstar_expected_input_holds(ctx)
        || !frame_sync_dstar_expected_window_holds(ctx)) {
        return DSD_SYNC_NONE;
    }
    const int inverted = rt->dstar_inverted;
    const int errors = dsd_sync_hamming_distance(ctx->synctest, inverted ? INV_DSTAR_SYNC : DSTAR_SYNC, 24);
    const int tolerant = errors <= DSD_DSTAR_RESYNC_MAX_BIT_ERRORS;
    /* A coast wants a damaged word at the place, not anything: where the transmission has ended, the place holds noise
       or the start of the next one, and a superframe read there on the old grid and timing would lose it. */
    if (!tolerant && (!rt->dstar_coast || errors > DSD_DSTAR_RESYNC_COAST_MAX_BIT_ERRORS)) {
        return DSD_SYNC_NONE;
    }
    const int synctype = inverted ? DSD_SYNC_DSTAR_VOICE_NEG : DSD_SYNC_DSTAR_VOICE_POS;
    state->carrier = 1;
    state->offset = ctx->synctest_pos;
    DSD_SNPRINTF(state->ftype, sizeof(state->ftype), "DSTAR ");
    if (opts->errorbars == 1) {
        printFrameSync(opts, state, inverted ? "-DSTAR VOICE " : "+DSTAR VOICE ", ctx->synctest_pos + 1,
                       ctx->modulation);
    }
    state->lastsynctype = synctype;
    state->dstar_resync_kind = (uint8_t)(tolerant ? DSD_DSTAR_RESYNC_TOLERANT : DSD_DSTAR_RESYNC_MISSED);
    state->dstar_resync_bit_errors = (uint8_t)errors;
    if (tolerant) {
        state->dstar_resync_tolerant_syncs++;
    } else {
        state->dstar_resync_coasts++;
    }
    /* A non-P25 accept, as frame_sync_try_protocol_matches_inner() does for an exact one. */
    dsd_rtl_stream_metrics_hook_forget_p25_proof();
    return synctype;
}

/* The symbol just read was stored as a four-level decision (@p four_level, the CQPSK hunt's on its fixed boundaries):
 * the X2-TDMA re-read takes none of the call's reads up to it, which dibit_buf holds as decided
 * (frame_sync_runtime_ctx::read_from_clock). The hunt can change its storing within a call (a modulation step, the RTL
 * CQPSK timing's status), so this runs at every read. */
static void
frame_sync_note_hunt_store(frame_sync_runtime_ctx* rt, const dsd_state* state, int four_level) {
    if (four_level) {
        rt->read_from_clock = state->symbol_clock;
        /* Nor is a D-STAR word expected on such a read: a four-level decision is no sign, though its outer levels are
           stored as a sign's are. */
        rt->dstar_reads_left = 0;
    }
}

/* How many symbols the call matching @p ctx read itself in the current epoch and stored as signs, the newest of the
 * symbol history (frame_sync_runtime_ctx::read_from_clock), up to what an int holds. */
static int
frame_sync_symbols_read(const frame_sync_match_ctx* ctx) {
    if (ctx->history == NULL || ctx->state->symbol_clock < ctx->history->read_from_clock) {
        return 0;
    }
    const uint64_t read = ctx->state->symbol_clock - ctx->history->read_from_clock;
    return read < (uint64_t)INT_MAX ? (int)read : INT_MAX;
}

static int
frame_sync_history_materialize(const frame_sync_runtime_ctx* rt, int length, char* out, size_t out_size) {
    if (!rt || !out || length <= 0 || length > FRAME_SYNC_HISTORY_CAPACITY || out_size <= (size_t)length
        || rt->history_count < length) {
        return 0;
    }

    int index = rt->history_head - length;
    if (index < 0) {
        index += FRAME_SYNC_HISTORY_CAPACITY;
    }
    int first = FRAME_SYNC_HISTORY_CAPACITY - index;
    if (first > length) {
        first = length;
    }
    DSD_MEMCPY(out, rt->symbol_history + index, (size_t)first);
    if (first < length) {
        DSD_MEMCPY(out + first, rt->symbol_history, (size_t)(length - first));
    }
    out[length] = '\0';
    return 1;
}

static void
frame_sync_materialize_ready_windows(frame_sync_runtime_ctx* rt) {
    rt->ready_windows = 0;
    if (frame_sync_history_materialize(rt, 8, rt->synctest8, sizeof(rt->synctest8))) {
        rt->ready_windows |= FRAME_SYNC_WINDOW_8;
    }
    if (frame_sync_history_materialize(rt, 10, rt->synctest10, sizeof(rt->synctest10))) {
        rt->ready_windows |= FRAME_SYNC_WINDOW_10;
    }
    if (frame_sync_history_materialize(rt, 12, rt->synctest12, sizeof(rt->synctest12))) {
        rt->ready_windows |= FRAME_SYNC_WINDOW_12;
    }
    if (frame_sync_history_materialize(rt, 16, rt->synctest16, sizeof(rt->synctest16))) {
        rt->ready_windows |= FRAME_SYNC_WINDOW_16;
    }
    if (frame_sync_history_materialize(rt, 20, rt->synctest20, sizeof(rt->synctest20))) {
        rt->ready_windows |= FRAME_SYNC_WINDOW_20;
    }
    if (frame_sync_history_materialize(rt, 24, rt->synctest, sizeof(rt->synctest))) {
        rt->ready_windows |= FRAME_SYNC_WINDOW_24;
    }
    if (frame_sync_history_materialize(rt, 32, rt->synctest32, sizeof(rt->synctest32))) {
        rt->ready_windows |= FRAME_SYNC_WINDOW_32;
    }
    if (frame_sync_history_materialize(rt, 48, rt->synctest48, sizeof(rt->synctest48))) {
        rt->ready_windows |= FRAME_SYNC_WINDOW_48;
    }
    if (!rt->tetra_windows) {
        return;
    }
    if (frame_sync_history_materialize(rt, 79, rt->synctest79, sizeof(rt->synctest79))) {
        rt->ready_windows |= FRAME_SYNC_WINDOW_79;
    }
    if (frame_sync_history_materialize(rt, 119, rt->synctest119, sizeof(rt->synctest119))) {
        rt->ready_windows |= FRAME_SYNC_WINDOW_119;
    }
}

static void
frame_sync_window_levels(const dsd_opts* opts, dsd_state* state, frame_sync_runtime_ctx* rt) {
    dsd_frame_sync_estimate_window_levels(rt->lbuf, rt->level_count, &rt->lmin, &rt->lmax);

    if (frame_sync_active_profile_modulation(opts, state) == 1) {
        dsd_state_push_minmax_window(state, opts->msize, rt->lmin, rt->lmax);
        state->center = ((state->max) + (state->min)) / 2.0f;
        state->maxref = (state->max) * 0.80F;
        state->minref = (state->min) * 0.80F;
    } else {
        state->maxref = state->max;
        state->minref = state->min;
    }
}

static int
frame_sync_profile_uses_gfsk_exclusively(const dsd_opts* opts, int profile_index) {
    if (dsd_frame_sync_profile_levels_force_gfsk(frame_sync_sps_profile_for_index(profile_index)->levels)) {
        return 1;
    }
    if (!opts) {
        return 0;
    }

    switch (profile_index) {
        case DSD_FRAME_SYNC_SPS_PROFILE_4800_4: {
            const int has_gfsk = opts->frame_dmr == 1 || opts->frame_nxdn96 == 1 || opts->frame_m17 == 1;
            const int has_other_modulation = opts->frame_p25p1 == 1 || opts->frame_ysf == 1;
            return has_gfsk && !has_other_modulation;
        }
        case DSD_FRAME_SYNC_SPS_PROFILE_2400_4: return opts->frame_nxdn48 == 1 || opts->frame_dpmr == 1;
        default: return 0;
    }
}

int
frame_sync_active_profile_modulation(const dsd_opts* opts, const dsd_state* state) {
    int profile_index = state ? state->sps_hunt_idx : DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    if (profile_index < 0 || profile_index >= DSD_FRAME_SYNC_SPS_PROFILE_COUNT) {
        profile_index = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    }
    if ((!opts || !opts->mod_cli_lock) && frame_sync_profile_uses_gfsk_exclusively(opts, profile_index)) {
        return 2;
    }
    if (state && state->rf_mod == 1) {
        return 1;
    }
    if (state && state->rf_mod == 2) {
        return 2;
    }
    return 0;
}

#ifdef USE_RADIO
double
frame_sync_active_profile_snr_db(const dsd_opts* opts, const dsd_state* state) {
    switch (frame_sync_active_profile_modulation(opts, state)) {
        case 1: return dsd_rtl_stream_metrics_hook_snr_cqpsk_db();
        case 2: return dsd_rtl_stream_metrics_hook_snr_gfsk_db();
        default: return dsd_rtl_stream_metrics_hook_snr_c4fm_db();
    }
}
#endif

int
frame_sync_should_skip_snr_or_power_gate(const dsd_opts* opts, const dsd_state* state) {
    const int active_modulation = frame_sync_active_profile_modulation(opts, state);
#ifdef USE_RADIO
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
        if (cfg && cfg->snr_sql_is_set) {
            double snr_db = frame_sync_active_profile_snr_db(opts, state);
            if (snr_db > -150.0 && snr_db < (double)cfg->snr_sql_db) {
                return 1;
            }
        }
    }
#endif
    if (opts->audio_in_type == AUDIO_IN_RTL && opts->rtl_pwr < dsd_squelch_level_in_force(opts)
        && active_modulation == 2) {
        return 1;
    }
    return 0;
}

int
frame_sync_hamming_distance_pattern(const char* symbols, const char* pattern, int len) {
    int ham = 0;
    for (int k = 0; k < len; k++) {
        int d = (unsigned char)symbols[k] - '0';
        int expect = pattern[k] - '0';
        if (d != expect) {
            ham++;
        }
    }
    return ham;
}

static void
frame_sync_update_c4fm_hamming(const dsd_opts* opts, const dsd_state* state, const frame_sync_runtime_ctx* rt) {
    if (!(opts->frame_p25p1 == 1 && !opts->mod_cli_lock) || state->sps_hunt_idx != DSD_FRAME_SYNC_SPS_PROFILE_4800_4
        || (rt->ready_windows & FRAME_SYNC_WINDOW_24) == 0) {
        return;
    }
    int ham_norm = 0;
    int ham_inv = 0;
    for (int k = 0; k < 24; k++) {
        int d = (unsigned char)rt->synctest[k] - '0';
        int expect_n = P25P1_SYNC[k] - '0';
        int expect_i = INV_P25P1_SYNC[k] - '0';
        if (d != expect_n) {
            ham_norm++;
        }
        if (d != expect_i) {
            ham_inv++;
        }
    }
    int c4fm_ham = (ham_norm < ham_inv) ? ham_norm : ham_inv;
    int ham_c4fm_cur = atomic_load(&g_ham_c4fm_recent);
    if (c4fm_ham < ham_c4fm_cur) {
        atomic_store(&g_ham_c4fm_recent, c4fm_ham);
    }
}

static void
frame_sync_update_qpsk_hamming(const dsd_opts* opts, const dsd_state* state, const frame_sync_runtime_ctx* rt) {
    if (!((opts->frame_p25p1 == 1 || opts->frame_p25p2 == 1) && !opts->mod_cli_lock)) {
        return;
    }

    int best_qpsk_ham = 24;
    int compared = 0;
    if (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4 && opts->frame_p25p1 == 1
        && (rt->ready_windows & FRAME_SYNC_WINDOW_24) != 0) {
        best_qpsk_ham = dsd_qpsk_sync_hamming_with_remaps(rt->synctest, P25P1_SYNC, INV_P25P1_SYNC, 24);
        compared = 1;
    }
    if (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4 && opts->frame_p25p2 == 1
        && (rt->ready_windows & FRAME_SYNC_WINDOW_20) != 0) {
        int ham_p2 = dsd_qpsk_sync_hamming_with_remaps(rt->synctest20, P25P2_SYNC, INV_P25P2_SYNC, 20);
        int ham_p2_scaled = (ham_p2 * 24 + 19) / 20;
        if (ham_p2_scaled < best_qpsk_ham || !compared) {
            best_qpsk_ham = ham_p2_scaled;
        }
        compared = 1;
    }
    if (!compared) {
        return;
    }
    int ham_qpsk_cur = atomic_load(&g_ham_qpsk_recent);
    if (best_qpsk_ham < ham_qpsk_cur) {
        atomic_store(&g_ham_qpsk_recent, best_qpsk_ham);
    }
}

int
frame_sync_best_ham_for_patterns(const char* symbols, const char* const patterns[], int pattern_count, int pattern_len,
                                 int best_start) {
    int best = best_start;
    for (int p = 0; p < pattern_count; p++) {
        int ham = frame_sync_hamming_distance_pattern(symbols, patterns[p], pattern_len);
        if (ham < best) {
            best = ham;
        }
    }
    return best;
}

int
frame_sync_best_nxdn_scaled_ham(const char* symbols10, int best_start) {
    const char* nxdn_patterns[] = {"3131331131", "1313113313"};
    int best = best_start;
    for (int p = 0; p < 2; p++) {
        int ham = frame_sync_hamming_distance_pattern(symbols10, nxdn_patterns[p], 10);
        int scaled_ham = (ham * 24 + 9) / 10;
        if (scaled_ham < best) {
            best = scaled_ham;
        }
    }
    return best;
}

static int
frame_sync_dmr_gfsk_ham(const dsd_opts* opts, const dsd_state* state, const frame_sync_runtime_ctx* rt) {
    if (state->sps_hunt_idx != DSD_FRAME_SYNC_SPS_PROFILE_4800_4 || opts->frame_dmr != 1
        || (rt->ready_windows & FRAME_SYNC_WINDOW_24) == 0) {
        return 24;
    }
    const char* dmr_patterns[] = {DMR_BS_DATA_SYNC, DMR_BS_VOICE_SYNC, DMR_MS_DATA_SYNC, DMR_MS_VOICE_SYNC};
    return frame_sync_best_ham_for_patterns(rt->synctest, dmr_patterns, 4, 24, 24);
}

static int
frame_sync_dpmr_gfsk_ham(const dsd_opts* opts, const dsd_state* state, const frame_sync_runtime_ctx* rt) {
    if (state->sps_hunt_idx != DSD_FRAME_SYNC_SPS_PROFILE_2400_4 || opts->frame_dpmr != 1
        || (rt->ready_windows & FRAME_SYNC_WINDOW_24) == 0) {
        return 24;
    }
    const char* dpmr_patterns[] = {DPMR_FRAME_SYNC_1, DPMR_FRAME_SYNC_4, INV_DPMR_FRAME_SYNC_1, INV_DPMR_FRAME_SYNC_4};
    return frame_sync_best_ham_for_patterns(rt->synctest, dpmr_patterns, 4, 24, 24);
}

static int
frame_sync_nxdn_gfsk_ham(const dsd_opts* opts, const dsd_state* state, const frame_sync_runtime_ctx* rt) {
    if ((rt->ready_windows & FRAME_SYNC_WINDOW_10) == 0) {
        return 24;
    }
    if (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4 && opts->frame_nxdn96 == 1) {
        /* Silent inside a P25p1 frame for the same reason the matcher is. Ten sign-sliced
         * symbols one error from an NXDN word score 3 on the 24-symbol axis these votes are
         * compared on, which is enough to carry the GFSK vote outright -- so P25 payload read
         * through this window walks the demodulator off the chain that is decoding it (#388).
         * Silent for a proved 2400/4 transmission too, whose payload read at 4800 supplies the
         * same misleading score (#445). The 2400/4 branch below is left alone: there the vote
         * is NXDN48's own, cast on the profile its transmission proved. */
        if (dsd_frame_sync_suppress_4800_4_for_p25p1_frame(opts, state)
            || dsd_frame_sync_suppress_4800_4_for_2400_4_transmission(opts, state)) {
            return 24;
        }
        return frame_sync_best_nxdn_scaled_ham(rt->synctest10, 24);
    }
    if (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_2400_4 && opts->frame_nxdn48 == 1) {
        return frame_sync_best_nxdn_scaled_ham(rt->synctest10, 24);
    }
    return 24;
}

static void
frame_sync_update_gfsk_hamming(const dsd_opts* opts, const dsd_state* state, const frame_sync_runtime_ctx* rt) {
    if (opts->mod_cli_lock) {
        return;
    }

    int best_gfsk_ham = frame_sync_dmr_gfsk_ham(opts, state, rt);
    int candidate_ham = frame_sync_dpmr_gfsk_ham(opts, state, rt);
    if (candidate_ham < best_gfsk_ham) {
        best_gfsk_ham = candidate_ham;
    }
    candidate_ham = frame_sync_nxdn_gfsk_ham(opts, state, rt);
    if (candidate_ham < best_gfsk_ham) {
        best_gfsk_ham = candidate_ham;
    }
    int ham_gfsk_cur = atomic_load(&g_ham_gfsk_recent);
    if (best_gfsk_ham < ham_gfsk_cur) {
        atomic_store(&g_ham_gfsk_recent, best_gfsk_ham);
    }
}

#ifdef USE_RADIO
static void
frame_sync_debug_sync_dmr(dsd_opts* opts, dsd_state* state, const frame_sync_runtime_ctx* rt) {
    DSD_FPRINTF(stderr, "[SYNC] pattern=%s expect=%s\n", rt->synctest, P25P1_SYNC);
    if (opts->frame_dmr != 1) {
        return;
    }

    const char* best_name = NULL;
    int best_ham = dmr_best_sync_hamming(rt->synctest, &best_name);
    int rtl_sym_rate = 0;
    int rtl_levels = 0;
    (void)dsd_rtl_stream_metrics_hook_symbol_profile(&rtl_sym_rate, &rtl_levels, NULL);
    double snr_gfsk = dsd_rtl_stream_metrics_hook_snr_gfsk_db();
    DSD_FPRINTF(stderr,
                "[DMRDBG] best=%s ham=%d rf_mod=%d lock=%d mods(c/q/g)=%d/%d/%d "
                "rtl_profile=%d/%d pwr=%.1fdB sql=%.1fdB snr_gfsk=%.1fdB win=%.*s\n",
                best_name ? best_name : "none", best_ham, state->rf_mod, opts->mod_cli_lock, opts->mod_c4fm,
                opts->mod_qpsk, opts->mod_gfsk, rtl_sym_rate, rtl_levels, pwr_to_dB(opts->rtl_pwr),
                pwr_to_dB(opts->rtl_squelch_level), snr_gfsk, 24, rt->synctest);
}

static void
frame_sync_debug_sync_cqpsk(const frame_sync_runtime_ctx* rt) {
    static const int d_rot_map[4] = {1, 3, 0, 2};
    int ham_norm = 0, ham_inv = 0, ham_ident = 0, ham_invert = 0, ham_swap = 0, ham_xor3 = 0, ham_rot = 0;
    for (int k = 0; k < 24; k++) {
        int d = (unsigned char)rt->synctest[k];
        if (d >= '0' && d <= '3') {
            d -= '0';
        }
        int expect_n = P25P1_SYNC[k] - '0';
        int expect_i = INV_P25P1_SYNC[k] - '0';
        ham_norm += (d != expect_n);
        ham_ident += (d != expect_n);
        ham_inv += (d != expect_i);
        int d_inv = (d == 0) ? 2 : (d == 1) ? 3 : (d == 2) ? 0 : 1;
        int d_swap = ((d & 1) << 1) | ((d & 2) >> 1);
        int d_xor3 = d ^ 0x3;
        int d_rot = d_rot_map[d & 0x3];
        ham_invert += (d_inv != expect_n);
        ham_swap += (d_swap != expect_n);
        ham_xor3 += (d_xor3 != expect_n);
        ham_rot += (d_rot != expect_n);
    }
    static int dbg_win = 0;
    if ((++dbg_win % 1200) == 0) {
        DSD_FPRINTF(stderr, "[SYNCDBG] ham(norm=%d inv=%d ident=%d inv2=%d swap=%d xor3=%d rot=%d) win=%.*s\n",
                    ham_norm, ham_inv, ham_ident, ham_invert, ham_swap, ham_xor3, ham_rot, 24, rt->synctest);
    }
}
#endif

static void
frame_sync_debug_sync_window(dsd_opts* opts, dsd_state* state, const frame_sync_runtime_ctx* rt) {
#ifdef USE_RADIO
    static int debug_count = 0;
    const dsdneoRuntimeConfig* cfg_dbg = dsd_neo_get_config();
    if (!cfg_dbg) {
        dsd_neo_config_init();
        cfg_dbg = dsd_neo_get_config();
    }
    int debug_sync = (cfg_dbg && cfg_dbg->debug_sync_enable) ? 1 : 0;
    int debug_cqpsk = (cfg_dbg && cfg_dbg->debug_cqpsk_enable) ? 1 : 0;

    if (debug_sync && (++debug_count % 4800) == 0) {
        frame_sync_debug_sync_dmr(opts, state, rt);
    }

    if (debug_cqpsk && state->rf_mod == 1) {
        frame_sync_debug_sync_cqpsk(rt);
    }
#else
    UNUSED2(opts, state);
    UNUSED(rt);
#endif
}

static int
frame_sync_eval_window(dsd_opts* opts, dsd_state* state, frame_sync_runtime_ctx* rt, time_t now, double nowm) {
    /* Some matchers accept windows shorter than the profile's level ring. Estimate
     * from every sample gathered so far before one of those matchers can return. */
    if (rt->level_count > 0) {
        frame_sync_window_levels(opts, state, rt);
    }
    frame_sync_materialize_ready_windows(rt);
    if (frame_sync_should_skip_snr_or_power_gate(opts, state)) {
        return DSD_SYNC_NONE;
    }

    if ((rt->ready_windows & FRAME_SYNC_WINDOW_24) != 0) {
        frame_sync_debug_sync_window(opts, state, rt);
    }
    frame_sync_update_c4fm_hamming(opts, state, rt);
    frame_sync_update_qpsk_hamming(opts, state, rt);
    frame_sync_update_gfsk_hamming(opts, state, rt);

    frame_sync_match_ctx match_ctx = {
        .opts = opts,
        .state = state,
        .now = now,
        .nowm = nowm,
        .synctest_pos = rt->synctest_pos,
        .lmax = rt->lmax,
        .lmin = rt->lmin,
        .ready_windows = rt->ready_windows,
        .own_symbols = rt->own_count,
        .modulation = rt->modulation,
        .synctest = rt->synctest,
        .synctest8 = rt->synctest8,
        .synctest10 = rt->synctest10,
        .synctest12 = rt->synctest12,
        .synctest16 = rt->synctest16,
        .synctest20 = rt->synctest20,
        .synctest32 = rt->synctest32,
        .synctest48 = rt->synctest48,
        .synctest79 = rt->synctest79,
        .synctest119 = rt->synctest119,
        .history = rt,
        .sign_bits = rt->sign_bits,
        .history_drops = state->frame_sync_carry.drops,
        .dstar_due = rt->dstar_due,
    };
    return frame_sync_try_protocol_matches(&match_ctx);
}

#ifdef DSD_NEO_TEST_HOOKS
int
dsd_frame_sync_test_history_window(const char* symbols, int symbol_count, int window_length, char* out, int out_size) {
    if (!symbols || symbol_count < 0 || !out || out_size < 0) {
        return 0;
    }
    static dsd_opts opts;
    static dsd_state state;
    frame_sync_runtime_ctx rt;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    frame_sync_runtime_init(&rt, &opts, &state);
    for (int i = 0; i < symbol_count; i++) {
        frame_sync_history_push(&rt, symbols[i]);
    }
    return frame_sync_history_materialize(&rt, window_length, out, (size_t)out_size);
}

int
dsd_frame_sync_test_try_protocol_matches(dsd_opts* opts, dsd_state* state, const char* symbols, int symbol_count) {
    if (!opts || !state || !symbols || symbol_count < 0) {
        return DSD_SYNC_NONE;
    }
    frame_sync_runtime_ctx rt;
    frame_sync_runtime_init(&rt, opts, state);
    rt.sign_only = 1;
    for (int i = 0; i < symbol_count; i++) {
        frame_sync_history_push(&rt, symbols[i]);
    }
    /* The window's symbols are the call's own reads, the newest on the symbol clock. */
    rt.read_from_clock =
        state->symbol_clock > (uint64_t)symbol_count ? state->symbol_clock - (uint64_t)symbol_count : 0U;
    frame_sync_materialize_ready_windows(&rt);
    frame_sync_match_ctx match_ctx = {
        .opts = opts,
        .state = state,
        .now = 0,
        .nowm = 0.0,
        .synctest_pos = symbol_count > 0 ? symbol_count - 1 : 0,
        .lmax = state->max,
        .lmin = state->min,
        .ready_windows = rt.ready_windows,
        .own_symbols = rt.own_count,
        .modulation = rt.modulation,
        .synctest = rt.synctest,
        .synctest8 = rt.synctest8,
        .synctest10 = rt.synctest10,
        .synctest12 = rt.synctest12,
        .synctest16 = rt.synctest16,
        .synctest20 = rt.synctest20,
        .synctest32 = rt.synctest32,
        .synctest48 = rt.synctest48,
        .synctest79 = rt.synctest79,
        .synctest119 = rt.synctest119,
        .history = &rt,
        .sign_bits = rt.sign_bits,
        .history_drops = state->frame_sync_carry.drops,
    };
    return frame_sync_try_protocol_matches(&match_ctx);
}

int
dsd_frame_sync_test_eval_window(dsd_opts* opts, dsd_state* state, const char* symbols, const float* levels,
                                int symbol_count) {
    if (!opts || !state || !symbols || !levels || symbol_count < 0) {
        return DSD_SYNC_NONE;
    }

    frame_sync_runtime_ctx rt;
    frame_sync_runtime_init(&rt, opts, state);
    for (int i = 0; i < symbol_count; i++) {
        rt.lbuf[rt.lidx] = levels[i];
        if (rt.level_count < rt.t_max) {
            rt.level_count++;
        }
        rt.lidx = (rt.lidx + 1) % rt.t_max;
        frame_sync_history_push(&rt, symbols[i]);
    }
    rt.synctest_pos = symbol_count > 0 ? symbol_count - 1 : 0;
    return frame_sync_eval_window(opts, state, &rt, 0, 0.0);
}

#endif

static void
frame_sync_advance_sync_window(dsd_opts* opts, dsd_state* state, frame_sync_runtime_ctx* rt) {
    /* One more symbol spent looking for a sync on this profile. Unlike synctest_pos this
     * lives in dsd_state, so returning a sync does not hand the profile a fresh budget. */
    if (state->sps_hunt_counter < INT_MAX) {
        state->sps_hunt_counter++;
    }
    if (rt->synctest_pos < 10200) {
        rt->synctest_pos++;
        return;
    }
    rt->synctest_pos = 0;
    dsd_frame_sync_hook_no_carrier(opts, state);
}

static int
frame_sync_sps_profile_has_candidate(const dsd_opts* opts, int profile_index) {
    if (!opts) {
        return 0;
    }
    switch (profile_index) {
        case DSD_FRAME_SYNC_SPS_PROFILE_4800_4: return frame_sync_opts_has_4800_four_level_mode(opts);
        case DSD_FRAME_SYNC_SPS_PROFILE_2400_4: return opts->frame_nxdn48 == 1 || opts->frame_dpmr == 1;
        case DSD_FRAME_SYNC_SPS_PROFILE_9600_2: return opts->frame_provoice == 1;
        case DSD_FRAME_SYNC_SPS_PROFILE_6000_4: return opts->frame_p25p2 == 1;
        case DSD_FRAME_SYNC_SPS_PROFILE_4800_2: return opts->frame_dstar == 1;
        case DSD_FRAME_SYNC_SPS_PROFILE_18000_4: return opts->frame_tetra == 1;
        default: return 0;
    }
}

/* The enabled profile the plain round-robin steps to from @p current (frame_sync_sps_hunt_next_index()). */
static int
frame_sync_sps_hunt_next_index_after(const dsd_opts* opts, int current) {
    if (current < 0 || current >= DSD_FRAME_SYNC_SPS_PROFILE_COUNT) {
        current = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    }
    int next_idx = (current + 1) % DSD_FRAME_SYNC_SPS_PROFILE_COUNT;
    for (int tries = 0; tries < DSD_FRAME_SYNC_SPS_PROFILE_COUNT; tries++) {
        if (frame_sync_sps_profile_has_candidate(opts, next_idx)) {
            return next_idx;
        }
        next_idx = (next_idx + 1) % DSD_FRAME_SYNC_SPS_PROFILE_COUNT;
    }
    return current;
}

int
frame_sync_sps_hunt_next_index(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state) {
        return DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    }
    return frame_sync_sps_hunt_next_index_after(opts, state->sps_hunt_idx);
}

int
frame_sync_sps_hunt_search_next_index(const dsd_opts* opts, int current) {
    static const int order[] = {
        DSD_FRAME_SYNC_SPS_PROFILE_4800_4, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, DSD_FRAME_SYNC_SPS_PROFILE_2400_4,
        DSD_FRAME_SYNC_SPS_PROFILE_9600_2, DSD_FRAME_SYNC_SPS_PROFILE_4800_2, DSD_FRAME_SYNC_SPS_PROFILE_18000_4,
    };
    const int count = (int)(sizeof(order) / sizeof(order[0]));
    int at = -1;
    for (int i = 0; i < count; i++) {
        if (order[i] == current) {
            at = i;
        }
    }
    for (int step = 1; step <= count; step++) {
        const int idx = order[(at + step + count) % count];
        if (frame_sync_sps_profile_has_candidate(opts, idx)) {
            return idx;
        }
    }
    return -1;
}

/* Whether a Signal search probe identifies an Auto detection, kept for the hunt's step and dwell to read
   (dsd_state::sps_hunt_search_order): asked here, where the hunt changes profile or resets its acquisition, never per
   symbol. */
static void
frame_sync_sample_search_order(const dsd_opts* opts, dsd_state* state) {
    state->sps_hunt_search_order = dsd_frame_sync_hook_signal_search_probe(opts, state) ? 1U : 0U;
}

/*
 * The samples per symbol that dsd_state::samplesPerSymbol stands for when the hunt compares it with each profile's
 * rounded timing. On an RTL output whose rate is not a whole multiple of @p profile_index's symbol rate, the FSK
 * discriminator slicer times each symbol at the floor or the ceiling of the ratio (symbol_rtl_fsk_next_sps(): 12 kHz at
 * 4800/s reads 2,3,2,3,...), so samplesPerSymbol holds the last symbol's length, not the profile's timing. Either length
 * is that profile's timing and reads as its rounded rate; a short symbol is not another profile's timing. Read once per
 * getFrameSync() entry or hunt step, never per symbol.
 */
static int
frame_sync_timing_sps(const dsd_opts* opts, const dsd_state* state, int profile_index, int demod_rate) {
    const int sps = state->samplesPerSymbol;
#ifdef USE_RADIO
    if (opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx && demod_rate > 0) {
        const int symbol_rate_hz = frame_sync_sps_profile_for_index(profile_index)->symbol_rate_hz;
        const int whole = demod_rate / symbol_rate_hz;
        /* The slicer's own clamp: outside 2..63 whole samples it times every symbol alike. */
        if (whole >= 2 && whole < 64 && (demod_rate % symbol_rate_hz) != 0 && (sps == whole || sps == whole + 1)) {
            return dsd_opts_compute_sps_rate(opts, symbol_rate_hz, demod_rate);
        }
    }
#else
    UNUSED(opts);
    UNUSED(profile_index);
    UNUSED(demod_rate);
#endif
    return sps;
}

static int
frame_sync_sps_hunt_next_index_matching_timing(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state) {
        return DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    }

    int current = state->sps_hunt_idx;
    if (current < 0 || current >= DSD_FRAME_SYNC_SPS_PROFILE_COUNT) {
        current = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    }
    if (state->samplesPerSymbol <= 0) {
        return current;
    }

    const int demod_rate = frame_sync_current_demod_rate(opts, state);
    const int timing_sps = frame_sync_timing_sps(opts, state, current, demod_rate);
    int next_idx = (current + 1) % DSD_FRAME_SYNC_SPS_PROFILE_COUNT;
    for (int tries = 0; tries < DSD_FRAME_SYNC_SPS_PROFILE_COUNT; tries++) {
        const frame_sync_sps_profile* profile = frame_sync_sps_profile_for_index(next_idx);
        const int expected_sps = dsd_opts_compute_sps_rate(opts, profile->symbol_rate_hz, demod_rate);
        if (frame_sync_sps_profile_has_candidate(opts, next_idx) && expected_sps == timing_sps) {
            return next_idx;
        }
        next_idx = (next_idx + 1) % DSD_FRAME_SYNC_SPS_PROFILE_COUNT;
    }
    return current;
}

#ifdef DSD_NEO_TEST_HOOKS
int
dsd_frame_sync_test_sps_hunt_profile_count(void) {
    return DSD_FRAME_SYNC_SPS_PROFILE_COUNT;
}

int
dsd_frame_sync_test_sps_hunt_profile_rate(int profile_index) {
    return frame_sync_sps_profile_for_index(profile_index)->symbol_rate_hz;
}

int
dsd_frame_sync_test_sps_hunt_profile_levels(int profile_index) {
    return frame_sync_sps_profile_for_index(profile_index)->levels;
}

int
dsd_frame_sync_test_sps_hunt_profile_has_candidate(const dsd_opts* opts, int profile_index) {
    return frame_sync_sps_profile_has_candidate(opts, profile_index);
}

#endif

static void
frame_sync_apply_sps_profile_timing(const dsd_opts* opts, dsd_state* state, const frame_sync_sps_profile* profile) {
    /* Locked modulation modes may also carry manual timing, notably the experimental -m3 path. */
    if (opts->mod_cli_lock && state->samplesPerSymbol > 0 && state->symbolCenter >= 0
        && state->symbolCenter < state->samplesPerSymbol) {
        return;
    }

    int demod_rate = frame_sync_current_demod_rate(opts, state);
    int sym_rate = profile->symbol_rate_hz;
    const int sps = dsd_opts_compute_sps_rate(opts, sym_rate, demod_rate);
    dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), sym_rate);
    if (opts->verbose > 1 && !dsd_frame_sync_suppress_tcp_no_signal_console(opts, state)) {
        DSD_FPRINTF(stderr, "SPS hunt: trying %d sps (sym=%d, demod=%d)\n", state->samplesPerSymbol, sym_rate,
                    demod_rate);
    }
}

/**
 * @brief Modulation a profile comes up on when the hunt normalises it.
 *
 * Four-level profiles default to C4FM, which is the right guess for a profile the hunt has
 * learned nothing about. Once a P25p1 NID has decoded through the CQPSK chain, though, the
 * 4800/4-level profile has been told which modulation the signal actually uses, and rotating
 * away and back must not throw that away -- otherwise an LSM control channel loses the chain
 * it just decoded on every time the hunt visits another protocol's profile.
 */
static int
frame_sync_sps_profile_normalized_modulation(const dsd_opts* opts, const dsd_state* state,
                                             const frame_sync_sps_profile* profile, int profile_index) {
    const int requested = ((profile_index == DSD_FRAME_SYNC_SPS_PROFILE_4800_4 && opts->frame_p25p1 == 1
                            && state->p25_p1_validated_rf_mod == 1)
                           || profile_index == DSD_FRAME_SYNC_SPS_PROFILE_18000_4)
                              ? 1
                              : 0;
    return dsd_frame_sync_profile_modulation(profile->levels, requested);
}

/**
 * @brief Adopt a profile's modulation and start the vote state over for it.
 *
 * The votes and hamming counters belong to the acquisition that just ended, so they are always
 * cleared. The QPSK dwell is different: it is the grace period a modulation gets before the
 * votes may argue with it, and clearing it under a restored CQPSK would let the SNR bias and
 * the three-vote C4FM re-entry evict that modulation before the first sync of the new dwell
 * could even arrive.
 */
static void
frame_sync_normalize_profile_modulation(dsd_state* state, int normalize, int modulation) {
    if (normalize) {
        state->rf_mod = modulation;
    }
    dsd_frame_sync_reset_mod_state();
    if (normalize && modulation == 1) {
        qpsk_dwell_arm();
    }
}

/* Under DSD_NEO_CQPSK, the modulation of the profile just adopted, before its filter is published: held on one P25 reads,
   a lock's own again off it. A step under a lock, or the profile a start adopts, normalises nothing. */
static void
frame_sync_hold_profile_modulation(const dsd_opts* opts, dsd_state* state) {
#ifdef USE_RADIO
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (cfg && cfg->cqpsk_is_set && opts->audio_in_type == AUDIO_IN_RTL) {
        frame_sync_move_rf_mod(state, frame_sync_modulation_in_force(opts, state));
    }
#else
    UNUSED2(opts, state);
#endif
}

void
frame_sync_apply_sps_hunt_profile(const dsd_opts* opts, dsd_state* state, int next_idx, int preserve_modulation) {
    if (!opts || !state || next_idx < 0 || next_idx >= DSD_FRAME_SYNC_SPS_PROFILE_COUNT) {
        return;
    }

    const frame_sync_sps_profile* profile = frame_sync_sps_profile_for_index(next_idx);
    const int profile_changed = next_idx != state->sps_hunt_idx;
    const int profile_default_modulation = frame_sync_sps_profile_normalized_modulation(opts, state, profile, next_idx);
    const int normalize_profile_modulation = !preserve_modulation && !opts->mod_cli_lock
                                             && state->rf_mod != profile_default_modulation
                                             && (profile_changed || profile->levels == 2);
    if (!profile_changed && !normalize_profile_modulation) {
        return;
    }

    state->sps_hunt_idx = next_idx;
    if (profile_changed) {
        /* The dwell belongs to the profile, so adopting one starts its budget over. That is
         * the defect: left alone, the incoming profile inherits whatever the outgoing one had
         * already spent, and one that arrives a symbol short of the dwell is stepped off again
         * on the very next symbol, because frame_sync_advance_sync_window() bills one symbol
         * per symbol (#394).
         *
         * The measurement anchor moves with the budget so the pair stays consistent, not
         * because it is stale today: every path that reaches here already has a current mark.
         * getFrameSync() runs frame_sync_sps_hunt_note_handler_consumption() -- which
         * re-anchors -- immediately before frame_sync_ensure_enabled_sps_profile(), and the
         * hunt's own call site leaves getFrameSync() through frame_sync_sps_hunt_mark_return()
         * at the same symbolcnt. A fresh budget paired with an anchor taken under the outgoing
         * profile is what would let frame_sync_sps_hunt_note_handler_consumption() credit the
         * new profile for symbols a handler consumed before it was selected, so the two are
         * written together rather than left to each caller to keep in step.
         *
         * This sits here rather than at the call sites so it covers every path through the
         * helper: the hunt itself (which zeroes the counter just before calling), both adopt
         * paths in frame_sync_ensure_enabled_sps_profile(), and any future caller. The guard is
         * load-bearing -- a call that leaves the index alone can still get past the early-out
         * above to normalise a two-level profile's modulation, and that is the same profile
         * spending the same dwell, so its budget must survive. */
        state->sps_hunt_counter = 0;
        state->sps_hunt_symbolcnt_mark = state->symbolcnt;
        /* The refund snapshot belongs to the budget it was taken against. This helper can run
         * after the snapshot has been stamped for the cycle in progress -- both adopt paths in
         * frame_sync_ensure_enabled_sps_profile() do, immediately after
         * frame_sync_sps_hunt_note_handler_consumption() -- so leaving it would let a withheld
         * frame refund the incoming profile to a figure the outgoing one had. */
        state->sps_hunt_counter_at_entry = 0;
        state->p25p1_word_hint_dwell_extra = 0;
    }
    frame_sync_normalize_profile_modulation(state, normalize_profile_modulation, profile_default_modulation);
    if (profile_changed) {
        frame_sync_hold_profile_modulation(opts, state);
        frame_sync_apply_sps_profile_timing(opts, state, profile);
        frame_sync_sample_search_order(opts, state);
    }

#ifdef USE_RADIO
    rtl_maybe_apply_demod_profile(opts, state, profile);
#endif
}

static int
frame_sync_sps_profile_matching_timing(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || state->samplesPerSymbol <= 0) {
        return -1;
    }

    /* On a radio the output rate can have changed under the timing (a P25 grant from a resampled C4FM control channel to a
       CQPSK voice channel, or a tune still in flight): samples per symbol set at the other rate can equal another
       protocol's at the rate in force. The profile in use is the timing's own when the timing was set for its
       symbol rate (dsd_state::symbol_timing_symbol_rate_hz). */
    if (opts->audio_in_type == AUDIO_IN_RTL && frame_sync_sps_profile_has_candidate(opts, state->sps_hunt_idx)
        && frame_sync_sps_profile_for_index(state->sps_hunt_idx)->symbol_rate_hz
               == state->symbol_timing_symbol_rate_hz) {
        return state->sps_hunt_idx;
    }

    const int demod_rate = frame_sync_current_demod_rate(opts, state);
    int matching_profile = -1;
    int matching_level_profile = -1;
    const int current_levels = frame_sync_sps_profile_for_index(state->sps_hunt_idx)->levels;
    const int timing_sps = frame_sync_timing_sps(opts, state, state->sps_hunt_idx, demod_rate);
    for (int profile_index = 0; profile_index < DSD_FRAME_SYNC_SPS_PROFILE_COUNT; profile_index++) {
        if (!frame_sync_sps_profile_has_candidate(opts, profile_index)) {
            continue;
        }
        const frame_sync_sps_profile* profile = frame_sync_sps_profile_for_index(profile_index);
        const int expected_sps = dsd_opts_compute_sps_rate(opts, profile->symbol_rate_hz, demod_rate);
        if (expected_sps != timing_sps) {
            continue;
        }
        if (profile_index == state->sps_hunt_idx) {
            return profile_index;
        }
        if (matching_profile < 0) {
            matching_profile = profile_index;
        }
        if (matching_level_profile < 0 && profile->levels == current_levels) {
            /* Shared-rate profiles can have identical timing; retain the current symbol-level selection. */
            matching_level_profile = profile_index;
        }
    }
    return matching_level_profile >= 0 ? matching_level_profile : matching_profile;
}

void
frame_sync_ensure_enabled_sps_profile(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    const int timing_profile = frame_sync_sps_profile_matching_timing(opts, state);
    if (timing_profile >= 0 && timing_profile != state->sps_hunt_idx) {
        /* Presets may select both timing and modulation before frame sync starts. */
        frame_sync_apply_sps_hunt_profile(opts, state, timing_profile, 1);
    }
    if (frame_sync_sps_profile_has_candidate(opts, state->sps_hunt_idx)) {
        frame_sync_apply_sps_hunt_profile(opts, state, state->sps_hunt_idx, 0);
        return;
    }
    for (int profile_index = 0; profile_index < DSD_FRAME_SYNC_SPS_PROFILE_COUNT; profile_index++) {
        if (frame_sync_sps_profile_has_candidate(opts, profile_index)) {
            frame_sync_apply_sps_hunt_profile(opts, state, profile_index, 0);
            return;
        }
    }
}

/** @brief Symbols a profile is owed before the hunt may leave it. */
static int
frame_sync_sps_hunt_dwell_symbols(const dsd_opts* opts, const dsd_state* state) {
    int passes = dsd_frame_sync_sps_hunt_dwell_passes(opts, state);
    if (passes < 1) {
        passes = 1;
    }
    /* Non-zero only on the 4800/4 dwell a P25p1 word hint opened (frame_sync_p25p1_word_hint_step()). */
    return (passes * DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS) + state->p25p1_word_hint_dwell_extra;
}

/**
 * @brief Debit what the last frame handler consumed from the hunt's budget.
 *
 * Called on entry to getFrameSync(), where dsd_state::symbolcnt has advanced by exactly the
 * symbols one protocol handler took since the previous return. The budget is a net count of
 * symbols the search burned that no frame handler claimed. A profile carrying traffic sits
 * at zero -- its handlers take a frame's worth between syncs that arrive a few symbols
 * apart -- while a profile matching nothing spends its dwell at one symbol per symbol.
 *
 * Credit is per sync and floored at DSD_FRAME_SYNC_MIN_FRAME_SYMBOLS. A handler that returns
 * inside that did not decode a frame; it recognised a marker and bailed, and buys nothing.
 * The floor is what keeps the rule independent of how often an unproductive matcher fires.
 * Crediting an accumulator instead made the dwell a function of that cadence -- a matcher
 * firing every few symbols, the shape an alternating bit-sync run on any other protocol
 * presents, banked a refund faster than the search could spend the budget and pinned the
 * profile for good (#388).
 *
 * Size alone cannot separate a decoded frame from a block skipped on a sync no CRC would
 * accept, so a handler that ran a check and failed it says so: processFrame() leaves its
 * dsd_frame_verdict in dsd_state::sps_hunt_last_frame_verdict, and an unproductive one is
 * refused the debit however much it took (#391). Where the check is per transmission rather
 * than per frame the protocol reports a sticky verdict instead, so a frame that fails its own
 * check inside a confirmed transmission still counts -- D-STAR voice and ProVoice were the
 * last two with no verdict at any point and now confirm this way (#421). The verdict is
 * default-productive, so every handler that still reports nothing -- DMR, P25 Phase 2, dPMR
 * and X2-TDMA, which is the whole of the set that does not -- buys dwell in proportion to
 * what it swallowed, as before.
 *
 * Consumption credit answers "how much of this profile's time went somewhere", which is not
 * the same question as "is this the right profile". A P25p1 control channel reads 134
 * symbols of a ~180-symbol TSDU slot -- it stops on the standard's last-block bit, not on a
 * budget -- so a decoded frame cannot get ahead of the slot it sat in, and the floor at zero
 * denies it a reserve to spend on the failures between. Runs of failing NIDs then rotated
 * the hunt off a control channel it was decoding (#400). A handler whose own check proves
 * the profile says so with DSD_FRAME_VERDICT_PROFILE_PROVEN, and the dwell restarts outright
 * -- the same thing a profile change does (#415), and for the same reason: this profile is
 * starting its dwell over, not being paid for a frame.
 *
 * Restarting cannot re-open #388 the way an accumulator did. Zero is the floor the credit
 * path already has, so nothing banks: holding a profile takes evidence recurring inside every
 * dwell, and one false proof buys exactly one dwell. Values are compared as literals because
 * the DSP layer includes no engine headers; anything this does not recognise is refused
 * credit, so an unhandled verdict degrades toward rotating rather than toward pinning.
 *
 * A withheld frame is measured by neither rule, because the engine declined to run the
 * handler at all: trunked DMR skips the MS paths, and a frame the retune generation makes
 * undispatchable skips processFrame(). Consumption is zero on both, so the credit path
 * refuses the debit at its size floor and the search that found the sync stands charged --
 * which is what rotated the hunt off channels the engine had just tuned (#392). The cycle is
 * made neutral instead: the counter goes back to what it was when the cycle began. Not
 * credit, because the reason for declining is about the engine's state and says nothing
 * about the profile; and not a reserve, because a refund can only reach the value it
 * started from.
 */
static void
frame_sync_sps_hunt_note_handler_consumption(dsd_state* state) {
    /* DSD_FRAME_VERDICT_* (engine/protocol_dispatch.h): 0 productive, 1 unproductive,
     * 2 profile proven, 3 withheld. Kept in step by FRAME_SYNC_SPS_HUNT_FALSE_SYNC, which
     * drives this through getFrameSync() with the enumerators themselves. */
    const int verdict = state->sps_hunt_last_frame_verdict;
    const int proven = verdict == 2;
    const int withheld = verdict == 3;
    const int unproductive = verdict != 0 && !proven && !withheld;
    /* One verdict answers for one handler call. processFrame() already re-stamps the field
     * on every dispatch, so this is belt and braces for the entries no handler precedes --
     * a no-sync return, or a frame the retune generation made undispatchable -- where a
     * stale verdict would be read against consumption that is not the handler's. */
    state->sps_hunt_last_frame_verdict = 0;

    /* Both operands wrap at 2^32, so this modular difference stays exact when the free-running
     * symbol counter rolls over mid-measurement. */
    uint32_t consumed = state->symbolcnt - state->sps_hunt_symbolcnt_mark;
    if (consumed > (uint32_t)INT_MAX) {
        /* symbolcnt went backwards, so an unrelated subsystem zeroed it rather than a
         * handler having consumed 4 billion symbols: nxdn_reset_after_cac_fail(), or
         * initState() on an in-process restart. Credit nothing; the mark below re-anchors
         * the measurement on the next call. (The datascope times its refresh from its own
         * mark and leaves the count running.) */
        consumed = 0;
    }
    if (proven) {
        /* The handler's check, not the measurement, is what carries this: a proof holds
         * however few symbols the frame took to read, so the size floor and the backwards-
         * jump guard above -- both of which exist to keep consumption honest -- have no say
         * in it. */
        state->sps_hunt_counter = 0;
        state->p25p1_word_hint_dwell_extra = 0;
    } else if (withheld) {
        /* Hand back this cycle's search and nothing else. Charging happens only inside
         * frame_sync_advance_sync_window(), between the snapshot below being stamped and
         * this read, so the snapshot is exactly what the counter held before the search
         * that produced the withheld frame.
         *
         * Clamped rather than assigned, because the counter can legitimately be lower than
         * the snapshot by now: a profile change, a retune, or a trunk-scan target switch
         * inside dsd_trunk_scan_hook_tick() can zero it in between, and the last of those
         * can even leave this stamp landing on a different target's budget. Every one of
         * those is a reset this has no business undoing, so the refund is only ever allowed
         * to lower the counter -- worst case it does nothing. */
        if (state->sps_hunt_counter > state->sps_hunt_counter_at_entry) {
            state->sps_hunt_counter = state->sps_hunt_counter_at_entry;
        }
    } else if (!unproductive && consumed >= (uint32_t)DSD_FRAME_SYNC_MIN_FRAME_SYMBOLS) {
        /* dsd_state::sps_hunt_counter only ever counts up from zero, so this is exact.
         * Sites outside the hunt park a profile by zeroing it; the floor at zero means
         * consumption measured across such a reset cannot drive it negative. */
        const uint32_t counter = (uint32_t)state->sps_hunt_counter;
        state->sps_hunt_counter = (int)(consumed >= counter ? 0U : counter - consumed);
    }
    state->sps_hunt_symbolcnt_mark = state->symbolcnt;
    state->sps_hunt_counter_at_entry = state->sps_hunt_counter;
}

#ifdef DSD_NEO_TEST_HOOKS
void
dsd_frame_sync_test_sps_hunt_note_handler_consumption(dsd_state* state) {
    frame_sync_sps_hunt_note_handler_consumption(state);
}
#endif

/** @brief Remember where the handler starts consuming, so the next call can measure it. */
static void
frame_sync_sps_hunt_mark_return(dsd_state* state) {
    state->sps_hunt_symbolcnt_mark = state->symbolcnt;
}

void
dsd_frame_sync_sps_hunt_restart_dwell(dsd_state* state) {
    if (!state) {
        return;
    }
    state->sps_hunt_counter = 0;
    state->sps_hunt_symbolcnt_mark = state->symbolcnt;
    state->sps_hunt_counter_at_entry = 0;
    state->p25p1_word_hint_dwell_extra = 0;
}

/**
 * @brief Spend alternate 4800/4-level dwells watching for P25p1 on the CQPSK chain.
 *
 * A P25p1 FDMA signal cannot argue its way onto CQPSK passively. Both passive routes are
 * structurally closed: while the CQPSK chain is off the front end runs the FM discriminator, so
 * the QPSK SNR estimate comes from a constellation ring fed raw un-derotated, un-timed IQ and
 * never clears the entry margin; and the sync-hamming candidate scores a superset of the C4FM
 * hypotheses, so an LSM signal -- which decodes its sync words unrotated through the
 * discriminator -- ties rather than wins, and the override only moves on a strict improvement.
 *
 * So the decision is made by trying it. This runs only where a dwell has already expired with
 * nothing productive decoded, which is exactly where the hunt was going to leave this profile
 * anyway: a control channel that is decoding never gets here, because its handlers keep the
 * dwell counter spent. Whichever chain then starts decoding P25p1 frames keeps the profile,
 * because frame_sync_hold_validated_p25p1_modulation() stops the votes from arguing with it --
 * after one comparison with the other chain (frame_sync_p25p1_mod_compare_note()), because a
 * chain that decodes part of an LSM signal decodes too.
 */
/* The 4800/4 dwell that just expired on @p expired_dwell_rf_mod decoded nothing: withdraw the evidence that put the
 * profile on that chain. This judges the dwell that ended, not the one about to start. */
static void
frame_sync_p25p1_withdraw_disproved_chain(dsd_state* state, int expired_dwell_idx, int expired_dwell_rf_mod) {
    if (expired_dwell_idx != DSD_FRAME_SYNC_SPS_PROFILE_4800_4) {
        return;
    }
    /* A learned CQPSK chain producing nothing is disproved, rather than let the restore keep handing the profile back
     * to it. */
    if (expired_dwell_rf_mod == 1 && state->p25_p1_validated_rf_mod == 1) {
        state->p25_p1_validated_rf_mod = -1;
        state->p25_p1_mod_compare.verdict_valid = 0;
        dsd_frame_sync_p25p1_mod_compare_publish(state);
    }
    /* A comparison's verdict is withdrawn the same way, whichever chain it chose: a C4FM verdict left standing would
     * stop a carrier C4FM reads in part from ever being compared again. */
    if (state->p25_p1_mod_compare.verdict_valid && state->p25_p1_mod_compare.verdict_rf_mod == expired_dwell_rf_mod) {
        state->p25_p1_mod_compare.verdict_valid = 0;
    }
}

static void
frame_sync_maybe_probe_p25p1_cqpsk(const dsd_opts* opts, dsd_state* state, int preserve_modulation,
                                   int expired_dwell_idx, int expired_dwell_rf_mod) {
    if (preserve_modulation || opts->mod_cli_lock || opts->frame_p25p1 != 1
        || frame_sync_held_chain(opts, state, state->sps_hunt_idx) == 0) {
        return;
    }
    if (opts->audio_in_type != AUDIO_IN_RTL || !state->rtl_ctx) {
        return;
    }
    frame_sync_p25p1_withdraw_disproved_chain(state, expired_dwell_idx, expired_dwell_rf_mod);
    if (state->sps_hunt_idx != DSD_FRAME_SYNC_SPS_PROFILE_4800_4) {
        return;
    }
    if (state->p25_p1_validated_rf_mod == 1) {
        return;
    }

    /* Own both directions. A profile the hunt re-enters at its own index is not normalised --
     * frame_sync_apply_sps_hunt_profile() returns early when neither the index nor a binary
     * profile forces its hand -- so without handing the chain back here a probe that decoded
     * nothing would keep it for good. */
    const int probe_qpsk = state->p25_p1_mod_probe_next_qpsk ? 1 : 0;
    state->p25_p1_mod_probe_next_qpsk = !probe_qpsk;
    if (state->rf_mod == probe_qpsk) {
        return;
    }

    frame_sync_move_rf_mod(state, probe_qpsk);
    state->p25_p1_mod_probe_active = 1;
    if (probe_qpsk) {
        qpsk_dwell_arm();
    }
#ifdef USE_RADIO
    rtl_maybe_apply_active_demod_profile(opts, state);
#endif
}

/* Put the 4800/4 profile on one P25p1 chain, as the probe above does. */
void
frame_sync_p25p1_set_chain(const dsd_opts* opts, dsd_state* state, int chain) {
    /* A chain step restarts what the P25p1 frames are read on, whichever way it goes. */
    dsd_state_forget_p25p1_sync_anchor(state);
    frame_sync_move_rf_mod(state, chain);
    if (chain == 1) {
        qpsk_dwell_arm();
    } else {
        qpsk_dwell_disarm();
    }
#ifdef USE_RADIO
    rtl_maybe_apply_active_demod_profile(opts, state);
#else
    UNUSED(opts);
#endif
}

/* A P25p1 chain step begins: the P25 SM tick guard, under which the watchdog tunes, is taken (re-entrant;
 * *@p taken for frame_sync_p25p1_chain_step_end()), and a tune it made before the guard was ours is reconciled first
 * (dsd_frame_sync_apply_off_thread_tunes()). 1 when one was: the tune moved the receiver and the chain under the step,
 * which then stands down. See frame_sync_p25p1_compare.c for the serialization rule. */
static int
frame_sync_p25p1_chain_step_begin(const dsd_opts* opts, dsd_state* state, int* taken) {
    *taken = dsd_frame_sync_hook_tick_guard_enter();
    return dsd_frame_sync_apply_off_thread_tunes(opts, state);
}

static void
frame_sync_p25p1_chain_step_end(int taken) {
    dsd_frame_sync_hook_tick_guard_leave(taken);
}

/* Where a comparison may run at all: the places the probe can switch the chain (an unlocked RTL session with P25p1 on,
 * on the 4800/4 profile), and not on a trunked voice channel, whose profile the grant chose. */
static int
frame_sync_p25p1_mod_compare_allowed(const dsd_opts* opts, const dsd_state* state) {
    return !opts->mod_cli_lock && opts->frame_p25p1 == 1 && opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx
           && state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4
           && !(opts->trunk_enable == 1 && opts->trunk_is_tuned == 1)
           && frame_sync_held_chain(opts, state, DSD_FRAME_SYNC_SPS_PROFILE_4800_4) != 0;
}

/* The other chain's pass was the decoder's own experiment, not the profile failing: the dwell gets back what that pass
 * searched, and nothing it had spent before. */
static void
frame_sync_p25p1_mod_compare_refund(dsd_state* state) {
    const dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    if (cmp->phase == 2 && state->sps_hunt_counter > cmp->counter_at_trial) {
        state->sps_hunt_counter = cmp->counter_at_trial;
    }
}

/* End a comparison without a verdict. The learned modulation the other chain's frames overwrote goes back to the
 * leading chain when @p restore_learned, and so does the demodulator when @p restore_chain says it is still the
 * comparison's to set (the profile, a lock or a trunked tune may own it now). A tune ends one with
 * dsd_frame_sync_p25p1_mod_compare_end_for_tune() instead, which leaves the front end to the tune. */
static void
frame_sync_p25p1_mod_compare_abort(const dsd_opts* opts, dsd_state* state, int restore_learned, int restore_chain) {
    dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    /* The stamp is consumed with or without a comparison: a boundary (an acquisition reset, a profile change) leaves
     * none for the next carrier's hunt to open one from. */
    cmp->seen_symbolcnt = state->p25_p1_validated_symbolcnt;
    if (cmp->phase == 0) {
        return;
    }
    const int leader = frame_sync_p25p1_mod_compare_leader(state);
    if (restore_learned) {
        state->p25_p1_validated_rf_mod = leader;
    }
    cmp->seen_symbolcnt = state->p25_p1_validated_symbolcnt;
    if (restore_chain && state->rf_mod != leader) {
        frame_sync_p25p1_set_chain(opts, state, leader);
    }
    frame_sync_p25p1_mod_compare_end(state);
}

/* Settle the comparison on @p winner: the chain the profile keeps, and the learned modulation. */
static void
frame_sync_p25p1_mod_compare_settle(const dsd_opts* opts, dsd_state* state, int winner) {
    dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    if (state->rf_mod != winner) {
        frame_sync_p25p1_set_chain(opts, state, winner);
    }
    /* The verdict is what the signal is, as a decoded NID is: the learned modulation the hold, the hunt's restore and
     * the trunk retunes read. Stamped now, so a CQPSK winner is held from here. */
    state->p25_p1_validated_rf_mod = winner;
    state->p25_p1_validated_symbolcnt = state->symbolcnt;
    /* The stamp is the verdict's, not a frame's: the next entry must not read it as one. */
    cmp->seen_symbolcnt = state->p25_p1_validated_symbolcnt;
    cmp->verdict_valid = 1;
    cmp->verdict_rf_mod = winner;
    frame_sync_p25p1_mod_compare_end(state);
}

/* The current pass read the carrier whole up to now: no frame went by unread between its frames (@p missed), and it is
 * not a frame's length or more past its last one. */
static int
frame_sync_p25p1_mod_compare_pass_read_whole(const dsd_state* state, int missed) {
    const dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    return !missed && (uint32_t)(state->symbolcnt - cmp->last_frame_end) < cmp->last_frame_read;
}

/* The other chain's pass is over: refund it to the dwell and settle on the chain it chose. */
static void
frame_sync_p25p1_mod_compare_decide(const dsd_opts* opts, dsd_state* state) {
    const dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    frame_sync_p25p1_mod_compare_refund(state);
    /* The CQPSK chain's pass starts cold, where the incumbent's started on a frame its chain had read: its loops can
     * spend most of the pass settling, syncing every slot while the NIDs fail (its first NID came up to 1155 symbols
     * after the step on site A). So a CQPSK pass is judged as the incumbent's was, from its own first frame:
     * two or more frames read whole from there to the pass's end take the profile, whatever the totals say, since the
     * incumbent's pass did not read whole (or there would be no trial). The C4FM chain has nothing to settle: on the
     * carriers it reads whole, its first NID came within a slot or two of a step (33 to 211 symbols). A C4FM pass whose
     * first frame comes late is reading part of the carrier, as C4FM does on an LSM simulcast one, and two frames it
     * caught at the end say nothing against a CQPSK incumbent that read most of its pass: it wins on its total
     * alone. */
    if (cmp->incumbent_rf_mod == 0 && cmp->trial_frames > 1
        && frame_sync_p25p1_mod_compare_pass_read_whole(state, cmp->trial_missed)) {
        frame_sync_p25p1_mod_compare_settle(opts, state, !cmp->incumbent_rf_mod);
        return;
    }
    const int winner = frame_sync_p25p1_mod_compare_leader(state);
    /* A verdict needs the winner to have validated something in its own pass: the other chain wins only by reading
     * more than the incumbent, but an incumbent whose only frame was the one that opened the comparison -- the
     * transmission ended, or one isolated NID decoded -- proved nothing against a pass over silence. */
    if (winner == cmp->incumbent_rf_mod && cmp->incumbent_frames == 0) {
        frame_sync_p25p1_mod_compare_abort(opts, state, 1, 1);
        return;
    }
    frame_sync_p25p1_mod_compare_settle(opts, state, winner);
}

/* A frame whose NID decoded on the chain the demodulator is on opens a comparison, unless that chain is the one a
 * verdict chose: its chain gets one search pass from the frame's sync, which @p consumed symbols back. */
static int
frame_sync_p25p1_mod_compare_open_due(const dsd_opts* opts, const dsd_state* state) {
    const dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    return frame_sync_p25p1_mod_compare_allowed(opts, state) && (state->rf_mod == 0 || state->rf_mod == 1)
           && state->p25_p1_validated_rf_mod == state->rf_mod
           && !(cmp->verdict_valid && cmp->verdict_rf_mod == state->rf_mod);
}

static void
frame_sync_p25p1_mod_compare_open(const dsd_opts* opts, dsd_state* state, uint32_t consumed) {
    dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    if (!frame_sync_p25p1_mod_compare_open_due(opts, state)) {
        return;
    }
    cmp->phase = 1;
    cmp->incumbent_rf_mod = state->rf_mod;
    cmp->incumbent_read = consumed;
    cmp->incumbent_frames = 0;
    cmp->incumbent_missed = 0;
    cmp->last_frame_end = state->symbolcnt;
    cmp->last_frame_read = consumed;
    cmp->trial_read = 0;
    cmp->trial_frames = 0;
    cmp->trial_missed = 0;
    cmp->window_start = state->symbolcnt - consumed;
    cmp->carrier_seq = state->carrier_seq;
    cmp->verdict_valid = 0;
    state->p25_p1_mod_probe_active = 1;
    dsd_frame_sync_p25p1_mod_compare_publish(state);
}

/* A frame validated in the current pass, @p consumed symbols long, counts for that pass's chain if it came on it. Each
 * pass also notes a search after one of its frames at least as long as the frame: a frame went by unread. The
 * incumbent's pass runs from the frame that opened it, the other chain's from its own first frame. */
static void
frame_sync_p25p1_mod_compare_count_frame(dsd_state* state, uint32_t consumed) {
    dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    const int incumbent_pass = cmp->phase == 1;
    const int window_chain = incumbent_pass ? cmp->incumbent_rf_mod : !cmp->incumbent_rf_mod;
    if (state->p25_p1_validated_rf_mod != window_chain) {
        return;
    }
    /* The search before the other chain's first frame is its cold start, not a frame gone by. */
    const uint32_t search = (state->symbolcnt - consumed) - cmp->last_frame_end;
    const int missed =
        (incumbent_pass || cmp->trial_frames > 0) && search <= (uint32_t)INT_MAX && search >= cmp->last_frame_read;
    cmp->last_frame_end = state->symbolcnt;
    cmp->last_frame_read = consumed;
    if (!incumbent_pass) {
        if (missed) {
            cmp->trial_missed = 1;
        }
        cmp->trial_read += consumed;
        cmp->trial_frames++;
        dsd_frame_sync_p25p1_mod_compare_publish(state);
        return;
    }
    if (missed) {
        cmp->incumbent_missed = 1;
    }
    cmp->incumbent_read += consumed;
    cmp->incumbent_frames++;
}

/* The incumbent's pass is over: a pass that read the carrier whole keeps its chain, any other puts the other chain on
 * for a pass of its own. */
static void
frame_sync_p25p1_mod_compare_end_incumbent_pass(const dsd_opts* opts, dsd_state* state) {
    dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    /* A pass that let a frame go by unread does not keep it, nor does one that ends a frame's length or more after its
     * last validated frame. A pass whose only frame is the one that opened the comparison has measured nothing: a long
     * opening frame (a data PDU) can fill most of it, and the search after it may hold a sync that never validated. */
    if (cmp->incumbent_frames > 0 && frame_sync_p25p1_mod_compare_pass_read_whole(state, cmp->incumbent_missed)) {
        frame_sync_p25p1_mod_compare_settle(opts, state, cmp->incumbent_rf_mod);
        return;
    }
    cmp->phase = 2;
    cmp->trial_read = 0;
    cmp->trial_frames = 0;
    cmp->trial_missed = 0;
    cmp->window_start = state->symbolcnt;
    cmp->counter_at_trial = state->sps_hunt_counter;
    frame_sync_p25p1_set_chain(opts, state, !cmp->incumbent_rf_mod);
    dsd_frame_sync_p25p1_mod_compare_publish(state);
}

/* frame_sync_p25p1_mod_compare_note()'s step, under the tick guard: open, count, end a pass, settle or abort. */
static void
frame_sync_p25p1_mod_compare_step(const dsd_opts* opts, dsd_state* state, int validated_now, uint32_t consumed) {
    const dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    if (cmp->phase == 0) {
        /* Only a frame read whole opens one: a stamp with nothing read since the mark is no frame of this hunt. */
        if (validated_now && consumed > 0U) {
            frame_sync_p25p1_mod_compare_open(opts, state, consumed);
        }
        return;
    }
    if (!frame_sync_p25p1_mod_compare_allowed(opts, state)) {
        frame_sync_p25p1_mod_compare_abort(opts, state, 1, 0);
        return;
    }
    if (state->carrier_seq != cmp->carrier_seq) {
        frame_sync_p25p1_mod_compare_abort(opts, state, 1, 1);
        return;
    }
    if (validated_now) {
        frame_sync_p25p1_mod_compare_count_frame(state, consumed);
    }
    if ((uint32_t)(state->symbolcnt - cmp->window_start) < (uint32_t)DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS) {
        return;
    }
    if (cmp->phase == 1) {
        frame_sync_p25p1_mod_compare_end_incumbent_pass(opts, state);
        return;
    }
    frame_sync_p25p1_mod_compare_decide(opts, state);
}

/**
 * @brief Compare the two P25p1 chains once per acquisition, on validated frames.
 *
 * The probe above settles the chain by trying one and keeping it if it decodes, which assumes a wrong chain decodes
 * nothing. On an LSM simulcast carrier both decode, at different rates -- C4FM read about half the 769 MHz control
 * channel's TSBKs the CQPSK chain reads, and a sixth of the simulcast fixture's -- and whichever the alternation
 * offered first kept the profile for as long as the carrier stayed up, because its own proofs keep the dwell from
 * ever expiring into another probe.
 *
 * So the first NID-decoded frame on 4800/4 opens a comparison, measured in what matters: the symbols validated P25p1
 * frames read (a frame whose NID decoded, which dispatch stamps in p25_p1_validated_symbolcnt; its size is what its
 * handler consumed). Its chain gets one search pass of symbols from that frame's sync. A P25p1 carrier sends its
 * frames back to back -- a control channel a TSDU per slot, a call LDU after LDU -- so a chain reading all of it
 * finds each frame's sync within a frame of the last one's end: a one-block TSDU reads 134 symbols of its 180-symbol
 * slot and the search to the next is 46. A search after a validated frame at least as long as that frame, before the
 * next one or the pass's end, means a frame went by unread. A pass with no such gap keeps its chain with no trial, so
 * a carrier one chain reads whole pays nothing; a pass with one gives the other chain a pass of its own. That pass
 * starts cold, where the incumbent's started on a frame its chain had read, and the CQPSK chain can spend most of it
 * settling, so a CQPSK pass is judged as the incumbent's was, from its own first frame: read whole from there to the
 * pass's end (two frames or more), it takes the profile. The C4FM chain settles within a slot, so a C4FM pass, and a
 * CQPSK one that does not read whole, take it only by reading strictly more. The probe's trial flag keeps the votes off
 * both passes, and the dwell gets back what the other chain's pass searched.
 *
 * The winner becomes the learned modulation, and a frame on the chain a comparison chose opens no other, so a control
 * channel the session returns to is not compared again until that knowledge is withdrawn (a dwell on that chain that
 * decodes nothing, an acquisition reset that forgets it). A verdict needs the winner to have validated a frame in its
 * own pass; an incumbent whose only frame opened the comparison ends it with nothing decided. A carrier boundary, a
 * profile change, a lock, a trunked tune, a dwell expiry or an acquisition reset ends a comparison without a verdict,
 * and every engine tune ends one first on the chain leading so far (dsd_frame_sync_p25p1_mod_compare_end_for_tune()).
 * Runs on getFrameSync() entry, before the hunt's own accounting re-anchors the consumption mark, and where the
 * other chain's pass runs out inside a call (frame_sync_p25p1_mod_compare_trial_pass_ended()): per symbol, one
 * phase check.
 */
void
frame_sync_p25p1_mod_compare_note(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    int validated_now = state->p25_p1_validated_symbolcnt != cmp->seen_symbolcnt;
    cmp->seen_symbolcnt = state->p25_p1_validated_symbolcnt;
    /* A stamp read across a carrier boundary may be the carrier left's: it opens nothing (a comparison running ends at
     * the boundary below). The next frame of the carrier reached opens one. */
    if (cmp->seen_carrier_seq != state->carrier_seq) {
        cmp->seen_carrier_seq = state->carrier_seq;
        validated_now = 0;
    }
    if (cmp->phase == 0 && !validated_now) {
        return;
    }
    /* What the last frame's handler read, measured as frame_sync_sps_hunt_note_handler_consumption() measures it. */
    uint32_t consumed = state->symbolcnt - state->sps_hunt_symbolcnt_mark;
    if (consumed > (uint32_t)INT_MAX) {
        consumed = 0;
    }

    /* Nothing to do on most frames: no comparison, and none this frame opens. */
    if (cmp->phase == 0 && (consumed == 0U || !frame_sync_p25p1_mod_compare_open_due(opts, state))) {
        return;
    }
    int taken = 0;
    if (!frame_sync_p25p1_chain_step_begin(opts, state, &taken)) {
        frame_sync_p25p1_mod_compare_step(opts, state, validated_now, consumed);
    }
    frame_sync_p25p1_chain_step_end(taken);
}

/**
 * @brief Give the second half of a CQPSK trial's dwell back to C4FM and the votes.
 *
 * The CQPSK chain cannot read DMR, NXDN96, YSF or M17, and the trial keeps the votes off it, so a session that also
 * decodes those spent every other 4800/4 dwell deaf to them: a DMR carrier arriving in one waited out the dwell and a
 * whole rotation behind it. The trial is there for a P25p1 signal that cannot argue its way onto CQPSK, and one that
 * decodes on the chain does so within a frame (a TSDU every ~180 symbols, an LDU every 864), so the second half of a
 * trial that has validated nothing buys it nothing. From half the dwell on, the demodulator goes back to C4FM with the
 * votes free, and the profile keeps the rest of its dwell. P25p1 alone keeps the whole trial, and so does a trunk-scan
 * target's (frame_sync_trunk_scan_p25p1_trial()), whose schedule budgets each demodulator a dwell of its own. A chain
 * comparison is not a trial: it runs on evidence and ends on its own.
 *
 * A step for the caller's sync window, like any change of demodulator under it, but not a no-sync exit: the dwell goes
 * on, so the P25 SM's no-sync accounting and noCarrier() are not owed. Running them here would end calls and reset the
 * decoder's frame state halfway through a dwell that has not expired (FRAME_SYNC_HUNT_CHAIN_HANDBACK).
 */
static int
frame_sync_p25p1_cqpsk_trial_half_dwell_due(const dsd_opts* opts, const dsd_state* state, int dwell) {
    /* Nor on a trunked voice channel the engine tuned, whose chain the grant's tune chose, as a full dwell expiry
     * holds the profile there (frame_sync_no_sync_sps_hunt_expire()). */
    if (opts->mod_cli_lock || (opts->trunk_enable == 1 && opts->trunk_is_tuned == 1) || !state->p25_p1_mod_probe_active
        || state->rf_mod != 1 || state->p25_p1_mod_compare.phase != 0
        || state->sps_hunt_idx != DSD_FRAME_SYNC_SPS_PROFILE_4800_4 || state->sps_hunt_counter < dwell / 2
        || state->sps_hunt_counter >= dwell) {
        return 0;
    }
    return (opts->frame_dmr == 1 || opts->frame_nxdn96 == 1 || opts->frame_ysf == 1 || opts->frame_m17 == 1)
           && !frame_sync_trunk_scan_p25p1_trial(opts, state);
}

static int
frame_sync_p25p1_cqpsk_trial_half_dwell(const dsd_opts* opts, dsd_state* state, int dwell) {
    if (!frame_sync_p25p1_cqpsk_trial_half_dwell_due(opts, state, dwell)) {
        return 0;
    }
    /* A chain step: a tune reconciled first moved the chain under it, and the window is rebuilt for that instead. */
    int taken = 0;
    if (!frame_sync_p25p1_chain_step_begin(opts, state, &taken)) {
        state->p25_p1_mod_probe_active = 0;
        frame_sync_p25p1_set_chain(opts, state, 0);
    }
    frame_sync_p25p1_chain_step_end(taken);
    return FRAME_SYNC_HUNT_CHAIN_HANDBACK;
}

/* The P25p1 frame sync word @p window, the hunt's last 24 x @p stride sign-sliced symbols, holds on the last of every
 * @p stride window symbols: DSD_SYNC_P25P1_POS or _NEG, else DSD_SYNC_NONE. On 9600/2 that reads one of each C4FM
 * symbol's two readings, and the window's slide by a symbol reads the other. */
static int
frame_sync_window_p25p1_word(const char* window, int stride) {
    static const char* const k_words[2] = {P25P1_SYNC, INV_P25P1_SYNC};
    static const int k_types[2] = {DSD_SYNC_P25P1_POS, DSD_SYNC_P25P1_NEG};
    for (int w = 0; w < 2; w++) {
        int i = 0;
        while (i < 24 && window[(i * stride) + stride - 1] == k_words[w][i]) {
            i++;
        }
        if (i == 24) {
            return k_types[w];
        }
    }
    return DSD_SYNC_NONE;
}

/* The window symbols one C4FM symbol takes on the binary profile the unlocked hunt is on, where the P25p1 word hint may
 * run (frame_sync_p25p1_word_hint_due()); 0 elsewhere. */
static int
frame_sync_p25p1_word_hint_stride(const dsd_opts* opts, const dsd_state* state) {
    int stride = 0;
    if (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_2) {
        stride = 1;
    } else if (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_9600_2) {
        stride = 2;
    } else {
        return 0;
    }
    if (opts->frame_p25p1 != 1 || opts->mod_cli_lock || (opts->trunk_enable == 1 && opts->trunk_is_tuned == 1)
        || state->sps_hunt_search_order || dsd_trunk_scan_owns_tuner(opts, state)) {
        return 0;
    }
    return stride;
}

/* Note the P25p1 word @p word read at this symbol on a profile reading @p stride window symbols a C4FM symbol: 1 when
 * it is the second of its polarity on this profile within a P25p1 frame after the last (another word, not the last one
 * read again at its other reading). The word is the carrier's: a carrier change, a trunk retune or a reset of the
 * symbol count drops it (dsd_state_forget_sync_join_histories()). */
static int
frame_sync_p25p1_word_hint_note(dsd_state* state, int word, int stride) {
    const uint32_t since = (uint32_t)state->symbolcnt - state->p25p1_word_hint_symbol;
    const int again = state->p25p1_word_hint_seen && state->p25p1_word_hint_type == word
                      && state->p25p1_word_hint_profile == state->sps_hunt_idx && since >= 24U * (uint32_t)stride
                      && since <= (uint32_t)DSD_FRAME_SYNC_P25P1_FRAME_SYMBOLS * (uint32_t)stride;
    state->p25p1_word_hint_symbol = (uint32_t)state->symbolcnt;
    state->p25p1_word_hint_type = word;
    state->p25p1_word_hint_profile = state->sps_hunt_idx;
    state->p25p1_word_hint_seen = (uint8_t)!again;
    return again;
}

/**
 * @brief Whether a keyed C4FM P25p1 carrier shows its frame sync word on the binary profile the unlocked hunt is on.
 *
 * Under Auto a P25p1 carrier keyed while the hunt dwells on another profile waits out that dwell and the rotation
 * behind it before the hunt is back on 4800/4: from 9600/2 that is 9600/2's rest, 6000/4 and 4800/2, about 2.6 s of
 * frames lost. Two of those profiles read the carrier well enough to see its 24-symbol sync word on the symbols' signs,
 * which is all the word is (its symbols are all outer): 4800/2 (D-STAR's) runs 4800/4's timing, and 9600/2
 * (ProVoice's and EDACS's) runs twice it, so each C4FM symbol reads twice. The word read whole there, on 9600/2 on
 * either of its symbols' two readings as the window slides (asking both missed the word at its transitions often
 * enough to cost a key-up's first frames), and another, of the same polarity, within one P25p1 frame
 * (DSD_FRAME_SYNC_P25P1_FRAME_SYMBOLS C4FM symbols) after it, as a carrier's next frame brings it, moves the hunt to
 * 4800/4 at once. One word alone is a 2^-24 event per symbol, polarity and reading: on the real NXDN and DMR scan
 * captures it moved the hunt twice in some four hours, a rotation phase that changed what they decoded; a second
 * within the frame is a 2^-24 event again. 6000/4 and 2400/4 have no such reading (no whole ratio, and the 2400/4
 * channel filter smears the word).
 *
 * It is the unlocked rotation's: not under a -m lock, whose walk keeps the demodulator; not on a trunked voice channel
 * the engine tuned, whose profile the grant chose; not in a Signal search's order or a P25 control-channel probe, which
 * pick their own profiles; not while trunk scan owns the tuner, whose schedule budgets each target's profiles; and only
 * with P25p1 on. A -Y typed row runs its own decoder set, and none of them has P25p1 and a binary protocol both. A
 * squelched window gives none. Like a CQPSK trial's handback it is a step for the caller's window, not a sync and not a
 * no-sync exit: the window is rebuilt in place and 4800/4 starts its own dwell.
 */
static int
frame_sync_p25p1_word_hint_due(const dsd_opts* opts, dsd_state* state, const frame_sync_runtime_ctx* rt) {
    const int stride = frame_sync_p25p1_word_hint_stride(opts, state);
    const unsigned int window_flag = stride == 1 ? FRAME_SYNC_WINDOW_24 : FRAME_SYNC_WINDOW_48;
    if (stride == 0 || (rt->ready_windows & window_flag) == 0) {
        return 0;
    }
    const int word = frame_sync_window_p25p1_word(stride == 1 ? rt->synctest : rt->synctest48, stride);
    if (word == DSD_SYNC_NONE || frame_sync_should_skip_snr_or_power_gate(opts, state)
        || dsd_frame_sync_hook_p25_probe_in_flight(opts, state)) {
        return 0;
    }
    return frame_sync_p25p1_word_hint_note(state, word, stride);
}

/**
 * @brief Step to 4800/4 on a word hint, owing its dwell the part of the rotation the step skipped.
 *
 * The hint moves 4800/4 earlier, not the rest of the rotation. A word read on a transmission's last frames steps the hunt
 * as that carrier drops, too late for its frames, and 4800/4's own dwell then ran out on the dead air before the
 * rotation would have reached 4800/4 at all, so the profiles after it came round early and a carrier keyed again in
 * the gap met 2400/4 (the committed p25p1_c4fm_vc fixture repeated with noise under -fa, keyed every 3 s, lost its next
 * call to the 2400/4 dwell). The new dwell is owed the rest of the binary profile's dwell and the whole dwells of the
 * profiles between it and 4800/4, each counted at its own symbol rate in 4800/4 symbols, so 4800/4 holds at least as
 * long as the rotation without the hint would have stayed off the profiles after it. A carrier that decodes proves
 * the profile and drops the extra with the dwell it restarts, so a call's end is covered as any other's. Every
 * profile's dwell has the same number of passes here: only a Signal search order or a trunk-scan target's P25 trial
 * varies it, and the hint runs under neither (frame_sync_p25p1_word_hint_stride()).
 */
static void
frame_sync_p25p1_word_hint_step(const dsd_opts* opts, dsd_state* state) {
    const int dwell = frame_sync_sps_hunt_dwell_symbols(opts, state);
    const int64_t target_rate = frame_sync_sps_profile_for_index(DSD_FRAME_SYNC_SPS_PROFILE_4800_4)->symbol_rate_hz;
    int idx = state->sps_hunt_idx;
    const int left = state->sps_hunt_counter < dwell ? dwell - state->sps_hunt_counter : 0;
    int64_t skipped = (int64_t)left * target_rate / frame_sync_sps_profile_for_index(idx)->symbol_rate_hz;
    for (int tries = 0; tries < DSD_FRAME_SYNC_SPS_PROFILE_COUNT; tries++) {
        idx = frame_sync_sps_hunt_next_index_after(opts, idx);
        if (idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4) {
            break;
        }
        skipped += (int64_t)dwell * target_rate / frame_sync_sps_profile_for_index(idx)->symbol_rate_hz;
    }
    frame_sync_apply_sps_hunt_profile(opts, state, DSD_FRAME_SYNC_SPS_PROFILE_4800_4, 0);
    state->p25p1_word_hint_dwell_extra = (int)skipped;
}

/* Step the unlocked hunt to 4800/4 on a P25p1 word read from a binary profile (frame_sync_p25p1_word_hint_due()). As at
 * a dwell's expiry, an RTL session with P25p1 on steps under the P25 SM tick guard, and a tune the watchdog made since
 * moved the receiver and its profile instead. 1 when the caller rebuilds its window. */
static int
frame_sync_p25p1_word_hint(const dsd_opts* opts, dsd_state* state, const frame_sync_runtime_ctx* rt) {
    if (!frame_sync_p25p1_word_hint_due(opts, state, rt)) {
        return 0;
    }
    if (opts->audio_in_type != AUDIO_IN_RTL || !state->rtl_ctx) {
        frame_sync_p25p1_word_hint_step(opts, state);
        return 1;
    }
    int taken = 0;
    if (!frame_sync_p25p1_chain_step_begin(opts, state, &taken)) {
        frame_sync_p25p1_word_hint_step(opts, state);
    }
    frame_sync_p25p1_chain_step_end(taken);
    return 1;
}

/**
 * @brief End a chain comparison whose other chain's pass ran out inside getFrameSync().
 *
 * The pass is one search pass long and starts at a getFrameSync() entry, so a chain that syncs nothing on the carrier
 * (the C4FM chain on an LSM simulcast carrier a CQPSK incumbent reads) reaches its end on the symbol the matchless-pass
 * timeout fires on. Ended here the comparison decides as it does on entry, and the caller rebuilds its window in place
 * and keeps hunting, as it does after a CQPSK trial's handback: a no-sync exit would end calls and reset frame state on
 * a carrier the incumbent is still decoding. If the carrier really ended, the next pass on the restored chain times
 * out as usual. The pass ends on whichever count runs out first, the symbols it read or the call's symbols searched
 * (@p searched): a read that commits no symbol advances only the second. 1 when it ended the comparison.
 */
static int
frame_sync_p25p1_mod_compare_trial_pass_ended(const dsd_opts* opts, dsd_state* state, int searched) {
    const dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    const uint32_t window = (uint32_t)DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS;
    if (cmp->phase == 0) {
        return 0;
    }
    /* A tune another thread made since ends the comparison here (dsd_frame_sync_apply_off_thread_tunes()); the tune
     * set the demodulator, so the window is not rebuilt for it. */
    if (dsd_frame_sync_off_thread_tune_pending()) {
        (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
        return 0;
    }
    if (cmp->phase != 2 || ((uint32_t)(state->symbolcnt - cmp->window_start) < window && searched < (int)window)) {
        return 0;
    }
    int taken = 0;
    if (!frame_sync_p25p1_chain_step_begin(opts, state, &taken)) {
        frame_sync_p25p1_mod_compare_note(opts, state);
        if (cmp->phase == 2) {
            frame_sync_p25p1_mod_compare_decide(opts, state);
        }
    }
    frame_sync_p25p1_chain_step_end(taken);
    return 1;
}

/* The unlocked hunt's next profile. While a P25-driven control-channel probe is in flight (the startup hunt, or P25
 * recovery) it steps only between the P25 profiles, as a P25-only rotation does: from 4800/4 to 6000/4, where the full
 * Auto rotation would step to 2400/4 and never try Phase 2 within the probe. DMR and NXDN96 control live
 * on 4800/4 and are found all the same. The engine answers once per step; the full rotation resumes when the hunt
 * ends. */
static int
frame_sync_sps_hunt_unlocked_next_index(const dsd_opts* opts, const dsd_state* state) {
    /* A Signal search probe identifying an Auto detection steps in the search order (issue #804); its answer was kept
       when this profile was adopted and asked again when its dwell was spent. */
    if (state->sps_hunt_search_order) {
        const int search_idx = frame_sync_sps_hunt_search_next_index(opts, state->sps_hunt_idx);
        if (search_idx >= 0) {
            return search_idx;
        }
    }
    if (dsd_frame_sync_hook_p25_probe_in_flight(opts, state)) {
        const int p25_idx = frame_sync_sps_hunt_p25_probe_next_index(opts, state->sps_hunt_idx);
        if (p25_idx >= 0) {
            return p25_idx;
        }
    }
    return frame_sync_sps_hunt_next_index(opts, state);
}

/* A dwell expired (frame_sync_no_sync_sps_hunt()): the hunt steps. */
static int
frame_sync_no_sync_sps_hunt_expire(const dsd_opts* opts, dsd_state* state) {
    state->sps_hunt_counter = 0;
    state->p25p1_word_hint_dwell_extra = 0;
    /* Reaching here is the trial's verdict: its dwell expired with nothing decoded. That is
     * true whether or not the profile then rotates, and this is the one place a probe's flag is
     * cleared (a chain comparison clears its own when it ends), so it must be cleared before the
     * hold below returns -- a probe left active across a grant would pin rf_mod against the
     * modulation votes for the whole call. A comparison the expiry overtook ends with it -- after the dwell's own
     * profile and chain are noted, since the expiry judges the chain the dwell ran on, which in the other chain's pass
     * is not the one the abort puts back. */
    const int previous_idx = state->sps_hunt_idx;
    const int previous_mod = state->rf_mod;
    frame_sync_p25p1_mod_compare_abort(opts, state, 1, 1);
    state->p25_p1_mod_probe_active = 0;

    /* The hunt does not get to second-guess a channel the engine chose. On a trunked voice
     * channel the profile came from the grant that tuned it, so rotating it is wrong however
     * the budget reads: a call fading toward the noise floor credits less than the search
     * between its syncs burns, and reaches the dwell while it is still decoding (#392).
     *
     * This holds the profile, not the channel, so it returns non-zero like any other dwell
     * expiry. The caller owes the P25 SM the same no-sync accounting either way (#393) --
     * VC no-sync pass, release check, no-carrier -- and that accounting is the only thing
     * that gives a dead voice channel up when false syncs keep arriving often enough to
     * stop the in-call timeout ever arming. Suppressing it here would leave nothing to drop
     * trunk_is_tuned, which is the flag this reads: the hold would never end.
     *
     * Control channels are not tuned in this sense -- the CC tune path deliberately leaves
     * the flag alone -- so the hunt still rotates and still probes there, unless a DMR call heard
     * on the parked channel itself is on the air or in its hangtime (issue #960). */
    if (opts->trunk_enable == 1 && (opts->trunk_is_tuned == 1 || dsd_frame_sync_hook_parked_voice_held(opts, state))) {
        return 1;
    }
    const int preserve_modulation = opts->mod_cli_lock ? 1 : 0;

    /* Generic modulation locks retain their demodulator while rotating equal-timing protocol gates. A P25p2-specific
     * lock retains whichever P25 profile was selected explicitly by the helper or by a CC retune. This keeps a known
     * FDMA return on profile 0 even when 4800 and 6000 symbols/s round to the same timing. */
    const int pin_selected_p25_profile = preserve_modulation && opts->mod_p25p2_profile_lock == 1
                                         && opts->frame_p25p2 == 1
                                         && (state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4
                                             || state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4)
                                         && frame_sync_sps_profile_has_candidate(opts, state->sps_hunt_idx);
    int next_idx = pin_selected_p25_profile
                       ? state->sps_hunt_idx
                       : (preserve_modulation ? frame_sync_sps_hunt_next_index_matching_timing(opts, state)
                                              : frame_sync_sps_hunt_unlocked_next_index(opts, state));
    if (frame_sync_trunk_scan_p25p1_trial(opts, state) && previous_mod != 1) {
        /* Both P25 phases are enabled per target. Waiting for 4800 -> 6000 ->
         * 4800 costs 3375 ms before CQPSK can be tried, beyond the default
         * 3000 ms visit. The scan policy budgets shorter 4800 dwells for each
         * demodulator before rotating, so Phase 2 also fits in the visit. */
        next_idx = previous_idx;
        state->p25_p1_mod_probe_next_qpsk = 1;
    }
    frame_sync_apply_sps_hunt_profile(opts, state, next_idx, preserve_modulation);
    frame_sync_maybe_probe_p25p1_cqpsk(opts, state, preserve_modulation, previous_idx, previous_mod);
    /* A repeated binary profile is a step too: frame_sync_apply_sps_hunt_profile() normalises
     * dsd_state::rf_mod and resets the modulation vote state without the index moving, and the
     * caller's sync window -- its level ring, its min/max, its history -- was captured under the
     * old modulation. Say so, so the window is rebuilt rather than matched across the change.
     * So is an overtaken comparison that put the other chain back. The two comparisons are
     * exact: the helper mutates nothing else once it is past its own no-op guard. */
    return state->sps_hunt_idx != previous_idx || state->rf_mod != previous_mod;
}

int
frame_sync_no_sync_sps_hunt(const dsd_opts* opts, dsd_state* state) {
    int dwell = frame_sync_sps_hunt_dwell_symbols(opts, state);
    if (state->sps_hunt_counter >= dwell && state->sps_hunt_search_order) {
        /* A Signal search probe's dwell is spent: ask again whether the probe still runs (issue #804). Evidence may have
           ended it since the profile was adopted; the carrier that confirmed is then owed the ordinary dwell, and the
           step after it the ordinary order. One question per expiry, never per symbol: the answer clears the flag or
           the step that follows samples it again. */
        frame_sync_sample_search_order(opts, state);
        dwell = frame_sync_sps_hunt_dwell_symbols(opts, state);
    }
    if (state->sps_hunt_counter < dwell) {
        return frame_sync_p25p1_cqpsk_trial_half_dwell(opts, state, dwell);
    }
    /* An expiry can end a comparison and switch the P25p1 chain (the probe): a chain step, where one can run (an RTL
     * session with P25p1 on). A tune the watchdog made since moved the receiver, its profile and its dwell, which
     * leaves no expiry to judge: the window is rebuilt for it, the dwell started over. */
    if (opts->audio_in_type != AUDIO_IN_RTL || !state->rtl_ctx || opts->frame_p25p1 != 1) {
        return frame_sync_no_sync_sps_hunt_expire(opts, state);
    }
    int taken = 0;
    int step = FRAME_SYNC_HUNT_CHAIN_HANDBACK;
    if (frame_sync_p25p1_chain_step_begin(opts, state, &taken)) {
        state->sps_hunt_counter = 0;
    } else {
        step = frame_sync_no_sync_sps_hunt_expire(opts, state);
    }
    frame_sync_p25p1_chain_step_end(taken);
    return step;
}

double
frame_sync_elapsed_seconds(double nowm, time_t now, double mono_stamp, time_t wall_stamp) {
    if (mono_stamp > 0.0) {
        return nowm - mono_stamp;
    }
    if (wall_stamp != 0) {
        return (double)(now - wall_stamp);
    }
    return 1e9;
}

// A slot is active while its audio gate is open, until the voice sync is a hangtime old, or while its MAC signalling
// is fresh. What the output still holds is no activity: the P25 Phase 2 playout drains it in either format (issue
// #651).
void
frame_sync_p25_slot_activity(const dsd_opts* opts, const dsd_state* state, time_t now, double nowm, double mac_hold,
                             double dt, int* left_active, int* right_active) {
    double l_dmac =
        frame_sync_elapsed_seconds(nowm, now, state->p25_p2_last_mac_active_m[0], state->p25_p2_last_mac_active[0]);
    double r_dmac =
        frame_sync_elapsed_seconds(nowm, now, state->p25_p2_last_mac_active_m[1], state->p25_p2_last_mac_active[1]);
    const int gates_count = dt < opts->trunk_hangtime;
    *left_active = (gates_count && state->p25_p2_audio_allowed[0]) || (l_dmac <= mac_hold);
    *right_active = (gates_count && state->p25_p2_audio_allowed[1]) || (r_dmac <= mac_hold);
}

static void
frame_sync_no_sync_try_p25_release(dsd_opts* opts, dsd_state* state, time_t now) {
    if (!(opts->trunk_enable == 1 && opts->trunk_is_tuned == 1)) {
        return;
    }
    double fallback_nowm = dsd_decode_now_mono_s();
    double dt = frame_sync_elapsed_seconds(fallback_nowm, now, state->last_vc_sync_time_m, state->last_vc_sync_time);
    double dt_since_tune =
        frame_sync_elapsed_seconds(fallback_nowm, now, state->p25_last_vc_tune_time_m, state->p25_last_vc_tune_time);

    const dsdneoRuntimeConfig* cfg_hold = dsd_neo_get_config();
    if (!cfg_hold) {
        dsd_neo_config_init();
        cfg_hold = dsd_neo_get_config();
    }
    double vc_grace = cfg_hold ? cfg_hold->p25_vc_grace_s : 0.75;
    int is_p2_vc = (state->p25_p2_active_slot != -1);
    double mac_hold = cfg_hold ? cfg_hold->p25_mac_hold_s : 0.75;
    int left_active = 0;
    int right_active = 0;
    frame_sync_p25_slot_activity(opts, state, now, fallback_nowm, mac_hold, dt, &left_active, &right_active);
    int both_slots_idle = (!is_p2_vc) ? 1 : !(left_active || right_active);
    if (dt >= opts->trunk_hangtime && both_slots_idle && dt_since_tune >= vc_grace) {
        dsd_frame_sync_hook_p25_sm_release(opts, state);
    }
}

/**
 * @brief The accounting every no-sync return from getFrameSync() owes, in contract order.
 *
 * The P25 trunk SM counts VC no-sync passes and decides releases off these, and expects
 * the VC no-sync note before the no-carrier teardown (the ordering is asserted in
 * tests/dsp/test_frame_sync_internal_helpers.c). Both no-sync exits -- the timeout and
 * the SPS hunt's budget exit -- go through here so they cannot drift apart (#393).
 */
static void
frame_sync_no_sync_run_hooks(dsd_opts* opts, dsd_state* state, time_t now) {
    dsd_frame_sync_hook_p25_sm_vc_no_sync(opts, state);
    frame_sync_no_sync_try_p25_release(opts, state, now);
    dsd_frame_sync_hook_no_carrier(opts, state);
}

/**
 * @brief Give up on this call once a whole matchless pass has gone by.
 *
 * The dwell is the only gate: no protocol gets a carve-out here. A
 * `lastsynctype == DSD_SYNC_P25P1_NEG` term used to short-circuit the whole timeout,
 * inherited unexplained from upstream DSD, which let an inverted P25p1 sync hold off
 * this exit -- and only this one -- until the sync window's 10200-symbol wrap fired
 * no_carrier and cleared lastsynctype (#389).
 *
 * The step this runs can be a CQPSK trial's handback, whose point the pass reached on the same symbol. As in
 * frame_sync_hunt_budget_exit(), that ends no reception: it is returned as FRAME_SYNC_HUNT_CHAIN_HANDBACK, with none of
 * the hooks run, for getFrameSync() to rebuild its window and keep hunting. 1: the no-sync accounting ran.
 */
static int
frame_sync_handle_no_sync_timeout(dsd_opts* opts, dsd_state* state, const frame_sync_runtime_ctx* rt, time_t now) {
    if (rt->synctest_pos < DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS) {
        return 0;
    }

    if (frame_sync_p25p1_cqpsk_trial_half_dwell_due(opts, state, frame_sync_sps_hunt_dwell_symbols(opts, state))) {
        (void)frame_sync_no_sync_sps_hunt(opts, state);
        return FRAME_SYNC_HUNT_CHAIN_HANDBACK;
    }
    if ((opts->errorbars == 1) && (opts->verbose > 1) && (state->carrier == 1)
        && !dsd_frame_sync_suppress_tcp_no_signal_console(opts, state)) {
        DSD_FPRINTF(stderr, "Sync: no sync\n");
    }

    (void)frame_sync_no_sync_sps_hunt(opts, state);
    frame_sync_no_sync_run_hooks(opts, state, now);
    return 1;
}

/**
 * @brief Step the hunt once its budget has run a pass, and say what getFrameSync() does next.
 *
 * A step the dwell ends with is a no-sync exit, FRAME_SYNC_HUNT_NO_SYNC_EXIT. It owes the P25 SM its accounting and
 * noCarrier(), in that order, and getFrameSync() returns no-sync, after which the engine runs noCarrier() too. A CQPSK
 * trial's handback (FRAME_SYNC_HUNT_CHAIN_HANDBACK) is not: it changes the demodulator under the window halfway through
 * a dwell that goes on, so getFrameSync() rebuilds its window in place and keeps hunting, and nothing that ends a call
 * or resets frame state runs. 0: the profile still owes symbols.
 */
static int
frame_sync_hunt_budget_exit(dsd_opts* opts, dsd_state* state, time_t now) {
    if (state->sps_hunt_counter < DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS) {
        return 0;
    }
    const int step = frame_sync_no_sync_sps_hunt(opts, state);
    if (step == FRAME_SYNC_HUNT_NO_SYNC_EXIT) {
        frame_sync_no_sync_run_hooks(opts, state, now);
    }
    return step;
}

#ifdef DSD_NEO_TEST_HOOKS
int
dsd_frame_sync_test_hunt_budget_exit(dsd_opts* opts, dsd_state* state) {
    return frame_sync_hunt_budget_exit(opts, state, dsd_decode_time());
}

int
dsd_frame_sync_test_handle_no_sync_timeout(dsd_opts* opts, dsd_state* state, int synctest_pos) {
    frame_sync_runtime_ctx rt = {0};
    rt.synctest_pos = synctest_pos;
    return frame_sync_handle_no_sync_timeout(opts, state, &rt, dsd_decode_time());
}
#endif

/* Symbols seen since the last sync or unsynced dump; only the DSP thread
 * touches it (same pattern as the g_vote_* diagnostics). */
static unsigned int g_unsynced_dmr_dump_symbols = 0;

/* --dmr-debug-unsynced: while hunting, print the trailing 144 dibits from the
 * rolling DMR payload buffer as non-overlapping "Debug Demod -Sync" chunks.
 * Chunk boundaries are arbitrary and thresholds may be uncalibrated; this is a
 * best-effort raw view of demod output that never achieved sync. The first
 * chunk after the rolling buffer rewinds its write pointer can also span
 * stale pre-rewind dibits. */
static void
frame_sync_maybe_dump_unsynced_dmr(const dsd_opts* opts, const dsd_state* state) {
    if (opts->dmr_debug_unsynced == 0 || opts->frame_dmr != 1) {
        return;
    }
    if (opts->audio_in_type != AUDIO_IN_SYMBOL_BIN && opts->audio_in_type != AUDIO_IN_SYMBOL_FLT
        && state->sps_hunt_idx != DSD_FRAME_SYNC_SPS_PROFILE_4800_4) {
        return;
    }
    if (++g_unsynced_dmr_dump_symbols < 144U) {
        return;
    }
    g_unsynced_dmr_dump_symbols = 0;

    if (state->dmr_payload_buf == NULL || state->dmr_payload_p == NULL
        || state->dmr_payload_p - state->dmr_payload_buf < 144) {
        return;
    }
    char line[192];
    if (dmr_debug_format_unsynced(line, sizeof(line), state->dmr_payload_p - 144, 144U) != 0U) {
        DSD_FPRINTF(stderr, "%s\n", line);
    }
}

/* After a symbol's window advanced: whether the call ends on a no-sync exit (the no-sync timeout or the hunt budget).
 * A CQPSK mod-compare trial whose pass ended, or a hunt-chain handback, rebuilds the window in place instead and the
 * call goes on. */
static int
frame_sync_pass_end_step(dsd_opts* opts, dsd_state* state, frame_sync_runtime_ctx* rt, time_t now) {
    if (frame_sync_p25p1_mod_compare_trial_pass_ended(opts, state, rt->synctest_pos)) {
        frame_sync_runtime_restart(rt, opts, state);
        return 0;
    }
    const int timeout_step = frame_sync_handle_no_sync_timeout(opts, state, rt, now);
    if (timeout_step == FRAME_SYNC_HUNT_CHAIN_HANDBACK) {
        frame_sync_runtime_restart(rt, opts, state);
        return 0;
    }
    if (timeout_step != 0) {
        return 1;
    }

    /* The timeout above is the usual trigger, but it needs a whole matchless pass
     * inside one call. Syncs arriving more often than that -- the permissive 4800/4
     * matchers do, on signals belonging to another profile entirely -- would otherwise
     * keep the hunt from ever running. The budget spans calls, so they cannot.
     *
     * One pass is the smallest dwell frame_sync_sps_hunt_dwell_symbols() can return, so
     * the compare below is a necessary condition for the step and keeps the policy call
     * out of the per-symbol path.
     *
     * This is a no-sync exit like the timeout above and owes the P25 SM the same
     * accounting, in the same order (frame_sync_hunt_budget_exit()). A CQPSK trial's
     * handback is not an exit: the window is rebuilt in place, as a new call would build it,
     * and the hunt goes on in the same dwell. */
    const int budget_step = frame_sync_hunt_budget_exit(opts, state, now);
    if (budget_step == FRAME_SYNC_HUNT_CHAIN_HANDBACK) {
        frame_sync_runtime_restart(rt, opts, state);
        return 0;
    }
    return budget_step != 0;
}

/* A call's runtime, set up with the last call's history taken up (frame_sync_history_resume()); the window ending on the last of the symbols a frame
   handler handed back (dsd_frame_sync_history_carry score_on_resume) is scored once where it ends, before the next
   symbol is read: the sync it holds, or none. */
static int
frame_sync_take_up_history(dsd_opts* opts, dsd_state* state, frame_sync_runtime_ctx* rt, time_t now, double nowm,
                           const frame_sync_cc_stamps* cc_stamp_at_entry) {
    frame_sync_runtime_init(rt, opts, state);
    rt->cc_stamp_at_entry = *cc_stamp_at_entry;
    /* The last call's history, when it ended on a no-sync exit and the stream went on unbroken from there. */
    frame_sync_history_resume(rt, state);
    if (!rt->score_on_resume || rt->history_count < 8) {
        return DSD_SYNC_NONE;
    }
    rt->score_on_resume = 0;
    const int sync_type = frame_sync_eval_window(opts, state, rt, now, nowm);
    if (sync_type != DSD_SYNC_NONE) {
        frame_sync_history_drop(state);
        frame_sync_sps_hunt_mark_return(state);
    }
    return sync_type;
}

/* A P25 tick inside the hunt moved the chain (frame_sync_watchdog_tick.c): the hunt hands back at once with no sync, as
   a read that left for a queued command does, and the engine's next call starts on the new carrier with the tuning
   generation and the decode time taken afresh. No no-carrier pass: nothing was lost, the receiver moved. */
static int
frame_sync_hand_back_after_tick(dsd_state* state) {
    state->input_interrupted = 1;
    frame_sync_history_drop(state);
    return DSD_SYNC_NONE;
}

/* The decoder's own once-a-second P25 tick at the hunt's entry: 1 when it ran and moved the chain. Nothing was read
   yet, so the hand-back leaves the handler's consumption for the next call to note. */
static int
frame_sync_entry_tick_moved_chain(dsd_opts* opts, dsd_state* state, time_t now) {
    frame_sync_chain_mark entry;
    frame_sync_chain_mark_take(&entry, state);
    return frame_sync_maybe_tick_p25_trunk_sm(opts, state, now) && frame_sync_chain_moved(&entry, state);
}

/* getFrameSync()'s entry: 1 when the call ends before it hunts, with *@p out its result: -1 with no context, or no sync
   when the decoder's own tick moved the chain (handed back). */
static int
frame_sync_entry_ends_call(dsd_opts* opts, dsd_state* state, time_t now, int* out) {
    if (!opts || !state) {
        *out = -1;
        return 1;
    }
    if (frame_sync_entry_tick_moved_chain(opts, state, now)) {
        *out = frame_sync_hand_back_after_tick(state);
        return 1;
    }
    return 0;
}

/* A Signal search probe asked the hunt to give way: an interruption, as a read that left for a command, with the history
   and any dPMR frame being read dropped. No sync. */
static int
frame_sync_yield_to_search(dsd_state* state) {
    dsd_state_raise_input_interrupt(state, DSD_INTERRUPT_SEARCH);
    frame_sync_history_drop(state);
    frame_sync_dpmr_forget(state);
    frame_sync_sps_hunt_mark_return(state);
    return DSD_SYNC_NONE;
}

/* The scan quiet check's event service before a hunt symbol (issue #834 follow-up): asked only while the last quiet
   answer said a check is under way, and not where the 300-symbol point just ran its own service. 1 when it hands back,
   the hunt then leaving with no sync and its history kept, as at that point's hand-back: no symbol was read for it. */
static int
frame_sync_quiet_event_hands_back(const dsd_opts* opts, dsd_state* state, frame_sync_runtime_ctx* rt) {
    if (!rt->quiet_live) {
        return 0;
    }
    const int quiet = dsd_frame_sync_hook_scan_quiet_event(opts, state);
    rt->quiet_live = quiet == DSD_SCAN_QUIET_LIVE;
    if (quiet != DSD_SCAN_QUIET_HAND_BACK) {
        return 0;
    }
    frame_sync_history_keep(rt, state);
    frame_sync_sps_hunt_mark_return(state);
    return 1;
}

/* The hunt's 300-symbol point: the UI publication, a P25 watchdog beat's tick (one that moved the chain hands back at
   once, as a read that left for a queued command does), a Signal search's yield, a trunk-scan target's idle dwell run
   out, and the scan quiet check's service. Returns 1 when the hunt leaves, with its return in @p out.

   A trunk-scan target's idle dwell ran out inside the pass (discussion #717). On dead air the hunt hands back once per
   1800-symbol pass, so a dwell checked only between passes ran up to a pass long (375 ms at 4800 sym/s, 750 ms at
   2400). The hand-back is a no-sync return like the pass's own, only earlier: the engine's next tick rotates under the
   coordinator's guard, and its no-carrier pass runs as after any. It keeps its history as the pass end does: a tick
   that keeps the target leaves a sync straddling the hand-back to the next call, and one that rotates retunes, which
   drops the history (issue #834). A scan quiet check whose quiet result the tick may skip on hands back the same way;
   it does its measurement work inside the call and costs one load with skip-silent off (issue #834); a check merely
   under way (LIVE) hands nothing back, and makes the hunt ask its event service before each symbol until the next
   answer (issue #834 follow-up). */
static int
frame_sync_hunt_point_leaves(dsd_opts* opts, dsd_state* state, frame_sync_runtime_ctx* rt, int* out) {
    frame_sync_publish_ui_throttled(opts, state);
    if (frame_sync_service_p25_watchdog(opts, state) == FRAME_SYNC_WD_MOVED) { /* a deferral hunts on */
        frame_sync_sps_hunt_mark_return(state);
        *out = frame_sync_hand_back_after_tick(state);
        return 1;
    }
    if (dsd_frame_sync_hook_signal_search_should_yield(opts, state)) {
        *out = frame_sync_yield_to_search(state);
        return 1;
    }
    const int dwell = dsd_trunk_scan_hook_dwell_due(opts, state);
    const int quiet = dwell ? DSD_SCAN_QUIET_NONE : dsd_frame_sync_hook_scan_quiet_service(opts, state);
    if (!dwell) {
        rt->quiet_live = quiet == DSD_SCAN_QUIET_LIVE;
    }
    if (dwell || quiet == DSD_SCAN_QUIET_HAND_BACK) {
        frame_sync_history_keep(rt, state);
        frame_sync_sps_hunt_mark_return(state);
        *out = DSD_SYNC_NONE;
        return 1;
    }
    return 0;
}

int
getFrameSync(dsd_opts* opts, dsd_state* state) {
    const time_t now = dsd_decode_time();
    const double nowm = dsd_decode_now_mono_s();
    const frame_sync_cc_stamps cc_stamp_at_entry = frame_sync_cc_stamps_take(state); /* before the entry tick's grace */
    int ended = DSD_SYNC_NONE;
    if (frame_sync_entry_ends_call(opts, state, now, &ended)) {
        return ended;
    }
    frame_sync_apply_cli_mod_lock(opts, state);
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
    frame_sync_p25p1_mod_compare_note(opts, state);
    frame_sync_sps_hunt_note_handler_consumption(state);
    frame_sync_ensure_enabled_sps_profile(opts, state);
    frame_sync_runtime_ctx rt;
    const int handed_back = frame_sync_take_up_history(opts, state, &rt, now, nowm, &cc_stamp_at_entry);
    if (handed_back != DSD_SYNC_NONE) {
        return handed_back;
    }

    frame_sync_publish_ui_throttled(opts, state);
    dsd_event_sync_slot(opts, state, 0);
    dsd_event_sync_slot(opts, state, 1);
    /* A check under way is asked at once: a READY result an engine publication collected hands back here. */
    rt.quiet_live = opts->scan_skip_silent;
    if (frame_sync_quiet_event_hands_back(opts, state, &rt)) {
        return DSD_SYNC_NONE;
    }

    for (;;) {
        rt.t++;
        if ((rt.t % 300) == 0) {
            if (frame_sync_hunt_point_leaves(opts, state, &rt, &ended)) {
                return ended;
            }
        } else if (frame_sync_quiet_event_hands_back(opts, state, &rt)) {
            return DSD_SYNC_NONE;
        }

        rt.symbol = getSymbol(opts, state, 0);
        if (state->input_interrupted) {
            /* The read left a silent input's wait for a queued command, the input ended (issue #634) or the read
               met a stream gap (issue #518): no symbol came and no pass ran, so nothing of it is counted. The engine
               loop applies the command, switches the input or resets what the gap cut; the next call hunts afresh. */
            frame_sync_read_left(state);
            /* A dPMR frame being read lost its symbols too. */
            frame_sync_dpmr_forget(state);
            frame_sync_sps_hunt_mark_return(state);
            return DSD_SYNC_NONE;
        }
        frame_sync_history_confirm(&rt, state);
        frame_sync_update_symbol_ring(opts, state, rt.symbol, rt.lbuf, &rt.lidx, &rt.level_count, rt.t_max);
        frame_sync_maybe_auto_switch_modulation(opts, state, rt.t_max, &rt.lastt);
        int four_level = 0;
        rt.dibit = frame_sync_process_dibit_and_payload(opts, state, rt.symbol, &four_level);
        frame_sync_note_hunt_store(&rt, state, four_level);
        frame_sync_history_push(&rt, (char)('0' + (rt.dibit & 0x3)));
        frame_sync_dstar_expected_step(&rt);

        if (rt.history_count >= 8) {
            int sync_type = frame_sync_eval_window(opts, state, &rt, now, nowm);
            if (sync_type != DSD_SYNC_NONE) {
                g_unsynced_dmr_dump_symbols = 0;
                frame_sync_history_drop(state);
                frame_sync_sps_hunt_mark_return(state);
                return sync_type;
            }
            if (frame_sync_p25p1_word_hint(opts, state, &rt)) {
                frame_sync_runtime_restart(&rt, opts, state);
                continue;
            }
        }
        frame_sync_maybe_dump_unsynced_dmr(opts, state);

        if (dsd_exitflag_load() == 1) {
            dsd_request_shutdown(opts, state);
            frame_sync_history_drop(state);
            frame_sync_sps_hunt_mark_return(state);
            return DSD_SYNC_NONE;
        }

        frame_sync_advance_sync_window(opts, state, &rt);
        if (frame_sync_pass_end_step(opts, state, &rt, now)) {
            /* A matchless pass ends the call, not the stream: the next call goes on from this history. */
            frame_sync_history_keep(&rt, state);
            frame_sync_sps_hunt_mark_return(state);
            return -1;
        }
    }
}
