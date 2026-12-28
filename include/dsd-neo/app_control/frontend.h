// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Frontend-facing app-control metrics API.
 *
 * This boundary exposes plain metric values without leaking live
 * dsd_opts/dsd_state pointers or IO-layer RTL types. The one accessor that does
 * take those pointers reads published snapshots, never the live objects — see
 * dsd_app_frontend_get_metrics_for_snapshot().
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_FRONTEND_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_FRONTEND_H_

#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>
#include "dsd-neo/platform/platform.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dsd_frontend_decode_health {
    int valid;
    uint32_t generation;
    unsigned int p25p1_fec_ok;
    unsigned int p25p1_fec_err;
    unsigned int p25p2_facch_ok;
    unsigned int p25p2_facch_err;
    unsigned int p25p2_sacch_ok;
    unsigned int p25p2_sacch_err;
    unsigned int p25p2_voice_err;
} dsd_frontend_decode_health;

typedef struct dsd_frontend_costas_metrics {
    int err_smooth_avg_q14;
    int err_raw_avg_q14;
    int confidence_avg_q14;
    int zero_conf_pct;
} dsd_frontend_costas_metrics;

typedef enum DSD_ATTR_PACKED {
    DSD_FRONTEND_RTL_OUTPUT_AUDIO_MONITOR = 0,
    DSD_FRONTEND_RTL_OUTPUT_FSK_DISCRIMINATOR = 1,
    DSD_FRONTEND_RTL_OUTPUT_SYMBOL_CQPSK = 2
} dsd_frontend_rtl_output_kind;

/* Whether a running RTL stream runs its channel filter where no width requests one (the unset NFM default, a
 * digital profile): the decision its configuration made (rtl_stream_channel_lpf_default()). */
typedef enum {
    DSD_FRONTEND_CHANNEL_LPF_DEFAULT_UNKNOWN = 0, /* no stream has published it (or not a radio build) */
    DSD_FRONTEND_CHANNEL_LPF_DEFAULT_OFF = 1,
    DSD_FRONTEND_CHANNEL_LPF_DEFAULT_ON = 2,
} dsd_frontend_channel_lpf_default;

typedef struct dsd_frontend_metrics {
    unsigned int output_rate_hz;
    int output_kind;
    int symbol_rate_hz;
    int symbol_levels;
    int channel_profile;
    /* Full width in Hz of the channel the demodulator is filtering. Digital:
     * twice the protected edge of channel_profile (the channel, not the filter:
     * see dsd_channel_lpf_protected_edge_hz()). Analog monitor: the published
     * analog channel width. 0 when the input is not a radio. */
    int channel_bandwidth_hz;
    /* 1 when channel_bandwidth_hz is the width the DSP rate leaves rather than
     * the configured analog width (the width-driven filter is off, or the rate
     * cannot realize the width). Always 0 for digital output. */
    int channel_bandwidth_dsp_limited;
    /* dsd_frontend_channel_lpf_default. The width the analog monitor returns to from a CQPSK toggle or a typed
     * digital scan row follows it, not the demod rate it runs at then. */
    int channel_lpf_default;
    /* The demodulator kind (DSD_ANALOG_DEMOD_*) of the analog profile behind
     * channel_bandwidth_hz, or -1 when it is not an analog monitor width: no
     * radio, digital output (including a typed scan row's profile), or the M17
     * encoder's monitor path, which publishes no analog profile. */
    int channel_analog_kind;
    uint32_t stream_generation;
    int stream_active;
    /* The stream's raw level (the producer's copy, unclassified; dsd_app_input_level_from_raw() classifies it). */
    dsd_input_level_snapshot input_level;
    /* The stream input_level belongs to (issue #936, dsd_app_input_level_identity): the stream session generation,
     * read after input_level, so a stream that opened or stopped in between always shows as a new one. */
    uint32_t stream_session_generation;

    int cqpsk_enable;
    int cqpsk_timing_active;
    int cqpsk_timing_bias;
    double snr_bias_evm;
    double snr_bias_c4fm;
    double snr_c4fm_db;
    double snr_c4fm_eye_db;
    double snr_cqpsk_db;
    double snr_gfsk_db;
    double snr_gfsk_eye_db;
    double snr_qpsk_const_db;

    int iq_balance;
    int iq_dc_enabled;
    int iq_dc_shift_k;
    int ted_sps;
    float ted_gain;
    double cfo_hz;
    int carrier_lock;
    int costas_err_q14;
    int nco_q15;
    int demod_rate_hz;
    /* The complex rate the digital chains run at, from the stream's start (rtl_stream_get_complex_rate_hz()); 0 with no
       stream. */
    int complex_rate_hz;
    double fll_band_edge_freq_hz;
    dsd_frontend_costas_metrics costas;

    int spectrum_size;
    int requested_ppm;
    int tuner_gain_tenth_db;
    int tuner_gain_is_auto;
    int tuner_gain_valid;
    int auto_ppm_enabled;
    int auto_ppm_locked;
    int auto_ppm_locked_ppm;
    int auto_ppm_step_dir;
    double auto_ppm_snr_db;
    double auto_ppm_df_hz;
    int tuner_autogain;
    dsd_frontend_decode_health decode_health;
} dsd_frontend_metrics;

enum {
    DSD_FRONTEND_SNR_FALLBACK_C4FM_EYE = 1u << 0,
    DSD_FRONTEND_SNR_FALLBACK_GFSK_EYE = 1u << 1,
    DSD_FRONTEND_SNR_FALLBACK_QPSK_CONST = 1u << 2,
    DSD_FRONTEND_SNR_FALLBACK_ALL = DSD_FRONTEND_SNR_FALLBACK_C4FM_EYE | DSD_FRONTEND_SNR_FALLBACK_GFSK_EYE
        | DSD_FRONTEND_SNR_FALLBACK_QPSK_CONST
};

int dsd_app_frontend_get_metrics(dsd_frontend_metrics* out);
int dsd_app_frontend_get_metrics_with_snr_fallbacks(dsd_frontend_metrics* out, unsigned int snr_fallbacks);

/**
 * @brief Metrics read from snapshots the caller already holds.
 *
 * The accessors above take a fresh snapshot each time. A frontend that reads both
 * metrics and snapshot fields to build one frame would therefore consume twice, and
 * a publish landing in between leaves the two halves of that frame describing
 * different generations. Consume once per frame (see app_control/snapshot.h) and
 * pass the result here.
 *
 * @param opts          Options snapshot from dsd_app_get_latest_opts_snapshot().
 * @param state         State snapshot from dsd_app_get_latest_snapshot().
 * @param out           Receives the metrics.
 * @param snr_fallbacks DSD_FRONTEND_SNR_FALLBACK_* mask.
 * @return 0 on success, negative on failure.
 */
int dsd_app_frontend_get_metrics_for_snapshot(const dsd_opts* opts, const dsd_state* state, dsd_frontend_metrics* out,
                                              unsigned int snr_fallbacks);

/**
 * @brief The radio input level a frontend shows.
 *
 * Built from the stream's own copy of the level, which the receiver's producer publishes with every block (never the
 * decoder's `state->input_level`, which refreshes only while it decodes), and classified by the classifier the
 * decoder warns with, against `opts->input_warn_db`. A level more than DSD_INPUT_LEVEL_STALE_MS old is a receiver
 * that stopped delivering samples (dsd_input_level_is_stale()).
 *
 * @param opts Options snapshot (dsd_app_get_latest_opts_snapshot()).
 * @param out  Receives the level; blank (status UNKNOWN, no samples, no readings) unless the result is 1.
 * @return 1 with a fresh level in @p out; 0 when the radio input has no fresh level (stopped, stalled, or none
 *         received yet), which a frontend shows as "No input" with no readings; -1 when the input is not a radio
 *         (a PCM input's level is the decoder's, measured as it reads) or @p out is NULL.
 */
int dsd_app_frontend_input_level(const dsd_opts* opts, dsd_input_level_snapshot* out);

/**
 * @brief Where an I/Q stream input stands (issue #743), as every frontend names it: "connecting", "reconnecting",
 * "connected" (TCP) or "opening", "receiving" (UDP), then "waiting for data" once up with no samples yet, "no input"
 * once samples stopped coming, "stopped" while no stream runs. From the stream's published state
 * (dsd_iq_net_published_state()), so any thread may ask with only an options snapshot.
 *
 * @return The words, or NULL when the input in @p opts is not an I/Q stream (dsd_opts_input_is_iq_stream()).
 */
const char* dsd_app_frontend_iq_stream_state(const dsd_opts* opts);

/**
 * @brief Where a receiver's IF audio input stands (issue #947), as every frontend names it: "opening" while its first
 * open runs, "receiving" while the sound card delivers audio, "no input" while it is open and nothing has come for 2 s
 * (or nothing yet), "reopening" after a failure or a reported loss, "stopped" while no input runs. From the reader's
 * published state (rtl_stream_if_audio_state()), so any thread may ask with only an options snapshot.
 *
 * @param out_channels Receives the open device's channels: 2, or 1 after the mono fallback, 0 while none is open (may
 *                     be NULL).
 * @return The words, or NULL when the input in @p opts is not an IF audio input (dsd_opts_input_is_if_audio()).
 */
const char* dsd_app_frontend_if_audio_state(const dsd_opts* opts, int* out_channels);

/** @brief One SNR reading, and whether an estimator actually produced it. */
typedef struct {
    double snr_db; /**< Reading in dB. Only meaningful while @c valid is nonzero. */
    int valid;     /**< Nonzero when an estimator reported; zero when none has yet. */
} dsd_frontend_snr_readout;

/**
 * @brief Pick the SNR estimator that matches @p rf_mod, applying the fallbacks.
 *
 * There is one estimator per modulation and they do not stand in for one another: a
 * GFSK stream reads nothing on the C4FM estimator, and a session with no demodulator
 * at all (UDP, file, rtl_tcp) reads nothing anywhere. Each estimator reports a large
 * negative sentinel until it has a measurement, so a frontend that publishes the
 * value unconditionally prints that sentinel as though it were a reading.
 *
 * Every frontend selects the same way through this: by modulation, then the eye or
 * constellation fallback for that modulation, and only then reports invalid.
 *
 * @param metrics Metrics filled with DSD_FRONTEND_SNR_FALLBACK_ALL, or NULL.
 * @param rf_mod  Modulation from dsd_state::rf_mod (0 C4FM, 1 QPSK, 2 GFSK).
 */
dsd_frontend_snr_readout dsd_app_frontend_snr_for_mod(const dsd_frontend_metrics* metrics, int rf_mod);

int dsd_app_frontend_constellation_get(float* out_xy, int max_points);
int dsd_app_frontend_eye_get(float* out, int max_samples, int* out_sps);
int dsd_app_frontend_spectrum_get(float* out_db, int max_bins, int* out_rate);

/**
 * @brief Copy the wideband spectrum covering the whole SDR capture span.
 *
 * Unlike dsd_app_frontend_spectrum_get(), which reports the narrow
 * post-decimation span used for tuner diagnostics, this covers the full
 * capture bandwidth so a frontend can draw a panorama around the tuned
 * frequency. Bins are DC-centered and the center/span are published together
 * with them, so the axis always matches the data.
 *
 * Production is off by default: a frontend must call
 * dsd_app_frontend_wideband_spectrum_set_enabled(1) while its view is open and
 * 0 when it closes, so the FFT costs nothing the rest of the time.
 *
 * @param out_db Destination buffer, at least DSD_WIDEBAND_SPECTRUM_BINS floats
 *               (from <dsd-neo/core/wideband_spectrum.h>).
 * @param max_bins Capacity of @p out_db in floats. A shorter buffer is refused
 *                 rather than filled with a prefix of the span.
 * @param out_center_freq_hz Optional; receives the tuned center in Hz.
 * @param out_span_hz Optional; receives the covered span in Hz.
 * @param out_frame_serial Optional; receives the frame's serial number, which
 *                         changes only when a new frame is published. A
 *                         frontend polling on its own timer needs it to tell a
 *                         fresh frame from a re-read of the one it already drew.
 * @return Number of bins written; 0 when disabled, unavailable, too large for
 *         @p out_db, or on a build with no radio backend.
 */
int dsd_app_frontend_wideband_spectrum_get(float* out_db, int max_bins, uint32_t* out_center_freq_hz,
                                           uint32_t* out_span_hz, uint32_t* out_frame_serial);
/** @brief Enable or disable wideband spectrum production (off = zero DSP cost). */
void dsd_app_frontend_wideband_spectrum_set_enabled(int on);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_FRONTEND_H_ */
