// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief RTL-SDR metrics, spectrum diagnostics, and auto-PPM helpers.
 *
 * Houses auto-PPM supervision state, spectrum and carrier diagnostics, and the
 * public query/toggle helpers used by the UI and protocol code.
 */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <dsd-neo/dsp/costas.h>
#include <dsd-neo/dsp/demod_state.h>
#include <dsd-neo/dsp/ted.h>
#include <dsd-neo/io/rtl_metrics.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/runtime/config.h>
#include <mutex>
#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
#include <numeric> /* the spectrum-hold test hook */
#endif
#include <stddef.h>
#include <stdint.h>

#include "rtl_fft_cache.h"
#include "rtl_finite.h"
#include "rtl_spectrum_kernels.h"
#include "rtl_stream_shared.hpp"
#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
#include "rtl_stream_test_support.h"
#include "rtl_test_hook.h"
#endif

#if defined(_MSC_VER)
#define DSD_RTL_SPECTRUM_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define DSD_RTL_SPECTRUM_NOINLINE __attribute__((noinline))
#else
#define DSD_RTL_SPECTRUM_NOINLINE
#endif

/* Spectrum capture and carrier diagnostics shared with RTL orchestrator. */
static const int kSpecMaxN = 1024; /* Max FFT size (power of two) */

/* The smoothed bins, which rtl_stream_spectrum_get() hands out on any thread (the frontends' spectrum, the autogain
 * gate). The demod thread, the only writer, folds each new frame out of place, from its last frame into a buffer no
 * reader holds, then makes that buffer current (g_spec_cur); a reader holds the current buffer (g_spec_holds) while it
 * copies it. So no buffer is written while it is read, and publishing a frame copies nothing. Should every buffer but
 * the current one be held, the frame goes to the writer's own buffer and the next one is published. */
namespace {
struct rtl_spec_frame {
    float db[kSpecMaxN];
    int n;
    int rate_hz;
};
} // namespace

static const int kSpecFrames = 4;
static rtl_spec_frame g_spec_frames[kSpecFrames];
static std::atomic<int> g_spec_holds[kSpecFrames];
static std::atomic<int> g_spec_cur{-1}; /* none yet */
/* Demod thread only: its own buffer, and the frame it folded last (the one the next blends with, and the bins the
 * peak search reads). */
static rtl_spec_frame g_spec_writer;
static const rtl_spec_frame* g_spec_last = &g_spec_writer;
static bool g_spec_seed = true;
#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
static RtlTestHook<> g_test_spectrum_pin_hook;

extern "C" void
rtl_metrics_test_spectrum_set_pin_hook(void (*hook)(void*), void* ctx) {
    g_test_spectrum_pin_hook.set(hook, ctx);
}

extern "C" int
rtl_metrics_test_spectrum_hold_count(void) {
    return std::accumulate(g_spec_holds, g_spec_holds + kSpecFrames, 0, [](int holds, const std::atomic<int>& count) {
        return holds + count.load(std::memory_order_seq_cst);
    });
}
#endif
static std::atomic<int> g_spec_N{256}; /* default N */
std::atomic<double> g_spec_peak_db{-100.0};
std::atomic<double> g_spec_snr_db{-100.0};
/* Carrier diagnostics (updated alongside spectrum) */
static std::atomic<double> g_cfo_nco_hz{0.0};
std::atomic<double> g_resid_cfo_phase_hz{0.0};
static std::atomic<int> g_carrier_lock{0};
static std::atomic<int> g_nco_q15{0};
static std::atomic<int> g_demod_rate_hz{0};
static std::atomic<int> g_costas_err_avg_q14{0};
static std::atomic<int> g_costas_err_raw_avg_q14{0};
static std::atomic<int> g_costas_conf_avg_q14{0};
static std::atomic<int> g_costas_zero_conf_pct{0};
static std::atomic<double> g_fll_band_edge_freq_rad{0.0}; /* FLL band-edge NCO freq (rad/sample) */

/* Supervisory tuner autogain gate (0/1), controlled via env/UI. */
std::atomic<int> g_tuner_autogain_on{0};
/* Counts the explicit settings (rtl_stream_set_tuner_autogain()), so a retune profile built before one knows it is
   older than the setting in force. An explicit setting and a retune's landing (rtl_stream_land_retune_autogain()) each
   read and write the flag and the count under g_tuner_autogain_mutex, so a landing cannot check the count, lose the
   race to a newer setting and then write its older value over it. */
std::atomic<uint32_t> g_tuner_autogain_set_seq{0U};
static std::mutex g_tuner_autogain_mutex;
/* The last explicit setting (-1: none yet) and the environment default (DSD_NEO_TUNER_AUTOGAIN) when it was made: a
   stream open (rtl_stream_open_tuner_autogain()) keeps the explicit setting until the default changes, as the
   terminal's toggle changes it while no stream runs. Under g_tuner_autogain_mutex. */
static int g_tuner_autogain_requested = -1;
static int g_tuner_autogain_requested_env = -1;

static int
tuner_autogain_env_default(void) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    return (cfg && cfg->tuner_autogain_enable) ? 1 : 0;
}

/* Auto-PPM status. */
std::atomic<int> g_auto_ppm_enabled{0};
/* User override for auto-PPM: -1 = follow env/opts; 0 = force off; 1 = force on. */
std::atomic<int> g_auto_ppm_requested{0};
std::atomic<int> g_auto_ppm_start_over{0};
std::atomic<int> g_auto_ppm_locked{0};
std::atomic<int> g_auto_ppm_training{0};
std::atomic<int> g_auto_ppm_lock_ppm{0};
std::atomic<double> g_auto_ppm_lock_snr_db{-100.0};
std::atomic<double> g_auto_ppm_lock_df_hz{0.0};
std::atomic<double> g_auto_ppm_snr_db{-100.0};
std::atomic<double> g_auto_ppm_df_hz{0.0};
std::atomic<double> g_auto_ppm_est_ppm{0.0};
std::atomic<int> g_auto_ppm_last_dir{0};
std::atomic<int> g_auto_ppm_cooldown{0};

static int
cqpsk_loop_lock_heuristic(float total_freq_rad, int out_rate_hz) {
    static int prev_valid = 0;
    static float prev_total_freq_rad = 0.0f;
    static int freq_stable_blocks = 0;

    if (!demod.cqpsk_enable || out_rate_hz <= 0) {
        prev_valid = 0;
        freq_stable_blocks = 0;
        return 0;
    }

    const ted_state_t* ted = &demod.ted_state;
    if (!demod.fll_band_edge_state.initialized || !demod.costas_state.initialized || ted->lock_count < 24) {
        prev_total_freq_rad = total_freq_rad;
        prev_valid = 1;
        freq_stable_blocks = 0;
        return 0;
    }

    double delta_hz = 0.0;
    if (prev_valid) {
        delta_hz = fabs((double)(total_freq_rad - prev_total_freq_rad)) * (double)out_rate_hz / (2.0 * M_PI);
    }
    prev_total_freq_rad = total_freq_rad;
    prev_valid = 1;

    if (delta_hz < 75.0) {
        if (freq_stable_blocks < 1000) {
            freq_stable_blocks++;
        }
    } else {
        freq_stable_blocks = 0;
    }

    float ted_lock = ted->lock_accum / (float)ted->lock_count;
    float costas_err = (float)demod.costas_err_avg_q14 / 16384.0f;
    /* Saturation is the FLL's own: its residual against its clamp. The TETRA mixer ahead of it is not clamped by it. */
    float fll_abs = fabsf(demod.fll_band_edge_state.freq);
    float fll_limit = fabsf(demod.fll_band_edge_state.max_freq);
    if (!dsd::io::radio::rtl_is_finite(fll_limit) || fll_limit <= 0.0f) {
        fll_limit = 1.0f;
    }
    float fll_lock_limit = fll_limit * 0.95f;

    return (freq_stable_blocks >= 2 && ted_lock > 0.25f && costas_err < 0.65f && fll_abs < fll_lock_limit) ? 1 : 0;
}

/* This tap's own caches. Kept separate from the wideband tap's by construction:
 * the two analyse different sizes on this same thread, so one shared cache
 * would rebuild the pffft setup on every alternating call. */
static dsd_io::FftSetupCache g_spec_fft_setup;
static dsd_io::HannWindowCache<kSpecMaxN> g_spec_hann;

namespace {

struct rtl_metrics_fft_frame {
    int N = 0;
    int take = 0;
    int start = 0;
    float meanI = 0.0f;
    float meanQ = 0.0f;
};

struct rtl_metrics_peak_metrics {
    int i_max = 0;
    float p_max = -100.0f;
    float spec_snr_db = -100.0f;
};

struct rtl_metrics_nco_metrics {
    float total_freq_rad = 0.0f;
    double cfo_hz = 0.0;
};

} // namespace

static int
rtl_metrics_fft_size(void) {
    int N = g_spec_N.load(std::memory_order_relaxed);
    if (N < 64) {
        N = 64;
    }
    if (N > kSpecMaxN) {
        N = kSpecMaxN;
    }
    return N;
}

static rtl_metrics_fft_frame
rtl_metrics_prepare_fft_input(const float* iq_interleaved, int pairs, int N, float* z) {
    rtl_metrics_fft_frame frame = {};
    frame.N = N;
    frame.take = (pairs >= N) ? N : pairs;
    frame.start = pairs - frame.take;

    const dsd_io::IqBlockMean mean = dsd_io::iq_block_mean(iq_interleaved, frame.start, frame.take);
    frame.meanI = mean.i;
    frame.meanQ = mean.q;

    if (frame.take < N) {
        for (int n = 0; n < (N << 1); n++) {
            z[n] = 0.0f;
        }
    }

    const float* hann = g_spec_hann.get(N);
    if (hann == nullptr) {
        /* N is clamped to [64, kSpecMaxN] upstream, so this is unreachable in
         * practice. Hand back a silent frame rather than transforming whatever
         * the buffer happened to hold. */
        for (int n = 0; n < (N << 1); n++) {
            z[n] = 0.0f;
        }
        frame.take = 0;
        return frame;
    }
    /* The leading frame.take points of an N-point window when the block is
     * short — a partial window, but the tail of z was zeroed above, so the
     * transform sees a shorter record rather than a discontinuity. */
    dsd_io::iq_window_dc_removed(iq_interleaved, frame.start, frame.take, hann, mean, z);
    return frame;
}

static double
rtl_metrics_phase_cfo_hz(const float* iq_interleaved, const rtl_metrics_fft_frame& frame, int out_rate_hz) {
    if (frame.take < 2 || out_rate_hz <= 0) {
        return 0.0;
    }

    double acc_re = 0.0;
    double acc_im = 0.0;
    float prevI = iq_interleaved[(frame.start << 1)] - frame.meanI;
    float prevQ = iq_interleaved[(frame.start << 1) + 1] - frame.meanQ;
    for (int n = 1; n < frame.take; n++) {
        int idx = frame.start + n;
        float I = iq_interleaved[(size_t)(idx << 1)] - frame.meanI;
        float Q = iq_interleaved[(size_t)(idx << 1) + 1] - frame.meanQ;
        acc_re +=
            static_cast<double>(prevI) * static_cast<double>(I) + static_cast<double>(prevQ) * static_cast<double>(Q);
        acc_im +=
            static_cast<double>(prevI) * static_cast<double>(Q) - static_cast<double>(prevQ) * static_cast<double>(I);
        prevI = I;
        prevQ = Q;
    }

    if (fabs(acc_re) <= 1e-9 && fabs(acc_im) <= 1e-9) {
        return 0.0;
    }
    return atan2(acc_im, acc_re) * static_cast<double>(out_rate_hz) / (2.0 * M_PI);
}

/* Share of each new frame in the smoothed bins. Light, because these feed the
 * auto-gain spectral gate and a peak search: a decision taken off one noisy
 * frame is a gain step taken for no reason. */
static const float kSpecEmaNewWeight = 0.2f;

/* A buffer to fold the next frame into: one that is not current and that no reader holds, else the writer's own. A
 * reader that took a hold after this check also finds the buffer no longer current, and lets go without reading it
 * (rtl_stream_spectrum_get()). */
static rtl_spec_frame*
rtl_metrics_spec_free_frame(void) {
    const int cur = g_spec_cur.load(std::memory_order_relaxed);
    /* Check the first noncurrent buffer directly before searching held spares. */
    const int preferred = (cur == 0) ? 1 : 0;
    if (g_spec_holds[preferred].load(std::memory_order_seq_cst) == 0) {
        return &g_spec_frames[preferred];
    }
    for (int i = 0; i < kSpecFrames; i++) {
        if (i != cur && i != preferred && g_spec_holds[i].load(std::memory_order_seq_cst) == 0) {
            return &g_spec_frames[i];
        }
    }
    return &g_spec_writer;
}

/* The FFT, CFO and fold all need vector temporaries. Keep this loop separate so LTO does not spill its state while
 * combining it with the rest of the update. A frame of another size than the last seeds: the last one's bins are
 * valid only up to its own n (the buffer's tail is whatever it last held), and a bin index names another frequency at
 * another size anyway. */
static DSD_RTL_SPECTRUM_NOINLINE void
rtl_metrics_smooth_spectrum_bins(int N, int out_rate_hz, const float* z) {
    rtl_spec_frame* out = rtl_metrics_spec_free_frame();
    const bool seed = g_spec_seed || g_spec_last->n != N;
    dsd_io::spectrum_fold_db(z, N, kSpecEmaNewWeight, seed, g_spec_last->db, out->db);
    out->n = N;
    out->rate_hz = out_rate_hz;
    g_spec_last = out;
    g_spec_seed = false;
    if (out != &g_spec_writer) {
        g_spec_cur.store((int)(out - g_spec_frames), std::memory_order_seq_cst);
    }
}

static void
rtl_metrics_peak_search_bounds(int N, int* k_center_i, int* i_lo, int* i_hi) {
    *k_center_i = N / 2;
    int W = N / 4;
    if (W < 8) {
        W = 8;
    }
    *i_lo = *k_center_i - W;
    *i_hi = *k_center_i + W;
    if (*i_lo < 2) {
        *i_lo = 2;
    }
    if (*i_hi > N - 3) {
        *i_hi = N - 3;
    }
}

static void
rtl_metrics_peak_find_bin(int i_lo, int i_hi, int* i_max, float* p_max) {
    *i_max = i_lo;
    const float* db = g_spec_last->db;
    *p_max = db[i_lo];
    for (int k = i_lo + 1; k <= i_hi; k++) {
        if (db[k] > *p_max) {
            *p_max = db[k];
            *i_max = k;
        }
    }
}

static float
rtl_metrics_peak_noise_snr(int i_lo, int i_hi, int i_max, float p_max) {
    alignas(16) float noise_bins[kSpecMaxN];
    const int noise_count = dsd_io::spectrum_copy_noise_bins(g_spec_last->db, i_lo, i_hi, i_max, noise_bins);
    if (noise_count < 16) {
        return -100.0f;
    }
    int mid = noise_count / 2;
    std::nth_element(noise_bins, noise_bins + mid, noise_bins + noise_count);
    return p_max - noise_bins[mid];
}

static float
rtl_metrics_peak_center_tone_filter(int N, int k_center_i, int i_max, float p_max, float spec_snr_db) {
    if (N < 3 || i_max <= 0 || i_max + 1 >= N || i_max != k_center_i) {
        return spec_snr_db;
    }
    const float* db = g_spec_last->db;
    float side_max = (db[i_max - 1] > db[i_max + 1]) ? db[i_max - 1] : db[i_max + 1];
    if ((p_max - side_max) > 12.0f) {
        return -100.0f;
    }
    return spec_snr_db;
}

static rtl_metrics_peak_metrics
rtl_metrics_compute_peak_metrics(int N) {
    rtl_metrics_peak_metrics peak = {};
    int k_center_i = 0;
    int i_lo = 0;
    int i_hi = 0;
    rtl_metrics_peak_search_bounds(N, &k_center_i, &i_lo, &i_hi);
    rtl_metrics_peak_find_bin(i_lo, i_hi, &peak.i_max, &peak.p_max);
    peak.spec_snr_db = rtl_metrics_peak_noise_snr(i_lo, i_hi, peak.i_max, peak.p_max);
    peak.spec_snr_db = rtl_metrics_peak_center_tone_filter(N, k_center_i, peak.i_max, peak.p_max, peak.spec_snr_db);
    return peak;
}

static rtl_metrics_nco_metrics
rtl_metrics_compute_nco_metrics(int out_rate_hz) {
    rtl_metrics_nco_metrics nco = {};
    if (out_rate_hz <= 0) {
        return nco;
    }

    if (!demod.cqpsk_enable) {
        return nco;
    }
    /* The combined estimate: the TETRA mixer's frequency plus the FLL's residual. */
    float band_edge_freq = dsd_fll_band_edge_total_freq(&demod.fll_band_edge_state);
    float costas_freq = demod.costas_state.freq;
    int sps = demod.ted_sps > 0 ? demod.ted_sps : 5;
    float costas_freq_sample_rate = costas_freq / static_cast<float>(sps);
    nco.total_freq_rad = band_edge_freq + costas_freq_sample_rate;
    nco.cfo_hz = static_cast<double>(nco.total_freq_rad) * static_cast<double>(out_rate_hz) / (2.0 * M_PI);
    return nco;
}

static void
rtl_metrics_store_nco_metrics(const rtl_metrics_nco_metrics& nco, int out_rate_hz) {
    g_cfo_nco_hz.store(nco.cfo_hz, std::memory_order_relaxed);
    int nco_freq_q15 = static_cast<int>(lrint(nco.total_freq_rad * (32768.0 / (2.0 * M_PI))));
    g_nco_q15.store(nco_freq_q15, std::memory_order_relaxed);
    g_demod_rate_hz.store(out_rate_hz, std::memory_order_relaxed);
    g_costas_err_avg_q14.store(demod.costas_err_avg_q14, std::memory_order_relaxed);
    g_costas_err_raw_avg_q14.store(demod.costas_err_raw_avg_q14, std::memory_order_relaxed);
    g_costas_conf_avg_q14.store(demod.costas_conf_avg_q14, std::memory_order_relaxed);
    g_costas_zero_conf_pct.store(demod.costas_zero_conf_pct, std::memory_order_relaxed);
}

/**
 * @brief Update spectrum, CFO, and SNR exports from an interleaved I/Q block.
 *
 * Copies the most recent samples into a windowed buffer, performs an FFT,
 * smooths the power spectrum, and updates residual CFO and Costas/band-edge exports.
 *
 * @param iq_interleaved Interleaved int16_t I/Q samples.
 * @param len_interleaved Number of int16_t elements in `iq_interleaved`.
 * @param out_rate_hz Output sample rate used for CFO scaling.
 */
void
rtl_metrics_update_spectrum_from_iq(const float* iq_interleaved, int len_interleaved, int out_rate_hz) {
    if (!iq_interleaved || len_interleaved < 2) {
        return;
    }
    const int pairs = len_interleaved >> 1;
    int N = rtl_metrics_fft_size();
    alignas(16) static float z[2 * kSpecMaxN];
    rtl_metrics_fft_frame frame = rtl_metrics_prepare_fft_input(iq_interleaved, pairs, N, z);
    double phase_cfo_hz = rtl_metrics_phase_cfo_hz(iq_interleaved, frame, out_rate_hz);
    g_resid_cfo_phase_hz.store(phase_cfo_hz, std::memory_order_relaxed);

    if (g_spec_fft_setup.forward(N, z)) {
        rtl_metrics_smooth_spectrum_bins(N, out_rate_hz, z);
    }
    rtl_metrics_peak_metrics peak = rtl_metrics_compute_peak_metrics(N);
    g_spec_peak_db.store(peak.p_max, std::memory_order_relaxed);
    g_spec_snr_db.store(peak.spec_snr_db, std::memory_order_relaxed);

    /* NCO CFO from CQPSK band-edge/Costas recovery (native float freq in rad/sample, scaled by Fs/(2π))
     *
     * For CQPSK (OP25-compatible flow), the total CFO is the sum of:
     *   1. FLL band-edge frequency (coarse, at sample rate) - dsd_fll_band_edge_total_freq(), the FLL's freq plus
     *      the TETRA mixer's pre_freq ahead of it
     *   2. Costas frequency (fine, at symbol rate) - costas_state.freq
     *
     * The Costas operates at symbol rate (Fs/sps), so its frequency must be scaled
     * by (1/sps) to convert to sample-rate equivalent before adding to FLL freq.
     */
    rtl_metrics_nco_metrics nco = rtl_metrics_compute_nco_metrics(out_rate_hz);
    rtl_metrics_store_nco_metrics(nco, out_rate_hz);

    /* Store the combined band-edge estimate (TETRA mixer included) for UI access. */
    g_fll_band_edge_freq_rad.store(static_cast<double>(dsd_fll_band_edge_total_freq(&demod.fll_band_edge_state)),
                                   std::memory_order_relaxed);

    /* CQPSK lock is loop-health based, not an SNR proxy: require the carrier NCO
     * to be stable, the Gardner TED eye metric to be positive, and Costas phase
     * error to be bounded. */
    int locked = cqpsk_loop_lock_heuristic(nco.total_freq_rad, out_rate_hz);
    g_carrier_lock.store(locked, std::memory_order_relaxed);
}

/* Spectrum and carrier diagnostics query helpers. */
static int
rtl_metrics_pin_spectrum_frame(void) {
    unsigned int held = 0U;
    int cur;
    for (;;) {
        cur = g_spec_cur.load(std::memory_order_seq_cst);
        if (cur < 0 || (held & (1U << cur))) {
            break;
        }
        g_spec_holds[cur].fetch_add(1, std::memory_order_seq_cst);
        held |= 1U << cur;
#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
        g_test_spectrum_pin_hook.invoke();
#endif
        if (g_spec_cur.load(std::memory_order_seq_cst) == cur) {
            break;
        }
        /* Keep raced candidates pinned. After at most four pins the writer must use its private scratch frame,
         * so publication cannot starve this reader. Seeing a previously pinned frame current proves its write ended. */
    }
    for (int i = 0; i < kSpecFrames; i++) {
        if (i != cur && (held & (1U << i))) {
            g_spec_holds[i].fetch_sub(1, std::memory_order_seq_cst);
        }
    }
    return cur;
}

/**
 * @brief Copy the smoothed spectrum into the caller's buffer.
 *
 * Returns the number of bins copied (clamped to both the published frame's FFT
 * size and `max_bins`). Optionally returns the sample rate that frame's FFT ran
 * at. Any thread: the frame is copied whole while the writer folds into another buffer.
 *
 * @param out_db   [out] Destination buffer for power values in dB.
 * @param max_bins Maximum bins to copy.
 * @param out_rate [out] Optional sample rate in Hz.
 * @return Number of bins copied (0 if not ready or on invalid input).
 */
extern "C" int
rtl_stream_spectrum_get(float* out_db, int max_bins, int* out_rate) {
    if (!out_db || max_bins <= 0) {
        return 0;
    }
    const int cur = rtl_metrics_pin_spectrum_frame();
    if (cur < 0) {
        return 0;
    }
    const rtl_spec_frame* frame = &g_spec_frames[cur];
    const int N = (frame->n < 0) ? 0 : ((frame->n > kSpecMaxN) ? kSpecMaxN : frame->n);
    const int n = (max_bins < N) ? max_bins : N;
    for (int i = 0; i < n; i++) {
        out_db[i] = frame->db[i];
    }
    if (out_rate) {
        *out_rate = frame->rate_hz;
    }
    g_spec_holds[cur].fetch_sub(1, std::memory_order_seq_cst);
    return n;
}

/**
 * @brief Configure the FFT size used for spectrum exports.
 *
 * The size is clamped to [64, kSpecMaxN] and rounded up to the next power of
 * two for the pffft complex transform.
 *
 * @param n Requested FFT length (bins).
 * @return Actual FFT length selected.
 */
extern "C" int
rtl_stream_spectrum_set_size(int n) {
    if (n < 64) {
        n = 64;
    }
    if (n > kSpecMaxN) {
        n = kSpecMaxN;
    }
    int p = 64;
    while (p < n) {
        p <<= 1;
    }
    if (p > kSpecMaxN) {
        p = kSpecMaxN;
    }
    g_spec_N.store(p, std::memory_order_relaxed);
    return p;
}

/**
 * @brief Get the current FFT size used for spectrum exports.
 * @return FFT length in bins.
 */
extern "C" int
rtl_stream_spectrum_get_size(void) {
    int N = g_spec_N.load(std::memory_order_relaxed);
    if (N < 64) {
        N = 64;
    }
    if (N > kSpecMaxN) {
        N = kSpecMaxN;
    }
    return N;
}

/** @brief Return the current NCO CFO estimate in Hz derived from Costas/FLL. */
extern "C" double
rtl_stream_get_cfo_hz(void) {
    return g_cfo_nco_hz.load(std::memory_order_relaxed);
}

/** @brief Return 1 when the CQPSK carrier lock heuristic is satisfied. */
extern "C" int
rtl_stream_get_carrier_lock(void) {
    return g_carrier_lock.load(std::memory_order_relaxed) ? 1 : 0;
}

/** @brief Get the current FLL/Costas NCO frequency in Q15 cycles/sample. */
extern "C" int
rtl_stream_get_nco_q15(void) {
    return g_nco_q15.load(std::memory_order_relaxed);
}

/** @brief Get the demodulator sample rate (Hz) used for CFO scaling. */
extern "C" int
rtl_stream_get_demod_rate_hz(void) {
    return g_demod_rate_hz.load(std::memory_order_relaxed);
}

/** @brief Get the smoothed Costas error term (Q14). */
extern "C" int
rtl_stream_get_costas_err_q14(void) {
    return g_costas_err_avg_q14.load(std::memory_order_relaxed);
}

/** @brief Get Costas discriminator health metrics for the latest DSP block. */
extern "C" int
rtl_stream_get_costas_metrics(rtl_stream_costas_metrics* out) {
    if (!out) {
        return -1;
    }
    out->err_smooth_avg_q14 = g_costas_err_avg_q14.load(std::memory_order_relaxed);
    out->err_raw_avg_q14 = g_costas_err_raw_avg_q14.load(std::memory_order_relaxed);
    out->confidence_avg_q14 = g_costas_conf_avg_q14.load(std::memory_order_relaxed);
    out->zero_conf_pct = g_costas_zero_conf_pct.load(std::memory_order_relaxed);
    return 0;
}

/** @brief Return the FLL band-edge frequency estimate in Hz. */
extern "C" double
rtl_stream_get_fll_band_edge_freq_hz(void) {
    int Fs = g_demod_rate_hz.load(std::memory_order_relaxed);
    if (Fs <= 0) {
        return 0.0;
    }
    /* FLL band-edge freq is in rad/sample; convert to Hz: f_hz = freq * Fs / (2π).
     * Read from atomic to avoid data race with demod thread. */
    double freq_rad = g_fll_band_edge_freq_rad.load(std::memory_order_relaxed);
    return freq_rad * static_cast<double>(Fs) / (2.0 * M_PI);
}

/* Smoothed SNR exports (for UI and protocol code). */
/** @brief Get the smoothed C4FM SNR estimate in dB (negative when unavailable). */
extern "C" double
rtl_stream_get_snr_c4fm(void) {
    return g_snr_c4fm_db.load(std::memory_order_relaxed);
}

/** @brief Get the smoothed CQPSK SNR estimate in dB (negative when unavailable). */
extern "C" double
rtl_stream_get_snr_cqpsk(void) {
    return g_snr_qpsk_db.load(std::memory_order_relaxed);
}

/** @brief Get the smoothed GFSK SNR estimate in dB (negative when unavailable). */
extern "C" double
rtl_stream_get_snr_gfsk(void) {
    return g_snr_gfsk_db.load(std::memory_order_relaxed);
}

/* Supervisory tuner autogain runtime control */
/** @brief Return the supervisory tuner auto-gain flag (1=enabled). */
extern "C" int
rtl_stream_get_tuner_autogain(void) {
    return g_tuner_autogain_on.load(std::memory_order_relaxed) ? 1 : 0;
}

/** @brief Enable or disable supervisory tuner auto-gain (atomic flag). */
extern "C" void
rtl_stream_set_tuner_autogain(int onoff) {
    const int env_default = tuner_autogain_env_default();
    std::lock_guard<std::mutex> lock(g_tuner_autogain_mutex);
    g_tuner_autogain_on.store(onoff ? 1 : 0, std::memory_order_relaxed);
    g_tuner_autogain_set_seq.fetch_add(1U, std::memory_order_acq_rel);
    g_tuner_autogain_requested = onoff ? 1 : 0;
    g_tuner_autogain_requested_env = env_default;
}

extern "C" void
rtl_stream_enforce_tuner_autogain(int onoff) {
    std::lock_guard<std::mutex> lock(g_tuner_autogain_mutex);
    g_tuner_autogain_on.store(onoff ? 1 : 0, std::memory_order_relaxed);
    g_tuner_autogain_set_seq.fetch_add(1U, std::memory_order_acq_rel);
}

void
rtl_stream_open_tuner_autogain(int capable) {
    const int env_default = tuner_autogain_env_default();
    std::lock_guard<std::mutex> lock(g_tuner_autogain_mutex);
    if (!capable) {
        g_tuner_autogain_on.store(0, std::memory_order_relaxed);
        return;
    }
    if (g_tuner_autogain_requested >= 0 && g_tuner_autogain_requested_env == env_default) {
        g_tuner_autogain_on.store(g_tuner_autogain_requested, std::memory_order_relaxed);
        return;
    }
    g_tuner_autogain_requested = -1;
    g_tuner_autogain_on.store(env_default, std::memory_order_relaxed);
}

extern "C" void
rtl_stream_session_reset_tuner_autogain(void) {
    const int env_default = tuner_autogain_env_default();
    std::lock_guard<std::mutex> lock(g_tuner_autogain_mutex);
    g_tuner_autogain_requested = -1;
    g_tuner_autogain_requested_env = -1;
    g_tuner_autogain_on.store(env_default, std::memory_order_relaxed);
}

extern "C" void
rtl_stream_test_reset_tuner_autogain(void) {
    std::lock_guard<std::mutex> lock(g_tuner_autogain_mutex);
    g_tuner_autogain_requested = -1;
    g_tuner_autogain_requested_env = -1;
    g_tuner_autogain_on.store(0, std::memory_order_relaxed);
}

void
rtl_stream_land_retune_autogain(int onoff, int only_if_current, uint32_t seq) {
    std::lock_guard<std::mutex> lock(g_tuner_autogain_mutex);
    if (only_if_current && seq != g_tuner_autogain_set_seq.load(std::memory_order_acquire)) {
        return;
    }
    g_tuner_autogain_on.store(onoff ? 1 : 0, std::memory_order_relaxed);
}

/**
 * @brief Snapshot auto-PPM supervision status.
 *
 * Fills out the optional output parameters with the latest SNR, frequency
 * offset, estimate, direction, cooldown, and lock status.
 *
 * @param enabled  [out] Whether auto-PPM is currently enabled.
 * @param snr_db   [out] Current SNR estimate in dB.
 * @param df_hz    [out] Current frequency offset estimate in Hz.
 * @param est_ppm  [out] Current PPM estimate applied.
 * @param last_dir [out] Most recent adjustment direction (-1/0/1).
 * @param cooldown [out] Remaining cooldown ticks before next adjustment.
 * @param locked   [out] Whether a stable PPM lock is latched.
 * @return 0 always (snapshot only).
 */
int
rtl_stream_auto_ppm_get_status(int* enabled, double* snr_db, double* df_hz, double* est_ppm, int* last_dir,
                               int* cooldown, int* locked) {
    if (enabled) {
        *enabled = g_auto_ppm_enabled.load(std::memory_order_relaxed);
    }
    if (snr_db) {
        *snr_db = g_auto_ppm_snr_db.load(std::memory_order_relaxed);
    }
    if (df_hz) {
        *df_hz = g_auto_ppm_df_hz.load(std::memory_order_relaxed);
    }
    if (est_ppm) {
        *est_ppm = g_auto_ppm_est_ppm.load(std::memory_order_relaxed);
    }
    if (last_dir) {
        *last_dir = g_auto_ppm_last_dir.load(std::memory_order_relaxed);
    }
    if (cooldown) {
        *cooldown = g_auto_ppm_cooldown.load(std::memory_order_relaxed);
    }
    if (locked) {
        *locked = g_auto_ppm_locked.load(std::memory_order_relaxed);
    }
    return 0;
}

/** @brief Return 1 if auto-PPM training is active. */
int
dsd_rtl_stream_auto_ppm_training_active(void) {
    return g_auto_ppm_training.load(std::memory_order_relaxed) ? 1 : 0;
}

/**
 * @brief Retrieve the last locked auto-PPM correction and supporting metrics.
 *
 * @param ppm    [out] Locked PPM value.
 * @param snr_db [out] SNR at lock time in dB.
 * @param df_hz  [out] Residual frequency offset at lock time in Hz.
 * @return 0 always (snapshot only).
 */
int
rtl_stream_auto_ppm_get_lock(int* ppm, double* snr_db, double* df_hz) {
    if (ppm) {
        *ppm = g_auto_ppm_lock_ppm.load(std::memory_order_relaxed);
    }
    if (snr_db) {
        *snr_db = g_auto_ppm_lock_snr_db.load(std::memory_order_relaxed);
    }
    if (df_hz) {
        *df_hz = g_auto_ppm_lock_df_hz.load(std::memory_order_relaxed);
    }
    return 0;
}

/** @brief Publish the status of a controller that does nothing: off, no lock, no training, no estimate. */
void
rtl_stream_auto_ppm_clear_status(void) {
    g_auto_ppm_enabled.store(0, std::memory_order_relaxed);
    g_auto_ppm_locked.store(0, std::memory_order_relaxed);
    g_auto_ppm_training.store(0, std::memory_order_relaxed);
    g_auto_ppm_lock_ppm.store(0, std::memory_order_relaxed);
    g_auto_ppm_lock_snr_db.store(-100.0, std::memory_order_relaxed);
    g_auto_ppm_lock_df_hz.store(0.0, std::memory_order_relaxed);
    g_auto_ppm_snr_db.store(-100.0, std::memory_order_relaxed);
    g_auto_ppm_df_hz.store(0.0, std::memory_order_relaxed);
    g_auto_ppm_est_ppm.store(0.0, std::memory_order_relaxed);
    g_auto_ppm_last_dir.store(0, std::memory_order_relaxed);
    g_auto_ppm_cooldown.store(0, std::memory_order_relaxed);
}

/**
 * @brief Ask the running stream for auto-PPM or for none. Decoder thread, as the reads that run the controller are.
 *
 * Switched off, its lock and training end at once, so a retune that follows is not held for a training that is over.
 *
 * @param onoff Non-zero to enable; zero to disable.
 */
void
rtl_stream_set_auto_ppm(int onoff) {
    const int on = onoff ? 1 : 0;
    if (g_auto_ppm_requested.exchange(on, std::memory_order_relaxed) == on || on) {
        return;
    }
    g_auto_ppm_start_over.store(1, std::memory_order_relaxed);
    rtl_stream_auto_ppm_clear_status();
}

/**
 * @brief Auto-PPM as the stream was asked for it; rtl_stream_auto_ppm_get_status() says whether it runs.
 * @return 1 when asked for, 0 otherwise.
 */
int
rtl_stream_get_auto_ppm(void) {
    return g_auto_ppm_requested.load(std::memory_order_relaxed);
}

#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
extern "C" void
rtl_metrics_test_spectrum_reset(void) {
    g_spec_cur.store(-1, std::memory_order_seq_cst);
    g_spec_last = &g_spec_writer;
    g_spec_seed = true;
}

extern "C" int
rtl_metrics_test_spectrum_hold_spares(int hold) {
    const int cur = g_spec_cur.load(std::memory_order_seq_cst);
    int held = 0;
    for (int i = 0; i < kSpecFrames; i++) {
        if (i != cur) {
            g_spec_holds[i].fetch_add(hold ? 1 : -1, std::memory_order_seq_cst);
            held++;
        }
    }
    return held;
}
#endif
