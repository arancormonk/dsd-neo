// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief DSP demodulation pipeline (FM/complex baseband) implementation.
 *
 * Provides decimation, CQPSK recovery, discrimination, deemphasis, DC block,
 * and audio filtering. Public APIs are declared in `dsp/demod_pipeline.h`.
 */

#include <atomic>
#include <climits>
#include <dsd-neo/core/power.h>
#include <dsd-neo/dsp/costas.h>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/dsp/demod_state.h>
#include <dsd-neo/dsp/firdes.h>
#include <dsd-neo/dsp/halfband.h>
#include <dsd-neo/dsp/iq_resampler.h>
#include <dsd-neo/dsp/live_iq_step.h>
#include <dsd-neo/dsp/math_utils.h>
#include <dsd-neo/dsp/nfm_noise_squelch.h>
#include <dsd-neo/dsp/simd_fir.h>
#include <dsd-neo/dsp/snr_bias.h>
#include <dsd-neo/dsp/squelch_floor.h>
#include <dsd-neo/dsp/squelch_reader_model.h>
#include <dsd-neo/dsp/squelch_step_model.h>
#include <dsd-neo/dsp/ted.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/digital_channel.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/mem.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/tetra_rate.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/dsp/fsk_modem.h"
#include "dsd-neo/dsp/tetra_uplink_timing.h"
#include "squelch_cascade_noise.h"
#ifdef DSD_NEO_TEST_HOOKS
#include "demod_pipeline_test_support.h"
#endif

#ifndef DSD_NEO_RESTRICT
#if defined(_MSC_VER)
#define DSD_NEO_RESTRICT __restrict
#elif defined(__GNUC__) || defined(__clang__)
#define DSD_NEO_RESTRICT __restrict__
#else
#define DSD_NEO_RESTRICT
#endif
#endif

static inline int
debug_cqpsk_enabled(void) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (!cfg) {
        dsd_neo_config_init();
        cfg = dsd_neo_get_config();
    }
    return (cfg && cfg->debug_cqpsk_enable) ? 1 : 0;
}

/* Platform-specific aligned pointer assumption */
template <typename T>
static inline T*
assume_aligned_ptr(T* p, size_t /*align_unused*/) {
    return p;
}

template <typename T>
static inline const T*
assume_aligned_ptr(const T* p, size_t /*align_unused*/) {
    return p;
}

static inline float
phase_delta_small_angle_or_atan2(float im, float re) {
    float abs_im = fabsf(im);
    if (re > 1.0e-7f && abs_im <= (0.35f * re)) {
        float x = im / re;
        float x2 = x * x;
        return x * (1.0f + x2 * (-0.3333333333333333f + x2 * 0.2f));
    }
    return atan2f(im, re);
}

static inline float
atan_unit_approx(float x) {
    float ax = fabsf(x);
    return x * (0.78539816339744830962f - (ax - 1.0f) * (0.2447f + 0.0663f * ax));
}

static inline float
atan2_qpsk_approx(float y, float x) {
    if (x == 0.0f && y == 0.0f) {
        return 0.0f;
    }

    float ax = fabsf(x);
    float ay = fabsf(y);
    if (ax >= ay) {
        float angle = atan_unit_approx(y / x);
        if (x < 0.0f) {
            angle += (y < 0.0f) ? -3.14159265358979323846f : 3.14159265358979323846f;
        }
        return angle;
    }

    float angle = atan_unit_approx(x / y);
    return (y > 0.0f) ? (1.57079632679489661923f - angle) : (-1.57079632679489661923f - angle);
}

static inline float
clamp_float(float value, float lo, float hi) {
    if (value < lo) {
        return lo;
    }
    if (value > hi) {
        return hi;
    }
    return value;
}

/* Fixed channel low-pass for high-rate mode.
 *
 * Profiles (see DSD_CH_LPF_PROFILE_*):
 *   - Wide/analog: 8000 Hz protected passband edge.
 *   - 6.25 kHz modes: 3125 Hz protected passband edge (NXDN48/dPMR/D-STAR).
 *   - 12.5 kHz 4FSK modes: 6250 Hz protected passband edge (DMR/NXDN96/X2TDMA/YSF/M17).
 *   - ProVoice: 6250 Hz protected passband edge.
 *   - P25 C4FM: 6250 Hz protected passband edge.
 *   - P25 CQPSK/LSM: 6250 Hz protected passband edge plus guard.
 *   - TETRA: 11250 Hz protected passband edge (cutoff 12.5 kHz, 2.5 kHz transition) while the TETRA chain runs
 *     (demod_state::tetra_chain) and on an uplink session (dsd_demod_tetra_channel_runs()); otherwise the legacy WIDE
 *     design, exactly as TETRA ran before it had a profile.
 *
 * GNU Radio firdes::low_pass() interprets cutoff_freq as the center of the
 * transition band, not the last flat passband frequency. The design centers
 * below include half of the transition width as guard so nominal channel edges
 * do not sit on the filter skirt.
 *
 * Fixed 63-tap Blackman prototypes provide the allocation/design fallback; preferred taps are
 * generated per sample rate to preserve the intended spectral shape at any Fs.
 *
 * At 48 kHz with 1200 Hz transition width:
 *   - Hamming: ntaps = (53 * 48000) / (22 * 1200) = 97
 *   - Blackman: ntaps = (74 * 48000) / (22 * 1200) = 135
 * Digital profiles design within the full DSD_CHANNEL_LPF_MAX_TAPS capacity
 * too (201 taps at 72 kHz), which holds every rate up to
 * DSD_DIGITAL_CHANNEL_MAX_RATE_HZ (about 102.7 kHz), and keep the 63-tap
 * fallback for rates above it. The analog family designs from the channel width
 * instead (cutoff W/2 + guard) with the full DSD_CHANNEL_LPF_MAX_TAPS capacity,
 * no Nyquist clamp and no fallback: an unrealizable width yields no plan, and
 * the block then runs with no channel filter. The stream layer holds every
 * width to the runtime validator (runtime/analog_channel.h) and does not run
 * such a width: it refuses one at stream start, on every request and on a
 * retune that lands on a rate that cannot realize it, and stops the stream when
 * the device does not return to a capture where it runs. The transition, guard
 * and capacity are shared with that validator. */
static const double kChannelLpfTransitionHz = (double)DSD_ANALOG_CHANNEL_TRANSITION_HZ;
static const double kChannelLpfGuardHz = kChannelLpfTransitionHz * 0.5;

static_assert(DSD_ANALOG_CHANNEL_GUARD_HZ * 2 == DSD_ANALOG_CHANNEL_TRANSITION_HZ,
              "analog guard must stay half the channel-filter transition");
static_assert(DSD_CHANNEL_LPF_MAX_TAPS == DSD_ANALOG_CHANNEL_MAX_TAPS,
              "demod_state channel LPF capacity must match the analog validator's tap limit");
static_assert(DSD_DEMOD_BUF_ALIGN == DSD_NEO_ALIGN,
              "the aligned demod_state buffers meet the alignment assumed of them");
/* The aligned buffers are declared rounded up to whole alignment blocks (DSD_DEMOD_ALIGNED_FLOATS), so each holds at
   least its capacity. The capacity constants, not sizeof, bound what is used of them. */
static_assert(sizeof(demod_state::channel_lpf_plan_taps) / sizeof(float) >= DSD_ANALOG_CHANNEL_MAX_TAPS,
              "channel LPF plan array must hold the analog tap capacity");
static_assert(sizeof(demod_state::channel_lpf_hist_i) / sizeof(float) >= DSD_CHANNEL_LPF_HIST_LEN
                  && sizeof(demod_state::channel_lpf_hist_q) / sizeof(float) >= DSD_CHANNEL_LPF_HIST_LEN,
              "channel LPF history arrays hold DSD_CHANNEL_LPF_HIST_LEN samples");
/* The streaming FIR's windows reach pending + c back, pending up to the largest c a plan had and c up to the largest
   c the capacity allows: a tap change without a reset must still find them in the history. */
static_assert(2 * ((DSD_CHANNEL_LPF_MAX_TAPS - 1) / 2) <= DSD_CHANNEL_LPF_HIST_LEN,
              "channel LPF history must hold pending + c at any two plans' tap counts");
static_assert(sizeof(demod_state::hb_workbuf) / sizeof(float) >= DSD_DEMOD_WORKBUF_LENGTH
                  && sizeof(demod_state::timing_buf) / sizeof(float) >= DSD_DEMOD_WORKBUF_LENGTH,
              "the channel LPF writes either work buffer");
static_assert(DSD_DEMOD_WORKBUF_LENGTH / 2 >= MAXIMUM_BUF_LENGTH / 2 + (DSD_CHANNEL_LPF_MAX_TAPS - 1) / 2,
              "a channel LPF work buffer holds a maximum block's outputs on a tap shrink");
static_assert(DSD_ANALOG_DEMOD_FM == 0, "a zeroed demod_state must mean the FM analog demodulator");
/* The Blackman tap count, (int)(74 x rate / (22 x 1200)) made odd, fits the even capacity while the quotient stays
   below it: true at DSD_DIGITAL_CHANNEL_MAX_RATE_HZ and false 1 Hz above (DSP_CHANNEL_FILTERS designs both). */
static_assert(DSD_CHANNEL_LPF_MAX_TAPS % 2 == 0
                  && (long long)DSD_ANALOG_CHANNEL_WINDOW_ATTENUATION_DB * DSD_DIGITAL_CHANNEL_MAX_RATE_HZ
                             / (22LL * DSD_ANALOG_CHANNEL_TRANSITION_HZ)
                         < DSD_CHANNEL_LPF_MAX_TAPS
                  && (long long)DSD_ANALOG_CHANNEL_WINDOW_ATTENUATION_DB * (DSD_DIGITAL_CHANNEL_MAX_RATE_HZ + 1)
                             / (22LL * DSD_ANALOG_CHANNEL_TRANSITION_HZ)
                         >= DSD_CHANNEL_LPF_MAX_TAPS,
              "DSD_DIGITAL_CHANNEL_MAX_RATE_HZ is the last rate whose digital channel design fits the plan array");
/* Protected channel edges: the highest frequency each profile's channel LPF is
 * designed to pass unattenuated. The cutoff constants below are these plus
 * design guard, and dsd_channel_lpf_protected_edge_hz() reports these — see its
 * doc comment for why P25 CQPSK reports 6250 while its cutoff is 7250. */
static const double kChannelEdgeWideHz = 8000.0;
static const double kChannelEdge6k25Hz = 3125.0;
static const double kChannelEdge12k5Hz = 6250.0;

static const double kChannelLpfWideCutoffHz = kChannelEdgeWideHz + kChannelLpfGuardHz;
static const double kChannelLpf6k25CutoffHz = kChannelEdge6k25Hz + kChannelLpfGuardHz;
static const double kChannelLpf12k5CutoffHz = kChannelEdge12k5Hz + kChannelLpfGuardHz;
static const double kChannelLpfProvoiceCutoffHz = kChannelEdge12k5Hz + kChannelLpfGuardHz;
static const double kChannelLpfP25C4fmCutoffHz = kChannelEdge12k5Hz + kChannelLpfGuardHz;
static const double kChannelLpfP25CqpskCutoffHz = 7250.0;
/* TETRA's 25 kHz channel: GNU Radio's window design with the transition centred on 12.5 kHz, so the passband ends at
 * 11.25 kHz and the stopband starts at 13.75 kHz. Its own transition, not the shared 1200 Hz one, and no clamp or
 * fallback: 49 / 97 / 193 taps at 36 / 72 / 144 kHz, all within DSD_CHANNEL_LPF_MAX_TAPS (test_dsp_channel_filters.cpp
 * designs each rate and pins those counts). */
static const double kChannelEdgeTetraHz = 11250.0;
static const double kChannelLpfTetraCutoffHz = 12500.0;
static const double kChannelLpfTetraTransitionHz = 2500.0;
/* Fixed fallback filters are 63 taps (designed for 24 kHz). Only used when
 * dynamic filter generation fails; prefer dynamically generated taps. */
static const int kChannelLpfFallbackTaps = 63;
static const float channel_lpf_wide[kChannelLpfFallbackTaps] = {
    0.0f,
    0.0f,
    -1.0f / 32768.0f,
    3.0f / 32768.0f,
    0.0f,
    -9.0f / 32768.0f,
    14.0f / 32768.0f,
    0.0f,
    -28.0f / 32768.0f,
    39.0f / 32768.0f,
    0.0f,
    -68.0f / 32768.0f,
    88.0f / 32768.0f,
    0.0f,
    -142.0f / 32768.0f,
    178.0f / 32768.0f,
    0.0f,
    -271.0f / 32768.0f,
    330.0f / 32768.0f,
    0.0f,
    -486.0f / 32768.0f,
    586.0f / 32768.0f,
    0.0f,
    -859.0f / 32768.0f,
    1047.0f / 32768.0f,
    0.0f,
    -1625.0f / 32768.0f,
    2111.0f / 32768.0f,
    0.0f,
    -4441.0f / 32768.0f,
    8995.0f / 32768.0f,
    21845.0f / 32768.0f,
    8995.0f / 32768.0f,
    -4441.0f / 32768.0f,
    0.0f,
    2111.0f / 32768.0f,
    -1625.0f / 32768.0f,
    0.0f,
    1047.0f / 32768.0f,
    -859.0f / 32768.0f,
    0.0f,
    586.0f / 32768.0f,
    -486.0f / 32768.0f,
    0.0f,
    330.0f / 32768.0f,
    -271.0f / 32768.0f,
    0.0f,
    178.0f / 32768.0f,
    -142.0f / 32768.0f,
    0.0f,
    88.0f / 32768.0f,
    -68.0f / 32768.0f,
    0.0f,
    39.0f / 32768.0f,
    -28.0f / 32768.0f,
    0.0f,
    14.0f / 32768.0f,
    -9.0f / 32768.0f,
    0.0f,
    3.0f / 32768.0f,
    -1.0f / 32768.0f,
    0.0f,
    0.0f,
};

double
dsd_channel_lpf_protected_edge_hz(int profile) {
    switch (profile) {
        case DSD_CH_LPF_PROFILE_6K25: return kChannelEdge6k25Hz;
        case DSD_CH_LPF_PROFILE_12K5:
        case DSD_CH_LPF_PROFILE_PROVOICE:
        case DSD_CH_LPF_PROFILE_P25_C4FM:
        case DSD_CH_LPF_PROFILE_P25_CQPSK: return kChannelEdge12k5Hz;
        case DSD_CH_LPF_PROFILE_TETRA: return kChannelEdgeTetraHz;
        default: return kChannelEdgeWideHz;
    }
}

/* Fixed digital-profile taps (fc≈5 kHz @ 24 kHz, 63 taps). Designed as
   Blackman-windowed sinc and normalized to unity DC gain. */
static const float channel_lpf_digital[kChannelLpfFallbackTaps] = {
    0.0f,
    0.0f,
    0.0f,
    -3.0f / 32768.0f,
    -4.0f / 32768.0f,
    5.0f / 32768.0f,
    15.0f / 32768.0f,
    0.0f,
    -31.0f / 32768.0f,
    -22.0f / 32768.0f,
    42.0f / 32768.0f,
    68.0f / 32768.0f,
    -26.0f / 32768.0f,
    -130.0f / 32768.0f,
    -43.0f / 32768.0f,
    178.0f / 32768.0f,
    180.0f / 32768.0f,
    -156.0f / 32768.0f,
    -368.0f / 32768.0f,
    0.0f,
    542.0f / 32768.0f,
    339.0f / 32768.0f,
    -579.0f / 32768.0f,
    -859.0f / 32768.0f,
    313.0f / 32768.0f,
    1492.0f / 32768.0f,
    486.0f / 32768.0f,
    -2111.0f / 32768.0f,
    -2367.0f / 32768.0f,
    2564.0f / 32768.0f,
    10033.0f / 32768.0f,
    13654.0f / 32768.0f,
    10033.0f / 32768.0f,
    2564.0f / 32768.0f,
    -2367.0f / 32768.0f,
    -2111.0f / 32768.0f,
    486.0f / 32768.0f,
    1492.0f / 32768.0f,
    313.0f / 32768.0f,
    -859.0f / 32768.0f,
    -579.0f / 32768.0f,
    339.0f / 32768.0f,
    542.0f / 32768.0f,
    0.0f,
    -368.0f / 32768.0f,
    -156.0f / 32768.0f,
    180.0f / 32768.0f,
    178.0f / 32768.0f,
    -43.0f / 32768.0f,
    -130.0f / 32768.0f,
    -26.0f / 32768.0f,
    68.0f / 32768.0f,
    42.0f / 32768.0f,
    -22.0f / 32768.0f,
    -31.0f / 32768.0f,
    0.0f,
    15.0f / 32768.0f,
    5.0f / 32768.0f,
    -4.0f / 32768.0f,
    -3.0f / 32768.0f,
    0.0f,
    0.0f,
    0.0f,
};

/* ---------------- Post-demod audio polyphase decimator (M > 1) -------------- */
/*
 * Lightweight 1/M polyphase decimator for audio. Designs a windowed-sinc
 * prototype (Q15) for the given M and streams with a circular history.
 * Keeps state in demod_state to persist across blocks.
 */
static inline int
audio_polydecim_requires_redesign(const struct demod_state* d, int M, int K) {
    return (!d->post_polydecim_taps || !d->post_polydecim_hist || d->post_polydecim_M != M || d->post_polydecim_K != K);
}

static void
audio_polydecim_release(struct demod_state* d) {
    if (!d) {
        return;
    }
    if (d->post_polydecim_taps) {
        dsd_neo_aligned_free(d->post_polydecim_taps);
        d->post_polydecim_taps = NULL;
    }
    if (d->post_polydecim_hist) {
        dsd_neo_aligned_free(d->post_polydecim_hist);
        d->post_polydecim_hist = NULL;
    }
}

#ifdef DSD_NEO_TEST_HOOKS
/* While set (dsd_demod_test_fail_post_polydecim_alloc()), the decimator's allocation fails. */
static int g_post_polydecim_test_fail_alloc = 0;

extern "C" void
dsd_demod_test_fail_post_polydecim_alloc(int fail) {
    g_post_polydecim_test_fail_alloc = fail ? 1 : 0;
}
#endif

static int
audio_polydecim_allocate(struct demod_state* d, int K) {
#ifdef DSD_NEO_TEST_HOOKS
    if (g_post_polydecim_test_fail_alloc) {
        return 0;
    }
#endif
    d->post_polydecim_taps = static_cast<float*>(dsd_neo_aligned_malloc((size_t)K * sizeof(float)));
    d->post_polydecim_hist = static_cast<float*>(dsd_neo_aligned_malloc((size_t)K * sizeof(float)));
    if (!d->post_polydecim_taps || !d->post_polydecim_hist) {
        audio_polydecim_release(d);
        return 0;
    }
    DSD_MEMSET(d->post_polydecim_hist, 0, (size_t)K * sizeof(float));
    d->post_polydecim_hist_head = 0;
    d->post_polydecim_phase = 0;
    return 1;
}

static void
audio_polydecim_design_taps(float* taps, int K, int M) {
    const double fc = 0.45 / (double)M;
    const int mid = (K - 1) / 2;
    double gain = 0.0;
    for (int n = 0; n < K; n++) {
        const int m = n - mid;
        const double w = 0.54 - 0.46 * cos(2.0 * 3.14159265358979323846 * (double)n / (double)(K - 1));
        const double h = 2.0 * fc * dsd_neo_sinc(2.0 * fc * (double)m);
        gain += h * w;
    }
    if (gain == 0.0) {
        gain = 1.0;
    }
    for (int n = 0; n < K; n++) {
        const int m = n - mid;
        const double w = 0.54 - 0.46 * cos(2.0 * 3.14159265358979323846 * (double)n / (double)(K - 1));
        const double h = 2.0 * fc * dsd_neo_sinc(2.0 * fc * (double)m);
        taps[n] = (float)((h * w) / gain);
    }
}

static inline int
audio_polydecim_passthrough(const float* in, int in_len, float* out) {
    if (in && out && in_len > 0 && in != out) {
        DSD_MEMCPY(out, in, (size_t)in_len * sizeof(float));
    }
    return in_len;
}

static inline float
audio_polydecim_dot_latest(const float* hist, const float* taps, int K, int head) {
    int idx = head - 1;
    if (idx < 0) {
        idx += K;
    }
    float acc = 0.0f;
    for (int k = 0; k < K; k++) {
        acc += hist[idx] * taps[k];
        idx--;
        if (idx < 0) {
            idx += K;
        }
    }
    return acc;
}

static void
audio_polydecim_ensure(struct demod_state* d, int M) {
    if (!d) {
        return;
    }
    if (M <= 1) {
        d->post_polydecim_enabled = 0;
        return;
    }
    const int K = 16; /* taps */
    if (!audio_polydecim_requires_redesign(d, M, K)) {
        d->post_polydecim_enabled = 1;
        return;
    }
    audio_polydecim_release(d);
    if (!audio_polydecim_allocate(d, K)) {
        d->post_polydecim_enabled = 0;
        return;
    }
    /* Design windowed-sinc low-pass: fc ≈ 0.45 / M (normalized), Hamming window. */
    audio_polydecim_design_taps(d->post_polydecim_taps, K, M);
    d->post_polydecim_M = M;
    d->post_polydecim_K = K;
    d->post_polydecim_enabled = 1;
}

static int
audio_polydecim_process(struct demod_state* d, const float* in, int in_len, float* out) {
    if (!d || !d->post_polydecim_enabled || !d->post_polydecim_taps || !d->post_polydecim_hist || in_len <= 0) {
        return audio_polydecim_passthrough(in, in_len, out);
    }
    const int K = d->post_polydecim_K;
    const int M = d->post_polydecim_M;
    int head = d->post_polydecim_hist_head;
    int phase = d->post_polydecim_phase;
    const float* taps = d->post_polydecim_taps;
    int out_len = 0;
    for (int n = 0; n < in_len; n++) {
        /* push */
        d->post_polydecim_hist[head] = in[n];
        if (++head == K) {
            head = 0;
        }
        /* phase accum */
        if (++phase < M) {
            continue;
        }
        phase -= M;
        out[out_len++] = audio_polydecim_dot_latest(d->post_polydecim_hist, taps, K, head);
    }
    d->post_polydecim_hist_head = head;
    d->post_polydecim_phase = phase;
    return out_len;
}

/* The post-demod decimator starts over on either path: the polyphase history and phase, and the fallback's one-pole and
   part-filled group, so the next output comes with the M-th sample from here and holds nothing from before. */
static void
post_decim_reset_state(struct demod_state* d) {
    if (d->post_polydecim_hist && d->post_polydecim_K > 0) {
        DSD_MEMSET(d->post_polydecim_hist, 0, (size_t)d->post_polydecim_K * sizeof(float));
    }
    d->post_polydecim_hist_head = 0;
    d->post_polydecim_phase = 0;
    d->post_fallback_lp_y = 0.0f;
    d->post_fallback_lp_valid = 0;
    d->post_fallback_box_acc = 0.0f;
    d->post_fallback_box_phase = 0;
    DSD_MEMSET(d->post_flag_hist, DSD_SQUELCH_FLAG_CLOSED, sizeof(d->post_flag_hist));
    d->post_flag_head = 0;
    d->post_fallback_mid_flag = DSD_SQUELCH_FLAG_CLOSED;
}

/* ---------------- Fixed channel LPF (complex, no decimation) ----------------- */

int
dsd_channel_lpf_design_analog(int rate_hz, int width_hz, float* taps_out, int max_taps) {
    if (!taps_out || max_taps <= 0 || !dsd_analog_width_realizable(width_hz, rate_hz)) {
        return -1;
    }
    if (max_taps > DSD_ANALOG_CHANNEL_MAX_TAPS) {
        max_taps = DSD_ANALOG_CHANNEL_MAX_TAPS;
    }
    const double cutoff_hz = (double)width_hz * 0.5 + kChannelLpfGuardHz;
    return dsd_firdes_low_pass(1.0, (double)rate_hz, cutoff_hz, kChannelLpfTransitionHz, DSD_WIN_BLACKMAN, taps_out,
                               max_taps);
}

/* The cutoff the profile design uses: at least 100 Hz, and held to 0.9 x Nyquist. */
static double
channel_lpf_profile_cutoff_hz(double sample_rate, double cutoff_hz) {
    const double nyquist = sample_rate * 0.5;
    const double max_cutoff = nyquist * 0.90;
    double cutoff = cutoff_hz;
    if (cutoff < 100.0) {
        cutoff = 100.0;
    }
    if (cutoff > max_cutoff) {
        cutoff = max_cutoff;
    }
    return cutoff;
}

static int
channel_lpf_design_low_pass(double sample_rate, double cutoff_hz, float* taps_out, int max_taps) {
    if (sample_rate <= 0.0 || !taps_out || max_taps <= 0) {
        return -1;
    }

    return dsd_firdes_low_pass(1.0, sample_rate, channel_lpf_profile_cutoff_hz(sample_rate, cutoff_hz),
                               kChannelLpfTransitionHz, DSD_WIN_BLACKMAN, taps_out, max_taps);
}

static const float*
channel_lpf_fallback_taps(int profile, int* taps_len) {
    if (!taps_len) {
        return channel_lpf_wide;
    }
    switch (profile) {
        case DSD_CH_LPF_PROFILE_6K25:
        case DSD_CH_LPF_PROFILE_12K5: *taps_len = kChannelLpfFallbackTaps; return channel_lpf_digital;
        case DSD_CH_LPF_PROFILE_PROVOICE:
        case DSD_CH_LPF_PROFILE_P25_C4FM:
        case DSD_CH_LPF_PROFILE_P25_CQPSK:
        case DSD_CH_LPF_PROFILE_TETRA: /* inactive TETRA chain: the legacy WIDE plan */
        case DSD_CH_LPF_PROFILE_WIDE:
        default: *taps_len = kChannelLpfFallbackTaps; return channel_lpf_wide;
    }
}

static double
channel_lpf_cutoff_for_profile(int profile) {
    switch (profile) {
        case DSD_CH_LPF_PROFILE_6K25: return kChannelLpf6k25CutoffHz;
        case DSD_CH_LPF_PROFILE_12K5: return kChannelLpf12k5CutoffHz;
        case DSD_CH_LPF_PROFILE_PROVOICE: return kChannelLpfProvoiceCutoffHz;
        case DSD_CH_LPF_PROFILE_P25_C4FM: return kChannelLpfP25C4fmCutoffHz;
        case DSD_CH_LPF_PROFILE_P25_CQPSK: return kChannelLpfP25CqpskCutoffHz;
        case DSD_CH_LPF_PROFILE_TETRA: /* inactive TETRA chain: the legacy WIDE plan */
        case DSD_CH_LPF_PROFILE_WIDE:
        default: return kChannelLpfWideCutoffHz;
    }
}

int
dsd_tetra_channel_design(int rate_hz, float* taps_out, int max_taps) {
    if (rate_hz <= 0 || !taps_out || max_taps <= 0) {
        return -1;
    }
    const double rate = (double)rate_hz;
    /* The whole transition, up to the stopband edge, must sit below Nyquist. */
    if (kChannelLpfTetraCutoffHz + kChannelLpfTetraTransitionHz * 0.5 >= rate * 0.5) {
        return -1;
    }
    const int cap = max_taps < DSD_CHANNEL_LPF_MAX_TAPS ? max_taps : DSD_CHANNEL_LPF_MAX_TAPS;
    return dsd_firdes_low_pass(1.0, rate, kChannelLpfTetraCutoffHz, kChannelLpfTetraTransitionHz, DSD_WIN_BLACKMAN,
                               taps_out, cap);
}

/* Profile design for the digital and legacy paths: within the plan array's DSD_CHANNEL_LPF_MAX_TAPS, so every profile
 * designs up to DSD_DIGITAL_CHANNEL_MAX_RATE_HZ, with the 63-tap fallback only above it. The TETRA profile designs its
 * own channel, with no fallback, while the TETRA channel filter runs (dsd_demod_tetra_channel_runs(): the TETRA chain,
 * or an uplink session); otherwise it runs the WIDE design. */
static int
channel_lpf_design_profile_plan(struct demod_state* d, int profile, int rate_out) {
    if (profile == DSD_CH_LPF_PROFILE_TETRA) {
        if (dsd_demod_tetra_channel_runs(d)) {
            const int tetra_len =
                dsd_tetra_channel_design(rate_out, d->channel_lpf_plan_taps, DSD_CHANNEL_LPF_MAX_TAPS);
            return tetra_len > 0 ? tetra_len : 0;
        }
        profile = DSD_CH_LPF_PROFILE_WIDE;
    }
    int taps_len = 0;
    if (rate_out > 0) {
        taps_len = channel_lpf_design_low_pass((double)rate_out, channel_lpf_cutoff_for_profile(profile),
                                               d->channel_lpf_plan_taps, DSD_CHANNEL_LPF_MAX_TAPS);
    }
    if (taps_len <= 0) {
        int fallback_len = 0;
        const float* fallback = channel_lpf_fallback_taps(profile, &fallback_len);
        DSD_MEMCPY(d->channel_lpf_plan_taps, fallback, (size_t)fallback_len * sizeof(float));
        taps_len = fallback_len;
    }
    return taps_len;
}

/* The 63-tap WIDE fallback prototype is a Blackman low-pass cut at a third of the rate it runs at (8 kHz at the 24 kHz
 * it was designed for). Being a fixed set of taps, its whole response, transition included, scales with that rate. */
static const double kChannelLpfWideFallbackCutoffPerRate = 1.0 / 3.0;

int
dsd_channel_lpf_legacy_wide_width_hz(int rate_hz) {
    if (rate_hz <= 0) {
        return 0;
    }
    const double rate = (double)rate_hz;
    double cutoff_hz = 0.0;
    double transition_hz = 0.0;
    if (dsd_firdes_compute_ntaps(rate, kChannelLpfTransitionHz, DSD_WIN_BLACKMAN) <= DSD_CHANNEL_LPF_MAX_TAPS) {
        /* channel_lpf_design_profile_plan() designs WIDE within the plan array's capacity. */
        cutoff_hz = channel_lpf_profile_cutoff_hz(rate, kChannelLpfWideCutoffHz);
        transition_hz = kChannelLpfTransitionHz;
    } else {
        /* ... and runs the fallback prototype where that design does not fit. */
        cutoff_hz = rate * kChannelLpfWideFallbackCutoffPerRate;
        transition_hz = dsd_window_max_attenuation(DSD_WIN_BLACKMAN) * rate / (22.0 * (double)kChannelLpfFallbackTaps);
    }
    /* The protected passband ends where the transition starts, half a transition below the cutoff. */
    const double width_hz = 2.0 * (cutoff_hz - transition_hz * 0.5);
    return width_hz > 0.0 ? (int)lround(width_hz) : 0;
}

/* The channel FIR starts over: no history, no pending outputs, so its next output is centred on its next input. The
   TETRA chain's transfer sub-blocks count from here (demod_state::tetra_sub_pos). */
static void
channel_lpf_reset_state(struct demod_state* d) {
    DSD_MEMSET(d->channel_lpf_hist_i, 0, sizeof(d->channel_lpf_hist_i));
    DSD_MEMSET(d->channel_lpf_hist_q, 0, sizeof(d->channel_lpf_hist_q));
    d->channel_lpf_pending = 0;
    d->tetra_sub_pos = 0;
}

/* The TETRA matched filter starts over: no history, no pending outputs. Its taps stay; a new sps redesigns them. */
static void
tetra_rrc_reset_state(struct demod_state* d) {
    DSD_MEMSET(d->tetra_rrc_hist_i, 0, sizeof(d->tetra_rrc_hist_i));
    DSD_MEMSET(d->tetra_rrc_hist_q, 0, sizeof(d->tetra_rrc_hist_q));
    d->tetra_rrc_pending = 0;
}

/* The half-band cascade starts over: no history and nothing pending in any stage, so each stage's next output is centred
   on its next input sample. */
static void
halfband_reset_state(struct demod_state* d) {
    for (int st = 0; st < 10; st++) {
        DSD_MEMSET(d->hb_hist_i[st], 0, sizeof(d->hb_hist_i[st]));
        DSD_MEMSET(d->hb_hist_q[st], 0, sizeof(d->hb_hist_q[st]));
    }
    DSD_MEMSET(d->hb_pending, 0, sizeof(d->hb_pending));
}

void
dsd_demod_reset_filter_state(struct demod_state* d) {
    if (!d) {
        return;
    }
    halfband_reset_state(d);
    /* The live step filters the cascade's own stream, so it starts over where the cascade does. */
    dsd_live_iq_step_clear(&d->live_iq_step);
    channel_lpf_reset_state(d);
    tetra_rrc_reset_state(d);
    if (d->tetra_chain) {
        /* On the TETRA chain the AGC average starts over with the channel filter (the AGC runs on its output). Other
           chains keep it, as they always have. */
        d->cqpsk_agc_avg = 1.0f;
    }
    post_decim_reset_state(d);
    /* The auto squelch's next block takes its context afresh: at the same context it keeps the floor, closes the gate
       and starts its windows (and the coherence history) over, so none spans the reset; at another it moves the floor.
       The noise squelch's next block starts it over. */
    d->squelch_auto_ran = 0;
    d->squelch_noise_ran = 0;
}

void
dsd_demod_squelch_note_retune(struct demod_state* d) {
    if (d) {
        d->squelch_new_stream = 0;
    }
}

/* The analog width the channel plan is designed for, or 0 for the profile design. Gated on the analog family's monitor
   output on its WIDE channel (dsd_demod_analog_monitor_active()), not on the profile alone: WIDE is also the digital
   fallback profile, and the M17 encoder shares the analog front end without being part of that family. CQPSK toggled
   on under -fA, or a typed digital scan row's symbol profile, keeps its own profile filter. */
static int
channel_lpf_plan_width_hz(const struct demod_state* d) {
    return (dsd_demod_analog_monitor_active(d) && d->channel_lpf_width_hz > 0) ? d->channel_lpf_width_hz : 0;
}

/* Whether the TETRA channel filter runs keys only the TETRA profile's plan: no other profile's design depends on it. */
static int
channel_lpf_plan_tetra(const struct demod_state* d, int profile, int width_hz) {
    return (width_hz == 0 && profile == DSD_CH_LPF_PROFILE_TETRA && dsd_demod_tetra_channel_runs(d)) ? 1 : 0;
}

/* Whether the cached plan is the one for this key. A profile plan that made no taps is never current, so an
   unrealizable design is tried again every block. Not reachable for the TETRA key: dsd_demod_tetra_channel_runs() and
   the chain's predicate admit a rate only where the TETRA design makes taps (memoized by rate,
   tetra_design_memo_refresh()). */
static int
channel_lpf_plan_current(const struct demod_state* d, int rate_out, int profile, int width_hz, int tetra) {
    const int planned = d->channel_lpf_plan_taps_len > 0 || d->channel_lpf_plan_width_hz > 0;
    return planned && d->channel_lpf_plan_rate_out == rate_out && d->channel_lpf_plan_profile == profile
           && d->channel_lpf_plan_width_hz == width_hz && d->channel_lpf_plan_tetra == tetra;
}

/**
 * @brief Ensure channel LPF taps are generated for this demodulator state.
 *
 * Uses dsd_firdes_low_pass() which is a direct port of GNU Radio's firdes::low_pass().
 * Keeps absolute cutoffs in Hz constant across sample rates and avoids global
 * per-block profile dispatch. The plan is cached by (complex_rate, profile, width, TETRA chain): the analog
 * family's width-driven design when it has a width, the profile design otherwise (for the TETRA profile, the TETRA
 * design while the TETRA chain runs and the WIDE design while it does not).
 *
 * A plan for another complex_rate than the previous one starts the channel over, since its history holds samples at the
 * old rate. A width or profile change at the same rate keeps the history and pending outputs: the streaming FIR
 * reconciles a new tap count through pending.
 */
static void
channel_lpf_ensure_plan(struct demod_state* d) {
    if (!d) {
        return;
    }
    const int profile = d->channel_lpf_profile;
    const int complex_rate_hz = d->complex_rate;
    const int width_hz = channel_lpf_plan_width_hz(d);
    const int tetra = channel_lpf_plan_tetra(d, profile, width_hz);
    if (channel_lpf_plan_current(d, complex_rate_hz, profile, width_hz, tetra)) {
        return;
    }

    if (d->channel_lpf_plan_rate_out > 0 && d->channel_lpf_plan_rate_out != complex_rate_hz) {
        channel_lpf_reset_state(d);
    }

    int taps_len = 0;
    if (width_hz > 0) {
        taps_len = dsd_channel_lpf_design_analog(complex_rate_hz, width_hz, d->channel_lpf_plan_taps,
                                                 DSD_CHANNEL_LPF_MAX_TAPS);
        if (taps_len < 0) {
            taps_len = 0; /* no clamp and no fallback: the block passes unfiltered */
        }
    } else {
        taps_len = channel_lpf_design_profile_plan(d, profile, complex_rate_hz);
    }
    d->channel_lpf_plan_rate_out = complex_rate_hz;
    d->channel_lpf_plan_profile = profile;
    d->channel_lpf_plan_width_hz = width_hz;
    d->channel_lpf_plan_tetra = tetra;
    d->channel_lpf_plan_taps_len = taps_len;
}

/* A block the channel filter does not run on (the filter off, or no plan for the width) passes unfiltered and breaks
   the stream the filter was on: what it held back is dropped and its next block starts over. pending is above 0
   exactly when the filter took samples since its last reset, so only the first such block clears. */
static void
channel_lpf_bypass(struct demod_state* d) {
    if (d->channel_lpf_pending != 0) {
        channel_lpf_reset_state(d);
    }
}

/*
 * The channel FIR, streaming: a block makes the outputs whose look-ahead it completes, max(0, pending + N - c), each
 * centred on its own input sample, so the output does not depend on where the blocks are cut. The first c samples
 * after a reset make no output yet (about 1.4 ms at 48 kHz with 135 taps), and a block can make none at all.
 */
static void
channel_lpf_apply(struct demod_state* d) {
    if (!d) {
        return;
    }
    if (!d->channel_lpf_enable) {
        channel_lpf_bypass(d);
        return;
    }

    channel_lpf_ensure_plan(d);
    const float* taps = d->channel_lpf_plan_taps;
    const int taps_len = d->channel_lpf_plan_taps_len;
    if (taps_len < 3 || !d->lowpassed || d->lp_len < 0) {
        channel_lpf_bypass(d);
        return;
    }

    const int N = d->lp_len >> 1; /* complex samples */
    const float* in = assume_aligned_ptr(d->lowpassed, DSD_NEO_ALIGN);
    float* out = (d->lowpassed == d->hb_workbuf) ? d->timing_buf : d->hb_workbuf;
    float* hi = assume_aligned_ptr(d->channel_lpf_hist_i, DSD_NEO_ALIGN);
    float* hq = assume_aligned_ptr(d->channel_lpf_hist_q, DSD_NEO_ALIGN);
    const int out_cap = DSD_DEMOD_WORKBUF_LENGTH / 2;

    /* Use SIMD-dispatched complex symmetric FIR */
    const int made = simd_fir_complex_apply(in, N, out, out_cap, hi, hq, DSD_CHANNEL_LPF_HIST_LEN,
                                            &d->channel_lpf_pending, taps, taps_len);
    if (made < 0) {
        /* Not reachable: a plan has odd taps within the capacity, pending stays within the history (the static
           asserts above), and a block fits the work buffer. Should it happen, the block passes unfiltered and the
           filter starts over. */
        channel_lpf_reset_state(d);
        return;
    }

    d->lowpassed = out;
    d->lp_len = made << 1;
}

#if defined(_MSC_VER) && !defined(__clang__)
/* MSVC: the same written order under /fp:fast (see the Clang pragma below). */
#pragma float_control(precise, on, push)
#endif
/*
 * The mean of each step consecutive samples, in place: output k overwrites sample k, which the loop has read by then.
 * *acc and *phase hold the group a call leaves part-filled (its sum and its sample count, 0..step-1), and the next call
 * completes it, so the output does not depend on where the blocks are cut. A group sums from 0 in sample order, as a
 * whole block would. Returns the outputs made.
 */
static int
boxcar_decimate_stream(float* signal, int len, int step, float* acc, int* phase) {
#if defined(__clang__)
    /* Each group's sum must round the same however the input is split into blocks. Under fast-math Clang reassociates
       the running sum across unrolled iterations, which groups the samples by where a block starts. Only the
       allocation-failure fallback decimator runs this, so keeping the written order costs nothing. */
#pragma clang fp reassociate(off)
#endif
    float sum = *acc;
    int count = *phase;
    int out_len = 0;
    for (int i = 0; i < len; i++) {
        sum += signal[i];
        if (++count < step) {
            continue;
        }
        signal[out_len++] = sum / (float)step;
        sum = 0.0f;
        count = 0;
    }
    *acc = sum;
    *phase = count;
    return out_len;
}
#if defined(_MSC_VER) && !defined(__clang__)
#pragma float_control(pop)
#endif

/**
 * @brief Boxcar low-pass and decimate by step (no wraparound).
 *
 * Length must be a multiple of step.
 *
 * @param signal2 In/out buffer of samples.
 * @param len     Length of input buffer.
 * @param step    Decimation factor.
 * @return New length after decimation.
 */
int
low_pass_simple(float* signal2, int len, int step) {
    if (step <= 0) {
        return len;
    }
    if (len <= 0) {
        return len / step;
    }
    /* One block on its own: a trailing part-filled group is dropped. */
    float acc = 0.0f;
    int phase = 0;
    const int out_len = boxcar_decimate_stream(signal2, len, step, &acc, &phase);
    /* Duplicate the final sample to provide one-sample lookahead for callers
	   that expect at least one extra element. Only do this when there is
	   capacity (i.e., out_len < len) to avoid writing past the end. */
    if (out_len > 0 && out_len < len) {
        signal2[out_len] = signal2[out_len - 1];
    }
    return out_len;
}

/**
 * @brief Simple square window FIR on real samples with decimation to rate_out2.
 *
 * @param s Demodulator state (uses result buffer and decimation state).
 */
void
low_pass_real(struct demod_state* s) {
    int i = 0, i2 = 0;
    float* r = assume_aligned_ptr(s->result, DSD_NEO_ALIGN);
    int fast = (int)s->rate_in;
    int slow = s->rate_out2;
    int decim = (slow != 0) ? (fast / slow) : 1;
    if (decim < 1) {
        decim = 1;
    }
    float recip = 1.0f / (float)decim;
    /* The auto squelch's flags: an output takes its last input's (every stream sets rate_out2 to rate_in, where this
       stage passes each sample through). */
    uint8_t* flags = s->result_flags_active ? s->result_flags : NULL;
    while (i < s->result_len) {
        s->now_lpr += r[i];
        const uint8_t flag = flags ? flags[i] : 0U;
        i++;
        s->prev_lpr_index += slow;
        if (s->prev_lpr_index < fast) {
            continue;
        }
        if (flags) {
            flags[i2] = flag;
        }
        r[i2] = s->now_lpr * recip;
        s->prev_lpr_index -= fast;
        s->now_lpr = 0.0f;
        i2 += 1;
    }
    s->result_len = i2;
}

/**
 * @brief Perform FM discrimination on interleaved low-passed I/Q to produce audio PCM.
 *
 * @param fm Demodulator state (uses lowpassed as input, writes to result).
 */
void
dsd_fm_demod(struct demod_state* fm) {
    const int pairs = fm->lp_len >> 1; /* complex samples */
    if (pairs <= 0) {
        fm->result_len = 0;
        return;
    }

    const float* iq = assume_aligned_ptr(fm->lowpassed, DSD_NEO_ALIGN);
    float* out = assume_aligned_ptr(fm->result, DSD_NEO_ALIGN);

    float prev_r = fm->pre_r;
    float prev_j = fm->pre_j;
    /* Seed history on first use so the first phase delta is well-defined.
       Uses an explicit validity flag rather than a (prev==0) heuristic, which
       would false-seed when a legitimately-zero sample happened to arrive as
       the first sample of a new stream. */
    if (!fm->fm_demod_history_valid) {
        prev_r = iq[0];
        prev_j = iq[1];
        fm->fm_demod_history_valid = 1;
    }

    for (int n = 0; n < pairs; n++) {
        float cr = iq[(size_t)(n << 1) + 0];
        float cj = iq[(size_t)(n << 1) + 1];
        /* z_n * conj(z_{n-1}) => phase delta; amplitude cancels inside atan2 */
        float re = cr * prev_r + cj * prev_j;
        float im = cj * prev_r - cr * prev_j;
        float angle = phase_delta_small_angle_or_atan2(im, re);
        out[n] = angle;
        prev_r = cr;
        prev_j = cj;
    }

    fm->pre_r = prev_r;
    fm->pre_j = prev_j;
    fm->result_len = pairs;
}

/* AM envelope detector (issue #524): output = kAmOutputGain x clamp(|z| / C - 1, +/-kAmEnvelopeClamp). The gain puts
   100% modulation at 0.25, where FM monitor audio sits at about 6 kHz deviation once the 1/pi output scale (live and
   I/Q replay) turns discriminator radians into audio, so the downstream voice filters and AGC see the level they see
   for FM. Below kAmCarrierFloor there is no carrier to normalise by. */
static const float kAmOutputGain = 0.25f;
static const float kAmEnvelopeClamp = 2.0f;
static const float kAmCarrierFloor = 1e-9f;

/* The rate the AM detector runs at: the complex rate, ahead of any post-demod decimator. */
static int
am_detector_rate_hz(const struct demod_state* d) {
    return d->complex_rate > 0 ? d->complex_rate : 48000;
}

/* One-pole coefficient for the DSD_AM_CARRIER_TAU_MS carrier estimate at the rate the detector runs. */
static float
am_carrier_alpha(const struct demod_state* d) {
    const double tau_s = (double)DSD_AM_CARRIER_TAU_MS / 1000.0;
    return (float)(1.0 - exp(-1.0 / ((double)am_detector_rate_hz(d) * tau_s)));
}

/* Count a squelched block into the closed run, saturating. */
static void
am_note_squelched_block(struct demod_state* d, int pairs) {
    const int room = INT_MAX - d->am_squelched_samples;
    d->am_squelched_samples = pairs < room ? d->am_squelched_samples + pairs : INT_MAX;
}

/* Whether the squelch has been closed long enough (DSD_AM_CARRIER_HOLD_MS) for the audio it lets through now to be
   another transmission, whose carrier the estimate must start over on. */
static int
am_squelch_ended_transmission(const struct demod_state* d) {
    const int hold_ms = DSD_AM_CARRIER_HOLD_MS;
    const long long hold_samples = (long long)am_detector_rate_hz(d) * hold_ms / 1000;
    return (long long)d->am_squelched_samples > hold_samples ? 1 : 0;
}

static float
am_block_mean_magnitude(const float* iq, int pairs) {
    double sum = 0.0;
    for (int n = 0; n < pairs; n++) {
        const double i = (double)iq[(size_t)(n << 1) + 0];
        const double q = (double)iq[(size_t)(n << 1) + 1];
        sum += sqrt(i * i + q * q);
    }
    return pairs > 0 ? (float)(sum / (double)pairs) : 0.0f;
}

/* The mean magnitude of the open run of samples starting at @p first (up to the next closed one): the carrier a
   transmission the auto squelch has just opened on starts from. */
static float
am_open_run_mean_magnitude(const float* iq, const uint8_t* flags, int first, int pairs) {
    double sum = 0.0;
    int count = 0;
    for (int n = first; n < pairs && (flags[n] & DSD_SQUELCH_FLAG_CLOSED) == 0U; n++) {
        const double i = (double)iq[(size_t)(n << 1) + 0];
        const double q = (double)iq[(size_t)(n << 1) + 1];
        sum += sqrt(i * i + q * q);
        count++;
    }
    return count > 0 ? (float)(sum / (double)count) : 0.0f;
}

/* An estimate this far (3 dB) from what the channel carries on reopening is not that carrier's: the gate closes a
   sub-window after the carrier leaves, and the estimate follows the noise until it does. */
static const float kAmReseedRatio = 1.41421356f;

/* The AM detector under the auto squelch, which gates per sample (result_flags): a closed sample is silence and leaves
   the carrier estimate where it was, as a squelched block does under the level squelch, and counts into the closed
   run. The first open sample after a run past the hold, or after any closed run when the estimate is 3 dB off the open
   run's mean magnitude, starts the estimate afresh from that open run. */
static void
am_demod_flagged(struct demod_state* fm, int pairs) {
    const float* iq = assume_aligned_ptr(fm->lowpassed, DSD_NEO_ALIGN);
    float* out = assume_aligned_ptr(fm->result, DSD_NEO_ALIGN);
    const uint8_t* flags = fm->result_flags;
    float carrier = fm->am_carrier;
    const float alpha = am_carrier_alpha(fm);
    for (int n = 0; n < pairs; n++) {
        if ((flags[n] & DSD_SQUELCH_FLAG_CLOSED) != 0U) {
            out[n] = 0.0f;
            am_note_squelched_block(fm, 1);
            continue;
        }
        if (fm->am_squelched_samples > 0) {
            const float run = am_open_run_mean_magnitude(iq, flags, n, pairs);
            if (am_squelch_ended_transmission(fm) || carrier > run * kAmReseedRatio || run > carrier * kAmReseedRatio) {
                carrier = run;
            }
            fm->am_squelched_samples = 0;
        }
        if (!(carrier >= kAmCarrierFloor)) {
            carrier = am_open_run_mean_magnitude(iq, flags, n, pairs);
        }
        const float i = iq[(size_t)(n << 1) + 0];
        const float q = iq[(size_t)(n << 1) + 1];
        const float a = sqrtf(i * i + q * q);
        out[n] = carrier >= kAmCarrierFloor
                     ? kAmOutputGain * clamp_float((a / carrier) - 1.0f, -kAmEnvelopeClamp, kAmEnvelopeClamp)
                     : 0.0f;
        carrier += alpha * (a - carrier);
    }
    fm->am_carrier = carrier;
}

/**
 * @brief AM envelope detector on interleaved low-passed I/Q (issue #524).
 *
 * @param fm Demodulator state (uses lowpassed as input, writes to result, updates am_carrier).
 */
void
dsd_am_demod(struct demod_state* fm) {
    const int pairs = fm->lp_len >> 1;
    if (pairs <= 0) {
        fm->result_len = 0;
        return;
    }
    float* out = assume_aligned_ptr(fm->result, DSD_NEO_ALIGN);
    fm->result_len = pairs;
    if (fm->result_flags_active) {
        am_demod_flagged(fm, pairs);
        return;
    }
    if (fm->channel_squelched) {
        /* The squelch zeroed the block. A zero envelope would read as -0.25 under the held carrier estimate; the block
           is silence instead, and the estimate stays for the audio the squelch lets through next, unless the squelch
           stays closed past the hold. */
        for (int n = 0; n < pairs; n++) {
            out[n] = 0.0f;
        }
        am_note_squelched_block(fm, pairs);
        return;
    }
    const float* iq = assume_aligned_ptr(fm->lowpassed, DSD_NEO_ALIGN);
    float carrier = fm->am_carrier;
    if (am_squelch_ended_transmission(fm)) {
        /* The squelch was closed long enough to end the transmission: whatever opened it is measured afresh, not
           divided by the last station's carrier. */
        carrier = 0.0f;
    }
    fm->am_squelched_samples = 0;
    if (!(carrier >= kAmCarrierFloor)) {
        /* Reset (or no carrier yet): start from this block's own level rather than fading in from nothing. */
        carrier = am_block_mean_magnitude(iq, pairs);
    }
    const float alpha = am_carrier_alpha(fm);
    for (int n = 0; n < pairs; n++) {
        const float i = iq[(size_t)(n << 1) + 0];
        const float q = iq[(size_t)(n << 1) + 1];
        const float a = sqrtf(i * i + q * q);
        if (carrier >= kAmCarrierFloor) {
            out[n] = kAmOutputGain * clamp_float((a / carrier) - 1.0f, -kAmEnvelopeClamp, kAmEnvelopeClamp);
        } else {
            out[n] = 0.0f;
        }
        carrier += alpha * (a - carrier);
    }
    fm->am_carrier = carrier;
}

int
dsd_demod_am_active(const struct demod_state* d) {
    return (d && d->mode_demod == &dsd_am_demod && dsd_demod_analog_monitor_active(d)) ? 1 : 0;
}

int
dsd_demod_iq_dc_block_active(const struct demod_state* d) {
    return (d && d->iq_dc_block_enable && !dsd_demod_am_active(d)) ? 1 : 0;
}

int
dsd_demod_iq_balance_active(const struct demod_state* d) {
    return (d && d->iqbal_enable && !d->cqpsk_enable && !dsd_demod_am_active(d)) ? 1 : 0;
}

/**
 * @brief Pass-through demodulator: copies low-passed samples to output unchanged.
 *
 * @param fm Demodulator state (copies lowpassed to result).
 */
void
raw_demod(struct demod_state* fm) {
    /* The channel FIR can make up to 143 complex samples more than a maximum block on a tap shrink (its work buffers
       hold them); result holds MAXIMUM_BUF_LENGTH floats. */
    const int capacity = (int)(sizeof(fm->result) / sizeof(fm->result[0]));
    const int n = fm->lp_len < capacity ? fm->lp_len : capacity;
    int i;
    for (i = 0; i < n; i++) {
        fm->result[i] = fm->lowpassed[i];
    }
    fm->result_len = n;
}

/**
 * @brief Differential phasor (OP25-style) applied before the Costas loop.
 *
 * Implements GNU Radio's `digital.diff_phasor_cc`: y[n] = x[n] * conj(x[n-1]).
 * Maintains the previous raw complex sample across blocks via
 * cqpsk_diff_prev_r/j. Treats inputs as Q15 to keep output on the same scale
 * as the incoming complex stream.
 *
 * @param d Demodulator state (in-place transform of interleaved I/Q in lowpassed).
 */
static void
cqpsk_diff_phasor(struct demod_state* d) {
    if (!d || !d->lowpassed || d->lp_len < 2) {
        return;
    }
    const int pairs = d->lp_len >> 1;
    float* iq = assume_aligned_ptr(d->lowpassed, DSD_NEO_ALIGN);
    float prev_r = d->cqpsk_diff_prev_r;
    float prev_j = d->cqpsk_diff_prev_j;

    for (int n = 0; n < pairs; n++) {
        float cr = iq[(size_t)(n << 1) + 0];
        float cj = iq[(size_t)(n << 1) + 1];

        float out_r = cr * prev_r + cj * prev_j;
        float out_j = cj * prev_r - cr * prev_j;

        iq[(size_t)(n << 1) + 0] = out_r;
        iq[(size_t)(n << 1) + 1] = out_j;

        prev_r = cr;
        prev_j = cj;
    }

    d->cqpsk_diff_prev_r = prev_r;
    d->cqpsk_diff_prev_j = prev_j;
}

/**
 * @brief QPSK helper demodulator: copy I channel from interleaved complex baseband.
 *
 * Assumes fm->lowpassed holds interleaved I/Q samples that have already passed
 * through CQPSK processing (front-end filtering, OP25 Gardner timing, Costas).
 * Produces a single real stream (I only) for the symbol sampler path.
 */
/**
 * @brief Phase extractor for CQPSK differential phasors (OP25-compatible).
 *
 * Expects fm->lowpassed to hold symbol-rate CQPSK samples after:
 *   op25_gardner_cc -> op25_diff_phasor_cc -> op25_costas_loop_cc
 * (differenced and carrier-corrected). Converts each complex phasor to a
 * scaled float symbol value:
 *   theta_n = arg(z_n) * (4/pi)
 *
 * The 4/pi scaling (OP25: multiply_const_ff(4.0/pi)) maps CQPSK constellation
 * points at ±45°/±135° to symbol levels ~{-3, -1, +1, +3}, matching OP25's
 * fsk4_slicer_fb input expectation.
 *
 * @param fm Demodulator state (reads interleaved I/Q in lowpassed, writes symbols to result).
 */
void
qpsk_differential_demod(struct demod_state* fm) {
    if (!fm || !fm->lowpassed || fm->lp_len < 2) {
        if (fm) {
            fm->result_len = 0;
        }
        return;
    }

    const int pairs = fm->lp_len >> 1; /* complex samples */
    const float* iq = assume_aligned_ptr(fm->lowpassed, DSD_NEO_ALIGN);
    float* out = assume_aligned_ptr(fm->result, DSD_NEO_ALIGN);

    /* OP25 scaling: 4/pi maps ±pi/4 (±45°) to ±1, ±3*pi/4 (±135°) to ±3 */
    const float k4_over_pi = 4.0f / 3.14159265358979323846f; /* ~1.2732 */

    for (int n = 0; n < pairs; n++) {
        float phase = atan2_qpsk_approx(iq[(size_t)(n << 1) + 1], iq[(size_t)(n << 1) + 0]);
        out[n] = phase * k4_over_pi;
    }

    fm->result_len = pairs;
}

extern "C" float
dsd_cqpsk_agc_alpha(int tetra_chain) {
    return tetra_chain ? 0.1f : 0.45f;
}

/*
 * OP25-style RMS AGC for CQPSK path.
 *
 * Direct port of op25/gr-op25_repeater/apps/rms_agc.py which uses:
 *   rms_agc.rms_agc(alpha=0.45, reference=0.85)
 *
 * The rms_agc.py algorithm (from Daniel Estevez):
 *   1. Compute RMS of input: rms = blocks.rms_cf(alpha)
 *   2. Scale: scaled_rms = rms / reference
 *   3. Add epsilon to avoid division by zero: scaled_rms += 1e-18
 *   4. Divide input by scaled_rms: out = in / scaled_rms
 *
 * The underlying blocks.rms_cf computes:
 *   d_avg = d_beta * d_avg + d_alpha * mag_sqrd
 *   rms = sqrt(d_avg)
 * where d_beta = 1 - d_alpha
 *
 * OP25 parameters: alpha=0.45, reference=0.85
 *
 * This matches op25/gr-op25_repeater/lib/rmsagc_ff_impl.cc exactly:
 *   d_avg = d_beta*d_avg + d_alpha*mag_sqrd;
 *   if (d_avg > 0)
 *       out[i] = d_gain * in[i] / sqrt(d_avg);
 *   else
 *       out[i] = d_gain * in[i];
 *
 * Copyright 2005,2010,2013 Free Software Foundation, Inc.
 * Copyright 2020 Graham J. Norbury, gnorbury@bondcar.com
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
static inline void
cqpsk_rms_agc(struct demod_state* d) {
    if (!d || !d->lowpassed || d->lp_len < 2) {
        return;
    }

    /* OP25 parameters from p25_demodulator.py line 409:
     *   self.agc = rms_agc.rms_agc(0.45, 0.85)
     * where alpha=0.45, reference=0.85. The TETRA chain averages longer (alpha 0.1). */
    const float alpha = dsd_cqpsk_agc_alpha(d->tetra_chain);
    const float beta = 1.0f - alpha; /* 0.55 off the TETRA chain */
    const float gain = 0.85f;        /* reference/k parameter */

    float* iq = d->lowpassed;
    const int pairs = d->lp_len >> 1;

    /* Get running average from state (initialized to 1.0 to avoid startup spike) */
    float avg = d->cqpsk_agc_avg;
    if (avg <= 0.0f) {
        avg = 1.0f; /* OP25 rmsagc_ff_impl.cc: set_alpha sets d_avg = 1.0 */
    }

    /* Process each complex sample exactly as op25's rmsagc_ff_impl.cc:
     *   d_avg = d_beta*d_avg + d_alpha*mag_sqrd;
     *   out = d_gain * in / sqrt(d_avg); */
    for (int i = 0; i < pairs; i++) {
        float I = iq[(size_t)(i << 1)];
        float Q = iq[(size_t)(i << 1) + 1];

        /* mag_sqrd = I*I + Q*Q (complex magnitude squared) */
        float mag_sqrd = I * I + Q * Q;

        /* Update running average: d_avg = d_beta*d_avg + d_alpha*mag_sqrd */
        avg = beta * avg + alpha * mag_sqrd;

        /* Compute gain and apply: out = gain * in / sqrt(avg) */
        if (avg > 0.0f) {
            float scale = gain / sqrtf(avg);
            iq[(size_t)(i << 1)] = I * scale;
            iq[(size_t)(i << 1) + 1] = Q * scale;
        }
        /* else: pass through unchanged (matches op25 behavior) */
    }

    /* Save state for next block */
    d->cqpsk_agc_avg = avg;
}

/*
 * The TETRA receive chain (demod_state::tetra_chain): the tracking mixer ahead of the channel LPF, the AGC at 0.1, the
 * root-raised-cosine matched filter ahead of the band-edge FLL (which runs TETRA's parameters), and the transfer of
 * the FLL's residual into the mixer after it. dsd_demod_tetra_chain_wanted() says when it can run; full_demod() keeps
 * the answer per block and runs the transition when it changes.
 */

/* The causes a TETRA profile whose chain cannot run is warned about, each once per stream
   (demod_state::tetra_chain_warned). */
enum {
    DSD_TETRA_CHAIN_WARN_RATE = 1,
    DSD_TETRA_CHAIN_WARN_TED = 2,
    DSD_TETRA_CHAIN_WARN_LPF = 4,
};

/* The samples per symbol the chain is timed at: a TED override when one is set, else the TED's own. */
static int
tetra_effective_sps(const struct demod_state* d) {
    return d->ted_sps_override > 0 ? d->ted_sps_override : d->ted_sps;
}

/* Whether the mode asks for the TETRA chain: the TETRA profile on CQPSK at TETRA's symbol rate. */
static int
tetra_chain_requested(const struct demod_state* d) {
    return (d->channel_lpf_profile == DSD_CH_LPF_PROFILE_TETRA && d->cqpsk_enable
            && d->symbol_rate_hz == DSD_TETRA_SYMBOL_RATE_HZ)
               ? 1
               : 0;
}

/* Whether the TETRA channel design is realizable at @p rate (at least 3 taps), whatever plan is installed now: the plan
   follows the chain, not the other way. */
static int
tetra_channel_design_realizable(int rate) {
    float taps[DSD_CHANNEL_LPF_MAX_TAPS];
    return dsd_tetra_channel_design(rate, taps, DSD_CHANNEL_LPF_MAX_TAPS) >= 3 ? 1 : 0;
}

/* Check the design once per rate (demod_state::tetra_design_rate_out); the block boundary calls this before it asks
   the predicate, so the predicate reads the memo rather than designing. */
static void
tetra_design_memo_refresh(struct demod_state* d) {
    if (!tetra_chain_requested(d) || !dsd_tetra_dsp_rate_runs(d->complex_rate)
        || d->tetra_design_rate_out == d->complex_rate) {
        return;
    }
    d->tetra_design_ok = tetra_channel_design_realizable(d->complex_rate);
    d->tetra_design_rate_out = d->complex_rate;
}

extern "C" int
dsd_demod_tetra_chain_wanted(const struct demod_state* d) {
    /* An uplink session never runs the chain: its short bursts, from radios at their own level and carrier, decode
       better on the path TETRA ran before the chain, which keeps only the TETRA channel filter. */
    if (!d || !tetra_chain_requested(d) || d->tetra_uplink) {
        return 0;
    }
    const int rate = d->complex_rate;
    if (!dsd_tetra_dsp_rate_runs(rate) || !d->channel_lpf_enable) {
        return 0;
    }
    /* The Gardner TED and the FLL time the chain at ted_sps (dsd_cqpsk_timing_sps()); an override reaches ted_sps only
       at the next rate refresh. Both must give the rate's samples per symbol. */
    const int sps = rate / DSD_TETRA_SYMBOL_RATE_HZ;
    if (tetra_effective_sps(d) != sps || d->ted_sps != sps) {
        return 0;
    }
    if (d->tetra_design_rate_out == rate) {
        return d->tetra_design_ok ? 1 : 0;
    }
    return tetra_channel_design_realizable(rate);
}

extern "C" int
dsd_demod_tetra_channel_runs(const struct demod_state* d) {
    /* The chain flag first, as dsd_demod_tetra_stage() reads it: between a setter that leaves the TETRA profile and the
       next block boundary the chain still runs, and its filter with it. */
    if (d && d->tetra_chain) {
        return 1;
    }
    if (!d || !tetra_chain_requested(d)) {
        return 0;
    }
    const int rate = d->complex_rate;
    if (!d->tetra_uplink || !d->channel_lpf_enable || !dsd_tetra_dsp_rate_runs(rate)) {
        return 0;
    }
    if (d->tetra_design_rate_out == rate) {
        return d->tetra_design_ok ? 1 : 0;
    }
    return tetra_channel_design_realizable(rate);
}

extern "C" int
dsd_demod_tetra_stage(const struct demod_state* d) {
    if (d && d->tetra_chain) {
        return DSD_SNR_TETRA_STAGE_CHAIN;
    }
    return dsd_demod_tetra_channel_runs(d) ? DSD_SNR_TETRA_STAGE_CHANNEL : DSD_SNR_TETRA_STAGE_WIDE;
}

extern "C" int
dsd_demod_tetra_uplink_timing_runs(const struct demod_state* d, int sps) {
    if (!d || sps < DSD_TETRA_UL_MIN_SPS || sps > DSD_TETRA_UL_MAX_SPS) {
        return 0;
    }
    if (!d->tetra_uplink) {
        return d->tetra_chain && d->tetra_direct_bursts ? 1 : 0;
    }
    return !d->tetra_chain && dsd_demod_tetra_channel_runs(d);
}

extern "C" size_t
dsd_demod_tetra_uplink_held(const struct demod_state* d) {
    if (!d || !d->cqpsk_enable || !d->ted_state.ul_lookahead_live
        || !dsd_demod_tetra_uplink_timing_runs(d, dsd_cqpsk_timing_sps(d))) {
        return 0U;
    }
    /* A sample the look-ahead returns stays in the Gardner's delay line for twice_sps more samples, and each symbol
       that reads it comes out only once the sample after its strobe is in: twice_sps samples after the last signal
       sample left the look-ahead, every symbol that read it is out. */
    const int twice_sps = d->ted_state.twice_sps;
    return dsd_tetra_ul_timing_held_through(&d->tetra_ul_timing, twice_sps > 0 ? (size_t)twice_sps : 0U);
}

/* @p pairs zero samples at @p buf through the uplink's Gardner (and its look-ahead), differential and Costas stages and
   the phase demodulator: the symbols the look-ahead held come out into result, then the zeros' symbols, 0. The AGC
   and the FLL do not run: zeros carry no level or frequency, and their state waits for the signal's return. */
static void
tetra_uplink_drain_zeros(struct demod_state* d, float* buf, int pairs) {
    DSD_MEMSET(buf, 0, (size_t)pairs * 2U * sizeof(float));
    d->lowpassed = buf;
    d->lp_len = pairs * 2;
    op25_gardner_cc(d);
    op25_diff_phasor_cc(d);
    op25_costas_loop_cc(d);
    qpsk_differential_demod(d);
}

extern "C" int
dsd_demod_tetra_uplink_flush(struct demod_state* d) {
    if (!d) {
        return 0;
    }
    d->result_len = 0;
    const size_t held = dsd_demod_tetra_uplink_held(d);
    if (held == 0U) {
        return 0;
    }
    /* Exactly what it holds, the Gardner's delay included: a closed block drains the same samples, so the symbols and
       the state after them do not depend on where the input stopped. */
    static_assert(sizeof(demod_state::timing_buf) / sizeof(float)
                      >= 2U * ((size_t)DSD_TETRA_TIMING_LOOKAHEAD_MAX * DSD_TETRA_UL_MAX_SPS + TED_DL_SIZE),
                  "the timing buffer holds a whole look-ahead and the Gardner's delay of zeros");
    const size_t cap = sizeof(d->timing_buf) / sizeof(float) / 2U;
    tetra_uplink_drain_zeros(d, d->timing_buf, (int)(held < cap ? held : cap));
    return d->result_len > 0 ? 1 : 0;
}

/* A squelched block on the uplink burst timing while the uplink holds signal (dsd_demod_tetra_uplink_held(): the
   look-ahead and the Gardner's delay behind it): as many of the block's samples as it holds run as zeros through the
   Gardner, so the burst the squelch closed on comes out now, whole, before the squelch's silence, and not after it once
   the squelch opens again. The rest of the block makes zero symbols, as a closed block does. Whatever the cut, the
   Gardner takes the same zeros, so the symbols the squelch's reopening finds do not depend on it either. The block
   makes about as many symbols as the zero symbols it stands for. */
static int
full_demod_drain_uplink_on_squelch(struct demod_state* d) {
    if (!d->cqpsk_enable || !d->channel_squelched || d->lp_len < 2) {
        return 0;
    }
    const size_t held = dsd_demod_tetra_uplink_held(d);
    if (held == 0U) {
        return 0;
    }
    const int pairs = d->lp_len >> 1;
    const int drained = held < (size_t)pairs ? (int)held : pairs;
    tetra_uplink_drain_zeros(d, d->lowpassed, drained);
    const int sps = dsd_cqpsk_timing_sps(d);
    const int rest = pairs - drained;
    int zeros = (rest > 0 && sps > 0) ? (rest + sps - 1) / sps : 0;
    if (zeros > MAXIMUM_BUF_LENGTH - d->result_len) {
        zeros = MAXIMUM_BUF_LENGTH - d->result_len;
    }
    for (int k = 0; k < zeros; k++) {
        d->result[d->result_len++] = 0.0f;
    }
    return 1;
}

/* What a stream with the TETRA profile on CQPSK decodes on when its TETRA stage cannot run: the downlink's chain, or
   the uplink's TETRA channel filter (and the burst timing behind it, dsd_demod_tetra_channel_runs()). */
static const char*
tetra_inactive_what(const struct demod_state* d) {
    return d->tetra_uplink ? "TETRA uplink channel filter inactive" : "TETRA receive chain inactive";
}

/* Says @p cause once per stream (demod_state::tetra_chain_warned): 0 when it was said already. */
static int
tetra_warn_once(struct demod_state* d, int cause) {
    if (d->tetra_chain_warned & cause) {
        return 0;
    }
    d->tetra_chain_warned |= cause;
    return 1;
}

/* A TETRA profile on CQPSK whose chain cannot run falls back to the generic CQPSK path, which decodes no TETRA at a rate
   outside the domain (no whole number of samples per symbol) or with timing set for another rate; say why and what
   fixes it, once per cause and stream. An unsupported rate is the whole story: the override and the channel filter
   are judged only at a rate TETRA runs at (the channel filter is on by default there, from 20 kHz). An uplink session
   never runs the chain, but its TETRA channel filter falls back the same way on a rate outside the domain or the
   channel filter off; the TED override does not reach it. Nothing is said for a chain the mode does not ask for. */
static void
tetra_chain_warn_inactive(struct demod_state* d) {
    if (!tetra_chain_requested(d)) {
        return;
    }
    const char* what = tetra_inactive_what(d);
    const int rate = d->complex_rate;
    if (rate <= 0) {
        return;
    }
    if (!dsd_tetra_dsp_rate_runs(rate)) {
        if (tetra_warn_once(d, DSD_TETRA_CHAIN_WARN_RATE)) {
            LOG_WARN("%s: TETRA cannot decode at %d Hz; it needs a multiple of 18 kHz from 36 to 144 kHz (a 72 kHz "
                     "DSP bandwidth).\n",
                     what, rate);
        }
        return;
    }
    const int ted = d->ted_sps_override;
    const int sps = rate / DSD_TETRA_SYMBOL_RATE_HZ;
    if (!d->tetra_uplink && ted > 0 && ted != sps && tetra_warn_once(d, DSD_TETRA_CHAIN_WARN_TED)) {
        LOG_WARN("%s: a timing setting from another mode is in force (%d samples per symbol, where %d Hz needs %d), so "
                 "TETRA cannot decode.\n",
                 what, ted, rate, sps);
    }
    if (!d->channel_lpf_enable && tetra_warn_once(d, DSD_TETRA_CHAIN_WARN_LPF)) {
        LOG_WARN("%s: the channel filter is off (DSD_NEO_CHANNEL_LPF=0); unset DSD_NEO_CHANNEL_LPF or set it to 1.\n",
                 what);
    }
}

/* What entering and leaving the chain start over: the mixer phasor, the channel LPF, the matched filter and the AGC
   average. Each holds samples or a level from the other chain. */
static void
tetra_chain_reset_histories(struct demod_state* d) {
    d->fll_band_edge_state.pre_re = 1.0f;
    d->fll_band_edge_state.pre_im = 0.0f;
    channel_lpf_reset_state(d);
    tetra_rrc_reset_state(d);
    d->cqpsk_agc_avg = 1.0f;
}

/*
 * The block boundary (and a stream open, dsd_demod_update_tetra_chain()): evaluate the predicate and, when it changed
 * since the last evaluation, run the transition.
 * - Entering: the combined estimate is split into the mixer (up to its bound at this rate) and the FLL, which is
 *   re-initialized with the TETRA parameters keeping its frequency.
 * - Leaving: the FLL is re-initialized with the P25 parameters keeping its frequency, then the mixer is folded into
 *   it (clamped to its +-1 rad/sample), so the TETRA profile runs the generic CQPSK path from this block on.
 * The FLL is designed for the sps op25_fll_band_edge_cc() runs at, so it does not redesign again on the block.
 */
extern "C" void
dsd_demod_update_tetra_chain(struct demod_state* d) {
    if (!d) {
        return;
    }
    tetra_design_memo_refresh(d);
    const int want = dsd_demod_tetra_chain_wanted(d);
    if (!want) {
        tetra_chain_warn_inactive(d);
    }
    if (want == (d->tetra_chain ? 1 : 0)) {
        return;
    }
    dsd_fll_band_edge_state_t* f = &d->fll_band_edge_state;
    const int fll_sps = dsd_cqpsk_timing_sps(d);
    if (want) {
        const float total = dsd_fll_band_edge_total_freq(f);
        dsd_fll_band_edge_init_params(f, fll_sps, dsd_fll_band_edge_params_for(1));
        dsd_fll_band_edge_split_total(f, total, dsd_tetra_pre_limit_rad(d->complex_rate));
    } else {
        dsd_fll_band_edge_init_params(f, fll_sps, dsd_fll_band_edge_params_for(0));
        dsd_fll_band_edge_fold(f);
    }
    tetra_chain_reset_histories(d);
    d->tetra_chain = want;
}

/* The transfer sub-block in samples at the chain's sps (DSD_TETRA_SUBBLOCK_SYMBOLS). */
static int
tetra_subblock_len(const struct demod_state* d) {
    return DSD_TETRA_SUBBLOCK_SYMBOLS * tetra_effective_sps(d);
}

/* The tracking mixer over a whole block, ahead of the channel LPF, on a block the chain runs whole (the raw CQPSK
   demodulator's; full_demod_tetra_stream_block() runs the rest). The sub-block position advances with it, so the
   boundaries stay on the input's sample count. */
static void
full_demod_tetra_premix(struct demod_state* d) {
    if (!d->tetra_chain || !d->lowpassed || d->lp_len < 2) {
        return;
    }
    const int pairs = d->lp_len >> 1;
    dsd_tetra_premix_block(&d->fll_band_edge_state, d->lowpassed, pairs);
    const int sub = tetra_subblock_len(d);
    if (sub > 0 && d->tetra_sub_pos >= 0) {
        d->tetra_sub_pos = (int)(((long long)d->tetra_sub_pos + (long long)pairs) % (long long)sub);
    } else {
        d->tetra_sub_pos = 0;
    }
}

/* The matched filter for @p sps: designed on first use and when the sps changes, which starts it over (its history
   holds samples timed for the old sps). Returns 0 when no design fits, which the predicate rules out. */
static int
tetra_rrc_ensure(struct demod_state* d, int sps) {
    if (d->tetra_rrc_taps_len >= 3 && d->tetra_rrc_sps == sps) {
        return 1;
    }
    const int len = dsd_tetra_rrc_design(sps, d->tetra_rrc_taps, DSD_TETRA_RRC_MAX_TAPS);
    tetra_rrc_reset_state(d);
    if (len < 3) {
        d->tetra_rrc_taps_len = 0;
        d->tetra_rrc_sps = 0;
        return 0;
    }
    d->tetra_rrc_taps_len = len;
    d->tetra_rrc_sps = sps;
    return 1;
}

/*
 * The matched filter, streaming like the channel FIR (simd_fir_complex_apply()): after the AGC, ahead of the FLL. Its
 * first (taps - 1) / 2 samples after a reset make no output, and a block can make none. The output goes to the work
 * buffer the input is not in. Without a design (not reachable while the chain runs) the block passes unfiltered.
 */
static void
tetra_rrc_apply(struct demod_state* d) {
    if (!d->lowpassed || d->lp_len < 0 || !tetra_rrc_ensure(d, tetra_effective_sps(d))) {
        return;
    }
    const int n = d->lp_len >> 1;
    const float* in = d->lowpassed;
    float* out = (d->lowpassed == d->hb_workbuf) ? d->timing_buf : d->hb_workbuf;
    float* hi = assume_aligned_ptr(d->tetra_rrc_hist_i, DSD_NEO_ALIGN);
    float* hq = assume_aligned_ptr(d->tetra_rrc_hist_q, DSD_NEO_ALIGN);
    const int made = simd_fir_complex_apply(in, n, out, DSD_DEMOD_WORKBUF_LENGTH / 2, hi, hq, DSD_TETRA_RRC_HIST_LEN,
                                            &d->tetra_rrc_pending, d->tetra_rrc_taps, d->tetra_rrc_taps_len);
    if (made < 0) {
        /* Not reachable: odd taps within the history, pending at most c (the taps change only with a reset), and a
           block that fits the work buffer. Should it happen, the block passes unfiltered and the filter starts over. */
        tetra_rrc_reset_state(d);
        return;
    }
    d->lowpassed = out;
    d->lp_len = made << 1;
}

#ifdef DSD_NEO_TEST_HOOKS
static dsd_demod_test_post_step_tap_fn g_demod_test_post_step_tap = NULL;
static void* g_demod_test_post_step_ctx = NULL;

extern "C" void
dsd_demod_test_set_post_step_tap(dsd_demod_test_post_step_tap_fn tap, void* ctx) {
    g_demod_test_post_step_tap = tap;
    g_demod_test_post_step_ctx = ctx;
}

/* The block after the half-band decimation and the step, to the installed tap. */
static void
full_demod_test_post_step_tap(const struct demod_state* d) {
    if (g_demod_test_post_step_tap) {
        g_demod_test_post_step_tap(d->lowpassed, d->lowpassed ? d->lp_len >> 1 : 0, g_demod_test_post_step_ctx);
    }
}
#else
#define full_demod_test_post_step_tap(d) ((void)0)
#endif

#ifdef DSD_NEO_TEST_HOOKS
extern "C" void
dsd_demod_test_tetra_linear_front_end(struct demod_state* d) {
    if (!d) {
        return;
    }
    full_demod_tetra_premix(d);
    channel_lpf_apply(d);
    tetra_rrc_apply(d);
}

extern "C" void
dsd_demod_test_cqpsk_rms_agc(struct demod_state* d) {
    cqpsk_rms_agc(d);
}
#endif

/**
 * @brief Apply post-demod deemphasis IIR filter.
 *
 * @param fm Demodulator state (reads/writes result, updates deemph_avg).
 */
void
deemph_filter(struct demod_state* fm) {
    float avg = fm->deemph_avg; /* per-instance state */
    float* res = assume_aligned_ptr(fm->result, DSD_NEO_ALIGN);
    float alpha = fm->deemph_a;
    if (alpha < 0.0f) {
        alpha = 0.0f;
    }
    if (alpha > 1.0f) {
        alpha = 1.0f;
    }
    /* Single-pole IIR: avg += (x - avg) * alpha */
    for (int i = 0; i < fm->result_len; i++) {
        float d = res[i] - avg;
        avg += d * alpha;
        res[i] = avg;
    }
    fm->deemph_avg = avg; /* write back state */
}

float
dsd_demod_deemph_alpha(int rate_hz, int tau_us) {
    if (tau_us <= 0) {
        return 0.0f;
    }
    const double fs = rate_hz >= 1 ? (double)rate_hz : 1.0;
    const double tau_s = (double)tau_us / 1000000.0;
    const double alpha = 1.0 - exp(-1.0 / (fs * tau_s));
    int coef_q15 = (int)lrint(alpha * (double)(1 << 15));
    if (coef_q15 < 1) {
        coef_q15 = 1;
    } else if (coef_q15 > ((1 << 15) - 1)) {
        coef_q15 = ((1 << 15) - 1);
    }
    return (float)((double)coef_q15 / (double)(1 << 15));
}

/* The inverse of the one-pole de-emphasis's magnitude at 1 kHz: H(z) = a / (1 - (1 - a) z^-1), so the gain is
   |1 - (1 - a) e^-jw| / a at w = 2 pi 1000 / rate. The filters clamp the coefficient to 1. */
static double
deemph_gain_at_1khz(float alpha, int rate_hz) {
    const double a = alpha < 1.0f ? (double)alpha : 1.0;
    const double pole = 1.0 - a;
    const double w = 2.0 * M_PI * 1000.0 / (double)rate_hz;
    return sqrt(1.0 - (2.0 * pole * cos(w)) + (pole * pole)) / a;
}

/* The conditions full_demod() runs deemph_filter() under: monitor output (the FSK discriminator returns before it),
   no CQPSK, not the raw pass-through, de-emphasis on with a coefficient. On the FSK discriminator, the voice lane's
   de-emphasis while it runs (full_demod_handle_fsk_output()). */
double
dsd_demod_deemph_compensation(const struct demod_state* d) {
    if (!d) {
        return 1.0;
    }
    float alpha = 0.0f;
    int rate_hz = 0;
    if (d->output_kind == DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR) {
        if (!d->voice_lane_enabled) {
            return 1.0;
        }
        alpha = d->voice_lane_deemph_a;
        rate_hz = d->complex_rate;
    } else {
        if (d->output_kind != DSD_DEMOD_OUTPUT_AUDIO_MONITOR || d->cqpsk_enable || d->mode_demod == &raw_demod) {
            return 1.0;
        }
        alpha = d->deemph ? d->deemph_a : 0.0f;
        rate_hz = d->rate_out;
    }
    const double gain = (alpha > 0.0f && rate_hz > 0) ? deemph_gain_at_1khz(alpha, rate_hz) : 1.0;
    return d->deemph_scale > 0.0 ? gain / d->deemph_scale : gain;
}

/**
 * @brief Apply a simple DC blocking (leaky integrator high-pass) filter to audio.
 *
 * @param fm Demodulator state (reads/writes result, updates dc_avg).
 */
void
dc_block_filter(struct demod_state* fm) {
    /* Leaky integrator high-pass: dc += (x - dc) / 2^k; y = x - dc */
    float dc = fm->dc_avg;
    const int k = 11; /* cutoff ~ Fs / (2π * 2^k) for small alpha=2^-k (k in 10..12) */
    float k_scale = 1.0f / (float)(1 << k);
    float* res = assume_aligned_ptr(fm->result, DSD_NEO_ALIGN);
    for (int i = 0; i < fm->result_len; i++) {
        float x = res[i];
        dc += (x - dc) * k_scale;
        float y = x - dc;
        res[i] = y;
    }
    fm->dc_avg = dc;
}

/**
 * @brief Apply a simple one-pole low-pass filter to audio.
 *
 * @param fm Demodulator state (reads/writes result, updates audio_lpf_state).
 */
void
audio_lpf_filter(struct demod_state* fm) {
    if (!fm->audio_lpf_enable) {
        return;
    }
    float* res = assume_aligned_ptr(fm->result, DSD_NEO_ALIGN);
    float y = fm->audio_lpf_state;
    float alpha = fm->audio_lpf_alpha;
    if (alpha < 0.0f) {
        alpha = 0.0f;
    }
    if (alpha > 1.0f) {
        alpha = 1.0f;
    }
    for (int i = 0; i < fm->result_len; i++) {
        float x = res[i];
        float d = x - y;
        y += d * alpha;
        res[i] = y;
    }
    fm->audio_lpf_state = y;
}

/**
 * @brief Calculate mean power (squared RMS) with DC bias removed.
 *
 * @param samples Input samples buffer.
 * @param len     Number of samples.
 * @param step    Step size for sampling.
 * @return Mean power (squared RMS) with DC bias removed.
 */
float
mean_power(const float* samples, int len, int step) {
    double p = 0.0;
    double t = 0.0;
    for (int i = 0; i < len; i += step) {
        double s = (double)samples[i];
        t += s;
        p += s * s;
    }
    /* DC-corrected energy ≈ p - (t^2)/len */
    double dc_corr = 0.0;
    if (len > 0) {
        dc_corr = (t * t) / (double)len;
    }
    double energy = p - dc_corr;
    if (energy < 0.0) {
        energy = 0.0;
    }
    return (float)(energy / (double)(len > 0 ? len : 1));
}

/* Optional complex DC blocker prior to FM discrimination (per-sample leaky integrator). Never under the AM detector,
   whose carrier sits at 0 Hz (dsd_demod_iq_dc_block_active()); its estimate then holds where it was. */
static inline void
iq_dc_block(struct demod_state* d) {
    if (!dsd_demod_iq_dc_block_active(d) || !d->lowpassed || d->lp_len < 2) {
        return;
    }
    int k = d->iq_dc_shift;
    if (k < 6) {
        k = 6;
    }
    if (k > 15) {
        k = 15;
    }
    float* iq = d->lowpassed;
    const int pairs = d->lp_len >> 1;
    if (d->iq_dc_start) {
        /* Switched on while the stream runs: from this block's mean, rather than converging from a stale estimate. */
        d->iq_dc_start = 0;
        double sum_i = 0.0;
        double sum_q = 0.0;
        for (int n = 0; n < pairs; n++) {
            sum_i += (double)iq[(size_t)(n << 1) + 0];
            sum_q += (double)iq[(size_t)(n << 1) + 1];
        }
        d->iq_dc_avg_r = (float)(sum_i / (double)pairs);
        d->iq_dc_avg_i = (float)(sum_q / (double)pairs);
    }
    float dcI = d->iq_dc_avg_r;
    float dcQ = d->iq_dc_avg_i;
    float alpha = 1.0f / (float)(1 << k);
    for (int n = 0; n < pairs; n++) {
        float I = iq[(size_t)(n << 1) + 0];
        float Q = iq[(size_t)(n << 1) + 1];
        /* Update leaky integrator toward current sample */
        dcI += (I - dcI) * alpha;
        dcQ += (Q - dcQ) * alpha;
        float yI = I - dcI;
        float yQ = Q - dcQ;
        iq[(size_t)(n << 1) + 0] = yI;
        iq[(size_t)(n << 1) + 1] = yQ;
    }
    d->iq_dc_avg_r = dcI;
    d->iq_dc_avg_i = dcQ;
}

/**
 * @brief Apply stage-wise half-band decimation for complex baseband.
 *
 * Streaming: each stage carries its look-ahead and decimation phase in hb_pending, so the cascade's output does not
 * depend on where the blocks are cut. A stage makes at most (N + 1) / 2 outputs for N in, so every stage after the first
 * fits the block's own buffer, which it writes in turn with hb_workbuf.
 */
static void
full_demod_apply_halfband_decimation(struct demod_state* d) {
    if (!d) {
        return;
    }
    if (d->hb_state_passes != d->downsample_passes) {
        /* Another cascade: its stages run at other rates, so what the old one held is not their past. The live step
           after it filters the same stream, so it starts over with it. */
        halfband_reset_state(d);
        dsd_live_iq_step_clear(&d->live_iq_step);
        d->hb_state_passes = d->downsample_passes;
    }
    if (d->downsample_passes <= 0) {
        return;
    }
    /* Whole complex samples: a stray trailing float was never a sample. */
    int in_len = d->lp_len > 0 ? (d->lp_len & ~1) : 0;
    float* src = d->lowpassed;
    float* dst = d->hb_workbuf;
    for (int i = 0; i < d->downsample_passes; i++) {
        const float* taps = (i == 0) ? hb31_q15_taps : hb_q15_taps;
        int taps_len = (i == 0) ? 31 : HB_TAPS;
        int out_len = simd_hb_decim2_complex(src, in_len, dst, d->hb_hist_i[i], d->hb_hist_q[i], &d->hb_pending[i],
                                             taps, taps_len);
        if (out_len < 0) {
            /* Not reachable: fixed odd taps, pending kept within 0..c by the decimator and a reset, and whole samples.
               Should it happen, the cascade and the live step after it start over and the block makes no samples. */
            halfband_reset_state(d);
            dsd_live_iq_step_clear(&d->live_iq_step);
            d->lp_len = 0;
            return;
        }
        src = dst;
        in_len = out_len;
        dst = (src == d->hb_workbuf) ? d->lowpassed : d->hb_workbuf;
    }
    d->lowpassed = src;
    d->lp_len = in_len;
}

/* The most complex inputs a block brings to the live step after @p passes half-band passes: a live read carries at most
   MAXIMUM_BUF_LENGTH / 2, and a pass makes at most (N + 1) / 2 of N. */
static size_t
live_step_max_block_in(int passes) {
    size_t n = MAXIMUM_BUF_LENGTH / 2;
    for (int i = 0; i < passes; i++) {
        n = (n + 1U) / 2U;
    }
    return n;
}

extern "C" int
dsd_demod_live_step_prepare(struct demod_state* d, const dsd_live_iq_step_plan* plan) {
    if (!d) {
        return DSD_LIVE_IQ_STEP_ERR_ARGS;
    }
    /* A plan out of range still goes to the step, which refuses it and drops any candidate, as for any refusal. */
    const int passes = plan ? plan->passes : 0;
    const size_t max_in =
        (passes >= 0 && passes <= DSD_IQ_RESAMPLER_MAX_RATE_SHIFT) ? live_step_max_block_in(passes) : 1U;
    return dsd_live_iq_step_prepare(&d->live_iq_step, plan, max_in, (size_t)DSD_DEMOD_WORKBUF_LENGTH / 2U);
}

/* The live step on a block: the active design from the block's buffer into the work buffer it is not in, as the
   channel filter writes. Its output never passes its input (it never upsamples), so the stages after it keep their
   capacities. */
static void
full_demod_run_live_step(struct demod_state* d) {
    const int n = (d->lowpassed && d->lp_len > 0) ? (d->lp_len >> 1) : 0;
    float* out = (d->lowpassed == d->hb_workbuf) ? d->timing_buf : d->hb_workbuf;
    const int made = dsd_iq_resampler_process(&d->live_iq_step.active, d->lowpassed, (size_t)n, out,
                                              (size_t)DSD_DEMOD_WORKBUF_LENGTH / 2U);
    if (made < 0) {
        /* Not reachable: dsd_demod_live_step_prepare() refuses a plan whose largest block would not fit. Should it
           happen, the step starts over and the block makes no samples. */
        dsd_live_iq_step_clear(&d->live_iq_step);
        d->lp_len = 0;
        return;
    }
    d->lowpassed = out;
    d->lp_len = made << 1;
}

/* The live I/Q rate step right after the half-band cascade (issue #806). A chain with no step pays this one branch. */
static inline void
full_demod_apply_live_step(struct demod_state* d) {
    if (!d->live_iq_step.enabled) {
        return;
    }
    full_demod_run_live_step(d);
}

/* The half-band cascade and the channel filter made no samples (a filter warm-up, or nothing in): the block has no
   output, and the per-block decisions after this point (squelch gate, envelope, CQPSK zero symbols) wait for one with
   samples. */
static int
full_demod_front_end_empty(struct demod_state* d) {
    if (d->lowpassed && d->lp_len >= 2) {
        d->front_end_empty = 0;
        return 0;
    }
    d->result_len = 0;
    d->front_end_empty = 1;
    return 1;
}

/* Mean of the squares of @p len interleaved I/Q floats: Σ(I²+Q²) over the complex samples divided by 2N, the scale
   mean_power() reads for a signal with no DC. */
static float
mean_square_iq(const float* samples, int len) {
    double p = 0.0;
    for (int i = 0; i < len; i++) {
        const double s = (double)samples[i];
        p += s * s;
    }
    return len > 0 ? (float)(p / (double)len) : 0.0f;
}

/* ---------------- The auto squelch (issue #518 follow-up) ---------------- */

/* The rate the channel-filtered I/Q runs at: the complex rate, ahead of any post-decimation. */
static int
squelch_channel_rate_hz(const struct demod_state* d) {
    return d->complex_rate > 0 ? d->complex_rate : 0;
}

/* A dynamic setting runs on the analog monitor, the M17 encoder's monitor and the 9600 bit/s FSK path EDACS analog
   voice reads (dsd_demod_dynamic_squelch_path(), issue #625); a digital channel elsewhere never shows its noise. The
   tracker runs AUTO, and NOISE where the noise squelch cannot (squelch_noise_wanted()). */
static int
squelch_auto_wanted(const struct demod_state* d) {
    return dsd_squelch_mode_is_dynamic(d->squelch_mode) && dsd_demod_dynamic_squelch_path(d);
}

/* What the squelch plans follow: the channel filter in force, the half-band cascade ahead of it (its pass count), the
   live step after it or the reader's resampler ahead of it, and the channel rate. */
static dsd_demod_squelch_plan_key
squelch_plan_key_of(const struct demod_state* d) {
    const int filtered = d->channel_lpf_enable && d->channel_lpf_plan_taps_len >= 3;
    dsd_demod_squelch_plan_key k;
    DSD_MEMSET(&k, 0, sizeof k);
    k.rate_hz = squelch_channel_rate_hz(d);
    k.hb_taps = d->downsample_passes <= 0 ? 0 : (d->downsample_passes == 1 ? 31 : HB_TAPS);
    k.passes = d->downsample_passes > 0 ? d->downsample_passes : 0;
    if (filtered) {
        k.taps_len = d->channel_lpf_plan_taps_len;
        k.rate_out = d->channel_lpf_plan_rate_out;
        k.profile = d->channel_lpf_plan_profile;
        k.width_hz = d->channel_lpf_plan_width_hz;
    }
    if (d->live_iq_step.enabled) {
        k.step = d->live_iq_step.plan;
    }
    if (d->iq_reader.enabled) {
        k.reader = d->iq_reader;
    }
    k.set = 1;
    return k;
}

static int
squelch_plan_key_same(const dsd_demod_squelch_plan_key* a, const dsd_demod_squelch_plan_key* b) {
    return a->set && b->set && a->rate_hz == b->rate_hz && a->taps_len == b->taps_len && a->hb_taps == b->hb_taps
           && a->passes == b->passes && a->rate_out == b->rate_out && a->profile == b->profile
           && a->width_hz == b->width_hz && a->step.enabled == b->step.enabled
           && (!a->step.enabled || dsd_live_iq_step_plan_equal(&a->step, &b->step))
           && dsd_iq_reader_plan_equal(&a->reader, &b->reader);
}

/* The half-band cascade as full_demod_apply_halfband_decimation() runs it: the 31-tap stage first, the 15-tap ones
   after. Returns the stage count, at most DSD_NOISE_SQUELCH_MAX_STAGES. */
static int
squelch_cascade_stages(int passes, dsd_noise_squelch_stage* stages) {
    const int count = passes < DSD_NOISE_SQUELCH_MAX_STAGES ? (passes > 0 ? passes : 0) : DSD_NOISE_SQUELCH_MAX_STAGES;
    for (int i = 0; i < count; i++) {
        stages[i].taps = (i == 0) ? hb31_q15_taps : hb_q15_taps;
        stages[i].len = (i == 0) ? 31 : HB_TAPS;
    }
    return count;
}

/* The step model for a key's step, or NULL when it is not the one built (not reachable: the rate chain builds it at
   every commit, dsd_demod_squelch_step_model_sync()); the plans are then not valid and the gate stays open. */
static dsd_squelch_step_model*
squelch_step_model_for(struct demod_state* d, const dsd_demod_squelch_plan_key* k) {
    return dsd_squelch_step_model_matches(&d->squelch_step_model, &k->step) ? &d->squelch_step_model : NULL;
}

extern "C" int
dsd_demod_squelch_step_model_sync(struct demod_state* d) {
    if (!d) {
        return -1;
    }
    if (!d->live_iq_step.enabled) {
        return 0;
    }
    if (dsd_squelch_step_model_matches(&d->squelch_step_model, &d->live_iq_step.plan)) {
        return 0;
    }
    /* A new model, or none after a failed build: the plans taken under this key (from no model, or another one) are
       taken again at the next block: each is designed again, or taken from its kept plans, which hold only valid plans
       designed from the model their key's step names, taken only while that model is the one built. */
    d->squelch_plan.set = 0;
    d->noise_plan.set = 0;
    dsd_noise_squelch_stage stages[DSD_NOISE_SQUELCH_MAX_STAGES];
    const int count = squelch_cascade_stages(d->live_iq_step.plan.passes, stages);
    return dsd_squelch_step_model_build(&d->squelch_step_model, &d->live_iq_step.plan, stages, count);
}

/* The reader model for a key's reader, or NULL when it is not the one built (not reachable: the rate plan's commit
   builds it, dsd_demod_squelch_reader_model_sync()); the plans are then not valid and the gate stays open. */
static dsd_squelch_reader_model*
squelch_reader_model_for(struct demod_state* d, const dsd_demod_squelch_plan_key* k) {
    return dsd_squelch_reader_model_matches(&d->squelch_reader_model, &k->reader, k->passes) ? &d->squelch_reader_model
                                                                                             : NULL;
}

/* A model is built for the reader and passes in force, or released: whichever, the plans taken under this key are
   taken again at the next block. */
static int
squelch_reader_model_build_for(struct demod_state* d, int build) {
    const int passes = d->downsample_passes > 0 ? d->downsample_passes : 0;
    if (!d->iq_reader.enabled) {
        dsd_squelch_reader_model_release(&d->squelch_reader_model);
        return 0;
    }
    if (dsd_squelch_reader_model_matches(&d->squelch_reader_model, &d->iq_reader, passes)) {
        return 0;
    }
    d->squelch_plan.set = 0;
    d->noise_plan.set = 0;
    if (!build) {
        dsd_squelch_reader_model_release(&d->squelch_reader_model);
        return 0;
    }
    dsd_noise_squelch_stage stages[DSD_NOISE_SQUELCH_MAX_STAGES];
    const int count = squelch_cascade_stages(passes, stages);
    return dsd_squelch_reader_model_build(&d->squelch_reader_model, &d->iq_reader, stages, count);
}

extern "C" int
dsd_demod_squelch_reader_model_sync(struct demod_state* d) {
    if (!d) {
        return -1;
    }
    /* A chain no dynamic squelch runs on (a digital decoder's) never reads the model: a model for another reader
       goes, and none is built for this one until a switch onto such a chain prepares it. */
    return squelch_reader_model_build_for(d, dsd_demod_dynamic_squelch_path(d));
}

extern "C" int
dsd_demod_squelch_reader_model_prepare(struct demod_state* d) {
    if (!d) {
        return -1;
    }
    return squelch_reader_model_build_for(d, 1);
}

/* The floor plan for @p k (not valid when it cannot be designed). Behind the live rate step it comes from the noise
   through the step itself (issue #806), behind the reader's resampler from the noise through the reader, the cascade
   and the channel taps (issue #899). With neither it comes from white noise at the capture rate through the whole
   cascade (issue #899; RTL-SDR runs 4 to 8 passes): with no pass or one that is the stage's own design, as before, bit
   for bit. */
static void
squelch_floor_design(struct demod_state* d, const dsd_demod_squelch_plan_key* k, dsd_squelch_floor_plan* plan) {
    const float* taps = k->taps_len > 0 ? d->channel_lpf_plan_taps : NULL;
    DSD_MEMSET(plan, 0, sizeof *plan);
    if (k->reader.enabled) {
        /* The reader and the live step never run together (a chain the reader resamples runs no step): should both
           be on, the plan is not valid and the gate stays open. */
        dsd_squelch_reader_model* model = k->step.enabled ? NULL : squelch_reader_model_for(d, k);
        if (model != NULL) {
            (void)dsd_squelch_reader_model_floor_plan(model, plan, taps, k->taps_len, k->rate_hz);
        }
    } else if (k->step.enabled) {
        dsd_squelch_step_model* model = squelch_step_model_for(d, k);
        if (model != NULL) {
            (void)dsd_squelch_step_model_floor_plan(model, plan, taps, k->taps_len, k->rate_hz);
        }
    } else if (k->passes <= 1) {
        (void)dsd_squelch_floor_plan_design(plan, taps, k->taps_len, k->passes == 1 ? hb31_q15_taps : NULL,
                                            k->passes == 1 ? 31 : 0, k->rate_hz);
    } else {
        dsd_noise_squelch_stage stages[DSD_NOISE_SQUELCH_MAX_STAGES];
        const int count = squelch_cascade_stages(k->passes, stages);
        (void)dsd_squelch_cascade_noise_floor_plan(plan, taps, k->taps_len, stages, count, k->rate_hz);
    }
}

/* Whether the model a key's plan comes from is the one built: none needed without a step or a reader. A kept plan is
   taken only then, so a model that failed to build leaves the plan not valid, as a design would. */
static int
squelch_plan_model_ready(struct demod_state* d, const dsd_demod_squelch_plan_key* k) {
    if (k->reader.enabled) {
        return !k->step.enabled && squelch_reader_model_for(d, k) != NULL;
    }
    return !k->step.enabled || squelch_step_model_for(d, k) != NULL;
}

/* The kept floor plan designed for @p k, now taken; NULL when none is kept. */
static const dsd_squelch_floor_plan*
squelch_floor_cached_plan(struct demod_state* d, const dsd_demod_squelch_plan_key* k) {
    for (int i = 0; i < DSD_DEMOD_FLOOR_PLAN_CACHE; i++) {
        dsd_demod_floor_plan_entry* e = &d->floor_plan_cache[i];
        if (e->used != 0U && squelch_plan_key_same(&e->key, k)) {
            e->used = ++d->floor_plan_cache_clock;
            return &e->plan;
        }
    }
    return NULL;
}

/* Keep @p plan, designed for @p k, in an empty entry or in place of the one taken longest ago. */
static void
squelch_floor_keep_plan(struct demod_state* d, const dsd_demod_squelch_plan_key* k,
                        const dsd_squelch_floor_plan* plan) {
    dsd_demod_floor_plan_entry* slot = &d->floor_plan_cache[0];
    for (int i = 1; i < DSD_DEMOD_FLOOR_PLAN_CACHE && slot->used != 0U; i++) {
        dsd_demod_floor_plan_entry* e = &d->floor_plan_cache[i];
        if (e->used < slot->used) {
            slot = e;
        }
    }
    slot->key = *k;
    slot->plan = *plan;
    slot->used = ++d->floor_plan_cache_clock;
}

/* The tracker takes the plan for the channel plan in force: the one it has, one kept from before (a channel alternating
   widths), or one designed now and kept. */
static void
squelch_floor_ensure_plan(struct demod_state* d) {
    const dsd_demod_squelch_plan_key k = squelch_plan_key_of(d);
    if (squelch_plan_key_same(&d->squelch_plan, &k)) {
        return;
    }
    const dsd_squelch_floor_plan* kept = squelch_plan_model_ready(d, &k) ? squelch_floor_cached_plan(d, &k) : NULL;
    if (kept != NULL) {
        dsd_squelch_floor_set_plan(&d->squelch_floor, kept);
        d->squelch_plan = k;
        return;
    }
    /* A plan that cannot be designed is not valid (not kept), and the tracker then keeps the gate open. */
    dsd_squelch_floor_plan plan;
    squelch_floor_design(d, &k, &plan);
    d->squelch_plan_designs++;
    if (plan.valid) {
        squelch_floor_keep_plan(d, &k, &plan);
    }
    dsd_squelch_floor_set_plan(&d->squelch_floor, &plan);
    d->squelch_plan = k;
}

/* Whatever the squelch setting: it is taken at every block from the IO layer's word, so one switched to AUTO or NOISE
   after the open finds its plan designed rather than stalling a block for it. */
extern "C" void
dsd_demod_squelch_prime_reader_plan(struct demod_state* d) {
    if (!d || !d->iq_reader.enabled || !dsd_demod_dynamic_squelch_path(d)) {
        return;
    }
    channel_lpf_ensure_plan(d);
    squelch_floor_ensure_plan(d);
}

/* The kept noise squelch plan designed for @p k, now taken; NULL when none is kept. */
static const dsd_noise_squelch_plan*
squelch_noise_cached_plan(struct demod_state* d, const dsd_demod_squelch_plan_key* k) {
    for (int i = 0; i < DSD_DEMOD_NOISE_PLAN_CACHE; i++) {
        dsd_demod_noise_plan_entry* e = &d->noise_plan_cache[i];
        if (e->used != 0U && squelch_plan_key_same(&e->key, k)) {
            e->used = ++d->noise_plan_cache_clock;
            return &e->plan;
        }
    }
    return NULL;
}

/* Keep @p plan, designed for @p k, in an empty entry or in place of the one taken longest ago. */
static void
squelch_noise_keep_plan(struct demod_state* d, const dsd_demod_squelch_plan_key* k,
                        const dsd_noise_squelch_plan* plan) {
    dsd_demod_noise_plan_entry* slot = &d->noise_plan_cache[0];
    for (int i = 1; i < DSD_DEMOD_NOISE_PLAN_CACHE && slot->used != 0U; i++) {
        dsd_demod_noise_plan_entry* e = &d->noise_plan_cache[i];
        if (e->used < slot->used) {
            slot = e;
        }
    }
    slot->key = *k;
    slot->plan = *plan;
    slot->used = ++d->noise_plan_cache_clock;
}

/* The noise squelch's plan for @p k (not valid when none can be designed: a channel with no band above voice, whose
   tracker runs the setting instead). Behind the live rate step the calibration noise runs through the step itself
   (issue #806); behind the reader's resampler its passband edge bounds the band and its magnitude shapes the noise
   (issue #899), and a reader that is on with the step has no plan (never: see squelch_floor_design()). */
static void
squelch_noise_design(struct demod_state* d, const dsd_demod_squelch_plan_key* k, dsd_noise_squelch_plan* plan) {
    const float* taps = k->taps_len > 0 ? d->channel_lpf_plan_taps : NULL;
    DSD_MEMSET(plan, 0, sizeof *plan);
    if (k->step.enabled && !k->reader.enabled) {
        dsd_squelch_step_model* model = squelch_step_model_for(d, k);
        if (model != NULL) {
            (void)dsd_squelch_step_model_noise_plan(model, plan, taps, k->taps_len, k->rate_hz);
        }
        return;
    }
    dsd_noise_squelch_stage stages[DSD_NOISE_SQUELCH_MAX_STAGES];
    const int count = squelch_cascade_stages(k->passes, stages);
    if (!k->reader.enabled) {
        (void)dsd_noise_squelch_plan_design(plan, taps, k->taps_len, stages, count, k->rate_hz);
        return;
    }
    const dsd_squelch_reader_model* model = k->step.enabled ? NULL : squelch_reader_model_for(d, k);
    if (model != NULL) {
        (void)dsd_squelch_reader_model_noise_plan(model, plan, taps, k->taps_len, stages, count, k->rate_hz);
    }
}

/* The noise squelch takes the plan for the channel plan in force: the one it has, one kept from before (a scan
   alternating widths), or one designed now and kept. A plan that cannot be designed is not kept (that costs little). */
static void
squelch_noise_ensure_plan(struct demod_state* d) {
    const dsd_demod_squelch_plan_key k = squelch_plan_key_of(d);
    if (squelch_plan_key_same(&d->noise_plan, &k)) {
        return;
    }
    const dsd_noise_squelch_plan* kept = squelch_noise_cached_plan(d, &k);
    if (kept != NULL) {
        dsd_noise_squelch_set_plan(&d->noise_squelch, kept);
        d->noise_plan = k;
        return;
    }
    dsd_noise_squelch_plan plan;
    squelch_noise_design(d, &k, &plan);
    d->noise_plan_designs++;
    if (plan.valid) {
        squelch_noise_keep_plan(d, &k, &plan);
    }
    dsd_noise_squelch_set_plan(&d->noise_squelch, &plan);
    d->noise_plan = k;
}

/* The flag histories of the post-decimator and the resampler start over, closed: their next outputs map to samples of
   the channel just taken, not to flags left from before. */
static void
squelch_flag_histories_reset(struct demod_state* d) {
    DSD_MEMSET(d->post_flag_hist, DSD_SQUELCH_FLAG_CLOSED, sizeof(d->post_flag_hist));
    d->post_fallback_mid_flag = DSD_SQUELCH_FLAG_CLOSED;
    DSD_MEMSET(d->resamp_flag_hist, DSD_SQUELCH_FLAG_CLOSED, sizeof(d->resamp_flag_hist));
}

/* The tracker takes the context it runs in: a gap since it last ran (a stream open or restart, a reconnect, a spell
   under another squelch) is a stream boundary, which keeps the floor, closes the gate and starts the windows over, and a
   new context moves the floor (remembered for the context left, seeded from the cache for the one taken, or learned),
   and drops a hold a restart left on the context before. The first context it takes on a stream the IO layer opened
   (demod_state::squelch_new_stream, which level, off and digital blocks before it leave in place) holds a floor the
   cache seeds as a kept one is (dsd_squelch_floor_stream_restart()): the sample time its age counts stopped while no
   stream ran, so it is no fresher than a kept floor. A retune seeds it as before, the open's mark gone with it
   (dsd_demod_squelch_note_retune()). A live
   plan change is not a gap: the tracker takes it in squelch_floor_ensure_plan(). A floor kept through a gap ages like a
   cached one: past DSD_SQUELCH_FLOOR_STALE_S of sample time (the level squelch, digital traffic) it is learned again,
   neither kept nor stored for its channel with a fresh stamp. */
static void
squelch_auto_take_context(struct demod_state* d) {
    dsd_squelch_floor* t = &d->squelch_floor;
    /* A stream open's mark lasts until the tracker's first context on the reopened stream, whatever ran before it. */
    const int new_stream = d->squelch_new_stream;
    d->squelch_new_stream = 0;
    const int same =
        d->squelch_context_applied_set && dsd_squelch_floor_key_equal(&d->squelch_context_applied, &d->squelch_context);
    if (d->squelch_auto_ran && same) {
        return;
    }
    if (d->squelch_context_applied_set
        && d->squelch_cache.clock_s - d->squelch_floor_active_s > (double)DSD_SQUELCH_FLOOR_STALE_S) {
        dsd_squelch_floor_reset(t);
    }
    if (same) {
        dsd_squelch_floor_stream_restart(t);
    } else {
        dsd_squelch_floor_change_context(t, &d->squelch_cache,
                                         d->squelch_context_applied_set ? &d->squelch_context_applied : NULL,
                                         &d->squelch_context);
        if (new_stream && t->state != DSD_SQUELCH_FLOOR_LEARNING) {
            dsd_squelch_floor_stream_restart(t);
        }
    }
    squelch_flag_histories_reset(d);
    d->squelch_context_applied = d->squelch_context;
    d->squelch_context_applied_set = 1;
}

/* Run the tracker over the block's channel samples, one flag per sample into result_flags. Nothing is zeroed. */
static void
squelch_auto_run(struct demod_state* d) {
    dsd_squelch_floor* t = &d->squelch_floor;
    squelch_floor_ensure_plan(d);
    int margin = d->squelch_margin_db;
    if (margin < DSD_SQUELCH_MARGIN_MIN_DB) {
        margin = DSD_SQUELCH_MARGIN_MIN_DB;
    } else if (margin > DSD_SQUELCH_MARGIN_MAX_DB) {
        margin = DSD_SQUELCH_MARGIN_MAX_DB;
    }
    if (t->margin_db != margin) {
        dsd_squelch_floor_set_margin(t, margin);
    }
    squelch_auto_take_context(d);
    d->squelch_auto_ran = 1;
    dsd_squelch_floor_process(t, d->lowpassed, d->lp_len >> 1, d->result_flags);
    d->squelch_floor_active_s = d->squelch_cache.clock_s;
    d->result_flags_active = 1;
}

/* A NOISE setting runs the noise squelch on the FM monitor, or the M17 encoder's, whose channel plan has a band above
   voice; on an AM channel, one too narrow for the band (8 and 10 kHz NFM), or the 9600 bit/s FSK path (whose
   discriminator output is on the modem's fixed scale in hertz, not the radians the noise squelch is calibrated on), the tracker runs it as
   AUTO with the same N. */
static int
squelch_noise_wanted(struct demod_state* d) {
    if (d->squelch_mode != DSD_SQUELCH_MODE_NOISE
        || !(dsd_demod_analog_monitor_active(d) || dsd_demod_encoder_monitor_active(d)) || dsd_demod_am_active(d)) {
        return 0;
    }
    squelch_noise_ensure_plan(d);
    return d->noise_squelch.plan.valid;
}

/* The noise squelch takes the context it runs in: a gap since it last ran, or another context, starts it over (gate
   closed, filters and windows empty), and the flag histories with it. */
static void
squelch_noise_take_context(struct demod_state* d) {
    dsd_noise_squelch* t = &d->noise_squelch;
    int threshold = d->squelch_margin_db;
    if (threshold < DSD_SQUELCH_MARGIN_MIN_DB) {
        threshold = DSD_SQUELCH_MARGIN_MIN_DB;
    } else if (threshold > DSD_SQUELCH_MARGIN_MAX_DB) {
        threshold = DSD_SQUELCH_MARGIN_MAX_DB;
    }
    if (t->threshold_db != threshold) {
        dsd_noise_squelch_set_threshold(t, threshold);
    }
    const int same = d->noise_context_set && dsd_squelch_floor_key_equal(&d->noise_context, &d->squelch_context);
    if (d->squelch_noise_ran && same) {
        return;
    }
    dsd_noise_squelch_reset(t);
    squelch_flag_histories_reset(d);
    d->noise_context = d->squelch_context;
    d->noise_context_set = 1;
}

/* After the discriminator: run the noise squelch over the block's outputs, one flag per sample into result_flags.
   Nothing is zeroed. */
static void
squelch_noise_run(struct demod_state* d) {
    if (!d->squelch_noise_armed) {
        return;
    }
    d->squelch_noise_armed = 0;
    const int pairs = d->lp_len >> 1;
    if (pairs <= 0 || d->result_len != pairs || !d->lowpassed) {
        /* Not reachable: an FM monitor block makes one discriminator output per channel sample. Should it happen, the
           block plays and the squelch starts over. */
        if (d->result_len > 0) {
            DSD_MEMSET(d->result_flags, 0, (size_t)d->result_len);
        }
        d->squelch_noise_ran = 0;
        return;
    }
    dsd_noise_squelch_process(&d->noise_squelch, d->result, d->lowpassed, pairs, d->result_flags);
    d->squelch_noise_ran = 1;
}

/* The per-channel floors age with the stream's sample time in every mode, digital and level squelch included, so a
   floor cached before an hour on other traffic is stale when its channel comes back. */
static void
squelch_cache_age(struct demod_state* d) {
    const int rate = squelch_channel_rate_hz(d);
    if (rate > 0 && d->lowpassed && d->lp_len >= 2) {
        dsd_squelch_floor_cache_advance(&d->squelch_cache, (double)(d->lp_len >> 1) / (double)rate);
    }
}

/* The block's channel power, squelch gates and floors, on the channel filter's output. A streamed TETRA block
   (full_demod_tetra_stream_block()) measured its channel power before its AGC ran over that output. */
static void
full_demod_update_channel_state(struct demod_state* d, int streamed) {
    squelch_cache_age(d);
    if (!streamed && d->lowpassed && d->lp_len >= 2) {
        int n = (d->lp_len > 512) ? 512 : d->lp_len;
        /* mean_power() pools I and Q and takes their common mean out. An AM carrier sits at 0 Hz, so that mean is the
           carrier itself and what is left swings with its phase, A²(1 - sin 2φ)/4, down to nothing: the squelch chopped
           an AM channel as the carrier drifted. On AM the carrier is the signal, so its power is measured whole (the IQ
           DC block, which runs after this, is bypassed on AM for the same reason). */
        d->channel_pwr = dsd_demod_am_active(d) ? mean_square_iq(d->lowpassed, n) : mean_power(d->lowpassed, n, 1);
    }
    if (squelch_noise_wanted(d)) {
        /* The noise squelch gates per sample at the decoder's sink, from the discriminator's output (squelch_noise_run()
           after the demodulator): the block runs whole, and the level gate is off. */
        squelch_noise_take_context(d);
        d->squelch_noise_armed = 1;
        d->squelch_auto_ran = 0;
        d->result_flags_active = 1;
        d->channel_squelched = 0;
        d->squelch_gate_open = 1;
        return;
    }
    d->squelch_noise_armed = 0;
    d->squelch_noise_ran = 0;
    if (squelch_auto_wanted(d)) {
        /* The auto squelch gates per sample at the decoder's sink: the block runs whole, and the level gate is off. */
        squelch_auto_run(d);
        d->channel_squelched = 0;
        d->squelch_gate_open = 1;
        return;
    }
    d->squelch_auto_ran = 0;
    d->result_flags_active = 0;
    /* The level gate runs under a LEVEL setting only: an AUTO one off the analog monitor is off, whatever level the
       stream still holds from before it. */
    const float squelch_level =
        d->squelch_mode == DSD_SQUELCH_MODE_LEVEL ? d->channel_squelch_level.load(std::memory_order_relaxed) : 0.0f;
    if (d->lowpassed && d->lp_len > 0 && squelch_level > 0.0f && d->channel_pwr < squelch_level) {
        d->channel_squelched = 1;
        d->squelch_gate_open = 0;
        for (int k = 0; k < d->lp_len; k++) {
            d->lowpassed[k] = 0.0f;
        }
        if (squelch_level >= (float)DSD_SQUELCH_LEVEL_CLOSED) {
            /* Closed outright (issue #899): each sample flagged closed too, so a decoder that reads the flags (a
               dynamic squelch in its options) neither plays nor learns its gain from the zeros. */
            DSD_MEMSET(d->result_flags, DSD_SQUELCH_FLAG_CLOSED, (size_t)(d->lp_len >> 1));
            d->result_flags_active = 1;
        }
        return;
    }
    d->channel_squelched = 0;
    d->squelch_gate_open = 1;
}

static int
full_demod_emit_zero_cqpsk_symbols(struct demod_state* d) {
    if (!d->cqpsk_enable || !d->channel_squelched) {
        return 0;
    }
    int in_pairs = d->lp_len >> 1;
    int sps = dsd_cqpsk_timing_sps(d);
    int out_syms = (in_pairs + sps - 1) / sps;
    if (out_syms < 1) {
        out_syms = 1;
    } else if (out_syms > MAXIMUM_BUF_LENGTH) {
        out_syms = MAXIMUM_BUF_LENGTH;
    }
    for (int k = 0; k < out_syms; k++) {
        d->result[k] = 0.0f;
    }
    d->result_len = out_syms;
    if (d->tetra_chain) {
        /* The matched filter does not run on a closed block, so at reopen its history would span the gap: it starts
           over. Nothing runs it until then, so starting it over now is the same. */
        tetra_rrc_reset_state(d);
    }
    return 1;
}

static void
full_demod_debug_post_agc(const float* iq, int len) {
    static int call_count = 0;
    if (!debug_cqpsk_enabled() || (++call_count % 50) != 0 || len < 8) {
        return;
    }
    float mag_sum = 0.0f;
    float max_env = 0.0f;
    int pairs = len >> 1;
    int limit = (pairs < 100) ? pairs : 100;
    for (int k = 0; k < limit; k++) {
        float I = iq[(k << 1)];
        float Q = iq[(k << 1) + 1];
        float mag = sqrtf(I * I + Q * Q);
        mag_sum += mag;
        if (mag > max_env) {
            max_env = mag;
        }
    }
    float avg_mag = mag_sum / (float)limit;
    DSD_FPRINTF(stderr, "[POST-AGC] avg_mag:%.3f max_env:%.3f samples:%d\n", avg_mag, max_env, pairs);
}

static void
full_demod_debug_op25_state(const struct demod_state* d, int pre_len) {
    static int call_count = 0;
    if (!debug_cqpsk_enabled() || (++call_count % 50) != 0) {
        return;
    }
    const dsd_costas_loop_state_t* c = &d->costas_state;
    const dsd_fll_band_edge_state_t* f = &d->fll_band_edge_state;
    const ted_state_t* ted = &d->ted_state;
    const float kTwoPi = 6.28318530717958647692f;
    float fll_be_freq_hz = f->freq * ((float)d->complex_rate / kTwoPi);
    int sym_rate = (d->ted_sps > 0 && d->complex_rate > 0) ? (d->complex_rate / d->ted_sps) : 4800;
    float costas_freq_hz = c->freq * ((float)sym_rate / kTwoPi);
    float ted_lock = (ted->lock_count > 0) ? (ted->lock_accum / (float)ted->lock_count) : 0.0f;
    DSD_FPRINTF(stderr,
                "[OP25] in:%d out:%d omega:%.3f ted_gain:%.3f ted_lock:%.3f fll_be_freq:%.1fHz "
                "costas_freq:%.1fHz phase:%.3f\n",
                pre_len / 2, d->lp_len / 2, ted->omega, d->ted_effective_gain, ted_lock, fll_be_freq_hz, costas_freq_hz,
                c->phase);
    if (d->lp_len < 8) {
        return;
    }
    const float* iq = d->lowpassed;
    DSD_FPRINTF(stderr, "[IQ] ");
    for (int k = 0; k < 4 && k < (d->lp_len >> 1); k++) {
        float I = iq[(k << 1)];
        float Q = iq[(k << 1) + 1];
        float phase_deg = atan2f(Q, I) * 57.2957795f;
        float mag = sqrtf(I * I + Q * Q);
        DSD_FPRINTF(stderr, "(%.2f,%.2f|%.0f°,%.2f) ", I, Q, phase_deg, mag);
    }
    DSD_FPRINTF(stderr, "\n");
}

/* What a streamed TETRA block (full_demod_tetra_stream_block()) leaves: the channel filter's output (after the AGC) and
   the FLL's, and the carrier loops' state from before the block, which a closed squelch gate puts back. */
namespace {

struct tetra_stream_block {
    float* channel;
    int channel_pairs;
    float* out;
    int out_pairs;
    int in_pairs;
    dsd_fll_band_edge_state_t fll_before;
    float agc_before;
};

/* Where a streamed block stands: its input (x), the channel filter's output (y) and the matched filter's (z), how far
   each has come, and the channel samples kept before the AGC for the block's channel power. */
struct tetra_stream_cursor {
    float* x;
    float* y;
    float* z;
    int in_pos;
    int y_len;
    int z_len;
    float probe[512];
    int probe_len;
};

} // namespace

/* Whether a block runs streamed (full_demod_tetra_stream_block()): the chain active on CQPSK with the FLL, a block with
   samples, and the channel and matched filter designed (which the predicate checked). Leaves the transfer sub-block's
   length in *sub. */
static int
tetra_stream_block_runs(struct demod_state* d, int* sub) {
    if (!d->tetra_chain || !d->cqpsk_enable || d->mode_demod == &raw_demod || !d->lowpassed || d->lp_len < 2) {
        return 0;
    }
    channel_lpf_ensure_plan(d);
    *sub = tetra_subblock_len(d);
    if (d->channel_lpf_plan_taps_len < 3 || *sub <= 0 || !tetra_rrc_ensure(d, tetra_effective_sps(d))) {
        return 0; /* not reachable: the predicate checked the design and the sps */
    }
    if (d->tetra_sub_pos < 0 || d->tetra_sub_pos >= *sub) {
        d->tetra_sub_pos = 0; /* not reachable: the position stays within its sub-block */
    }
    return 1;
}

/* The channel filter over one piece: the outputs it made at @p ys. */
static int
tetra_stream_channel(struct demod_state* d, const float* xs, int seg, float* ys, int out_cap) {
    const int made = simd_fir_complex_apply(xs, seg, ys, out_cap, d->channel_lpf_hist_i, d->channel_lpf_hist_q,
                                            DSD_CHANNEL_LPF_HIST_LEN, &d->channel_lpf_pending, d->channel_lpf_plan_taps,
                                            d->channel_lpf_plan_taps_len);
    if (made >= 0) {
        return made;
    }
    /* Not reachable (channel_lpf_apply()): the filter starts over and the piece passes unfiltered. Its sub-block
       position stays (channel_lpf_reset_state() would clear it). */
    DSD_MEMSET(d->channel_lpf_hist_i, 0, sizeof(d->channel_lpf_hist_i));
    DSD_MEMSET(d->channel_lpf_hist_q, 0, sizeof(d->channel_lpf_hist_q));
    d->channel_lpf_pending = 0;
    DSD_MEMCPY(ys, xs, (size_t)seg * 2U * sizeof(float));
    return seg;
}

/* The matched filter over one piece's channel output: the outputs it made at @p zs. */
static int
tetra_stream_matched(struct demod_state* d, const float* ys, int made, float* zs, int out_cap) {
    const int out =
        simd_fir_complex_apply(ys, made, zs, out_cap, d->tetra_rrc_hist_i, d->tetra_rrc_hist_q, DSD_TETRA_RRC_HIST_LEN,
                               &d->tetra_rrc_pending, d->tetra_rrc_taps, d->tetra_rrc_taps_len);
    if (out >= 0) {
        return out;
    }
    /* Not reachable (tetra_rrc_apply()): the matched filter starts over and the piece makes no samples. */
    tetra_rrc_reset_state(d);
    return 0;
}

/* One piece of @p seg samples: mixer, channel LPF, AGC, matched filter and FLL, each on what the stage before made. */
static void
tetra_stream_piece(struct demod_state* d, tetra_stream_cursor* c, int seg) {
    const int cap = DSD_DEMOD_WORKBUF_LENGTH / 2;
    float* xs = c->x + (size_t)c->in_pos * 2U;
    dsd_tetra_premix_block(&d->fll_band_edge_state, xs, seg);
    float* ys = c->y + (size_t)c->y_len * 2U;
    const int made = tetra_stream_channel(d, xs, seg, ys, cap - c->y_len);
    for (int k = 0; k < made * 2 && c->probe_len < 512; k++) {
        c->probe[c->probe_len++] = ys[k];
    }
    d->lowpassed = ys;
    d->lp_len = made * 2;
    cqpsk_rms_agc(d);
    /* The matched filter writing the input's own buffer stays behind what the block still has to read. */
    float* zs = c->z + (size_t)c->z_len * 2U;
    const int z_cap = (c->z == c->x) ? (c->in_pos + seg - c->z_len) : (cap - c->z_len);
    const int made2 = tetra_stream_matched(d, ys, made, zs, z_cap);
    d->lowpassed = zs;
    d->lp_len = made2 * 2;
    op25_fll_band_edge_cc(d);
    c->y_len += made;
    c->z_len += made2;
    c->in_pos += seg;
}

/*
 * The TETRA chain's block in pieces cut at its transfer sub-block boundaries (DSD_TETRA_SUBBLOCK_SYMBOLS, counted by
 * demod_state::tetra_sub_pos): each piece runs the mixer, the channel LPF, the AGC, the matched filter and the FLL
 * (tetra_stream_piece()), and a piece that ends on a boundary decides the FLL's gear (dsd_fll_band_edge_tetra_boundary())
 * and moves its residual into the mixer (dsd_fll_band_edge_transfer()), which the next piece mixes with. Every stage
 * streams with a fixed lag, so the FLL has taken the same samples at every boundary however the input was cut into
 * blocks, and the chain's output does not depend on the cut. The rest of a block after its last boundary runs too; its
 * transfer waits for the next boundary, in a later block.
 *
 * The squelch gate is still the block's: full_demod_update_channel_state() decides it on channel_pwr, which this
 * measures as on a whole block, over the first 256 channel samples before the AGC. The pieces run first, as for an
 * open gate; a closed one puts the loops back (tetra_stream_block_close()). It runs while the chain is active on CQPSK
 * with the FLL; the raw CQPSK demodulator runs no FLL, so nothing transfers and its block runs whole.
 *
 * Returns 0, with nothing touched, for a block it does not run.
 */
static int
full_demod_tetra_stream_block(struct demod_state* d, tetra_stream_block* r) {
    /* Defined on every return, so the caller reads no indeterminate field whichever way the gate goes. */
    r->channel = NULL;
    r->channel_pairs = 0;
    r->out = NULL;
    r->out_pairs = 0;
    r->in_pairs = 0;
    r->agc_before = 0.0f;
    int sub = 0;
    if (!tetra_stream_block_runs(d, &sub)) {
        return 0;
    }
    dsd_fll_band_edge_state_t* f = &d->fll_band_edge_state;
    r->fll_before = *f;
    r->agc_before = d->cqpsk_agc_avg;
    const float pre_limit = dsd_tetra_pre_limit_rad(d->complex_rate);
    const int n = d->lp_len >> 1;
    /* The channel filter writes the work buffer the input is not in, the matched filter the other one, as on a whole
       block. When that is the input's own buffer it writes behind what the block still has to read (a filter makes no
       more outputs than it took samples since the block began), and its output capacity holds it there. */
    tetra_stream_cursor c;
    c.x = d->lowpassed;
    c.y = (c.x == d->hb_workbuf) ? d->timing_buf : d->hb_workbuf;
    c.z = (c.y == d->hb_workbuf) ? d->timing_buf : d->hb_workbuf;
    c.in_pos = 0;
    c.y_len = 0;
    c.z_len = 0;
    c.probe_len = 0;
    while (c.in_pos < n) {
        const int seg = (sub - d->tetra_sub_pos < n - c.in_pos) ? sub - d->tetra_sub_pos : n - c.in_pos;
        tetra_stream_piece(d, &c, seg);
        d->tetra_sub_pos += seg;
        if (d->tetra_sub_pos >= sub) {
            dsd_fll_band_edge_tetra_boundary(f);
            dsd_fll_band_edge_transfer(f, pre_limit);
            d->tetra_sub_pos = 0;
        }
    }
    if (c.probe_len >= 2) {
        d->channel_pwr = mean_power(c.probe, c.probe_len, 1);
    }
    r->channel = c.y;
    r->channel_pairs = c.y_len;
    r->out = c.z;
    r->out_pairs = c.z_len;
    r->in_pairs = n;
    /* The block is the channel filter's output until the gate is decided. */
    d->lowpassed = c.y;
    d->lp_len = c.y_len * 2;
    return 1;
}

/* A streamed block the gate opened goes on from the FLL's output. */
static void
tetra_stream_block_open(struct demod_state* d, const tetra_stream_block* r) {
    full_demod_debug_post_agc(r->channel, r->channel_pairs * 2);
    d->lowpassed = r->out;
    d->lp_len = r->out_pairs * 2;
}

/* A streamed block the gate closed runs as a closed whole block does: the mixer and the channel LPF advanced, nothing
   after them did. The FLL (its transfers with it) and the AGC average go back to where they were, the mixer's phasor
   to the rotation a whole block makes at that frequency, and full_demod_emit_zero_cqpsk_symbols() starts the matched
   filter over. */
static void
tetra_stream_block_close(struct demod_state* d, const tetra_stream_block* r) {
    dsd_fll_band_edge_state_t* f = &d->fll_band_edge_state;
    *f = r->fll_before;
    dsd_tetra_premix_skip(f, r->in_pairs);
    d->cqpsk_agc_avg = r->agc_before;
}

static void
full_demod_run_cqpsk_chain(struct demod_state* d, int streamed) {
    if (!d->cqpsk_enable || d->channel_squelched) {
        return;
    }
    int pre_len = d->lp_len;
    if (!streamed) {
        cqpsk_rms_agc(d);
        full_demod_debug_post_agc(d->lowpassed, d->lp_len);
        if (d->tetra_chain) {
            tetra_rrc_apply(d);
        }
        if (d->mode_demod == &raw_demod) {
            cqpsk_diff_phasor(d);
            return;
        }
        pre_len = d->lp_len;
        op25_fll_band_edge_cc(d);
        if (d->tetra_chain) {
            /* Not reachable: the chain's blocks with an FLL run streamed (full_demod_tetra_stream_block()). Should one
               run whole, the FLL's residual moves into the mixer after it, up to its bound. */
            dsd_fll_band_edge_transfer(&d->fll_band_edge_state, dsd_tetra_pre_limit_rad(d->complex_rate));
        }
    }
    op25_gardner_cc(d);
    op25_diff_phasor_cc(d);
    op25_costas_loop_cc(d);
    full_demod_debug_op25_state(d, pre_len);
}

static void
full_demod_run_non_cqpsk_chain(struct demod_state* d) {
    if (d->cqpsk_enable || d->channel_squelched) {
        return;
    }
    int fsk_direct_output = (d->output_kind == DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR);
    iq_dc_block(d);
    if (fsk_direct_output) {
        return;
    }
}

/* Optional I/Q image suppression before the discriminator. Never under the AM detector (dsd_demod_iq_balance_active()):
   its estimate reads a carrier at 0 Hz, whose I/Q is a fixed phasor, as a full image and subtracts the wanted signal
   with it; the estimate then holds where it was. */
static void
full_demod_apply_iq_balance(struct demod_state* d) {
    if (!dsd_demod_iq_balance_active(d) || d->channel_squelched || !d->lowpassed || d->lp_len < 2) {
        return;
    }
    double s2r = 0.0, s2i = 0.0, p2 = 0.0;
    int N = d->lp_len >> 1;
    const float* iq = d->lowpassed;
    for (int n = 0; n < N; n++) {
        double I = (double)iq[(size_t)(n << 1) + 0];
        double Q = (double)iq[(size_t)(n << 1) + 1];
        s2r += I * I - Q * Q;
        s2i += 2.0 * I * Q;
        p2 += I * I + Q * Q;
    }
    if (p2 <= 1e-9) {
        p2 = 1e-9;
    }
    float er = d->iqbal_alpha_ema_r;
    float ei = d->iqbal_alpha_ema_i;
    float ar = (float)(s2r / p2);
    float ai = (float)(s2i / p2);
    float ema_alpha = d->iqbal_alpha_ema_a > 0.0f ? d->iqbal_alpha_ema_a : 0.2f;
    er += ema_alpha * (ar - er);
    ei += ema_alpha * (ai - ei);
    d->iqbal_alpha_ema_r = er;
    d->iqbal_alpha_ema_i = ei;
    float thr = d->iqbal_thr > 0.0f ? d->iqbal_thr : 0.02f;
    if ((er * er + ei * ei) < (thr * thr)) {
        return;
    }
    float* out = d->lowpassed;
    for (int n = 0; n < N; n++) {
        float I = out[(size_t)(n << 1) + 0];
        float Q = out[(size_t)(n << 1) + 1];
        float tI = er * I + ei * Q;
        float tQ = -er * Q + ei * I;
        out[(size_t)(n << 1) + 0] = I - tI;
        out[(size_t)(n << 1) + 1] = Q - tQ;
    }
}

/* The voice lane's de-emphasis coefficient for the rate the discriminator runs at and the time constant asked for,
   made again only when either moved. */
void
dsd_demod_voice_lane_track_coefficient(struct demod_state* d) {
    if (d->voice_lane_coef_rate_hz == d->complex_rate && d->voice_lane_coef_tau_us == d->voice_lane_tau_us) {
        return;
    }
    d->voice_lane_deemph_a = dsd_demod_deemph_alpha(d->complex_rate, d->voice_lane_tau_us);
    d->voice_lane_coef_rate_hz = d->complex_rate;
    d->voice_lane_coef_tau_us = d->voice_lane_tau_us;
}

/* The voice lane's discriminator over the block's samples into voice_result (issue #518): the phase step per sample
   less the slow carrier centring, the modem's own computation ahead of its fixed scale, from where the modem stood
   before this block (@p modem, its state then), so the lane is the modem's centred output in every case: a reset, a new
   configuration or the lane turning on mid-stream. Then the FM monitor's output scale for the rate the discriminator
   runs at (DSD_DEMOD_MONITOR_OUTPUT_SCALE) and the lane's de-emphasis. So EDACS analog voice reads at the monitor
   audio's level, and its de-emphasis is the one dsd_demod_deemph_compensation() makes up. It runs beside the modem,
   never inside it, so the modem's loop, which every FSK digital decode runs, stays as it was. */
static void
voice_lane_run(struct demod_state* d, const dsd_fsk_modem_state* modem) {
    const int rate_hz = d->complex_rate > 0 ? d->complex_rate : 48000;
    const float scale =
        (float)(DSD_DEMOD_MONITOR_OUTPUT_SCALE * ((double)rate_hz / DSD_DEMOD_MONITOR_SCALE_REFERENCE_HZ)
                * (d->deemph_scale > 0.0 ? d->deemph_scale : 1.0));
    const float alpha = d->voice_lane_deemph_a < 1.0f ? d->voice_lane_deemph_a : 1.0f;
    const int deemph = alpha > 0.0f;
    const float* iq = d->lowpassed;
    float* v = d->voice_result;
    int have_prev = modem->have_prev;
    float prev_i = modem->prev_i;
    float prev_q = modem->prev_q;
    float dc = modem->dc_est;
    float avg = d->voice_lane_deemph_avg;
    for (int n = 0; n < d->result_len; n++) {
        const float cur_i = iq[(size_t)(n << 1) + 0];
        const float cur_q = iq[(size_t)(n << 1) + 1];
        float centred = 0.0f;
        if (have_prev) {
            const float re = cur_i * prev_i + cur_q * prev_q;
            const float im = cur_q * prev_i - cur_i * prev_q;
            const float freq = phase_delta_small_angle_or_atan2(im, re);
            dc += 0.00025f * (freq - dc);
            centred = freq - dc;
        }
        have_prev = 1;
        prev_i = cur_i;
        prev_q = cur_q;
        const float x = centred * scale;
        if (deemph) {
            avg += (x - avg) * alpha;
            v[n] = avg;
        } else {
            v[n] = x;
        }
    }
    d->voice_lane_deemph_avg = avg;
}

static int
full_demod_handle_fsk_output(struct demod_state* d) {
    if (d->output_kind != DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR) {
        return 0;
    }
    d->voice_lane_active = d->voice_lane_enabled ? 1 : 0;
    if (d->voice_lane_active) {
        /* On a squelched block too: the compensation the block publishes is the coefficient's at this rate. */
        dsd_demod_voice_lane_track_coefficient(d);
    }
    int in_pairs = d->lp_len >> 1;
    if (d->channel_squelched) {
        dsd_fsk_modem_reset(&d->fsk_modem_state);
        d->result_len = in_pairs < MAXIMUM_BUF_LENGTH ? in_pairs : MAXIMUM_BUF_LENGTH;
        for (int i = 0; i < d->result_len; i++) {
            d->result[i] = 0.0f;
        }
        if (d->voice_lane_active) {
            /* Silence, and the lane's de-emphasis starts over with the modem. */
            DSD_MEMSET(d->voice_result, 0, (size_t)d->result_len * sizeof(float));
            d->voice_lane_deemph_avg = 0.0f;
        }
    } else if (d->voice_lane_active) {
        /* Where the modem stands before the block: the lane runs its discriminator on from there. */
        const dsd_fsk_modem_state modem = d->fsk_modem_state;
        d->result_len = dsd_fsk_modem_discriminator_process(&d->fsk_modem_state, d->lowpassed, d->lp_len, d->result,
                                                            MAXIMUM_BUF_LENGTH);
        voice_lane_run(d, &modem);
    } else {
        d->result_len = dsd_fsk_modem_discriminator_process(&d->fsk_modem_state, d->lowpassed, d->lp_len, d->result,
                                                            MAXIMUM_BUF_LENGTH);
    }
    return 1;
}

static void
full_demod_debug_cqpsk_symbols(const struct demod_state* d) {
    static unsigned int call_count = 0;
    static int hist_p3 = 0, hist_p1 = 0, hist_m1 = 0, hist_m3 = 0, hist_other = 0;
    static int hist_samples = 0;
    static double evm_err_acc = 0.0;
    static double evm_ref_acc = 0.0;
    static int evm_count = 0;
    if (!debug_cqpsk_enabled()) {
        return;
    }
    const float* syms = d->result;
    for (int k = 0; k < d->result_len; k++) {
        float s = syms[k];
        float ideal = 0.0f;
        if (s > 2.0f) {
            hist_p3++;
            ideal = 3.0f;
        } else if (s > 0.0f) {
            hist_p1++;
            ideal = 1.0f;
        } else if (s > -2.0f) {
            hist_m1++;
            ideal = -1.0f;
        } else {
            hist_m3++;
            ideal = -3.0f;
        }
        hist_samples++;
        double err = (double)s - (double)ideal;
        evm_err_acc += err * err;
        evm_ref_acc += (double)ideal * (double)ideal;
        evm_count++;
    }
    if ((++call_count % 25) != 0 || hist_samples <= 0) {
        return;
    }
    float total = (float)hist_samples;
    DSD_FPRINTF(stderr, "[SYM] +3:%.1f%% +1:%.1f%% -1:%.1f%% -3:%.1f%% (n=%d)\n", 100.0f * hist_p3 / total,
                100.0f * hist_p1 / total, 100.0f * hist_m1 / total, 100.0f * hist_m3 / total, hist_samples);
    if (evm_count > 0 && evm_ref_acc > 1e-9) {
        double mse = evm_err_acc / (double)evm_count;
        double ref_pwr = evm_ref_acc / (double)evm_count;
        double ref_rms = sqrt(ref_pwr);
        double bias = dsd_rtl_stream_metrics_hook_snr_bias_evm();
        /* On the CQPSK SNR meter's Es/N0 scale, not against ref_pwr (5, the levels' mean power, which read about
           4.9 dB above the meter on any channel). The RMS AGC ahead of the timing loop leaves the I/Q error about the
           four points almost all tangential, and a tangential error of variance v reads (4/pi)^2 * v in these level
           units, so the meter's ratio is (16/pi^2) / mse. EVM is measured against the same reference, so before the
           bias SNR = -20*log10(EVM/100); the line names the bias it takes off the SNR (EVM keeps it).
           IO_RTL_CQPSK_DEBUG_SNR holds the SNR to the meter and the fields to each other. */
        const double meter_scale = 16.0 / (3.14159265358979323846 * 3.14159265358979323846);
        double evm_pct = sqrt(mse / meter_scale) * 100.0;
        double snr_db = (mse > 1e-12) ? 10.0 * log10(meter_scale / mse) - bias : 99.0;
        DSD_FPRINTF(stderr, "[CQPSK] EVM:%.2f%% SNR:%.1f dB bias:%.1f dB ref_rms:%.2f n:%d\n", evm_pct, snr_db, bias,
                    ref_rms, evm_count);
    }
    hist_p3 = hist_p1 = hist_m1 = hist_m3 = hist_other = 0;
    hist_samples = 0;
    evm_err_acc = 0.0;
    evm_ref_acc = 0.0;
    evm_count = 0;
}

static void
full_demod_run_output_demod(struct demod_state* d) {
    if (d->cqpsk_enable) {
        qpsk_differential_demod(d);
        full_demod_debug_cqpsk_symbols(d);
    } else if (d->mode_demod == &dsd_am_demod && !dsd_demod_am_active(d)) {
        /* A typed digital scan row's profile on an AM session: its signal is FM, so the discriminator reads it as under
           -fA, and the AM detector's carrier estimate is left for the monitor's return (a family switch, which resets
           it). The audio chain after it is the AM session's, not -fA's: AM runs no de-emphasis, so the row's
           discriminator output is not de-emphasized, as on a digital open, where -fA's FM monitor de-emphasizes it. */
        dsd_fm_demod(d);
    } else {
        d->mode_demod(d);
    }
}

/* A block that runs the post-demod decimator with another factor, rate_out or path than the block before (the factor
   and rate a replay's rate chain sets, the path the polyphase allocation decides) starts it over: its state holds
   samples at the old rate, or belongs to the other path. */
static void
post_decim_track_state_key(struct demod_state* d, int decim) {
    const int fallback = d->post_polydecim_enabled ? 0 : 1;
    if (d->post_decim_state_M == decim && d->post_decim_state_rate_out == d->rate_out
        && d->post_decim_state_fallback == fallback) {
        return;
    }
    post_decim_reset_state(d);
    d->post_decim_state_M = decim;
    d->post_decim_state_rate_out = d->rate_out;
    d->post_decim_state_fallback = fallback;
}

/* The fallback when the polyphase decimator cannot be allocated: a one-pole low-pass, then the mean of each decim
   samples. Both carry their state across blocks: the one-pole starts from the first sample after a reset and then runs
   on, and a group a block leaves part-filled is completed by the next one. */
static void
post_decim_run_fallback(struct demod_state* d, int decim) {
    const int n = d->result_len > 0 ? d->result_len : 0;
    if (n == 0) {
        d->result_len = 0;
        return;
    }
    int Fs = (d->rate_out > 0) ? d->rate_out : 48000;
    double fc = 0.2 * ((double)Fs / (double)decim);
    if (fc < 50.0) {
        fc = 50.0;
    }
    double a = 1.0 - exp(-2.0 * 3.14159265358979323846 * fc / (double)Fs);
    if (a < 0.0) {
        a = 0.0;
    } else if (a > 1.0) {
        a = 1.0;
    }
    float alpha_f = clamp_float((float)a, 0.0f, 1.0f);
    float y = d->post_fallback_lp_y;
    if (!d->post_fallback_lp_valid) {
        y = d->result[0];
        d->post_fallback_lp_valid = 1;
    }
    for (int k = 0; k < n; k++) {
        float x = d->result[k];
        y += (x - y) * alpha_f;
        d->result[k] = y;
    }
    d->post_fallback_lp_y = y;
    d->result_len = boxcar_decimate_stream(d->result, n, decim, &d->post_fallback_box_acc, &d->post_fallback_box_phase);
}

/* The auto squelch's flags through the polyphase decimator, in place, before it runs (from its phase): each output
   takes the flag of the input at or just before its filter's centre, K/2 samples back. */
static void
post_decim_map_flags_polyphase(struct demod_state* d, int in_len) {
    if (!d->post_polydecim_enabled || !d->post_polydecim_taps || !d->post_polydecim_hist || in_len <= 0) {
        return;
    }
    const int M = d->post_polydecim_M;
    const int delay = d->post_polydecim_K / 2 < 31 ? d->post_polydecim_K / 2 : 31;
    uint8_t* flags = d->result_flags;
    int phase = d->post_polydecim_phase;
    int head = d->post_flag_head;
    int out_len = 0;
    for (int n = 0; n < in_len; n++) {
        d->post_flag_hist[head] = flags[n];
        head = (head + 1) & 31;
        if (++phase < M) {
            continue;
        }
        phase -= M;
        flags[out_len++] = d->post_flag_hist[(head + 31 - delay) & 31];
    }
    d->post_flag_head = head;
}

/* The same through the fallback, before it runs: each group's output takes the flag of the group's middle sample. */
static void
post_decim_map_flags_fallback(struct demod_state* d, int in_len, int decim) {
    uint8_t* flags = d->result_flags;
    int count = d->post_fallback_box_phase;
    uint8_t mid = d->post_fallback_mid_flag;
    int out_len = 0;
    for (int n = 0; n < in_len; n++) {
        if (count == (decim - 1) / 2) {
            mid = flags[n];
        }
        if (++count < decim) {
            continue;
        }
        flags[out_len++] = mid;
        count = 0;
    }
    d->post_fallback_mid_flag = mid;
}

/* Decimate the audio by post_downsample, streaming on either path: the block publishes the outputs its samples
   complete, 0 included (a block shorter than what the next output still needs makes none and its samples wait in the
   decimator's state), so the output does not depend on where the blocks are cut. */
static void
full_demod_apply_post_audio_decimation(struct demod_state* d) {
    if (d->cqpsk_enable || d->post_downsample <= 1) {
        return;
    }
    const int decim = d->post_downsample;
    audio_polydecim_ensure(d, decim);
    post_decim_track_state_key(d, decim);
    if (d->post_polydecim_enabled) {
        if (d->result_flags_active) {
            post_decim_map_flags_polyphase(d, d->result_len);
        }
        const int out_n = audio_polydecim_process(d, d->result, d->result_len, d->timing_buf);
        if (out_n > 0) {
            DSD_MEMCPY(d->result, d->timing_buf, (size_t)out_n * sizeof(float));
        }
        d->result_len = out_n > 0 ? out_n : 0;
        return;
    }
    if (d->result_flags_active && d->result_len > 0) {
        post_decim_map_flags_fallback(d, d->result_len, decim);
    }
    post_decim_run_fallback(d, decim);
}

/* demod_state::deemph_scale over the block, behind the filters and the DC blocker, which so run as an open leaves them. */
static void
full_demod_apply_deemph_scale(struct demod_state* d) {
    const float scale = (float)d->deemph_scale;
    float* res = assume_aligned_ptr(d->result, DSD_NEO_ALIGN);
    for (int i = 0; i < d->result_len; i++) {
        res[i] *= scale;
    }
}

static void
full_demod_apply_audio_post_filters(struct demod_state* d) {
    if (!d->cqpsk_enable) {
        if (d->deemph) {
            deemph_filter(d);
        }
        audio_lpf_filter(d);
        if (d->dc_block) {
            dc_block_filter(d);
        }
        if (d->deemph_scale > 0.0) {
            full_demod_apply_deemph_scale(d);
        }
        if (d->rate_out2 > 0) {
            low_pass_real(d);
        }
    }
}

static void
full_demod_apply_squelch_envelope(struct demod_state* d) {
    if (d->cqpsk_enable) {
        return;
    }
    float env = d->squelch_env;
    float target = d->squelch_gate_open ? 1.0f : 0.0f;
    float alpha = d->squelch_gate_open ? (d->squelch_env_attack > 0.0f ? d->squelch_env_attack : 0.125f)
                                       : (d->squelch_env_release > 0.0f ? d->squelch_env_release : 0.03125f);
    env = clamp_float(env + alpha * (target - env), 0.0f, 1.0f);
    d->squelch_env = env;
    for (int k = 0; k < d->result_len; k++) {
        d->result[k] = d->result[k] * env;
    }
}

/**
 * @brief Full demodulation pipeline for one block.
 */
void
full_demod(struct demod_state* d) {
    /* Only an FSK discriminator block with the lane asked for makes it (full_demod_handle_fsk_output()). */
    d->voice_lane_active = 0;
    full_demod_apply_halfband_decimation(d);
    full_demod_apply_live_step(d);
    full_demod_test_post_step_tap(d);
    dsd_demod_update_tetra_chain(d);
    tetra_stream_block streamed_block;
    const int streamed = full_demod_tetra_stream_block(d, &streamed_block);
    if (!streamed) {
        full_demod_tetra_premix(d);
        channel_lpf_apply(d);
    }
    if (full_demod_front_end_empty(d)) {
        return;
    }
    full_demod_update_channel_state(d, streamed);
    if (streamed) {
        if (d->channel_squelched) {
            tetra_stream_block_close(d, &streamed_block);
        } else {
            tetra_stream_block_open(d, &streamed_block);
        }
    }
    if (full_demod_drain_uplink_on_squelch(d) || full_demod_emit_zero_cqpsk_symbols(d)) {
        return;
    }
    full_demod_run_cqpsk_chain(d, streamed);
    full_demod_run_non_cqpsk_chain(d);
    full_demod_apply_iq_balance(d);
    if (full_demod_handle_fsk_output(d)) {
        return;
    }
    full_demod_run_output_demod(d);
    squelch_noise_run(d);
    if (d->mode_demod == &raw_demod) {
        return;
    }
    full_demod_apply_post_audio_decimation(d);
    full_demod_apply_audio_post_filters(d);
    full_demod_apply_squelch_envelope(d);
}
