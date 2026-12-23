// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <dsd-neo/app_control/frontend.h>
#include <dsd-neo/app_control/snapshot.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>

static const dsd_opts* g_latest_opts;
static const dsd_state* g_latest_state;
static int g_latest_opts_calls;
static int g_latest_state_calls;
static int g_snr_c4fm_eye_calls;
static int g_snr_gfsk_eye_calls;
static int g_snr_qpsk_const_calls;
static double g_snr_c4fm = 23.5;
static double g_snr_cqpsk = 19.25;
static double g_snr_gfsk = 17.75;

const dsd_opts*
dsd_app_get_latest_opts_snapshot(void) {
    g_latest_opts_calls++;
    return g_latest_opts;
}

const dsd_state*
dsd_app_get_latest_snapshot(void) {
    g_latest_state_calls++;
    return g_latest_state;
}

/* input_level.c is compiled in for the classifier the decoder uses; its warnings print through the log, which this
 * target does not link. */
void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    (void)level;
    (void)format;
}

/* Forward declaration for the stub defined below. External (non-static) linkage
 * is required here: frontend.c is compiled and linked into this same test
 * binary and calls this symbol expecting another translation unit to define
 * it, which is exactly what this file does. */
double dsd_channel_lpf_protected_edge_hz(int profile); // NOLINT(misc-use-internal-linkage)

/* The real one lives in dsd-neo_dsp, which this target deliberately does not
 * link: dsp carries dsd-neo_feature_radio PUBLIC, and that would define
 * USE_RADIO and turn this no-radio stub test into a radio build. Task 1's
 * DSP_DEMOD_MISC pins the real per-profile values; what needs pinning HERE is
 * that frontend.c publishes the full width rather than the half-width. */
double
dsd_channel_lpf_protected_edge_hz(int profile) {
    if (profile == DSD_RTL_STREAM_CHANNEL_PROFILE_TETRA) {
        return 11250.0; /* TETRA's protected edge, as DSP_CHANNEL_FILTERS pins it */
    }
    return 6250.0; /* the 12.5 kHz channel half-width */
}

static void
fill_metric_inputs(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->rtlsdr_ppm_error = -3;
    /* Radio input: everything the hooks publish describes an RTL stream, and only
     * an RTL input has one. See test_metrics_ignore_stream_hooks_off_radio(). */
    opts->audio_in_type = AUDIO_IN_RTL;
}

static int
hook_output_kind(void) {
    return DSD_FRONTEND_RTL_OUTPUT_SYMBOL_CQPSK;
}

static unsigned int
hook_output_rate(void) {
    return 48000U;
}

static int
hook_symbol_profile(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile) {
    if (out_symbol_rate_hz) {
        *out_symbol_rate_hz = 4800;
    }
    if (out_levels) {
        *out_levels = 4;
    }
    if (out_channel_profile) {
        *out_channel_profile = 5;
    }
    return 0;
}

/* A TETRA stream whose receive chain runs: the front end publishes the TETRA profile (it publishes WIDE while the
 * chain cannot run, rtl_stream_get_running_symbol_profile()). */
static int
hook_symbol_profile_tetra(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile) {
    if (out_symbol_rate_hz) {
        *out_symbol_rate_hz = 18000;
    }
    if (out_levels) {
        *out_levels = 4;
    }
    if (out_channel_profile) {
        *out_channel_profile = DSD_RTL_STREAM_CHANNEL_PROFILE_TETRA;
    }
    return 0;
}

/*
 * The shape a radio session has before the front end has published a profile:
 * the mirror behind channel_profile is process-global and reads WIDE until then,
 * so a width derived from it unconditionally would report 16 kHz for a channel
 * nothing has chosen yet -- and carry the previous session's width into the next.
 */
static int
hook_symbol_profile_unpublished(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile) {
    if (out_symbol_rate_hz) {
        *out_symbol_rate_hz = 0;
    }
    if (out_levels) {
        *out_levels = 0;
    }
    if (out_channel_profile) {
        *out_channel_profile = 0; /* DSD_CH_LPF_PROFILE_WIDE */
    }
    return 0;
}

static int
hook_cqpsk_status(int* out_cqpsk_enable, int* out_cqpsk_timing_active) {
    if (out_cqpsk_enable) {
        *out_cqpsk_enable = 1;
    }
    if (out_cqpsk_timing_active) {
        *out_cqpsk_timing_active = 1;
    }
    return 0;
}

static double
hook_snr_c4fm(void) {
    return g_snr_c4fm;
}

static double
hook_snr_cqpsk(void) {
    return g_snr_cqpsk;
}

static double
hook_snr_gfsk(void) {
    return g_snr_gfsk;
}

static double
hook_snr_c4fm_eye(void) {
    ++g_snr_c4fm_eye_calls;
    return 7.25;
}

static double
hook_snr_gfsk_eye(void) {
    ++g_snr_gfsk_eye_calls;
    return 6.5;
}

static double
hook_snr_qpsk_const(void) {
    ++g_snr_qpsk_const_calls;
    return 9.75;
}

static void
reset_snr_hook_fakes(double c4fm, double cqpsk, double gfsk) {
    g_snr_c4fm = c4fm;
    g_snr_cqpsk = cqpsk;
    g_snr_gfsk = gfsk;
    g_snr_c4fm_eye_calls = 0;
    g_snr_gfsk_eye_calls = 0;
    g_snr_qpsk_const_calls = 0;
}

static void
test_metrics_fallback_and_runtime_hooks(void) {
    static dsd_opts opts;
    static dsd_state state;
    dsd_frontend_metrics metrics;
    fill_metric_inputs(&opts, &state);

    dsd_rtl_stream_metrics_hooks_set(NULL);
    g_latest_opts = &opts;
    g_latest_state = NULL;
    assert(dsd_app_frontend_get_metrics(&metrics) == 0);
    assert(metrics.output_rate_hz == 0U);
    assert(metrics.snr_c4fm_db == -100.0);
    assert(metrics.snr_gfsk_eye_db == -100.0);
    assert(metrics.requested_ppm == -3);
    assert(metrics.tuner_gain_is_auto == 1);
    assert(metrics.spectrum_size == 0);
    assert(dsd_app_frontend_constellation_get(NULL, 0) == 0);

    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.output_kind = hook_output_kind;
    hooks.output_rate_hz = hook_output_rate;
    hooks.symbol_profile = hook_symbol_profile;
    hooks.cqpsk_status = hook_cqpsk_status;
    hooks.snr_c4fm_db = hook_snr_c4fm;
    hooks.snr_c4fm_eye_db = hook_snr_c4fm_eye;
    hooks.snr_cqpsk_db = hook_snr_cqpsk;
    hooks.snr_gfsk_db = hook_snr_gfsk;
    hooks.snr_gfsk_eye_db = hook_snr_gfsk_eye;
    hooks.snr_qpsk_const_db = hook_snr_qpsk_const;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    reset_snr_hook_fakes(23.5, 19.25, 17.75);
    g_latest_opts = &opts;
    g_latest_state = &state;
    assert(dsd_app_frontend_get_metrics(&metrics) == 0);
    assert(metrics.output_kind == DSD_FRONTEND_RTL_OUTPUT_SYMBOL_CQPSK);
    assert(metrics.output_rate_hz == 48000U);
    assert(metrics.symbol_rate_hz == 4800);
    assert(metrics.symbol_levels == 4);
    assert(metrics.channel_profile == 5);
    assert(metrics.channel_bandwidth_hz == 12500);
    assert(metrics.cqpsk_enable == 1);
    assert(metrics.cqpsk_timing_active == 1);
    assert(metrics.snr_c4fm_db == 23.5);
    assert(metrics.snr_cqpsk_db == 19.25);
    assert(metrics.snr_gfsk_db == 17.75);
    assert(metrics.snr_c4fm_eye_db == -100.0);
    assert(metrics.snr_gfsk_eye_db == -100.0);
    assert(metrics.snr_qpsk_const_db == -100.0);
    assert(g_snr_c4fm_eye_calls == 0);
    assert(g_snr_gfsk_eye_calls == 0);
    assert(g_snr_qpsk_const_calls == 0);

    /* No profile published yet: the width has to say "nothing to draw" rather than
     * the WIDE fallback's 16 kHz, or a consumer shades a channel band over a
     * session that has not chosen a channel. */
    hooks.symbol_profile = hook_symbol_profile_unpublished;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    assert(dsd_app_frontend_get_metrics(&metrics) == 0);
    assert(metrics.symbol_rate_hz == 0);
    assert(metrics.channel_bandwidth_hz == 0);
    /* A TETRA stream draws its 22.5 kHz channel; it drew WIDE's 16 kHz while TETRA ran on WIDE. */
    hooks.symbol_profile = hook_symbol_profile_tetra;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    assert(dsd_app_frontend_get_metrics(&metrics) == 0);
    assert(metrics.symbol_rate_hz == 18000);
    assert(metrics.channel_profile == DSD_RTL_STREAM_CHANNEL_PROFILE_TETRA);
    assert(metrics.channel_bandwidth_hz == 22500);
    hooks.symbol_profile = hook_symbol_profile;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    assert(dsd_app_frontend_get_metrics(&metrics) == 0);
    assert(metrics.channel_bandwidth_hz == 12500);

    assert(dsd_app_frontend_get_metrics_with_snr_fallbacks(&metrics, DSD_FRONTEND_SNR_FALLBACK_ALL) == 0);
    assert(metrics.snr_c4fm_db == 23.5);
    assert(metrics.snr_cqpsk_db == 19.25);
    assert(metrics.snr_gfsk_db == 17.75);
    assert(metrics.snr_c4fm_eye_db == -100.0);
    assert(metrics.snr_gfsk_eye_db == -100.0);
    assert(metrics.snr_qpsk_const_db == -100.0);
    assert(g_snr_c4fm_eye_calls == 0);
    assert(g_snr_gfsk_eye_calls == 0);
    assert(g_snr_qpsk_const_calls == 0);

    reset_snr_hook_fakes(-100.0, -100.0, -100.0);
    assert(dsd_app_frontend_get_metrics_with_snr_fallbacks(&metrics, DSD_FRONTEND_SNR_FALLBACK_C4FM_EYE
                                                                         | DSD_FRONTEND_SNR_FALLBACK_QPSK_CONST)
           == 0);
    assert(metrics.snr_c4fm_eye_db == 7.25);
    assert(metrics.snr_qpsk_const_db == 9.75);
    assert(metrics.snr_gfsk_eye_db == -100.0);
    assert(g_snr_c4fm_eye_calls == 1);
    assert(g_snr_gfsk_eye_calls == 0);
    assert(g_snr_qpsk_const_calls == 1);

    reset_snr_hook_fakes(-100.0, -100.0, -100.0);
    assert(dsd_app_frontend_get_metrics_with_snr_fallbacks(&metrics, DSD_FRONTEND_SNR_FALLBACK_GFSK_EYE) == 0);
    assert(metrics.snr_c4fm_eye_db == -100.0);
    assert(metrics.snr_gfsk_eye_db == 6.5);
    assert(metrics.snr_qpsk_const_db == -100.0);
    assert(g_snr_c4fm_eye_calls == 0);
    assert(g_snr_gfsk_eye_calls == 1);
    assert(g_snr_qpsk_const_calls == 0);
    dsd_rtl_stream_metrics_hooks_set(NULL);
}

/*
 * Metrics read from a snapshot the caller already holds.
 *
 * A frontend building one frame reads metrics and snapshot fields both. Through the
 * implicit accessors that is two consumes, and a publish landing between them leaves
 * the two halves of the frame describing different generations. This variant exists
 * so the caller can consume once; the whole point is that it does not consume again.
 */
static void
test_metrics_for_snapshot_does_not_consume(void) {
    /* Static, like the case below: these are far too large for the stack. */
    static dsd_opts opts;
    static dsd_state state;
    dsd_frontend_metrics from_accessors;
    dsd_frontend_metrics from_snapshot;

    fill_metric_inputs(&opts, &state);
    g_latest_opts = &opts;
    g_latest_state = &state;

    g_latest_opts_calls = 0;
    g_latest_state_calls = 0;
    assert(dsd_app_frontend_get_metrics_with_snr_fallbacks(&from_accessors, DSD_FRONTEND_SNR_FALLBACK_ALL) == 0);
    assert(g_latest_opts_calls == 1);
    assert(g_latest_state_calls == 1);

    g_latest_opts_calls = 0;
    g_latest_state_calls = 0;
    assert(dsd_app_frontend_get_metrics_for_snapshot(&opts, &state, &from_snapshot, DSD_FRONTEND_SNR_FALLBACK_ALL)
           == 0);
    assert(g_latest_opts_calls == 0);
    assert(g_latest_state_calls == 0);

    /* Same inputs, same answer: the two differ only in where the snapshot comes from. */
    assert(from_snapshot.requested_ppm == from_accessors.requested_ppm);
    assert(from_snapshot.output_rate_hz == from_accessors.output_rate_hz);
    assert(from_snapshot.symbol_rate_hz == from_accessors.symbol_rate_hz);
    assert(from_snapshot.cqpsk_enable == from_accessors.cqpsk_enable);

    /* Missing snapshots are the pre-first-publish state, not an error; a missing
     * output buffer is the only thing there is to reject. */
    assert(dsd_app_frontend_get_metrics_for_snapshot(NULL, NULL, &from_snapshot, 0U) == 0);
    assert(dsd_app_frontend_get_metrics_for_snapshot(&opts, &state, NULL, 0U) < 0);

    g_latest_opts = NULL;
    g_latest_state = NULL;
}

/*
 * A session on a non-radio input publishes none of the RTL stream's readings.
 *
 * The stream globals behind these hooks outlive the session that filled them, so a
 * host that starts a second session on a different input used to show the previous
 * run's output rate, symbol clock and SNR next to a decoder that never had a
 * demodulator. Only the Android app can reach this -- the CLI is one input per
 * process -- and there it put a live-looking carrier lock on screen for a UDP feed.
 */
static void
test_metrics_ignore_stream_hooks_off_radio(void) {
    static dsd_opts opts;
    static dsd_state state;
    dsd_frontend_metrics metrics;

    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.output_kind = hook_output_kind;
    hooks.output_rate_hz = hook_output_rate;
    hooks.symbol_profile = hook_symbol_profile;
    hooks.cqpsk_status = hook_cqpsk_status;
    hooks.snr_c4fm_db = hook_snr_c4fm;
    hooks.snr_c4fm_eye_db = hook_snr_c4fm_eye;
    hooks.snr_cqpsk_db = hook_snr_cqpsk;
    hooks.snr_gfsk_db = hook_snr_gfsk;
    hooks.snr_gfsk_eye_db = hook_snr_gfsk_eye;
    hooks.snr_qpsk_const_db = hook_snr_qpsk_const;
    dsd_rtl_stream_metrics_hooks_set(&hooks);

    /* Hooks installed and reporting healthy values throughout: the input type is
     * the only thing that changes between the two halves of this case. */
    const dsd_audio_in_type non_radio[] = {AUDIO_IN_PULSE, AUDIO_IN_UDP, AUDIO_IN_TCP, AUDIO_IN_WAV,
                                           AUDIO_IN_SYMBOL_BIN};
    for (size_t i = 0; i < sizeof(non_radio) / sizeof(non_radio[0]); i++) {
        fill_metric_inputs(&opts, &state);
        opts.audio_in_type = non_radio[i];
        reset_snr_hook_fakes(23.5, 19.25, 17.75);

        assert(dsd_app_frontend_get_metrics_for_snapshot(&opts, &state, &metrics, DSD_FRONTEND_SNR_FALLBACK_ALL) == 0);
        assert(metrics.output_rate_hz == 0U);
        assert(metrics.symbol_rate_hz == 0);
        assert(metrics.symbol_levels == 0);
        assert(metrics.cqpsk_enable == 0);
        assert(metrics.stream_active == 0);
        assert(metrics.carrier_lock == 0);
        assert(metrics.cfo_hz == 0.0);
        /* The invalid sentinel, not a number: a frontend renders this as "no
         * reading" rather than as a measurement. */
        assert(metrics.snr_c4fm_db == -100.0);
        assert(metrics.snr_cqpsk_db == -100.0);
        assert(metrics.snr_gfsk_db == -100.0);
        /* The eye/constellation estimators are never consulted either. */
        assert(metrics.snr_c4fm_eye_db == -100.0);
        assert(metrics.snr_gfsk_eye_db == -100.0);
        assert(metrics.snr_qpsk_const_db == -100.0);
        assert(g_snr_c4fm_eye_calls == 0);
        assert(g_snr_gfsk_eye_calls == 0);
        assert(g_snr_qpsk_const_calls == 0);
        /* Requested PPM is opts-derived, so it survives; it describes the request,
         * not a measurement. */
        assert(metrics.requested_ppm == -3);
    }

    /* Issue #1093: MBE playback runs no stream either, though its options still name the radio, so what an earlier
     * session's stream left is not its reading. */
    fill_metric_inputs(&opts, &state);
    opts.playfiles = 1;
    reset_snr_hook_fakes(23.5, 19.25, 17.75);
    assert(dsd_app_frontend_get_metrics_for_snapshot(&opts, &state, &metrics, DSD_FRONTEND_SNR_FALLBACK_ALL) == 0);
    assert(metrics.output_rate_hz == 0U && metrics.symbol_rate_hz == 0);
    assert(metrics.snr_c4fm_db == -100.0 && metrics.snr_c4fm_eye_db == -100.0);
    assert(g_snr_c4fm_eye_calls == 0);
    opts.playfiles = 0;

    /* Same hooks, radio input: the readings come back. This is what proves the
     * assertions above are about the input type and not about a broken hook table. */
    fill_metric_inputs(&opts, &state);
    reset_snr_hook_fakes(23.5, 19.25, 17.75);
    assert(dsd_app_frontend_get_metrics_for_snapshot(&opts, &state, &metrics, DSD_FRONTEND_SNR_FALLBACK_ALL) == 0);
    assert(metrics.output_rate_hz == 48000U);
    assert(metrics.symbol_rate_hz == 4800);
    assert(metrics.snr_c4fm_db == 23.5);

    dsd_rtl_stream_metrics_hooks_set(NULL);
}

/*
 * A new metrics field has to be zero on an input with no demodulator behind it.
 * frontend_metrics_defaults() memsets the struct, so this is really a guard
 * against someone later filling the field ahead of the radio check.
 */
static void
test_channel_bandwidth_is_zero_off_radio(void) {
    static dsd_opts opts;
    static dsd_state state;
    dsd_frontend_metrics metrics;
    fill_metric_inputs(&opts, &state);
    opts.audio_in_type = AUDIO_IN_PULSE;

    /* Poison, so a field left unwritten is visible rather than accidentally right. */
    metrics.channel_bandwidth_hz = 12500;
    assert(dsd_app_frontend_get_metrics_for_snapshot(&opts, &state, &metrics, 0) == 0);
    assert(metrics.channel_bandwidth_hz == 0);
}

static int g_analog_kind;
static int g_analog_width_hz;
static int g_analog_lpf_on;
static int g_analog_active;

static int
hook_output_kind_monitor(void) {
    return DSD_FRONTEND_RTL_OUTPUT_AUDIO_MONITOR;
}

static int
hook_symbol_profile_wide(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile) {
    if (out_symbol_rate_hz) {
        *out_symbol_rate_hz = 4800;
    }
    if (out_levels) {
        *out_levels = 4;
    }
    if (out_channel_profile) {
        *out_channel_profile = 0; /* DSD_CH_LPF_PROFILE_WIDE */
    }
    return 0;
}

static int
hook_analog_profile(int* out_kind, int* out_width_hz, int* out_lpf_on) {
    if (out_kind) {
        *out_kind = g_analog_active ? g_analog_kind : 0;
    }
    if (out_width_hz) {
        *out_width_hz = g_analog_active ? g_analog_width_hz : 0;
    }
    if (out_lpf_on) {
        *out_lpf_on = g_analog_active ? g_analog_lpf_on : 0;
    }
    return g_analog_active;
}

/*
 * On the analog monitor the channel is the analog width the front end published,
 * not twice a digital profile's edge: the width-driven filter reports its own
 * width, and where the DSP rate is what bounds the channel (the historical
 * default below a 20 kHz DSP rate) the width is flagged as DSP-limited. Digital
 * output and the M17 encoder's monitor path keep the profile rule.
 */
static void
test_analog_channel_bandwidth(void) {
    static dsd_opts opts;
    static dsd_state state;
    dsd_frontend_metrics metrics;
    fill_metric_inputs(&opts, &state);
    g_latest_opts = &opts;
    g_latest_state = &state;

    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.output_kind = hook_output_kind_monitor;
    hooks.symbol_profile = hook_symbol_profile_wide;
    hooks.analog_profile = hook_analog_profile;
    dsd_rtl_stream_metrics_hooks_set(&hooks);

    g_analog_active = 1;
    g_analog_kind = DSD_ANALOG_DEMOD_FM;
    g_analog_width_hz = 12500;
    g_analog_lpf_on = 1;
    assert(dsd_app_frontend_get_metrics(&metrics) == 0);
    assert(metrics.channel_bandwidth_hz == 12500);
    assert(metrics.channel_bandwidth_dsp_limited == 0);
    assert(metrics.channel_analog_kind == DSD_ANALOG_DEMOD_FM);

    g_analog_width_hz = 12000;
    g_analog_lpf_on = 0;
    assert(dsd_app_frontend_get_metrics(&metrics) == 0);
    assert(metrics.channel_bandwidth_hz == 12000);
    assert(metrics.channel_bandwidth_dsp_limited == 1);

    /* The AM monitor (issue #524) reports its width with the AM kind. */
    g_analog_kind = DSD_ANALOG_DEMOD_AM;
    g_analog_width_hz = 6000;
    g_analog_lpf_on = 1;
    assert(dsd_app_frontend_get_metrics(&metrics) == 0);
    assert(metrics.channel_bandwidth_hz == 6000);
    assert(metrics.channel_analog_kind == DSD_ANALOG_DEMOD_AM);

    /* Monitor output without the analog family (the M17 encoder): the profile rule. */
    g_analog_active = 0;
    assert(dsd_app_frontend_get_metrics(&metrics) == 0);
    assert(metrics.channel_bandwidth_hz == 12500); /* the stub's 6250 Hz edge, doubled */
    assert(metrics.channel_bandwidth_dsp_limited == 0);
    assert(metrics.channel_analog_kind == -1);

    /* Digital output ignores a stale analog mirror. */
    g_analog_active = 1;
    g_analog_width_hz = 8000;
    hooks.output_kind = hook_output_kind;
    hooks.symbol_profile = hook_symbol_profile;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    assert(dsd_app_frontend_get_metrics(&metrics) == 0);
    assert(metrics.channel_bandwidth_hz == 12500);
    assert(metrics.channel_bandwidth_dsp_limited == 0);
    assert(metrics.channel_analog_kind == -1);

    /* Off radio nothing is reported, analog or not. */
    hooks.output_kind = hook_output_kind_monitor;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    opts.audio_in_type = AUDIO_IN_PULSE;
    metrics.channel_bandwidth_dsp_limited = 1;
    metrics.channel_analog_kind = DSD_ANALOG_DEMOD_AM;
    assert(dsd_app_frontend_get_metrics_for_snapshot(&opts, &state, &metrics, 0) == 0);
    assert(metrics.channel_bandwidth_hz == 0);
    assert(metrics.channel_bandwidth_dsp_limited == 0);
    assert(metrics.channel_analog_kind == -1);

    g_analog_active = 0;
    dsd_rtl_stream_metrics_hooks_set(NULL);
}

/*
 * Visualizer accessors on a build with no radio backend.
 *
 * This target compiles frontend.c without USE_RADIO, so every accessor takes
 * its stub branch. A frontend that renders whatever comes back needs a zero
 * count and defined out-params from that branch, not an uninitialised axis.
 */
static void
test_visualizer_getters_without_radio(void) {
    float bins[8];
    int rate = 1234;
    int sps = 7;
    uint32_t center = 99U;
    uint32_t span = 99U;

    assert(dsd_app_frontend_constellation_get(bins, 4) == 0);
    assert(dsd_app_frontend_eye_get(bins, 4, &sps) == 0);
    assert(sps == 0);
    assert(dsd_app_frontend_spectrum_get(bins, 4, &rate) == 0);
    assert(rate == 0);

    uint32_t serial = 99U;
    assert(dsd_app_frontend_wideband_spectrum_get(bins, 4, &center, &span, &serial) == 0);
    assert(center == 0U);
    assert(span == 0U);
    assert(serial == 0U);
    assert(dsd_app_frontend_wideband_spectrum_get(NULL, 0, NULL, NULL, NULL) == 0);

    /* Toggling production must stay harmless with no stream behind it. */
    dsd_app_frontend_wideband_spectrum_set_enabled(1);
    assert(dsd_app_frontend_wideband_spectrum_get(bins, 4, NULL, NULL, NULL) == 0);
    dsd_app_frontend_wideband_spectrum_set_enabled(0);
}

/* The receiver's own level, as the stream publishes it from the producer (the reader thread, or the demod for a
   replay): unclassified, stamped when it was measured. g_level_age_ms ages the stamp against now; a producer that is
   still delivering stamps every block, so a fresh level has age 0. */
static dsd_input_level_snapshot g_stream_level;
static uint64_t g_level_age_ms;
static int g_stream_level_calls;

static int
hook_input_level(dsd_input_level_snapshot* out) {
    g_stream_level_calls++;
    *out = g_stream_level;
    if (out->sample_count > 0U) {
        out->updated_ms = dsd_realtime_mono_ms() - g_level_age_ms;
    }
    return 0;
}

static int
db_near(double a, double b) {
    return fabs(a - b) < 1e-9;
}

static void
install_stream_level(double rms_dbfs, double peak_dbfs, double clip_pct, uint64_t age_ms) {
    DSD_MEMSET(&g_stream_level, 0, sizeof(g_stream_level));
    g_stream_level.status = DSD_INPUT_LEVEL_UNKNOWN;
    g_stream_level.source = DSD_INPUT_LEVEL_SOURCE_RTL_CU8;
    g_stream_level.rms_dbfs = rms_dbfs;
    g_stream_level.peak_dbfs = peak_dbfs;
    g_stream_level.clip_pct = clip_pct;
    g_stream_level.sample_count = 16384U;
    g_level_age_ms = age_ms;
    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.input_level = hook_input_level;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
}

/* Issue B6: the level a frontend shows is classified by the classifier the decoder warns with, against the user's own
   threshold (opts->input_warn_db), not the default. */
static void
test_input_level_fresh_levels_classified_with_custom_threshold(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    fill_metric_inputs(opts, state);
    dsd_input_level_snapshot level;

    install_stream_level(-50.0, -20.0, 0.0, 0U);
    opts->input_warn_db = -40.0;
    assert(dsd_app_frontend_input_level(opts, &level) == 1);
    assert(level.status == DSD_INPUT_LEVEL_LOW);
    assert(level.source == DSD_INPUT_LEVEL_SOURCE_RTL_CU8);
    assert(level.sample_count == 16384U);
    assert(db_near(level.rms_dbfs, -50.0));
    assert(db_near(level.peak_dbfs, -20.0));

    opts->input_warn_db = -60.0;
    assert(dsd_app_frontend_input_level(opts, &level) == 1);
    assert(level.status == DSD_INPUT_LEVEL_OK);

    install_stream_level(-20.0, -0.5, 0.0, 0U);
    assert(dsd_app_frontend_input_level(opts, &level) == 1);
    assert(level.status == DSD_INPUT_LEVEL_HOT);
    install_stream_level(-20.0, -0.5, 0.2, 0U);
    assert(dsd_app_frontend_input_level(opts, &level) == 1);
    assert(level.status == DSD_INPUT_LEVEL_CLIPPING);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    free(state);
    free(opts);
}

/* The decoder copies the stream's level into its state only every 64 decoded symbols, so it goes quiet whenever the
   decoder does (no sync, a blocked decode loop). The frontend reads the stream's own copy: while the producer delivers
   samples, the level stays fresh whatever the decoder's copy says. */
static void
test_input_level_producer_samples_without_decoder_stay_fresh(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    fill_metric_inputs(opts, state);
    opts->input_warn_db = -40.0;
    /* The decoder's copy: published long ago, before it stopped publishing. */
    state->input_level.status = DSD_INPUT_LEVEL_LOW;
    state->input_level.source = DSD_INPUT_LEVEL_SOURCE_RTL_CU8;
    state->input_level.rms_dbfs = -70.0;
    state->input_level.sample_count = 16384U;
    state->input_level.updated_ms = 1U;

    install_stream_level(-29.0, -10.0, 0.0, 0U);
    g_stream_level_calls = 0;
    dsd_input_level_snapshot level;
    for (int i = 0; i < 3; i++) {
        assert(dsd_app_frontend_input_level(opts, &level) == 1);
        assert(level.status == DSD_INPUT_LEVEL_OK);
        assert(db_near(level.rms_dbfs, -29.0));
    }
    assert(g_stream_level_calls == 3);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    free(state);
    free(opts);
}

/* A receiver that stops delivering keeps its last level in the stream's copy: older than DSD_INPUT_LEVEL_STALE_MS it
   is "No input", with no readings and no status, never its last reading. */
static void
test_input_level_silence_shows_no_input(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    fill_metric_inputs(opts, state);
    opts->input_warn_db = -40.0;
    dsd_input_level_snapshot level;

    install_stream_level(-29.0, -10.0, 0.0, DSD_INPUT_LEVEL_STALE_MS - 500U);
    assert(dsd_app_frontend_input_level(opts, &level) == 1);
    assert(level.status == DSD_INPUT_LEVEL_OK);

    install_stream_level(-29.0, -10.0, 0.0, DSD_INPUT_LEVEL_STALE_MS + 500U);
    DSD_MEMSET(&level, 0x5a, sizeof(level));
    assert(dsd_app_frontend_input_level(opts, &level) == 0);
    assert(level.status == DSD_INPUT_LEVEL_UNKNOWN);
    assert(level.sample_count == 0U);
    assert(db_near(level.rms_dbfs, 0.0) && db_near(level.peak_dbfs, 0.0) && db_near(level.clip_pct, 0.0));

    /* A stale level that would classify as a warning is no warning either. */
    install_stream_level(-6.0, -0.1, 0.5, DSD_INPUT_LEVEL_STALE_MS + 500U);
    assert(dsd_app_frontend_input_level(opts, &level) == 0);
    assert(level.status == DSD_INPUT_LEVEL_UNKNOWN);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    free(state);
    free(opts);
}

/* No level yet (the stream has not started, or dropped its level at a stop): blank, never a LOW made up from the
   empty copy's -120 dBFS. Not a radio: no RF level at all, and the decoder's PCM path stays the frontend's. */
static void
test_input_level_never_received_is_blank(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    fill_metric_inputs(opts, state);
    opts->input_warn_db = -40.0;
    dsd_input_level_snapshot level;

    dsd_rtl_stream_metrics_hooks_set(NULL);
    assert(dsd_app_frontend_input_level(opts, &level) == 0);
    assert(level.status == DSD_INPUT_LEVEL_UNKNOWN);
    assert(level.sample_count == 0U);

    install_stream_level(-120.0, -120.0, 0.0, 0U);
    g_stream_level.source = DSD_INPUT_LEVEL_SOURCE_UNKNOWN;
    g_stream_level.sample_count = 0U;
    assert(dsd_app_frontend_input_level(opts, &level) == 0);
    assert(level.status == DSD_INPUT_LEVEL_UNKNOWN);
    assert(level.sample_count == 0U);
    assert(db_near(level.rms_dbfs, 0.0));

    install_stream_level(-29.0, -10.0, 0.0, 0U);
    opts->audio_in_type = AUDIO_IN_PULSE;
    g_stream_level_calls = 0;
    assert(dsd_app_frontend_input_level(opts, &level) == -1);
    assert(level.status == DSD_INPUT_LEVEL_UNKNOWN);
    assert(level.sample_count == 0U);
    assert(g_stream_level_calls == 0);
    assert(dsd_app_frontend_input_level(NULL, &level) == -1);
    assert(dsd_app_frontend_input_level(opts, NULL) == -1);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    free(state);
    free(opts);
}

int
main(void) {
    test_metrics_for_snapshot_does_not_consume();
    test_metrics_fallback_and_runtime_hooks();
    test_metrics_ignore_stream_hooks_off_radio();
    test_channel_bandwidth_is_zero_off_radio();
    test_analog_channel_bandwidth();
    test_visualizer_getters_without_radio();
    test_input_level_fresh_levels_classified_with_custom_threshold();
    test_input_level_producer_samples_without_decoder_stay_fresh();
    test_input_level_silence_shows_no_input();
    test_input_level_never_received_is_blank();
    printf("UI_FRONTEND_METRICS: OK\n");
    return 0;
}
