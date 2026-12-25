// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <stddef.h>

#include "engine_hooks_install.h"

#ifdef USE_RADIO
#include <dsd-neo/io/rtl_stream_c.h>

unsigned int dsd_rtl_stream_output_rate(void);

static int
rtl_stream_metrics_cqpsk_timing_bias(void) {
    return rtl_stream_cqpsk_timing_bias(NULL);
}

static int
rtl_stream_metrics_apply_demod_profile(int cqpsk_enable, int cqpsk_explicit, int symbol_rate_hz, int levels,
                                       int channel_profile, int ted_sps) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    /* Queue for the demod thread instead of touching demod state from the
     * decode thread; a user cqpsk override (-1) leaves the family unchanged
     * for an automatic request, while a scan row's own choice stands over it
     * (issue #890), as the row's retune lands it.
     * ted_sps<=0 maps to 0 (clear the override without applying a value),
     * matching the previous synchronous behavior of this hook. */
    const int cqpsk = (cqpsk_explicit || !cfg || !cfg->cqpsk_is_set) ? (cqpsk_enable ? 1 : 0) : -1;
    return rtl_stream_request_demod_profile(cqpsk, symbol_rate_hz, levels, channel_profile, ted_sps > 0 ? ted_sps : 0,
                                            0);
}

/* Whether the newest receive request is still unsettled: requests settle in order, so none is then (issue #899). */
static int
rtl_stream_metrics_receive_requests_pending(void) {
    return rtl_stream_receive_request_outcome(rtl_stream_receive_request_seq()) == RTL_STREAM_RX_REQUEST_PENDING;
}

/* The fields DSP reads of the replay batch tag: the labels, the media span its samples run the decode clock on, the
 * centre they were captured on (issue #575) and the stream gaps recorded before them (issue #518). The decoder thread
 * calls it while the stream is open, the one thread rtl_stream_get_replay_batch() may be called on. */
static int
rtl_stream_metrics_replay_batch(dsd_rtl_stream_replay_batch* out) {
    rtl_stream_replay_batch tag;
    if (!out || rtl_stream_get_replay_batch(&tag) != 0) {
        return 0;
    }
    out->generation = tag.output_generation;
    out->output_kind = tag.output_kind;
    out->channel_profile = tag.channel_profile;
    out->symbol_rate_hz = tag.symbol_rate_hz;
    out->levels = tag.symbol_levels;
    out->media_start_ns = tag.media_start_ns;
    out->media_duration_ns = tag.media_duration_ns;
    out->output_count = tag.output_count;
    out->first_index = tag.first_index;
    out->center_frequency_hz = tag.center_frequency_hz;
    out->boundary_seq = tag.boundary_seq;
    return 1;
}
#endif

void
dsd_engine_rtl_stream_metrics_hooks_install(void) {
    dsd_rtl_stream_metrics_hooks hooks = {0};
#ifdef USE_RADIO
    hooks.output_rate_hz = dsd_rtl_stream_output_rate;
    hooks.output_kind = rtl_stream_get_output_kind;
    hooks.symbol_profile = rtl_stream_get_running_symbol_profile;
    hooks.stream_generation = rtl_stream_output_generation;
    hooks.apply_demod_profile = rtl_stream_metrics_apply_demod_profile;
    hooks.apply_analog_profile = rtl_stream_request_analog_profile;
    hooks.request_digital_family_landing = rtl_stream_request_digital_family_landing;
    hooks.analog_profile = rtl_stream_get_analog_profile;
    hooks.analog_family_active = rtl_stream_analog_family_active;
    hooks.family_landing_after_pending = rtl_stream_family_landing_after_pending;
    hooks.output_rate_for_family = rtl_stream_output_rate_for_family;
    hooks.cqpsk_status = rtl_stream_get_cqpsk_status;
    hooks.request_cqpsk_reacquire = rtl_stream_request_cqpsk_reacquire;
    hooks.cqpsk_timing_bias = rtl_stream_metrics_cqpsk_timing_bias;
    hooks.snr_bias_evm = rtl_stream_get_snr_bias_evm;
    hooks.snr_c4fm_db = rtl_stream_get_snr_c4fm;
    hooks.snr_c4fm_eye_db = rtl_stream_estimate_snr_c4fm_eye;
    hooks.snr_cqpsk_db = rtl_stream_get_snr_cqpsk;
    hooks.snr_gfsk_db = rtl_stream_get_snr_gfsk;
    hooks.snr_gfsk_eye_db = rtl_stream_estimate_snr_gfsk_eye;
    hooks.snr_qpsk_const_db = rtl_stream_estimate_snr_qpsk_const;
    hooks.p25p1_ber_update = rtl_stream_p25p1_ber_update;
    hooks.p25p2_err_update = rtl_stream_p25p2_err_update;
    hooks.p25_timing_proof = rtl_stream_set_p25_timing_proof;
    hooks.stream_active = rtl_stream_is_active;
    hooks.stream_session_generation = rtl_stream_session_generation;
    hooks.input_level = rtl_stream_get_input_level;
    /* No bare squelch setter (issue #899): the engine writes the gate through the closed-start rules. */
    hooks.write_squelch_gate = rtl_stream_write_squelch_gate;
    hooks.gate_closed_start = rtl_stream_gate_closed_start;
    hooks.receive_requests_pending = rtl_stream_metrics_receive_requests_pending;
    hooks.replay_batch = rtl_stream_metrics_replay_batch;
    hooks.discontinuity_seq = rtl_stream_discontinuity_seq;
    hooks.monitor_deemph_gain = rtl_stream_monitor_deemph_gain;
    hooks.monitor_deemph_scale = rtl_stream_monitor_deemph_scale;
    hooks.applied_center_freq = rtl_stream_get_last_applied_freq;
#endif
    dsd_rtl_stream_metrics_hooks_set(&hooks);
}
