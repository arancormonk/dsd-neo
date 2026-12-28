// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/frontend.h>
#include <dsd-neo/app_control/input_level_view.h>
#include <dsd-neo/app_control/input_view.h>
#include <dsd-neo/app_control/snapshot.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <stddef.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

#ifdef USE_RADIO
#include <dsd-neo/io/iq_net.h>
#include <dsd-neo/io/rtl_stream_c.h>
#endif

enum { FRONTEND_SNR_INVALID_DB = -50 };

static void
frontend_metrics_defaults(dsd_frontend_metrics* out, const dsd_opts* opts) {
    DSD_MEMSET(out, 0, sizeof(*out));
    out->snr_c4fm_db = -100.0;
    out->snr_c4fm_eye_db = -100.0;
    out->snr_cqpsk_db = -100.0;
    out->snr_gfsk_db = -100.0;
    out->snr_gfsk_eye_db = -100.0;
    out->snr_qpsk_const_db = -100.0;
    out->requested_ppm = opts ? opts->rtlsdr_ppm_error : 0;
    out->tuner_gain_is_auto = 1;
    out->channel_analog_kind = -1;
}

static int
frontend_snr_value_is_valid(double snr_db) {
    return snr_db > (double)FRONTEND_SNR_INVALID_DB;
}

/*
 * Whether anything below the decoder is a radio at all.
 *
 * Every reading gathered further down comes from the RTL stream, whose state is
 * process-global and outlives the session that produced it. A host that runs a
 * second session on a different input -- the Android app is the only frontend
 * that can, since the CLI is one input per process -- would otherwise republish
 * the previous run's carrier lock, CFO, SNR and output rate as though a decoder
 * with no demodulator behind it had measured them. The input type is what says
 * whether any of it applies; it is re-parsed per session, so it cannot go stale
 * the way the stream globals do.
 *
 * MBE playback has no radio below it either, though its options may still name one.
 *
 * Shared with the notification publisher through <dsd-neo/app_control/input_view.h> so
 * the two cannot come to disagree about whether a session has a tuner behind it.
 */
static int
frontend_input_is_radio(const dsd_opts* opts) {
    return dsd_app_input_is_radio(opts);
}

/*
 * The channel width to draw. On the analog monitor it is the analog width the front
 * end published: the configured width while the width-driven filter runs, otherwise
 * the width the DSP rate leaves (flagged), with the demodulator kind it belongs to.
 * The M17 encoder shares the monitor output without being the analog family, and
 * publishes no analog profile.
 */
static int
frontend_channel_bandwidth_hz(const dsd_frontend_metrics* m, int* out_dsp_limited, int* out_analog_kind) {
    *out_dsp_limited = 0;
    *out_analog_kind = -1;
    if (m->output_kind == DSD_FRONTEND_RTL_OUTPUT_AUDIO_MONITOR) {
        int kind = 0;
        int width_hz = 0;
        int lpf_on = 0;
        if (dsd_rtl_stream_metrics_hook_analog_profile(&kind, &width_hz, &lpf_on) > 0 && width_hz > 0) {
            *out_dsp_limited = lpf_on ? 0 : 1;
            *out_analog_kind = kind;
            return width_hz;
        }
    }
    /* Only once the front end has actually published a profile. The mirror behind
     * channel_profile is process-global and reads WIDE until the first publish, so
     * deriving a width from it unconditionally reports 16 kHz for a session that
     * has not chosen a channel yet -- and a consumer drawing that shades a channel
     * band over the waterfall that belongs to nothing. 0 is the documented "there
     * is nothing to draw". */
    return (m->symbol_rate_hz > 0) ? (int)(2.0 * dsd_channel_lpf_protected_edge_hz(m->channel_profile)) : 0;
}

static void
frontend_metrics_from_runtime_hooks(dsd_frontend_metrics* out) {
    out->output_rate_hz = dsd_rtl_stream_metrics_hook_output_rate_hz();
    out->output_kind = dsd_rtl_stream_metrics_hook_output_kind();
    (void)dsd_rtl_stream_metrics_hook_symbol_profile(&out->symbol_rate_hz, &out->symbol_levels, &out->channel_profile);
    out->channel_bandwidth_hz =
        frontend_channel_bandwidth_hz(out, &out->channel_bandwidth_dsp_limited, &out->channel_analog_kind);
    out->stream_generation = dsd_rtl_stream_metrics_hook_stream_generation();
    out->stream_active = dsd_rtl_stream_metrics_hook_stream_active();
    (void)dsd_rtl_stream_metrics_hook_input_level(&out->input_level);
    /* After the level: a stream that opened or stopped since the level was read moves it (issue #936). */
    out->stream_session_generation = dsd_rtl_stream_metrics_hook_stream_session_generation();
    (void)dsd_rtl_stream_metrics_hook_cqpsk_status(&out->cqpsk_enable, &out->cqpsk_timing_active);
    out->cqpsk_timing_bias = dsd_rtl_stream_metrics_hook_cqpsk_timing_bias();
    out->snr_bias_evm = dsd_rtl_stream_metrics_hook_snr_bias_evm();
    out->snr_c4fm_db = dsd_rtl_stream_metrics_hook_snr_c4fm_db();
    out->snr_cqpsk_db = dsd_rtl_stream_metrics_hook_snr_cqpsk_db();
    out->snr_gfsk_db = dsd_rtl_stream_metrics_hook_snr_gfsk_db();
}

/*
 * The receiver's level from the stream's own copy, which the producer publishes with every block it delivers (B6).
 * The decoder's copy (state->input_level) refreshes only every 64 decoded symbols, so it holds its last reading
 * whenever the decoder stops, and the stream's copy holds it when the receiver stops: only the measurement's age says
 * which. The classification is the decoder's own, against the user's threshold, so the row and the warnings agree.
 */
int
dsd_app_frontend_input_level(const dsd_opts* opts, dsd_input_level_snapshot* out) {
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!frontend_input_is_radio(opts)) {
        return -1;
    }
    dsd_input_level_snapshot level;
    DSD_MEMSET(&level, 0, sizeof(level));
    if (dsd_rtl_stream_metrics_hook_input_level(&level) != 0) {
        return 0;
    }
    return dsd_app_input_level_from_raw(opts, &level, dsd_realtime_mono_ms(), out) == 1 ? 1 : 0;
}

const char*
dsd_app_frontend_iq_stream_state(const dsd_opts* opts) {
    if (!opts || !dsd_opts_input_is_iq_stream(opts)) {
        return NULL;
    }
#ifdef USE_RADIO
    const int udp = dsd_opts_audio_in_dev_is_iqudp_spec(opts->audio_in_dev);
    int reconnecting = 0;
    switch (dsd_iq_net_published_state(&reconnecting)) {
        case DSD_IQ_NET_STATE_CONNECTING: return udp ? "opening" : (reconnecting ? "reconnecting" : "connecting");
        case DSD_IQ_NET_STATE_WAITING: return "waiting for data";
        case DSD_IQ_NET_STATE_STREAMING: return udp ? "receiving" : "connected";
        case DSD_IQ_NET_STATE_STALLED: return "no input";
        default: return "stopped";
    }
#else
    return "stopped";
#endif
}

const char*
dsd_app_frontend_if_audio_state(const dsd_opts* opts, int* out_channels) {
    if (out_channels) {
        *out_channels = 0;
    }
    if (!opts || !dsd_opts_input_is_if_audio(opts)) {
        return NULL;
    }
#ifdef USE_RADIO
    /* The state of the open these options describe (the input and its IF settings), never of one a later switch or
       restart made in its place. */
    switch (rtl_stream_if_audio_state_of(opts->audio_in_dev, &opts->real_if, out_channels)) {
        case RTL_IF_AUDIO_STATE_OPENING: return "opening";
        case RTL_IF_AUDIO_STATE_RECEIVING: return "receiving";
        case RTL_IF_AUDIO_STATE_NO_INPUT: return "no input";
        case RTL_IF_AUDIO_STATE_REOPENING: return "reopening";
        default: return "stopped";
    }
#else
    return "stopped";
#endif
}

static void
frontend_metrics_add_snr_fallbacks(dsd_frontend_metrics* out, unsigned int snr_fallbacks) {
    if ((snr_fallbacks & DSD_FRONTEND_SNR_FALLBACK_C4FM_EYE) != 0u && !frontend_snr_value_is_valid(out->snr_c4fm_db)) {
        out->snr_c4fm_eye_db = dsd_rtl_stream_metrics_hook_snr_c4fm_eye_db();
    }
    if ((snr_fallbacks & DSD_FRONTEND_SNR_FALLBACK_GFSK_EYE) != 0u && !frontend_snr_value_is_valid(out->snr_gfsk_db)) {
        out->snr_gfsk_eye_db = dsd_rtl_stream_metrics_hook_snr_gfsk_eye_db();
    }
    if ((snr_fallbacks & DSD_FRONTEND_SNR_FALLBACK_QPSK_CONST) != 0u
        && !frontend_snr_value_is_valid(out->snr_cqpsk_db)) {
        out->snr_qpsk_const_db = dsd_rtl_stream_metrics_hook_snr_qpsk_const_db();
    }
}

#ifdef USE_RADIO
/*
 * Every reading here is a value the stream published (B15, B18): frontends poll from their own threads while the
 * decoder thread soft-stops the stream or replaces the input, which frees the device, the stream internals and the
 * stream context. A snapshot's state->rtl_ctx is a copy of that pointer, never dereferenced here; the output rate is
 * the metrics hook's (frontend_metrics_from_runtime_hooks()).
 */
static void
frontend_metrics_from_radio(const dsd_opts* opts, dsd_frontend_metrics* out) {
    /* The settings, from the options (issue #1072): a stopped stream leaves its last published ones behind. */
    out->iq_balance = opts->rtl_iq_balance ? 1 : 0;
    out->iq_dc_enabled = opts->rtl_iq_dc_block ? 1 : 0;
    out->iq_dc_shift_k = dsd_opts_iq_dc_shift(opts);
    out->ted_gain = dsd_opts_ted_gain(opts);
    out->ted_sps = rtl_stream_get_ted_sps();
    out->cfo_hz = rtl_stream_get_cfo_hz();
    out->carrier_lock = rtl_stream_get_carrier_lock();
    out->costas_err_q14 = rtl_stream_get_costas_err_q14();
    out->nco_q15 = rtl_stream_get_nco_q15();
    out->demod_rate_hz = rtl_stream_get_demod_rate_hz();
    /* The getter keeps the last stream's rate; no stream has none. */
    out->complex_rate_hz = out->stream_active ? rtl_stream_get_complex_rate_hz() : 0;
    const int lpf_default = rtl_stream_channel_lpf_default();
    if (lpf_default >= 0) {
        out->channel_lpf_default =
            lpf_default ? DSD_FRONTEND_CHANNEL_LPF_DEFAULT_ON : DSD_FRONTEND_CHANNEL_LPF_DEFAULT_OFF;
    }
    out->fll_band_edge_freq_hz = rtl_stream_get_fll_band_edge_freq_hz();
    out->spectrum_size = rtl_stream_spectrum_get_size();
    out->snr_bias_c4fm = rtl_stream_get_snr_bias_c4fm();
    out->requested_ppm = rtl_stream_get_requested_ppm(opts);
    out->tuner_gain_valid = (rtl_stream_get_gain(&out->tuner_gain_tenth_db, &out->tuner_gain_is_auto) == 0) ? 1 : 0;
    out->tuner_autogain = rtl_stream_get_tuner_autogain();

    rtl_stream_costas_metrics cm;
    DSD_MEMSET(&cm, 0, sizeof(cm));
    if (rtl_stream_get_costas_metrics(&cm) == 0) {
        out->costas.err_smooth_avg_q14 = cm.err_smooth_avg_q14;
        out->costas.err_raw_avg_q14 = cm.err_raw_avg_q14;
        out->costas.confidence_avg_q14 = cm.confidence_avg_q14;
        out->costas.zero_conf_pct = cm.zero_conf_pct;
        out->costas_err_q14 = cm.err_smooth_avg_q14;
    }

    int ap_locked = 0;
    (void)rtl_stream_auto_ppm_get_status(&out->auto_ppm_enabled, &out->auto_ppm_snr_db, &out->auto_ppm_df_hz, NULL,
                                         &out->auto_ppm_step_dir, NULL, &ap_locked);
    out->auto_ppm_locked = ap_locked;
    if (ap_locked) {
        (void)rtl_stream_auto_ppm_get_lock(&out->auto_ppm_locked_ppm, NULL, NULL);
    }

    rtl_stream_decode_health health;
    DSD_MEMSET(&health, 0, sizeof(health));
    if (rtl_stream_get_decode_health(&health) == 0) {
        out->decode_health.valid = health.valid;
        out->decode_health.generation = health.generation;
        out->decode_health.p25p1_fec_ok = health.p25p1_fec_ok;
        out->decode_health.p25p1_fec_err = health.p25p1_fec_err;
        out->decode_health.p25p2_facch_ok = health.p25p2_facch_ok;
        out->decode_health.p25p2_facch_err = health.p25p2_facch_err;
        out->decode_health.p25p2_sacch_ok = health.p25p2_sacch_ok;
        out->decode_health.p25p2_sacch_err = health.p25p2_sacch_err;
        out->decode_health.p25p2_voice_err = health.p25p2_voice_err;
    }
}
#endif

static int
frontend_get_metrics(const dsd_opts* opts, const dsd_state* state, dsd_frontend_metrics* out) {
    if (!out) {
        return -1;
    }
    frontend_metrics_defaults(out, opts);
    if (!frontend_input_is_radio(opts)) {
        /* The defaults are the whole truth here: no tuner, no demodulator, and an
         * invalid-SNR sentinel that keeps the estimators' no-reading value off the
         * screen. See frontend_input_is_radio(). */
        (void)state;
        return 0;
    }
    frontend_metrics_from_runtime_hooks(out);
#ifdef USE_RADIO
    frontend_metrics_from_radio(opts, out);
#endif
    (void)state;
    return 0;
}

static int
frontend_get_metrics_with_snr_fallbacks(const dsd_opts* opts, const dsd_state* state, dsd_frontend_metrics* out,
                                        unsigned int snr_fallbacks) {
    int rc = frontend_get_metrics(opts, state, out);
    if (rc != 0) {
        return rc;
    }
    /* The fallbacks are estimators of last resort, and they read the same stream
     * globals: on a non-radio input every primary reading is the invalid sentinel,
     * so asking for them would substitute a previous session's eye measurement for
     * the "no estimator reported" the caller is owed. */
    if (frontend_input_is_radio(opts)) {
        frontend_metrics_add_snr_fallbacks(out, snr_fallbacks);
    }
    return 0;
}

int
dsd_app_frontend_get_metrics(dsd_frontend_metrics* out) {
    return frontend_get_metrics(dsd_app_get_latest_opts_snapshot(), dsd_app_get_latest_snapshot(), out);
}

int
dsd_app_frontend_get_metrics_with_snr_fallbacks(dsd_frontend_metrics* out, unsigned int snr_fallbacks) {
    return frontend_get_metrics_with_snr_fallbacks(dsd_app_get_latest_opts_snapshot(), dsd_app_get_latest_snapshot(),
                                                   out, snr_fallbacks);
}

int
dsd_app_frontend_get_metrics_for_snapshot(const dsd_opts* opts, const dsd_state* state, dsd_frontend_metrics* out,
                                          unsigned int snr_fallbacks) {
    return frontend_get_metrics_with_snr_fallbacks(opts, state, out, snr_fallbacks);
}

int
dsd_app_frontend_constellation_get(float* out_xy, int max_points) {
#ifdef USE_RADIO
    return rtl_stream_constellation_get(out_xy, max_points);
#else
    (void)out_xy;
    (void)max_points;
    return 0;
#endif
}

int
dsd_app_frontend_eye_get(float* out, int max_samples, int* out_sps) {
#ifdef USE_RADIO
    return rtl_stream_eye_get(out, max_samples, out_sps);
#else
    (void)out;
    (void)max_samples;
    if (out_sps) {
        *out_sps = 0;
    }
    return 0;
#endif
}

int
dsd_app_frontend_spectrum_get(float* out_db, int max_bins, int* out_rate) {
#ifdef USE_RADIO
    return rtl_stream_spectrum_get(out_db, max_bins, out_rate);
#else
    (void)out_db;
    (void)max_bins;
    if (out_rate) {
        *out_rate = 0;
    }
    return 0;
#endif
}

int
dsd_app_frontend_wideband_spectrum_get(float* out_db, int max_bins, uint32_t* out_center_freq_hz, uint32_t* out_span_hz,
                                       uint32_t* out_frame_serial) {
#ifdef USE_RADIO
    return rtl_stream_wideband_spectrum_get(out_db, max_bins, out_center_freq_hz, out_span_hz, out_frame_serial);
#else
    (void)out_db;
    (void)max_bins;
    if (out_center_freq_hz) {
        *out_center_freq_hz = 0;
    }
    if (out_span_hz) {
        *out_span_hz = 0;
    }
    if (out_frame_serial) {
        *out_frame_serial = 0;
    }
    return 0;
#endif
}

void
dsd_app_frontend_wideband_spectrum_set_enabled(int on) {
#ifdef USE_RADIO
    rtl_stream_wideband_spectrum_set_enabled(on);
#else
    (void)on;
#endif
}
