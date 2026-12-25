// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "dsd-neo/core/input_level.h"

#include <dsd-neo/core/power.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>

#include <stdint.h>

#if defined(_MSC_VER)
#define DSD_RTL_METRICS_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define DSD_RTL_METRICS_NOINLINE __attribute__((noinline))
#else
#define DSD_RTL_METRICS_NOINLINE
#endif

static dsd_rtl_stream_metrics_hooks g_rtl_stream_metrics_hooks = {0};
static atomic_int g_rtl_symbol_cache_pending;

void
dsd_rtl_stream_metrics_hooks_set(const dsd_rtl_stream_metrics_hooks* hooks) {
    g_rtl_stream_metrics_hooks = hooks ? *hooks : (dsd_rtl_stream_metrics_hooks){0};
}

unsigned int
dsd_rtl_stream_metrics_hook_output_rate_hz(void) {
    if (g_rtl_stream_metrics_hooks.output_rate_hz) {
        return g_rtl_stream_metrics_hooks.output_rate_hz();
    }
    return 0;
}

int
dsd_rtl_stream_metrics_hook_output_kind(void) {
    if (g_rtl_stream_metrics_hooks.output_kind) {
        return g_rtl_stream_metrics_hooks.output_kind();
    }
    return 0;
}

int
dsd_rtl_stream_metrics_hook_symbol_profile(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile) {
    if (g_rtl_stream_metrics_hooks.symbol_profile) {
        return g_rtl_stream_metrics_hooks.symbol_profile(out_symbol_rate_hz, out_levels, out_channel_profile);
    }
    if (out_symbol_rate_hz) {
        *out_symbol_rate_hz = 0;
    }
    if (out_levels) {
        *out_levels = 0;
    }
    if (out_channel_profile) {
        *out_channel_profile = 0;
    }
    return 0;
}

uint32_t
dsd_rtl_stream_metrics_hook_stream_generation(void) {
    if (g_rtl_stream_metrics_hooks.stream_generation) {
        return g_rtl_stream_metrics_hooks.stream_generation();
    }
    return 0;
}

double
dsd_rtl_stream_metrics_hook_monitor_deemph_gain(void) {
    if (g_rtl_stream_metrics_hooks.monitor_deemph_gain) {
        const double gain = g_rtl_stream_metrics_hooks.monitor_deemph_gain();
        if (gain > 0.0) {
            return gain;
        }
    }
    return 1.0;
}

double
dsd_rtl_stream_metrics_hook_monitor_deemph_scale(void) {
    if (g_rtl_stream_metrics_hooks.monitor_deemph_scale) {
        const double scale = g_rtl_stream_metrics_hooks.monitor_deemph_scale();
        if (scale > 0.0) {
            return scale;
        }
    }
    return 1.0;
}

int
dsd_rtl_stream_metrics_hook_stream_active(void) {
    if (g_rtl_stream_metrics_hooks.stream_active) {
        return g_rtl_stream_metrics_hooks.stream_active() ? 1 : 0;
    }
    return 0;
}

uint32_t
dsd_rtl_stream_metrics_hook_stream_session_generation(void) {
    if (g_rtl_stream_metrics_hooks.stream_session_generation) {
        return g_rtl_stream_metrics_hooks.stream_session_generation();
    }
    return 0;
}

int
dsd_rtl_stream_metrics_hook_input_level(dsd_input_level_snapshot* out) {
    if (g_rtl_stream_metrics_hooks.input_level) {
        return g_rtl_stream_metrics_hooks.input_level(out);
    }
    if (out) {
        *out = (dsd_input_level_snapshot){0};
    }
    return 0;
}

int
dsd_rtl_stream_metrics_hook_apply_demod_profile(int cqpsk_enable, int cqpsk_explicit, int symbol_rate_hz, int levels,
                                                int channel_profile, int ted_sps) {
    if (g_rtl_stream_metrics_hooks.apply_demod_profile) {
        return g_rtl_stream_metrics_hooks.apply_demod_profile(cqpsk_enable, cqpsk_explicit, symbol_rate_hz, levels,
                                                              channel_profile, ted_sps);
    }
    (void)cqpsk_enable;
    (void)cqpsk_explicit;
    (void)symbol_rate_hz;
    (void)levels;
    (void)channel_profile;
    (void)ted_sps;
    return -1;
}

int
dsd_rtl_stream_metrics_hook_set_channel_squelch(double mean_power) {
    if (g_rtl_stream_metrics_hooks.set_channel_squelch) {
        g_rtl_stream_metrics_hooks.set_channel_squelch(mean_power);
        return 0;
    }
    return -1;
}

int
dsd_rtl_stream_metrics_hook_set_channel_squelch_setting(const dsd_squelch_setting* setting) {
    if (!setting) {
        return -1;
    }
    if (g_rtl_stream_metrics_hooks.set_channel_squelch_setting) {
        g_rtl_stream_metrics_hooks.set_channel_squelch_setting(setting);
        return 0;
    }
    /* A threshold alone: a dynamic setting is off there. */
    return dsd_rtl_stream_metrics_hook_set_channel_squelch(dsd_squelch_mode_is_dynamic(setting->mode) ? 0.0
                                                                                                      : setting->level);
}

int
dsd_rtl_stream_metrics_hook_write_squelch_gate(const dsd_squelch_setting* gate, const dsd_squelch_setting* digital,
                                               const dsd_squelch_setting* session) {
    if (!gate || !g_rtl_stream_metrics_hooks.write_squelch_gate) {
        return -1;
    }
    g_rtl_stream_metrics_hooks.write_squelch_gate(gate, digital, session);
    return 0;
}

int
dsd_rtl_stream_metrics_hook_gate_closed_start(void) {
    return g_rtl_stream_metrics_hooks.gate_closed_start ? g_rtl_stream_metrics_hooks.gate_closed_start() : 0;
}

int
dsd_rtl_stream_metrics_hook_receive_requests_pending(void) {
    return g_rtl_stream_metrics_hooks.receive_requests_pending ? g_rtl_stream_metrics_hooks.receive_requests_pending()
                                                               : 0;
}

int
dsd_rtl_stream_metrics_hook_applied_center_freq(uint32_t* out_freq_hz) {
    if (!out_freq_hz || !g_rtl_stream_metrics_hooks.applied_center_freq) {
        return -1;
    }
    return g_rtl_stream_metrics_hooks.applied_center_freq(out_freq_hz) == 0 ? 0 : -1;
}

int
dsd_rtl_stream_metrics_hook_apply_analog_profile(int family, int kind, int width_hz) {
    if (g_rtl_stream_metrics_hooks.apply_analog_profile) {
        return g_rtl_stream_metrics_hooks.apply_analog_profile(family, kind, width_hz);
    }
    (void)family;
    (void)kind;
    (void)width_hz;
    return -1;
}

int
dsd_rtl_stream_metrics_hook_request_digital_family_landing(int cqpsk_explicit) {
    if (g_rtl_stream_metrics_hooks.request_digital_family_landing) {
        return g_rtl_stream_metrics_hooks.request_digital_family_landing(cqpsk_explicit);
    }
    /* A table without it (a test's fake front end) gets the plain digital family request, as before the hook existed. */
    (void)cqpsk_explicit;
    return dsd_rtl_stream_metrics_hook_apply_analog_profile(DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0);
}

int
dsd_rtl_stream_metrics_hook_analog_profile(int* out_kind, int* out_width_hz, int* out_lpf_on) {
    /* Outputs are zeroed whenever this returns 0, whatever an installed hook left in them. */
    if (g_rtl_stream_metrics_hooks.analog_profile
        && g_rtl_stream_metrics_hooks.analog_profile(out_kind, out_width_hz, out_lpf_on) > 0) {
        return 1;
    }
    if (out_kind) {
        *out_kind = 0;
    }
    if (out_width_hz) {
        *out_width_hz = 0;
    }
    if (out_lpf_on) {
        *out_lpf_on = 0;
    }
    return 0;
}

int
dsd_rtl_stream_metrics_hook_analog_family_active(void) {
    if (g_rtl_stream_metrics_hooks.analog_family_active) {
        return g_rtl_stream_metrics_hooks.analog_family_active() > 0 ? 1 : 0;
    }
    return 0;
}

int
dsd_rtl_stream_metrics_hook_family_landing_after_pending(void) {
    if (g_rtl_stream_metrics_hooks.family_landing_after_pending) {
        return g_rtl_stream_metrics_hooks.family_landing_after_pending() > 0 ? 1 : 0;
    }
    /* A table without it (a test's fake front end) answers for the live family, as the decoder did before it. */
    return dsd_rtl_stream_metrics_hook_analog_family_active();
}

unsigned int
dsd_rtl_stream_metrics_hook_output_rate_for_family(int family, int cqpsk_enable, int symbol_rate_hz,
                                                   int cqpsk_explicit) {
    if (g_rtl_stream_metrics_hooks.output_rate_for_family) {
        return g_rtl_stream_metrics_hooks.output_rate_for_family(family, cqpsk_enable, symbol_rate_hz, cqpsk_explicit);
    }
    (void)family;
    (void)cqpsk_enable;
    (void)symbol_rate_hz;
    (void)cqpsk_explicit;
    return 0U;
}

int
dsd_rtl_stream_metrics_hook_replay_batch(dsd_rtl_stream_replay_batch* out) {
    if (!out) {
        return 0;
    }
    /* The output is zeroed whenever this returns 0, whatever an installed hook left in it. */
    if (g_rtl_stream_metrics_hooks.replay_batch && g_rtl_stream_metrics_hooks.replay_batch(out) == 1) {
        return 1;
    }
    *out = (dsd_rtl_stream_replay_batch){0};
    return 0;
}

int
dsd_rtl_stream_metrics_hook_replay_advance_decode_clock(uint32_t* center_hz_out) {
    dsd_rtl_stream_replay_batch batch;
    if (dsd_rtl_stream_metrics_hook_replay_batch(&batch) != 1) {
        return 0;
    }
    dsd_decode_clock_set_media_ns(dsd_decode_clock_batch_media_ns(batch.media_start_ns, batch.media_duration_ns,
                                                                  batch.output_count, batch.first_index));
    if (center_hz_out) {
        *center_hz_out = batch.center_frequency_hz;
    }
    return 1;
}

static inline uint64_t
rtl_stream_discontinuity_seq(void) {
    if (g_rtl_stream_metrics_hooks.discontinuity_seq) {
        return g_rtl_stream_metrics_hooks.discontinuity_seq();
    }
    return 0U;
}

uint64_t
dsd_rtl_stream_metrics_hook_discontinuity_seq(void) {
    return rtl_stream_discontinuity_seq();
}

/* A gap is rare; keep its replay-tag stack frame off the per-sample live check, including in builds without
   LTO. The tag is needed only after the stream count moves. */
static DSD_RTL_METRICS_NOINLINE uint64_t
rtl_stream_read_gap_seq(uint64_t stream_seq) {
    /* A replay moves the count when it applies a recorded gap, on an idle pipeline: the samples read before it carry
       their batch's count, the gap reaches the decoder with the first batch after it. */
    dsd_rtl_stream_replay_batch batch;
    if (dsd_rtl_stream_metrics_hook_replay_batch(&batch) == 1) {
        return batch.boundary_seq;
    }
    return stream_seq;
}

uint64_t
dsd_rtl_stream_metrics_hook_read_discontinuity_seq(uint64_t consumed) {
    const uint64_t stream_seq = rtl_stream_discontinuity_seq();
    return stream_seq == consumed ? consumed : rtl_stream_read_gap_seq(stream_seq);
}

int
dsd_rtl_stream_metrics_hook_cqpsk_status(int* out_cqpsk_enable, int* out_cqpsk_timing_active) {
    if (g_rtl_stream_metrics_hooks.cqpsk_status) {
        return g_rtl_stream_metrics_hooks.cqpsk_status(out_cqpsk_enable, out_cqpsk_timing_active);
    }
    if (out_cqpsk_enable) {
        *out_cqpsk_enable = 0;
    }
    if (out_cqpsk_timing_active) {
        *out_cqpsk_timing_active = 0;
    }
    return 0;
}

int
dsd_rtl_stream_metrics_hook_request_cqpsk_reacquire(void) {
    if (g_rtl_stream_metrics_hooks.request_cqpsk_reacquire) {
        return g_rtl_stream_metrics_hooks.request_cqpsk_reacquire();
    }
    return -1;
}

int
dsd_rtl_stream_metrics_hook_cqpsk_timing_bias(void) {
    if (g_rtl_stream_metrics_hooks.cqpsk_timing_bias) {
        return g_rtl_stream_metrics_hooks.cqpsk_timing_bias();
    }
    return 0;
}

double
dsd_rtl_stream_metrics_hook_snr_bias_evm(void) {
    if (g_rtl_stream_metrics_hooks.snr_bias_evm) {
        return g_rtl_stream_metrics_hooks.snr_bias_evm();
    }
    return 2.43;
}

double
dsd_rtl_stream_metrics_hook_snr_c4fm_db(void) {
    if (g_rtl_stream_metrics_hooks.snr_c4fm_db) {
        return g_rtl_stream_metrics_hooks.snr_c4fm_db();
    }
    return -100.0;
}

double
dsd_rtl_stream_metrics_hook_snr_c4fm_eye_db(void) {
    if (g_rtl_stream_metrics_hooks.snr_c4fm_eye_db) {
        return g_rtl_stream_metrics_hooks.snr_c4fm_eye_db();
    }
    return -100.0;
}

double
dsd_rtl_stream_metrics_hook_snr_cqpsk_db(void) {
    if (g_rtl_stream_metrics_hooks.snr_cqpsk_db) {
        return g_rtl_stream_metrics_hooks.snr_cqpsk_db();
    }
    return -100.0;
}

double
dsd_rtl_stream_metrics_hook_snr_gfsk_db(void) {
    if (g_rtl_stream_metrics_hooks.snr_gfsk_db) {
        return g_rtl_stream_metrics_hooks.snr_gfsk_db();
    }
    return -100.0;
}

double
dsd_rtl_stream_metrics_hook_snr_gfsk_eye_db(void) {
    if (g_rtl_stream_metrics_hooks.snr_gfsk_eye_db) {
        return g_rtl_stream_metrics_hooks.snr_gfsk_eye_db();
    }
    return -100.0;
}

double
dsd_rtl_stream_metrics_hook_snr_qpsk_const_db(void) {
    if (g_rtl_stream_metrics_hooks.snr_qpsk_const_db) {
        return g_rtl_stream_metrics_hooks.snr_qpsk_const_db();
    }
    return -100.0;
}

void
dsd_rtl_stream_metrics_hook_p25p1_ber_update(int ok_delta, int err_delta) {
    if (g_rtl_stream_metrics_hooks.p25p1_ber_update) {
        g_rtl_stream_metrics_hooks.p25p1_ber_update(ok_delta, err_delta);
    }
}

void
dsd_rtl_stream_metrics_hook_p25p2_err_update(int slot, int facch_ok, int facch_err, int sacch_ok, int sacch_err,
                                             int voice_err) {
    if (g_rtl_stream_metrics_hooks.p25p2_err_update) {
        g_rtl_stream_metrics_hooks.p25p2_err_update(slot, facch_ok, facch_err, sacch_ok, sacch_err, voice_err);
    }
}

void
dsd_rtl_stream_metrics_hook_note_p25_proven(uint64_t tune_generation) {
    if (g_rtl_stream_metrics_hooks.p25_timing_proof) {
        g_rtl_stream_metrics_hooks.p25_timing_proof(tune_generation + 1U);
    }
}

void
dsd_rtl_stream_metrics_hook_forget_p25_proof(void) {
    if (g_rtl_stream_metrics_hooks.p25_timing_proof) {
        g_rtl_stream_metrics_hooks.p25_timing_proof(0U);
    }
}

int
dsd_rtl_stream_metrics_hook_symbol_cache_pending(void) {
    int pending = atomic_load(&g_rtl_symbol_cache_pending);
    return pending > 0 ? pending : 0;
}

void
dsd_rtl_stream_metrics_hook_symbol_cache_pending_delta(int delta) {
    if (delta == 0) {
        return;
    }
    int next = atomic_fetch_add(&g_rtl_symbol_cache_pending, delta) + delta;
    if (next < 0) {
        atomic_store(&g_rtl_symbol_cache_pending, 0);
    }
}

void
dsd_rtl_stream_metrics_hook_symbol_cache_pending_reset(void) {
    atomic_store(&g_rtl_symbol_cache_pending, 0);
}
