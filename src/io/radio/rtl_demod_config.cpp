// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief RTL-SDR demodulation configuration helpers.
 *
 * Centralizes initialization and configuration of the demodulation state
 * used by the RTL-SDR stream pipeline, including mode selection, env/opts
 * driven DSP toggles, and rate-dependent helpers.
 */

#include <atomic>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/dsp/demod_state.h>
#include <dsd-neo/dsp/math_utils.h>
#include <dsd-neo/dsp/resampler.h>
#include <dsd-neo/dsp/ted.h>
#include <dsd-neo/io/rtl_demod_config.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/mem.h>
#include <dsd-neo/runtime/ring.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/tetra_rate.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/dsp/costas.h"
#include "dsd-neo/dsp/fsk_modem.h"
#include "dsd-neo/dsp/live_iq_step.h"
#include "dsd-neo/dsp/squelch_reader_model.h"
#include "dsd-neo/dsp/squelch_step_model.h"
#include "dsd-neo/platform/threading.h"
#include "rtl_stream_mirrors.hpp"

/* Allow disabling the fs/4 capture frequency shift via env for trunking/exact-center use cases. */
int disable_fs4_shift = 0; /* Set by env DSD_NEO_DISABLE_FS4_SHIFT=1 */

namespace {

enum DemodMode : unsigned char { DEMOD_DIGITAL = 0, DEMOD_ANALOG = 1, DEMOD_RO2 = 2 };

struct DemodInitParams {
    int deemph_default;
};

static void
fsk_modem_apply_config(struct demod_state* s) {
    if (!s) {
        return;
    }
    /* The discriminator runs at the complex rate: the FSK path never post-decimates (issue #806). */
    dsd_fsk_modem_config cfg = {};
    cfg.sample_rate_hz = s->complex_rate > 0 ? s->complex_rate : s->rate_in;
    cfg.symbol_rate_hz = s->symbol_rate_hz > 0 ? s->symbol_rate_hz : 4800;
    cfg.levels = (s->symbol_levels == 2) ? 2 : 4;
    cfg.channel_profile = s->channel_lpf_profile;
    dsd_fsk_modem_configure(&s->fsk_modem_state, &cfg);
}

static int
opts_flag_is_set(int flag) {
    return (flag == 1) ? 1 : 0;
}

static int
opts_digital_mode_count(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return opts_flag_is_set(opts->frame_p25p1) + opts_flag_is_set(opts->frame_p25p2)
           + opts_flag_is_set(opts->frame_provoice) + opts_flag_is_set(opts->frame_dmr)
           + opts_flag_is_set(opts->frame_nxdn48) + opts_flag_is_set(opts->frame_nxdn96)
           + opts_flag_is_set(opts->frame_x2tdma) + opts_flag_is_set(opts->frame_ysf)
           + opts_flag_is_set(opts->frame_dstar) + opts_flag_is_set(opts->frame_dpmr)
           + opts_flag_is_set(opts->frame_m17) + opts_flag_is_set(opts->frame_tetra);
}

/* TETRA's 25 kHz pi/4-DQPSK channel runs CQPSK symbols at 18 ksym/s on its own channel profile
   (DSD_CH_LPF_PROFILE_TETRA, rtl_demod_cqpsk_channel_profile()); every P25-specific CQPSK rule (the 4800 sym/s
   control-channel default and the P25 CQPSK channel filter) leaves it alone. */
static int
opts_tetra_only(const dsd_opts* opts) {
    return opts && opts->frame_tetra == 1 && opts_digital_mode_count(opts) == 1;
}

static int
opts_6000_mode_count(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return opts_flag_is_set(opts->frame_p25p2);
}

static int
opts_2400_mode_count(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return opts_flag_is_set(opts->frame_nxdn48) + opts_flag_is_set(opts->frame_dpmr);
}

static int
opts_has_any_four_level_mode(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return (opts->frame_p25p1 == 1 || opts->frame_p25p2 == 1 || opts->frame_dmr == 1 || opts->frame_nxdn48 == 1
            || opts->frame_nxdn96 == 1 || opts->frame_x2tdma == 1 || opts->frame_ysf == 1 || opts->frame_dpmr == 1
            || opts->frame_m17 == 1);
}

static int
opts_has_4800_four_level_mode(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return (opts->frame_p25p1 == 1 || opts->frame_x2tdma == 1 || opts->frame_dmr == 1 || opts->frame_nxdn96 == 1
            || opts->frame_ysf == 1 || opts->frame_m17 == 1);
}

static int
opts_symbol_rate_hz(const dsd_opts* opts) {
    if (!opts) {
        return 4800;
    }
    int digital_count = opts_digital_mode_count(opts);
    if (opts->frame_tetra == 1 && digital_count == 1) {
        return 18000;
    }
    if (opts->frame_provoice == 1 && digital_count == 1) {
        return 9600;
    }
    if (opts->frame_p25p2 == 1 && opts->frame_p25p1 == 0 && digital_count == opts_6000_mode_count(opts)) {
        return 6000;
    }
    if ((opts->frame_nxdn48 == 1 || opts->frame_dpmr == 1) && digital_count == opts_2400_mode_count(opts)) {
        return 2400;
    }
    return 4800;
}

static int
opts_symbol_levels_for_rate(const dsd_opts* opts, int symbol_rate_hz) {
    if (!opts) {
        return 4;
    }
    if (symbol_rate_hz == 9600 && opts->frame_provoice == 1) {
        return 2;
    }
    if (symbol_rate_hz == 4800 && opts->frame_dstar == 1 && !opts_has_4800_four_level_mode(opts)) {
        return 2;
    }
    if ((opts->frame_dstar == 1 || opts->frame_provoice == 1) && !opts_has_any_four_level_mode(opts)) {
        return 2;
    }
    return 4;
}

static int
opts_has_6k25_mode(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return (opts->frame_nxdn48 == 1 || opts->frame_dpmr == 1 || opts->frame_dstar == 1);
}

/* X2-TDMA runs on the P25 Phase 1 modulation (C4FM, or CQPSK/LSM on simulcast) at 4800 sym/s, so it takes the P25
   channel filters (discussion #717). */
static int
opts_has_p25_mode(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return (opts->frame_p25p1 == 1 || opts->frame_p25p2 == 1 || opts->frame_x2tdma == 1);
}

static int
opts_has_2400_mode(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return (opts->frame_nxdn48 == 1 || opts->frame_dpmr == 1);
}

static int
demod_uses_cqpsk_profile(const demod_state* demod) {
    return (demod && demod->cqpsk_enable) ? 1 : 0;
}

/* The profile a symbol rate picks among the enabled modes, or -1 when the rate leaves it to the modes alone. */
static int
opts_channel_profile_for_symbol_rate(const dsd_opts* opts, int symbol_rate_hz) {
    switch (symbol_rate_hz) {
        case 9600:
            if (opts->frame_provoice == 1) {
                return DSD_CH_LPF_PROFILE_PROVOICE;
            }
            break;
        case 2400:
            if (opts_has_2400_mode(opts)) {
                return DSD_CH_LPF_PROFILE_6K25;
            }
            break;
        case 6000:
            if (opts->frame_p25p2 == 1) {
                return DSD_CH_LPF_PROFILE_P25_CQPSK;
            }
            break;
        default: break;
    }
    return -1;
}

static int
opts_channel_profile_for_rate(const dsd_opts* opts, const demod_state* demod, int symbol_rate_hz) {
    /* The M17 encoder's monitor runs WIDE, whatever digital frame flags -fZ left set (issue #625). */
    if (!opts || dsd_opts_runs_m17_encoder(opts)) {
        return DSD_CH_LPF_PROFILE_WIDE;
    }
    const int by_rate = opts_channel_profile_for_symbol_rate(opts, symbol_rate_hz);
    if (by_rate >= 0) {
        return by_rate;
    }
    if (dsd_opts_uses_wide_4800_profile(opts)) {
        return DSD_CH_LPF_PROFILE_12K5;
    }
    if (opts_has_p25_mode(opts)) {
        return demod_uses_cqpsk_profile(demod) ? DSD_CH_LPF_PROFILE_P25_CQPSK : DSD_CH_LPF_PROFILE_P25_C4FM;
    }
    if (opts_has_6k25_mode(opts)) {
        return DSD_CH_LPF_PROFILE_6K25;
    }
    if (opts->frame_provoice == 1) {
        return DSD_CH_LPF_PROFILE_PROVOICE;
    }
    return DSD_CH_LPF_PROFILE_WIDE;
}

static void
demod_apply_output_kind(struct demod_state* s, const dsd_opts* opts) {
    if (!s || !opts) {
        return;
    }
    s->symbol_rate_hz = opts_symbol_rate_hz(opts);
    s->symbol_levels = opts_symbol_levels_for_rate(opts, s->symbol_rate_hz);

    if (!dsd_opts_has_digital_decode_mode(opts) || opts->analog_only == 1 || opts->m17encoder == 1) {
        s->output_kind = DSD_DEMOD_OUTPUT_AUDIO_MONITOR;
    } else if (s->cqpsk_enable) {
        s->output_kind = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
        s->symbol_levels = 4;
    } else {
        s->output_kind = DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    }

    if (s->output_kind == DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR) {
        s->cqpsk_enable = 0;
        s->ted_enabled = 0;
    } else if (s->output_kind == DSD_DEMOD_OUTPUT_SYMBOL_CQPSK) {
        s->cqpsk_enable = 1;
        s->ted_enabled = 1;
    }
    fsk_modem_apply_config(s);
}

static void
rtl_demod_free_resampler_buffers(struct demod_state* demod) {
    if (demod->resamp_taps) {
        dsd_neo_aligned_free(demod->resamp_taps);
        demod->resamp_taps = NULL;
    }
    if (demod->resamp_hist) {
        dsd_neo_aligned_free(demod->resamp_hist);
        demod->resamp_hist = NULL;
    }
}

static void
demod_init_common_defaults(struct demod_state* s, int rtl_dsp_bw_hz, struct output_state* output) {
    (void)output;
    s->rate_in = rtl_dsp_bw_hz;
    s->rate_out = rtl_dsp_bw_hz;
    s->complex_rate = rtl_dsp_bw_hz;
    s->squelch_level = 0.0f;
    s->conseq_squelch = 10;
    s->terminate_on_squelch = 0;
    s->squelch_hits = 11;
    s->downsample_passes = 0;
    s->post_downsample = 1;
    s->custom_atan = 0;
    s->deemph_wanted = 0;
    s->deemph = 0;
    s->deemph_scale = 0.0;
    /* A lane asked for from the first block on starts as any lane does, not on what the last stream's held. */
    s->voice_lane_enabled = 0;
    s->voice_lane_deemph_avg = 0.0f;
    s->rate_out2 = -1;
    s->mode_demod = &dsd_fm_demod;
    s->pre_j = s->pre_r = 0.0f;
    s->fm_demod_history_valid = 0;
    s->prev_lpr_index = 0;
    s->deemph_a = 0.0f;
    s->deemph_avg = 0.0f;
    s->am_carrier = 0.0f;
    s->am_squelched_samples = 0;
    s->channel_lpf_enable = 0;
    s->channel_lpf_profile = DSD_CH_LPF_PROFILE_WIDE;
    s->channel_pwr = 0.0f;
    g_channel_pwr.store(0.0f, std::memory_order_relaxed);
    s->channel_squelch_level.store(0.0f, std::memory_order_relaxed);
    s->channel_squelched = 0;
    s->front_end_empty = 0;
    s->audio_lpf_enable = 0;
    s->audio_lpf_alpha = 0.0f;
    s->audio_lpf_state = 0.0f;
    s->now_lpr = 0.0f;
    s->dc_block = 1;
    s->dc_avg = 0.0f;
    s->resamp_enabled = 0;
    s->digital_resample_mode = DSD_DIGITAL_RESAMPLE_AUTO;
    s->capture_rate_device_forced = 0;
    s->resamp_target_hz = 0;
    s->resamp_L = 1;
    s->resamp_M = 1;
    s->resamp_phase = 0;
    s->resamp_taps_len = 0;
    s->resamp_taps_per_phase = 0;
    /* A profile or an external retune that applied after the last stream's cleanup can have designed a resampler. */
    rtl_demod_free_resampler_buffers(s);
    s->post_polydecim_enabled = 0;
    s->post_polydecim_M = 1;
    s->post_polydecim_K = 0;
    s->post_polydecim_hist_head = 0;
    s->post_polydecim_taps = NULL;
    s->post_polydecim_hist = NULL;
    /* No decimator state yet: the first block that decimates starts it (its history, phase and the fallback's state
       are cleared by the filter reset below). */
    s->post_decim_state_M = 0;
    s->post_decim_state_rate_out = 0;
    s->post_decim_state_fallback = 0;
    s->ted_enabled = 0;
    s->ted_gain = 0.0f;
    s->ted_gain_is_set = 0;
    s->ted_effective_gain = 0.0f;
    s->p25_timing_proof.store(0U, std::memory_order_relaxed);
    s->ted_sps = 0;
    s->costas_reset_pending = 0;
    s->ted_mu = 0.0f;
    s->sps_is_integer = 1;
    /* A stream starts off the TETRA chain until its predicate is evaluated: by dsd_rtl_stream_open() once the open's
       configuration is final, then at every block boundary (dsd_demod_update_tetra_chain()). It warns afresh about a
       TETRA profile whose chain cannot run. */
    s->tetra_chain = 0;
    s->tetra_chain_warned = 0;
    ted_init_state(&s->ted_state);
    s->squelch_running_power = 0;
    s->squelch_decim_phase = 0;
    s->squelch_gate_open = 1;
    s->squelch_env = 1.0f;
    s->squelch_env_attack = 0.125f;
    s->squelch_env_release = 0.03125f;
    dsd_demod_reset_filter_state(s);
    s->lowpassed = s->input_cb_buf;
    s->lp_len = 0;
    s->iqbal_alpha_ema_r = 0.0f;
    s->iqbal_alpha_ema_i = 0.0f;
    dsd_cond_init(&s->ready);
    dsd_mutex_init(&s->ready_m);
}

static void
demod_init_squelch_windows(struct demod_state* s) {
    const int base_fs = 12000;
    int stride = (s->rate_in > 0) ? (int)((int64_t)s->rate_in * 16 / base_fs) : 16;
    if (stride < 4) {
        stride = 4;
    } else if (stride > 256) {
        stride = 256;
    }
    s->squelch_decim_stride = stride;
    int window = (s->rate_in > 0) ? (int)((int64_t)s->rate_in * 2048 / base_fs) : 2048;
    if (window < 256) {
        window = 256;
    } else if (window > 32768) {
        window = 32768;
    }
    s->squelch_window = window;
}

static void
demod_init_cqpsk_defaults(struct demod_state* s) {
    s->cqpsk_enable = 0;
    s->output_kind = DSD_DEMOD_OUTPUT_AUDIO_MONITOR;
    s->symbol_rate_hz = 4800;
    s->symbol_levels = 4;
    s->cqpsk_diff_prev_r = 1.0f;
    s->cqpsk_diff_prev_j = 0.0f;
    s->cqpsk_agc_avg = 1.0f;
    dsd_fsk_modem_config fsk_cfg = {};
    fsk_cfg.sample_rate_hz = s->complex_rate;
    fsk_cfg.symbol_rate_hz = s->symbol_rate_hz;
    fsk_cfg.levels = s->symbol_levels;
    fsk_cfg.channel_profile = s->channel_lpf_profile;
    dsd_fsk_modem_init(&s->fsk_modem_state, &fsk_cfg);
}

static void
demod_apply_mode_defaults(struct demod_state* s, DemodMode mode, const DemodInitParams* p, int rtl_dsp_bw_hz) {
    if (mode == DEMOD_ANALOG) {
        s->downsample_passes = 1;
        s->deemph_wanted = 1;
    } else {
        s->downsample_passes = 0;
        s->deemph_wanted = (p && p->deemph_default) ? 1 : 0;
    }
    s->deemph = s->deemph_wanted;
    s->custom_atan = 0;
    s->rate_out2 = rtl_dsp_bw_hz;
}

static void
demod_init_mode(struct demod_state* s, DemodMode mode, const DemodInitParams* p, int rtl_dsp_bw_hz,
                struct output_state* output) {
    demod_init_common_defaults(s, rtl_dsp_bw_hz, output);
    demod_init_squelch_windows(s);
    demod_init_cqpsk_defaults(s);
    demod_apply_mode_defaults(s, mode, p, rtl_dsp_bw_hz);

    /* Generic IQ balance defaults (image suppression); mode-aware guards in DSP pipeline.
       Start disabled so the UI/DSP menu fully controls this DSP block. */
    s->iqbal_enable = 0;
    s->iqbal_thr = 0.02f;
    s->iqbal_alpha_ema_r = 0.0f;
    s->iqbal_alpha_ema_i = 0.0f;
    s->iqbal_alpha_ema_a = 0.2f;
}

static void
demod_apply_runtime_global_flags(const dsd_opts* opts, const dsdneoRuntimeConfig* cfg) {
    if (cfg->fs4_shift_disable_is_set) {
        disable_fs4_shift = (cfg->fs4_shift_disable != 0);
    }
    if (opts->rtltcp_enabled && !cfg->fs4_shift_disable_is_set) {
        disable_fs4_shift = 0;
    }
}

static void
demod_apply_resampler_target_defaults(struct demod_state* demod, const dsdneoRuntimeConfig* cfg) {
    int enable_resamp = 1;
    int target = 48000;
    if (cfg->resamp_is_set) {
        enable_resamp = cfg->resamp_disable ? 0 : 1;
        target = cfg->resamp_target_hz > 0 ? cfg->resamp_target_hz : 48000;
    }
    demod->resamp_target_hz = enable_resamp ? target : 0;
    demod->resamp_enabled = 0;
}

/* Starts the Costas loop over. Its gains and frequency limits are fixed, set on its first update
   (costas_init_if_needed() in costas.cpp). */
static void
demod_reset_costas_loop(struct demod_state* demod) {
    dsd_costas_loop_state_t* cl = &demod->costas_state;
    cl->phase = 0.0f;
    cl->freq = 0.0f;
    cl->error = 0.0f;
    cl->error_smooth = 0.0f;
    cl->initialized = 0;
    demod->costas_err_avg_q14 = 0;
    demod->costas_err_raw_avg_q14 = 0;
    demod->costas_conf_avg_q14 = 0;
    demod->costas_zero_conf_pct = 0;
}

static void
demod_apply_ted_defaults(struct demod_state* demod, const dsd_opts* opts) {
    demod->ted_enabled = 0;
    demod->ted_gain = dsd_opts_ted_gain(opts);
    demod->ted_gain_is_set = opts->rtl_ted_gain > 0.0f ? 1 : 0;
    demod->ted_effective_gain = demod->ted_gain;
    demod->ted_sps = 10;
    demod->ted_mu = 0.0f;
}

static void
demod_apply_cqpsk_defaults(struct demod_state* demod, const dsd_opts* opts) {
    /* The analog family's monitor audio comes from the FM discriminator, never the CQPSK path, whatever DSD_NEO_CQPSK
       or the modulation say (rtl_demod_enter_analog_family() holds a live switch to the same), and so does the M17
       encoder's (issue #625). */
    demod->cqpsk_enable = (!dsd_opts_is_analog_family(opts) && !dsd_opts_runs_m17_encoder(opts)
                           && rtl_demod_open_cqpsk_request((opts->mod_qpsk == 1) ? 1 : 0) > 0)
                              ? 1
                              : 0;
    if (demod->cqpsk_enable) {
        if (!demod->ted_enabled) {
            demod->ted_enabled = 1;
        }
        demod->mode_demod = &::qpsk_differential_demod;
        demod->cqpsk_diff_prev_r = 1.0f;
        demod->cqpsk_diff_prev_j = 0.0f;
    }
    demod_apply_output_kind(demod, opts);
}

static void
demod_apply_iq_defaults(struct demod_state* demod, const dsd_opts* opts) {
    demod->iq_dc_block_enable = opts->rtl_iq_dc_block ? 1 : 0;
    demod->iq_dc_shift = dsd_opts_iq_dc_shift(opts);
    demod->iq_dc_avg_r = demod->iq_dc_avg_i = 0;
    demod->iq_dc_start = 0;
    demod->iqbal_enable = opts->rtl_iq_balance ? 1 : 0;
}

/* The historical channel-LPF enable rule: DSD_NEO_CHANNEL_LPF when set, otherwise on from a 20 kHz rate_in. */
static int
demod_channel_lpf_default_enable(const struct demod_state* demod, const dsdneoRuntimeConfig* cfg) {
    if (cfg && cfg->channel_lpf_is_set) {
        return (cfg->channel_lpf_enable != 0) ? 1 : 0;
    }
    return (demod->rate_in >= 20000) ? 1 : 0;
}

static void
demod_apply_channel_lpf_defaults(struct demod_state* demod, const dsd_opts* opts, const dsdneoRuntimeConfig* cfg) {
    int channel_lpf = demod_channel_lpf_default_enable(demod, cfg);
    demod->channel_lpf_default_enable = channel_lpf;
    int profile = DSD_CH_LPF_PROFILE_WIDE;
    if (channel_lpf) {
        profile = opts_channel_profile_for_rate(opts, demod, demod->symbol_rate_hz);
    }
    demod->channel_lpf_enable = channel_lpf ? 1 : 0;
    demod->channel_lpf_profile = profile;
    if (demod->output_kind == DSD_DEMOD_OUTPUT_SYMBOL_CQPSK) {
        /* TETRA (the only mode that runs 18000 sym/s, opts_symbol_rate_hz()) opens on its own profile, the P25 CQPSK
           one otherwise. With the channel filter off, the TETRA profile stays, so the chain it cannot run is warned
           about; on the FSK discriminator TETRA filters with WIDE (opts_channel_profile_for_rate()). */
        demod->channel_lpf_profile = rtl_demod_cqpsk_channel_profile(demod->symbol_rate_hz);
    }
    demod->analog_family = 0;
    demod->symbol_profile_on_analog = 0;
    demod->analog_demod = DSD_ANALOG_DEMOD_FM;
    demod->channel_lpf_width_hz = 0;
    demod->analog_width_request_hz = 0;
    demod->analog_width_setting_hz = 0;
    if (dsd_opts_is_analog_family(opts)) {
        /* Provisional: complex_rate is not final yet. rtl_demod_finalize_analog_channel() settles it. */
        (void)rtl_demod_apply_analog_channel(demod, opts->analog_demod, dsd_opts_analog_width_hz(opts));
    }
    fsk_modem_apply_config(demod);
}

/* The detector and de-emphasis of an analog kind: FM runs the discriminator with the configured de-emphasis, AM the
   envelope detector with none (de-emphasis would tilt AM audio, which is not pre-emphasized). */
static void
demod_install_analog_detector(struct demod_state* demod, int kind) {
    const int am = (kind == DSD_ANALOG_DEMOD_AM) ? 1 : 0;
    demod->mode_demod = am ? &dsd_am_demod : &dsd_fm_demod;
    demod->deemph_wanted = am ? 0 : 1;
    demod->deemph = demod->deemph_wanted;
    if (am) {
        /* As an AM open has it: no de-emphasis coefficient either (FM's comes back from the config on the way back). */
        demod->deemph_tau_us = 0;
        demod->deemph_a = 0.0f;
    }
}

/* Note the configured input corrections the AM detector bypasses (dsd_demod_iq_dc_block_active(),
   dsd_demod_iq_balance_active()), once each per process. */
static void
demod_note_am_input_bypasses(const struct demod_state* demod) {
    const int am_active = dsd_demod_am_active(demod);
    (void)rtl_demod_note_am_iq_dc_bypass(demod->iq_dc_block_enable, am_active);
    (void)rtl_demod_note_am_iq_balance_bypass(demod->iqbal_enable, am_active);
}

static void
demod_finalize_runtime_profile(struct demod_state* demod, const dsd_opts* opts) {
    /* The level the level gate uses: off under the auto squelch, which gates per sample. */
    demod->channel_squelch_level.store((float)dsd_squelch_level_in_force(opts), std::memory_order_relaxed);
    if (demod->output_kind == DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR) {
        demod->ted_enabled = 0;
    }
    fsk_modem_apply_config(demod);
}

} // namespace

/**
 * @brief Initialize the demodulator for the requested mode and attach output ring.
 *
 * Chooses RO2/digital/analog initialization based on @p opts flags, seeds mode
 * defaults and wires up the output ring target.
 * Returns immediately when inputs are NULL.
 *
 * @param demod         Demodulator state to initialize.
 * @param output        Output ring target for demodulated audio.
 * @param opts          Decoder options to derive mode/config flags.
 * @param rtl_dsp_bw_hz Baseband bandwidth in Hz for initial rate defaults.
 */
void
rtl_demod_init_for_mode(struct demod_state* demod, struct output_state* output, const dsd_opts* opts,
                        int rtl_dsp_bw_hz) {
    if (!demod || !output || !opts) {
        return;
    }

    DemodInitParams params = {};
    /* The M17 encoder's monitor is the FM discriminator with de-emphasis, whatever digital frame flags -fZ left at
       their defaults (issue #625): they would otherwise pick RO2, which runs neither. */
    const int encoder = dsd_opts_runs_m17_encoder(opts);
    if (!encoder && (opts->frame_p25p1 == 1 || opts->frame_p25p2 == 1 || opts->frame_provoice == 1)) {
        demod_init_mode(demod, DEMOD_RO2, &params, rtl_dsp_bw_hz, output);
    } else if (opts->analog_only == 1 || encoder) {
        params.deemph_default = 1;
        demod_init_mode(demod, DEMOD_ANALOG, &params, rtl_dsp_bw_hz, output);
        if (dsd_opts_is_analog_family(opts)) {
            /* The M17 encoder's monitor stays on the FM discriminator. */
            demod_install_analog_detector(demod, opts->analog_demod);
        }
    } else {
        demod_init_mode(demod, DEMOD_DIGITAL, &params, rtl_dsp_bw_hz, output);
    }
    demod->cqpsk_enable = (!encoder && opts->mod_qpsk == 1) ? 1 : 0;
    /* Written on every open: the global demod outlives a session. The dynamic squelch runs on the encoder's monitor
       (dsd_demod_encoder_monitor_active()). */
    demod->m17_encoder_monitor = encoder;
    /* Written on every open as well: an uplink session keeps the receive path TETRA ran on before its chain, with the
       TETRA channel filter (dsd_demod_tetra_channel_runs()). */
    demod->tetra_uplink = (opts->tetra_uplink != 0) ? 1 : 0;
    /* A new stream: a floor the auto squelch takes from its cache on the first block is held as a kept one is. */
    demod->squelch_new_stream = 1;
    demod_apply_output_kind(demod, opts);
}

/**
 * @brief Apply environment/runtime overrides to the demodulator state.
 *
 * Mirrors CLI/env-driven configuration into the demodulator, covering DSP
 * toggles (FS/4 shift, combine-rotate), resampler targets, CQPSK path enable,
 * CQPSK timing gain, and IQ balance defaults. Early-exits on NULL inputs.
 *
 * @param demod Demodulator state to configure.
 * @param opts  Decoder options used for runtime flags.
 */
void
rtl_demod_config_from_env_and_opts(struct demod_state* demod, const dsd_opts* opts) {
    if (!demod || !opts) {
        return;
    }

    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (!cfg) {
        return;
    }

    demod_apply_runtime_global_flags(opts, cfg);
    demod_apply_resampler_target_defaults(demod, cfg);
    demod->digital_resample_mode = opts->digital_resample_mode;
    demod_reset_costas_loop(demod);
    demod_apply_ted_defaults(demod, opts);
    demod_apply_cqpsk_defaults(demod, opts);
    demod_apply_iq_defaults(demod, opts);
    demod_apply_channel_lpf_defaults(demod, opts, cfg);
    demod_finalize_runtime_profile(demod, opts);
    demod_note_am_input_bypasses(demod);
}

static int
rtl_demod_resolve_complex_rate(const struct demod_state* demod, const struct output_state* output) {
    int fs = demod->complex_rate > 0 ? demod->complex_rate : (int)output->rate;
    return (fs > 0) ? fs : 48000;
}

static int
rtl_demod_clamp_sps(int sps) {
    if (sps < 2) {
        return 2;
    }
    if (sps > 64) {
        return 64;
    }
    return sps;
}

static void
rtl_demod_apply_digital_default_tracking(struct demod_state* demod, const dsd_opts* opts,
                                         const struct output_state* output, int ted_gain_is_set) {
    /* Before the rate plan: the device may still force another rate, so nothing is warned about this one. The timing
       warning comes once the plan is final (rtl_demod_warn_symbol_timing()). */
    int fs_cx = rtl_demod_resolve_complex_rate(demod, output);
    int sym_rate = opts_symbol_rate_hz(opts);
    int sps = rtl_demod_clamp_sps((fs_cx + (sym_rate / 2)) / sym_rate);
    demod->ted_sps = sps;
    demod->sps_is_integer = (fs_cx % sym_rate) == 0 ? 1 : 0;
    if (!ted_gain_is_set) {
        demod->ted_gain = 0.025f;
        demod->ted_effective_gain = demod->ted_gain;
    }
}

static void
rtl_demod_disable_resampler(struct demod_state* demod, int reset_ratio) {
    rtl_demod_free_resampler_buffers(demod);
    demod->resamp_enabled = 0;
    if (!reset_ratio) {
        return;
    }
    demod->resamp_L = 1;
    demod->resamp_M = 1;
    demod->resamp_phase = 0;
    demod->resamp_hist_head = 0;
}

/* The rate the FSK decoder reads its symbols best at, and the resampler's default target. Below it auto resamples every
   rate: at 24 kHz and under, a 4800 sym/s stream has 5 samples per symbol or fewer, and DMR, YSF and P25 C4FM voice lose
   frames even where the number is whole. */
static constexpr int kDigitalResampleFullRateHz = 48000;

int
rtl_demod_digital_resample_target_for(int output_kind, int digital_resample_mode, int resamp_target_hz,
                                      int symbol_rate_hz, int complex_rate_hz, int capture_rate_device_forced) {
    /* Only the FSK discriminator stream is at sample rate. CQPSK output is already one value per symbol from the
       Gardner loop, so there is nothing to resample after it. The loop cannot time a fractional SPS (it slips
       symbols), which rtl_demod_warn_symbol_timing() says. */
    if (output_kind != DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR) {
        return 0;
    }
    if (digital_resample_mode == DSD_DIGITAL_RESAMPLE_OFF) {
        return 0;
    }
    const int target = resamp_target_hz;
    const int sym_rate = symbol_rate_hz > 0 ? symbol_rate_hz : 4800;
    const int in_rate = complex_rate_hz;
    if (target <= 0 || in_rate <= 0 || target == in_rate) {
        return 0;
    }
    if ((target % sym_rate) != 0) {
        /* Resampling here would not buy an integer SPS. */
        return 0;
    }
    if (digital_resample_mode != DSD_DIGITAL_RESAMPLE_AUTO) {
        return target;
    }
    if (target == kDigitalResampleFullRateHz && in_rate < target) {
        /* Whoever chose the rate, and whichever of the decoders' symbol rates runs (each divides 48 kHz, checked above): the
           frame-sync hunt then never moves the output rate. */
        return target;
    }
    /* Above it (or toward a target of the user's own), only a rate the device forced that gives no whole number of
       samples per symbol. A chosen bandwidth keeps its chain: at 72 kHz ProVoice's 7.5 samples per symbol decode better
       than 5 at 48 kHz. */
    return (capture_rate_device_forced && (in_rate % sym_rate) != 0) ? target : 0;
}

int
rtl_demod_emitted_rate_hz(const struct demod_state* demod) {
    if (!demod) {
        return 0;
    }
    /* Only the audio monitor runs the post-demod decimator (full_demod_apply_post_audio_decimation()). */
    const int complex_path = demod->cqpsk_enable || demod->output_kind == DSD_DEMOD_OUTPUT_SYMBOL_CQPSK
                             || demod->output_kind == DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    return complex_path ? demod->complex_rate : demod->rate_out;
}

int
rtl_demod_digital_resample_target_hz(const struct demod_state* demod) {
    if (!demod) {
        return 0;
    }
    return rtl_demod_digital_resample_target_for(demod->output_kind, demod->digital_resample_mode,
                                                 demod->resamp_target_hz, demod->symbol_rate_hz, demod->complex_rate,
                                                 demod->capture_rate_device_forced);
}

static int
rtl_demod_should_skip_resampler(const struct demod_state* demod) {
    if (demod->output_kind == DSD_DEMOD_OUTPUT_SYMBOL_CQPSK) {
        return 1;
    }
    if (demod->output_kind == DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR) {
        return rtl_demod_digital_resample_target_hz(demod) <= 0;
    }
    return 0;
}

int
rtl_demod_resampler_ratio(int in_rate_hz, int target_hz, int* L, int* M) {
    int l = 1;
    int m = 1;
    const int g = gcd_int(in_rate_hz, target_hz);
    if (g > 0) {
        l = target_hz / g;
        m = in_rate_hz / g;
    }
    if (l < 1) {
        l = 1;
    }
    if (m < 1) {
        m = 1;
    }
    if (L) {
        *L = l;
    }
    if (M) {
        *M = m;
    }
    /* In 64 bits: an arbitrary DSD_NEO_RESAMP target makes L + M - 1 overflow an int. */
    const int64_t scale = ((int64_t)l + (int64_t)m - 1) / (int64_t)m;
    return (scale <= 12 && dsd_resampler_ratio_designable(l, m, DSD_RESAMPLER_DEFAULT_TAPS_PER_PHASE)) ? 1 : 0;
}

static int
rtl_demod_resampler_needs_reconfigure(const struct demod_state* demod, int L, int M) {
    return (!demod->resamp_enabled || demod->resamp_L != L || demod->resamp_M != M || demod->resamp_taps == NULL
            || demod->resamp_hist == NULL);
}

/**
 * @brief Apply sane defaults for digital vs analog demodulation when unset.
 *
 * Populates CQPSK timing defaults and SPS based on the selected mode when the
 * user has not overridden settings via env/CLI. Relies on @p output for
 * effective rate.
 *
 * @param demod  Demodulator state to update.
 * @param opts   Decoder options (mode flags).
 * @param output Output ring used to infer sample rate.
 */
void
rtl_demod_select_defaults_for_mode(struct demod_state* demod, const dsd_opts* opts, const struct output_state* output) {
    if (!demod || !opts || !output) {
        return;
    }

    if (dsd_opts_has_digital_decode_mode(opts)) {
        rtl_demod_apply_digital_default_tracking(demod, opts, output, demod->ted_gain_is_set);
    }
}

/**
 * @brief Recompute resampler design after rate changes.
 *
 * Updates the resampler taps/ratios based on the current demod/output rates
 * and the requested target, falling back to @p rtl_dsp_bw_hz when needed.
 * Also updates output.rate to reflect the new sink rate.
 *
 * @param demod         Demodulator state (contains resampler config).
 * @param output        Output ring state to refresh.
 * @param rtl_dsp_bw_hz DSP baseband bandwidth in Hz when the demod rates are unset.
 */
void
rtl_demod_maybe_update_resampler_after_rate_change(struct demod_state* demod, struct output_state* output,
                                                   int rtl_dsp_bw_hz) {
    if (!demod || !output) {
        return;
    }
    const int emitted_hz = rtl_demod_emitted_rate_hz(demod);
    int inRate = emitted_hz > 0 ? emitted_hz : rtl_dsp_bw_hz;
    if (rtl_demod_should_skip_resampler(demod)) {
        rtl_demod_disable_resampler(demod, 0);
        output->rate = inRate;
        fsk_modem_apply_config(demod);
        return;
    }
    if (demod->resamp_target_hz <= 0) {
        rtl_demod_disable_resampler(demod, 0);
        output->rate = inRate;
        return;
    }
    int target = demod->resamp_target_hz;
    if (target == inRate) {
        rtl_demod_disable_resampler(demod, 1);
        output->rate = inRate;
        return;
    }
    int L = 1;
    int M = 1;
    if (!rtl_demod_resampler_ratio(inRate, target, &L, &M)) {
        rtl_demod_disable_resampler(demod, 0);
        output->rate = inRate;
        LOG_WARN("WARNING: Resampler ratio too large on retune (L=%d,M=%d). Disabled.\n", L, M);
        return;
    }

    if (rtl_demod_resampler_needs_reconfigure(demod, L, M)) {
        rtl_demod_free_resampler_buffers(demod);
        if (!resamp_design(demod, L, M)) {
            /* The samples would pass through at inRate: publishing the target would mislabel them (issue #633). */
            rtl_demod_disable_resampler(demod, 0);
            output->rate = inRate;
            LOG_WARN("WARNING: Resampler design failed on retune (L=%d,M=%d). Disabled.\n", L, M);
            return;
        }
        demod->resamp_L = L;
        demod->resamp_M = M;
        demod->resamp_enabled = 1;
        LOG_INFO("Resampler reconfigured: %d -> %d Hz (L=%d,M=%d).\n", inRate, target, L, M);
    }
    output->rate = target;
}

/* The symbol rate and level count the timing SPS is derived for. */
static void
rtl_demod_ted_symbol_profile(const struct demod_state* demod, const dsd_opts* opts, int preserve_active_profile,
                             int* out_rate, int* out_levels) {
    int sym_rate;
    if (preserve_active_profile) {
        /* Retunes keep whatever the SPS hunt, the trunking engine, or the operator last published
         * through rtl_stream_set_symbol_profile(); only the timing SPS follows the new rate. The
         * option flags cannot answer this: with more than one rate class enabled they always say
         * 4800/4, which would drag a run parked on 2400/4 (NXDN48, dPMR) or 9600/2 (ProVoice) off
         * its profile on every hop. Fall back to the option-derived default only when no profile
         * has been established yet. */
        sym_rate = demod->symbol_rate_hz > 0 ? demod->symbol_rate_hz : opts_symbol_rate_hz(opts);
        *out_rate = sym_rate;
        *out_levels = (demod->symbol_levels == 2 || demod->symbol_levels == 4)
                          ? demod->symbol_levels
                          : opts_symbol_levels_for_rate(opts, sym_rate);
        return;
    }
    /* When only P25P2 is enabled (without P25P1), use 6000 sym/s.
     * When mod_qpsk is set for P25P1 CQPSK/LSM, use 4800 sym/s.
     * When both P25P1 and P25P2 are enabled (trunking mode), default to
     * P25P1 rate (4800) since CC is typically encountered first; a P25P2
     * voice channel's retune brings its own profile. */
    sym_rate = opts_symbol_rate_hz(opts);
    if (opts && !opts_tetra_only(opts) && opts->mod_qpsk == 1 && sym_rate != 6000) {
        sym_rate = 4800;
    }
    *out_rate = sym_rate;
    *out_levels = opts_symbol_levels_for_rate(opts, sym_rate);
}

/**
 * @brief Refresh timing SPS after a change of the capture rate or the rate chain.
 *
 * Recompute the nominal samples-per-symbol for the complex rate the demodulator runs at (demod_state::complex_rate, not
 * the output rate, which a resampler can move). The symbol rate and level count come either from the
 * profile the front end is already on or from the decoder options, per @p preserve_active_profile.
 *
 * @param demod                   Demodulator state.
 * @param opts                    Decoder options (mode flags); may be NULL.
 * @param output                  Output ring (for sink rate).
 * @param preserve_active_profile Non-zero keeps the active symbol rate and level count (retunes);
 *                                zero derives them from @p opts (stream open).
 */
void
rtl_demod_maybe_refresh_ted_sps_after_rate_change(struct demod_state* demod, const dsd_opts* opts,
                                                  const struct output_state* output, int preserve_active_profile) {
    if (!demod || !output) {
        return;
    }

    int Fs_cx = rtl_demod_resolve_complex_rate(demod, output);
    int sym_rate;
    int sym_levels;
    rtl_demod_ted_symbol_profile(demod, opts, preserve_active_profile, &sym_rate, &sym_levels);
    int sps = (Fs_cx + (sym_rate / 2)) / sym_rate;
    demod->sps_is_integer = (Fs_cx % sym_rate) == 0 ? 1 : 0;
    demod->symbol_rate_hz = sym_rate;
    demod->symbol_levels = sym_levels;
    sps = rtl_demod_clamp_sps(sps);
    demod->ted_sps = sps;
    /* CQPSK runs the P25 CQPSK channel filter except on TETRA's 18 ksym/s profile, which keeps the filter it runs: its
       own (rtl_demod_cqpsk_channel_profile(), installed by the open, the mode's profile requests and every CQPSK
       install). The profile settled on above decides, not the options: a retune keeps the active profile, and the
       options a stream opened with still describe the mode it opened in after a live switch to TETRA. */
    if (demod->cqpsk_enable && sym_rate != DSD_TETRA_SYMBOL_RATE_HZ) {
        demod->channel_lpf_profile = DSD_CH_LPF_PROFILE_P25_CQPSK;
    }
    fsk_modem_apply_config(demod);
}

/* Symbol timing runs at @p rate_hz for @p sym_rate: a whole number of samples per symbol, at least 2. */
static int
rtl_demod_sps_is_whole(int rate_hz, int sym_rate) {
    return rate_hz > 0 && sym_rate > 0 && rate_hz % sym_rate == 0 && rate_hz / sym_rate >= 2;
}

/* "; use a DSP bandwidth of 24, 48 or 72 kHz" for @p sym_rate into @p out, empty when no bandwidth gives it a whole
   number of samples per symbol. */
static void
rtl_demod_whole_sps_advice(int sym_rate, char* out, size_t out_size) {
    char list[64];
    out[0] = '\0';
    if (dsd_analog_rtl_bandwidths_with_whole_sps(sym_rate, list, sizeof list) == 0 && list[0] != '\0') {
        DSD_SNPRINTF(out, out_size, "; use a DSP bandwidth of %s kHz", list);
    }
}

void
rtl_demod_warn_symbol_timing(const struct demod_state* demod) {
    if (!demod) {
        return;
    }
    const int rate = demod->complex_rate;
    const int sym_rate = demod->symbol_rate_hz;
    if (rate <= 0 || sym_rate <= 0) {
        return;
    }
    char advice[96];
    if (demod->cqpsk_enable) {
        /* TETRA's own warnings name its rate and cause (dsd_tetra_dsp_rate_advice(), the chain's inactive warning). */
        if (sym_rate == DSD_TETRA_SYMBOL_RATE_HZ || rtl_demod_sps_is_whole(rate, sym_rate)) {
            return;
        }
        rtl_demod_whole_sps_advice(sym_rate, advice, sizeof advice);
        LOG_WARN("WARNING: CQPSK cannot time symbols at %d Hz (%.3f samples per symbol for %d sym/s)%s.\n", rate,
                 (double)rate / (double)sym_rate, sym_rate, advice);
        return;
    }
    if (demod->output_kind != DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR) {
        return;
    }
    /* The FSK decoder slices the stream the output resampler hands it, when it runs (digital_resample can ask for a ratio
       it refuses): a rate resampled to a whole number of samples per symbol is no reason to warn. */
    const int decoder_hz = (demod->resamp_enabled && demod->resamp_target_hz > 0) ? demod->resamp_target_hz : rate;
    if (rtl_demod_sps_is_whole(decoder_hz, sym_rate)) {
        return;
    }
    rtl_demod_whole_sps_advice(sym_rate, advice, sizeof advice);
    LOG_WARN("WARNING: The decoder gets %d Hz, %.3f samples per symbol for %d sym/s; symbol timing works best with a "
             "whole number%s.\n",
             decoder_hz, (double)decoder_hz / (double)sym_rate, sym_rate, advice);
}

/**
 * @brief Release resources allocated by demod_init_mode/config helpers.
 *
 * Tears down resampler/filter buffers, the ready primitives, and any dynamically
 * allocated state within the demodulator instance. Safe on partially
 * initialized structures.
 *
 * @param demod Demodulator state to clean up.
 */
void
rtl_demod_cleanup(struct demod_state* demod) {
    if (!demod) {
        return;
    }
    dsd_cond_destroy(&demod->ready);
    dsd_mutex_destroy(&demod->ready_m);
    dsd_fsk_modem_release(&demod->fsk_modem_state);
    dsd_live_iq_step_disable(&demod->live_iq_step);
    dsd_squelch_step_model_release(&demod->squelch_step_model);
    dsd_squelch_reader_model_release(&demod->squelch_reader_model);
    if (demod->resamp_taps) {
        dsd_neo_aligned_free(demod->resamp_taps);
        demod->resamp_taps = NULL;
    }
    if (demod->resamp_hist) {
        dsd_neo_aligned_free(demod->resamp_hist);
        demod->resamp_hist = NULL;
    }
    if (demod->post_polydecim_taps) {
        dsd_neo_aligned_free(demod->post_polydecim_taps);
        demod->post_polydecim_taps = NULL;
    }
    if (demod->post_polydecim_hist) {
        dsd_neo_aligned_free(demod->post_polydecim_hist);
        demod->post_polydecim_hist = NULL;
    }
}

/* ---------------- Analog receive family ---------------- */

static const double kAudioFilterPi = 3.14159265358979323846;

static void
demod_error_text(char* err, size_t err_size, const char* text) {
    if (err && err_size > 0U) {
        DSD_SNPRINTF(err, err_size, "%s", text);
    }
}

int
rtl_demod_analog_requested_width_hz(int kind, int explicit_width_hz) {
    if (explicit_width_hz > 0) {
        return explicit_width_hz;
    }
    return kind == DSD_ANALOG_DEMOD_FM ? 0 : dsd_analog_width_default_hz(kind);
}

/* Only 0 selects the kind's default: a negative width is not a width, whichever caller stored it. */
static int
demod_refuse_negative_analog_width(int kind, int explicit_width_hz, char* err, size_t err_size) {
    if (err && err_size > 0U) {
        char default_text[DSD_ANALOG_WIDTH_TEXT_MAX];
        (void)dsd_analog_width_format(dsd_analog_width_default_hz(kind), default_text, sizeof default_text);
        DSD_SNPRINTF(err, err_size,
                     "%s bandwidth %d Hz is negative; set 0 for the %s default or a width from %d to %d Hz",
                     dsd_analog_demod_label(kind), explicit_width_hz, default_text, dsd_analog_width_min_hz(kind),
                     dsd_analog_width_max_hz(kind));
    }
    return -1;
}

/* DSD_NEO_CHANNEL_LPF=0 forces the channel filter off, which an explicit width cannot run without. */
static int
demod_channel_lpf_forced_off(void) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    return (cfg && cfg->channel_lpf_is_set && cfg->channel_lpf_enable == 0) ? 1 : 0;
}

/* @p rate_source (dsd_analog_rate_source): what sets @p rate_hz, which decides the fix a width it cannot filter is
   refused with (dsd_analog_width_check_at()). */
static int
demod_check_analog_channel(int kind, int explicit_width_hz, int rate_hz, int rate_source, char* err, size_t err_size) {
    demod_error_text(err, err_size, "");
    if (!dsd_analog_demod_is_valid(kind)) {
        demod_error_text(err, err_size, "unknown analog demodulator");
        return -1;
    }
    if (explicit_width_hz < 0) {
        return demod_refuse_negative_analog_width(kind, explicit_width_hz, err, err_size);
    }
    if (explicit_width_hz <= 0 && kind == DSD_ANALOG_DEMOD_FM) {
        /* The unset NFM default keeps the historical filter behaviour at every rate. */
        return 0;
    }
    /* Every other width is a request for that filter, including the unset AM default: AM is new, so its default is
       held to the same rules as an explicit width. */
    if (dsd_analog_channel_lpf_off_check(kind, explicit_width_hz, demod_channel_lpf_forced_off(), err, err_size) != 0) {
        return -1;
    }
    const int width_hz = rtl_demod_analog_requested_width_hz(kind, explicit_width_hz);
    if (rate_hz <= 0 && dsd_analog_width_in_range(kind, width_hz)) {
        /* No DSP rate yet (no stream running): the next stream open checks the width against the rate it delivers. */
        return 0;
    }
    return dsd_analog_width_check_at(kind, width_hz, rate_hz, rate_source, err, err_size);
}

int
rtl_demod_check_analog_channel(int kind, int explicit_width_hz, int rate_hz, char* err, size_t err_size) {
    return demod_check_analog_channel(kind, explicit_width_hz, rate_hz, DSD_ANALOG_RATE_RTL_BW, err, err_size);
}

int
rtl_demod_apply_analog_channel(struct demod_state* demod, int kind, int explicit_width_hz) {
    if (!demod) {
        return 0;
    }
    const int prev_family = demod->analog_family;
    const int prev_width = demod->channel_lpf_width_hz;
    const int prev_enable = demod->channel_lpf_enable;
    const int prev_profile = demod->channel_lpf_profile;
    const int analog_kind = dsd_analog_demod_is_valid(kind) ? kind : DSD_ANALOG_DEMOD_FM;
    const int requested_hz = rtl_demod_analog_requested_width_hz(analog_kind, explicit_width_hz);
    const int width_hz = dsd_analog_width_effective_hz(analog_kind, requested_hz);

    demod->analog_family = 1;
    /* The analog channel is the monitor's: no digital decode's symbol profile runs any more. */
    demod->symbol_profile_on_analog = 0;
    demod->analog_demod = analog_kind;
    demod->analog_width_request_hz = requested_hz;
    demod->analog_width_setting_hz = explicit_width_hz > 0 ? explicit_width_hz : 0;
    demod->channel_lpf_profile = DSD_CH_LPF_PROFILE_WIDE;
    if (requested_hz > 0) {
        /* A requested width (explicit, or the AM default) is a request for that filter: it turns the channel LPF on. */
        demod->channel_lpf_enable = 1;
        demod->channel_lpf_width_hz = width_hz;
    } else {
        /* The unset NFM default keeps the enable decision stream configuration made, and where the rate cannot fit
           the default width the legacy WIDE design (width 0) stays in charge rather than failing the stream. */
        demod->channel_lpf_enable = demod->channel_lpf_default_enable;
        demod->channel_lpf_width_hz = dsd_analog_width_realizable(width_hz, demod->complex_rate) ? width_hz : 0;
    }
    return (prev_family != 1 || prev_width != demod->channel_lpf_width_hz || prev_enable != demod->channel_lpf_enable
            || prev_profile != demod->channel_lpf_profile)
               ? 1
               : 0;
}

int
rtl_demod_refresh_analog_channel_for_rate(struct demod_state* demod, char* err, size_t err_size) {
    demod_error_text(err, err_size, "");
    /* The analog monitor output on the analog channel, not the family flag: CQPSK toggled on under -fA, or a typed
       digital scan row's symbol profile, keeps the analog family but runs its own profile filter, which re-applying
       the analog channel would replace with WIDE. */
    if (!dsd_demod_analog_monitor_active(demod)) {
        return 0;
    }
    const int requested_hz = demod->analog_width_request_hz;
    int rc = 0;
    if (requested_hz > 0
        && dsd_analog_width_check(demod->analog_demod, requested_hz, demod->complex_rate, err, err_size) != 0) {
        /* Kept as requested: never clamped and never swapped for another design. */
        rc = -1;
    }
    /* From the setting, which resolves to the same request, so an unset AM default stays unset. */
    (void)rtl_demod_apply_analog_channel(demod, demod->analog_demod, demod->analog_width_setting_hz);
    return rc;
}

int
rtl_demod_finalize_analog_channel(struct demod_state* demod, const dsd_opts* opts, char* err, size_t err_size) {
    demod_error_text(err, err_size, "");
    if (!demod || !opts) {
        return -1;
    }
    if (!dsd_opts_is_analog_family(opts)) {
        return 0;
    }
    const int kind = opts->analog_demod;
    const int explicit_width_hz = dsd_opts_analog_width_hz(opts);
    if (demod_check_analog_channel(kind, explicit_width_hz, demod->complex_rate, dsd_input_dsp_rate_policy(opts).source,
                                   err, err_size)
        != 0) {
        return -1;
    }
    (void)rtl_demod_apply_analog_channel(demod, kind, explicit_width_hz);
    return 0;
}

static int
demod_deemph_tau_us_from_config(const dsdneoRuntimeConfig* cfg) {
    if (!cfg || !cfg->deemph_is_set) {
        return 75;
    }
    switch (cfg->deemph_mode) {
        case DSD_NEO_DEEMPH_OFF: return 0;
        case DSD_NEO_DEEMPH_50: return 50;
        case DSD_NEO_DEEMPH_NFM: return 750;
        default: return 75;
    }
}

/* The audio low-pass cutoff the config asks for in Hz, 0 for none. */
static int
demod_audio_lpf_hz_from_config(const dsdneoRuntimeConfig* cfg) {
    if (!cfg || !cfg->audio_lpf_is_set || cfg->audio_lpf_disable || cfg->audio_lpf_cutoff_hz <= 0) {
        return 0;
    }
    return cfg->audio_lpf_cutoff_hz;
}

static void
demod_set_deemph(struct demod_state* demod, int tau_us) {
    /* The FSK voice lane runs the configured de-emphasis whatever the monitor's own (none on a digital open). */
    demod->voice_lane_tau_us = tau_us;
    demod->deemph_tau_us = demod->deemph_wanted ? tau_us : 0;
    demod->deemph = demod->deemph_tau_us > 0 ? 1 : 0;
}

static void
demod_set_audio_lpf(struct demod_state* demod, int cutoff_hz) {
    demod->audio_lpf_cutoff_hz = cutoff_hz;
    demod->audio_lpf_enable = cutoff_hz > 0 ? 1 : 0;
}

int
rtl_demod_apply_audio_filters_from_config(struct demod_state* demod) {
    if (!demod) {
        return 0;
    }
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    demod->loaded_deemph_tau_us = demod_deemph_tau_us_from_config(cfg);
    demod->loaded_audio_lpf_hz = demod_audio_lpf_hz_from_config(cfg);
    demod_set_deemph(demod, demod->loaded_deemph_tau_us);
    demod->deemph_scale = 0.0;
    demod->audio_lpf_alpha = 0.0f;
    demod->audio_lpf_state = 0.0f;
    demod_set_audio_lpf(demod, demod->loaded_audio_lpf_hz);
    rtl_demod_refresh_audio_coefficients(demod);
    return demod->audio_lpf_enable;
}

/* The monitor's filter states for a scale @p ratio times lower behind them: the audio they hold, over the level a carrier
   off the channel's centre stands at (the DC blocker's estimate), plays on where it was. */
static void
demod_rescale_monitor_states(struct demod_state* demod, float ratio) {
    demod->deemph_avg = demod->dc_avg + ((demod->deemph_avg - demod->dc_avg) * ratio);
    demod->audio_lpf_state = demod->dc_avg + ((demod->audio_lpf_state - demod->dc_avg) * ratio);
}

/* Another de-emphasis on the monitor or the voice lane as it runs. The decoder makes up a de-emphasis with one gain it
   reads beside the samples (dsd_demod_deemph_compensation()), and samples made before the change are still on their way
   to it, in the resampler and the output ring: that gain stays, and the audio from here on is scaled to fit it. The M17
   encoder reads its monitor without the gain, so nothing is scaled there. */
static void
demod_follow_deemph(struct demod_state* demod, int tau_us) {
    if (tau_us == demod->voice_lane_tau_us) {
        return;
    }
    const double published = dsd_demod_deemph_compensation(demod);
    const double scale_before = demod->deemph_scale > 0.0 ? demod->deemph_scale : 1.0;
    if (demod->voice_lane_tau_us <= 0) {
        /* Switched on: from the level the audio stands at. The lane's is centred. */
        demod->deemph_avg = demod->dc_avg;
        demod->voice_lane_deemph_avg = 0.0f;
    }
    demod_set_deemph(demod, tau_us);
    rtl_demod_refresh_audio_coefficients(demod);
    dsd_demod_voice_lane_track_coefficient(demod);
    demod->deemph_scale = 0.0;
    if (!demod->m17_encoder_monitor) {
        demod->deemph_scale = dsd_demod_deemph_compensation(demod) / published;
        demod_rescale_monitor_states(demod, (float)(scale_before / demod->deemph_scale));
    }
}

static void
demod_follow_audio_lpf(struct demod_state* demod, int cutoff_hz) {
    if (cutoff_hz == demod->audio_lpf_cutoff_hz) {
        return;
    }
    if (!demod->audio_lpf_enable) {
        demod->audio_lpf_state = demod->dc_avg;
    }
    demod_set_audio_lpf(demod, cutoff_hz);
    rtl_demod_refresh_audio_coefficients(demod);
}

void
rtl_demod_follow_audio_config(struct demod_state* demod) {
    /* Off the monitor's path: no audio filter runs on CQPSK symbols, and none is there to take over from. */
    if (!demod || demod->cqpsk_enable) {
        return;
    }
    /* A digital decode's profile applied without a family switch reads the monitor output, through its filters: it runs
       those the stream loaded, whatever the monitor's rows were set to since. */
    if (demod->symbol_profile_on_analog) {
        demod_follow_deemph(demod, demod->loaded_deemph_tau_us);
        demod_follow_audio_lpf(demod, demod->loaded_audio_lpf_hz);
        return;
    }
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    demod_follow_deemph(demod, demod_deemph_tau_us_from_config(cfg));
    demod_follow_audio_lpf(demod, demod_audio_lpf_hz_from_config(cfg));
}

void
rtl_demod_refresh_audio_coefficients(struct demod_state* demod) {
    if (!demod) {
        return;
    }
    double fs = (double)demod->rate_out;
    if (fs < 1.0) {
        fs = 1.0;
    }
    if (demod->deemph && demod->deemph_tau_us > 0) {
        demod->deemph_a = dsd_demod_deemph_alpha((int)fs, demod->deemph_tau_us);
    }
    if (demod->audio_lpf_enable && demod->audio_lpf_cutoff_hz > 0) {
        double a = 1.0 - exp(-2.0 * kAudioFilterPi * (double)demod->audio_lpf_cutoff_hz / fs);
        if (a < 0.0) {
            a = 0.0;
        }
        if (a > 1.0) {
            a = 1.0;
        }
        demod->audio_lpf_alpha = (float)a;
    }
}

void
rtl_demod_reset_audio_monitor_state(struct demod_state* demod) {
    if (!demod) {
        return;
    }
    demod->deemph_avg = 0.0f;
    demod->voice_lane_deemph_avg = 0.0f;
    demod->dc_avg = 0.0f;
    demod->audio_lpf_state = 0.0f;
    /* Cold, so the AM detector warm-starts from the new channel's own level rather than dividing it by the last one's
       carrier. */
    demod->am_carrier = 0.0f;
    demod->am_squelched_samples = 0;
    /* Fresh-open envelope: open, so the first block of a live channel is not faded in from the last one's squelch. */
    demod->squelch_env = 1.0f;
    demod->squelch_gate_open = 1;
    demod->now_lpr = 0.0f;
    demod->prev_lpr_index = 0;
    demod->fm_demod_history_valid = 0;
    demod->pre_r = 0.0f;
    demod->pre_j = 0.0f;
}

void
rtl_demod_clear_filter_histories(struct demod_state* demod) {
    dsd_demod_reset_filter_state(demod);
}

void
rtl_demod_reset_resampler_state(struct demod_state* demod) {
    if (!demod) {
        return;
    }
    demod->resamp_phase = 0;
    demod->resamp_hist_head = 0;
    if (demod->resamp_hist && demod->resamp_taps_per_phase > 0) {
        DSD_MEMSET(demod->resamp_hist, 0, (size_t)demod->resamp_taps_per_phase * 2U * sizeof(float));
    }
    /* Its outputs' flags start over with it, closed until real inputs reach the filter's centre. */
    DSD_MEMSET(demod->resamp_flag_hist, DSD_SQUELCH_FLAG_CLOSED, sizeof(demod->resamp_flag_hist));
    demod->resamp_flag_head = 0;
    resamp_clear_voice_lane(demod);
}

/* A fresh open starts the carrier and timing loops from nothing: Costas and the band-edge FLL (and the TETRA mixer
 * ahead of it) at zero frequency and phase with empty delay lines, the Gardner TED uninitialised (it seeds itself
 * from the SPS on its first block), and the CQPSK differential and AGC state at their open values. A family switch
 * carries none of the old session's loop state over. */
static void
demod_family_switch_reset_loops(struct demod_state* demod) {
    ted_init_state(&demod->ted_state);
    demod->ted_mu = 0.0f;
    demod_reset_costas_loop(demod);
    demod->costas_reset_pending = 0;
    dsd_fll_band_edge_state_t* fll = &demod->fll_band_edge_state;
    fll->freq = 0.0f;
    fll->pre_freq = 0.0f;
    fll->pre_re = 1.0f;
    fll->pre_im = 0.0f;
    fll->phase = 0.0f;
    fll->delay_idx = 0;
    DSD_MEMSET(fll->delay_r, 0, sizeof(fll->delay_r));
    DSD_MEMSET(fll->delay_i, 0, sizeof(fll->delay_i));
    demod->cqpsk_diff_prev_r = 1.0f;
    demod->cqpsk_diff_prev_j = 0.0f;
    demod->cqpsk_agc_avg = 1.0f;
}

/* The input corrections an open starts from nothing: the I/Q DC blocker and I/Q balance estimates. A replay's
 * post-demod decimator, whose state holds the old family's demodulated samples, starts over with the filters
 * (rtl_demod_clear_filter_histories()). */
static void
demod_family_switch_reset_input_corrections(struct demod_state* demod) {
    demod->iq_dc_avg_r = 0.0f;
    demod->iq_dc_avg_i = 0.0f;
    demod->iqbal_alpha_ema_r = 0.0f;
    demod->iqbal_alpha_ema_i = 0.0f;
}

static void
demod_family_switch_reset(struct demod_state* demod) {
    rtl_demod_reset_audio_monitor_state(demod);
    /* The squelch dwell an open starts from: the old family's run of squelched blocks must not count toward a
       multi-frequency hop on the new family's first squelched block. */
    demod->squelch_hits = 0;
    demod->squelch_running_power = 0;
    demod->squelch_decim_phase = 0;
    rtl_demod_clear_filter_histories(demod);
    rtl_demod_reset_resampler_state(demod);
    demod_family_switch_reset_input_corrections(demod);
    demod_family_switch_reset_loops(demod);
    /* Force a fresh channel-filter plan for the new family. */
    demod->channel_lpf_plan_taps_len = 0;
    demod->channel_lpf_plan_width_hz = 0;
}

int
rtl_demod_set_analog_kind(struct demod_state* demod, int kind) {
    if (!demod || !dsd_analog_demod_is_valid(kind)) {
        return -1;
    }
    if (demod->analog_family && demod->analog_demod == kind) {
        return 0;
    }
    demod->analog_demod = kind;
    demod_install_analog_detector(demod, kind);
    (void)rtl_demod_apply_audio_filters_from_config(demod);
    rtl_demod_reset_audio_monitor_state(demod);
    /* AM runs neither the I/Q DC blocker nor I/Q balance, so FM would otherwise resume from the estimates it had
       before AM. */
    demod->iq_dc_avg_r = 0.0f;
    demod->iq_dc_avg_i = 0.0f;
    demod->iqbal_alpha_ema_r = 0.0f;
    demod->iqbal_alpha_ema_i = 0.0f;
    demod_note_am_input_bypasses(demod);
    return 1;
}

namespace {

/* The first time, per process, that a configured input correction (@p enabled) is bypassed because the AM detector
   runs (@p am_active), log @p text. Returns 1 while it is bypassed, else 0. */
int
note_am_bypass_once(std::atomic<int>& noted, int enabled, int am_active, const char* text) {
    if (!enabled || !am_active) {
        return 0;
    }
    if (noted.exchange(1, std::memory_order_relaxed) == 0) {
        LOG_INFO("%s", text);
    }
    return 1;
}

} // namespace

int
rtl_demod_note_am_iq_dc_bypass(int iq_dc_block_enabled, int am_active) {
    static std::atomic<int> noted{0};
    return note_am_bypass_once(noted, iq_dc_block_enabled, am_active,
                               "NOTICE: The I/Q DC blocker stays off while AM is demodulated: it would remove an AM "
                               "carrier at 0 Hz. It applies again to FM.\n");
}

int
rtl_demod_note_am_iq_balance_bypass(int iq_balance_enabled, int am_active) {
    static std::atomic<int> noted{0};
    return note_am_bypass_once(noted, iq_balance_enabled, am_active,
                               "NOTICE: I/Q balance stays off while AM is demodulated: it would read an AM carrier at "
                               "0 Hz as an image and cancel it. It applies again to FM.\n");
}

void
rtl_demod_enter_analog_family(struct demod_state* demod, struct output_state* output, int kind, int explicit_width_hz,
                              int rtl_dsp_bw_hz) {
    if (!demod || !output) {
        return;
    }
    demod->cqpsk_enable = 0;
    demod->output_kind = DSD_DEMOD_OUTPUT_AUDIO_MONITOR;
    demod->ted_enabled = 0;
    /* A fresh -fA open has no digital decoder enabled, so it derives the 4800/4 default symbol profile. */
    demod->symbol_rate_hz = 4800;
    demod->symbol_levels = 4;
    demod->analog_family = 0;
    (void)rtl_demod_set_analog_kind(demod, kind);
    (void)rtl_demod_apply_analog_channel(demod, kind, explicit_width_hz);
    rtl_demod_maybe_update_resampler_after_rate_change(demod, output, rtl_dsp_bw_hz);
    rtl_demod_maybe_refresh_ted_sps_after_rate_change(demod, NULL, output, /*preserve_active_profile=*/1);
    demod_family_switch_reset(demod);
    /* rtl_demod_set_analog_kind() notes the bypasses on the running monitor only: here the family was off until the
       analog channel went in, so a switch onto AM from the digital family (or from a profile CQPSK or a typed digital
       row put in place) is noted now that the AM detector runs. */
    demod_note_am_input_bypasses(demod);
}

int
rtl_demod_open_cqpsk_request(int requested_cqpsk) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (cfg && cfg->cqpsk_is_set) {
        return (cfg->cqpsk_enable != 0) ? 1 : 0;
    }
    return requested_cqpsk;
}

int
rtl_demod_landing_cqpsk(int requested_cqpsk, int requested_is_explicit) {
    if (requested_is_explicit && requested_cqpsk >= 0) {
        return requested_cqpsk ? 1 : 0;
    }
    return rtl_demod_open_cqpsk_request(requested_cqpsk);
}

int
rtl_demod_cqpsk_channel_profile(int symbol_rate_hz) {
    return symbol_rate_hz == DSD_TETRA_SYMBOL_RATE_HZ ? DSD_CH_LPF_PROFILE_TETRA : DSD_CH_LPF_PROFILE_P25_CQPSK;
}

int
rtl_demod_open_channel_profile(int landing_cqpsk, int requested_cqpsk, int channel_profile, int symbol_rate_hz,
                               int channel_lpf_enabled) {
    if (landing_cqpsk <= 0 && !channel_lpf_enabled) {
        /* demod_apply_channel_lpf_defaults(): an open picks a protocol profile only for a channel filter that runs. */
        return DSD_CH_LPF_PROFILE_WIDE;
    }
    if (landing_cqpsk <= 0 && channel_profile == DSD_CH_LPF_PROFILE_TETRA) {
        /* The TETRA profile describes the CQPSK chain; on the FSK discriminator TETRA filters with WIDE, as it did
           before it had a profile, and says so. */
        return DSD_CH_LPF_PROFILE_WIDE;
    }
    if (landing_cqpsk == requested_cqpsk) {
        return channel_profile;
    }
    if (landing_cqpsk > 0) {
        /* demod_apply_channel_lpf_defaults(): CQPSK output runs the P25 CQPSK filter, except at TETRA's 18000 sym/s,
           whose own profile describes its CQPSK chain; the one rule every CQPSK install shares. */
        return rtl_demod_cqpsk_channel_profile(symbol_rate_hz);
    }
    if (channel_profile == DSD_CH_LPF_PROFILE_P25_CQPSK && symbol_rate_hz == 4800) {
        /* A P25 Phase 1 open on the FSK discriminator filters with the C4FM profile. */
        return DSD_CH_LPF_PROFILE_P25_C4FM;
    }
    return channel_profile;
}

int
rtl_demod_open_on_p25p2(struct demod_state* demod) {
    if (!demod || demod->output_kind == DSD_DEMOD_OUTPUT_AUDIO_MONITOR) {
        return 0;
    }
    demod->cqpsk_enable = 1;
    demod->ted_enabled = 1;
    demod->mode_demod = &::qpsk_differential_demod;
    demod->cqpsk_diff_prev_r = 1.0f;
    demod->cqpsk_diff_prev_j = 0.0f;
    demod->output_kind = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
    demod->symbol_rate_hz = 6000;
    demod->symbol_levels = 4;
    demod->channel_lpf_profile = rtl_demod_cqpsk_channel_profile(demod->symbol_rate_hz);
    fsk_modem_apply_config(demod);
    return 1;
}

void
rtl_demod_enter_digital_family(struct demod_state* demod, struct output_state* output, int channel_profile,
                               int cqpsk_enable, int symbol_rate_hz, int rtl_dsp_bw_hz) {
    if (!demod || !output) {
        return;
    }
    demod->analog_family = 0;
    demod->symbol_profile_on_analog = 0;
    demod->analog_demod = DSD_ANALOG_DEMOD_FM;
    demod->channel_lpf_width_hz = 0;
    demod->analog_width_request_hz = 0;
    demod->analog_width_setting_hz = 0;
    demod->cqpsk_enable = 0;
    demod->ted_enabled = 0;
    demod->mode_demod = &dsd_fm_demod;
    /* Digital opens never run de-emphasis, and never compute its coefficient. */
    demod->deemph_wanted = 0;
    demod->deemph = 0;
    demod->deemph_scale = 0.0;
    demod->deemph_tau_us = 0;
    demod->deemph_a = 0.0f;
    demod->channel_lpf_enable = demod->channel_lpf_default_enable;
    demod->channel_lpf_profile =
        (channel_profile >= DSD_CH_LPF_PROFILE_WIDE && channel_profile <= DSD_CH_LPF_PROFILE_TETRA)
            ? channel_profile
            : DSD_CH_LPF_PROFILE_WIDE;
    if (symbol_rate_hz > 0) {
        demod->symbol_rate_hz = symbol_rate_hz;
    }
    /* The integer-SPS flag an open derives from the complex demod rate and the symbol rate it runs. The analog family's
       flag was decided for the monitor's 4800 sym/s placeholder: at a forced 60000 Hz that is 12.5 samples per symbol,
       where a 2400 sym/s profile gets a whole 25. */
    const int fs_cx = rtl_demod_resolve_complex_rate(demod, output);
    demod->sps_is_integer = (demod->symbol_rate_hz > 0 && (fs_cx % demod->symbol_rate_hz) == 0) ? 1 : 0;
    /* The digital resampler depends on the symbol profile the family lands on, exactly as a fresh open decides it:
       CQPSK symbols are never resampled, and above 48 kHz the FSK discriminator stream only when that profile's
       symbol rate needs it at a forced rate. It is decided here, once, so the output rate the caller commits is already final; the
       analog monitor's 4800 sym/s placeholder would pick the wrong chain at forced rates such as 78125 or 60000 Hz.
       The family itself lands on the FSK discriminator; the CQPSK toggle that follows the switch changes the output
       kind. */
    demod->output_kind = cqpsk_enable > 0 ? DSD_DEMOD_OUTPUT_SYMBOL_CQPSK : DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    rtl_demod_maybe_update_resampler_after_rate_change(demod, output, rtl_dsp_bw_hz);
    demod->output_kind = DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    if (!demod->resamp_enabled) {
        /* Match a fresh digital open, which never configured the monitor's ratio. */
        rtl_demod_disable_resampler(demod, 1);
    }
    fsk_modem_apply_config(demod);
    dsd_fsk_modem_reset(&demod->fsk_modem_state);
    demod_family_switch_reset(demod);
}

int
rtl_demod_monitor_output_rate_for(int resamp_target_hz, int rate_out_hz) {
    if (rate_out_hz <= 0) {
        return 0;
    }
    if (resamp_target_hz <= 0 || resamp_target_hz == rate_out_hz) {
        return rate_out_hz;
    }
    return rtl_demod_resampler_ratio(rate_out_hz, resamp_target_hz, NULL, NULL) ? resamp_target_hz : rate_out_hz;
}
