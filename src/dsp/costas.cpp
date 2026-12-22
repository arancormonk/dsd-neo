// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Gardner symbol recovery block for GR - Copyright 2010, 2011, 2012, 2013, 2014, 2015 KA1RBI
 * Costas loop for carrier recovery - Copyright 2006,2010-2012 Free Software Foundation, Inc.
 * Lock detector based on Yair Linn's research - Copyright 2022 gnorbury@bondcar.com
 * Port to dsd-neo - Copyright (C) 2026 by arancormonk
 *
 * This is a direct port of OP25's CQPSK signal chain:
 *   AGC -> Gardner (timing only) -> diff_phasor -> Costas (at symbol rate)
 *
 * The key insight from OP25 (p25_demodulator_dev.py line 486):
 *   self.connect(self.if_out, self.agc, self.fll, self.clock, self.diffdec, self.costas, ...)
 *
 * Where:
 *   - clock = op25_repeater.gardner_cc (timing recovery only, NO carrier tracking)
 *   - diffdec = digital.diff_phasor_cc (differential decoding at symbol rate)
 *   - costas = op25_repeater.costas_loop_cc (carrier tracking at symbol rate)
 */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <dsd-neo/dsp/costas.h>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/dsp/demod_state.h>
#include <dsd-neo/dsp/tetra_uplink_timing.h>
#include <dsd-neo/platform/fp_opaque.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <iterator>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/dsp/ted.h"
#include "mmse_interp.h"

static void fll_band_edge_design_filter(dsd_fll_band_edge_state_t* f, int sps, float rolloff, int n_taps);

namespace {

constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kPi = 3.14159265358979323846f;
static bool g_warned_ted_dl_oversize = false;

static inline bool
debug_cqpsk_enabled(void) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (!cfg) {
        dsd_neo_config_init();
        cfg = dsd_neo_get_config();
    }
    return cfg && cfg->debug_cqpsk_enable;
}

static inline void
fll_band_edge_clear_delay(dsd_fll_band_edge_state_t* f) {
    if (!f) {
        return;
    }
    for (int i = 0; i < FLL_BAND_EDGE_MAX_TAPS * 2; i++) {
        f->delay_r[i] = 0.0f;
        f->delay_i[i] = 0.0f;
    }
}

/* Saturating clip equivalent to GNU Radio's branchless_clip. */
static inline float
clipf_limit(float x, float limit) {
    if (x > limit) {
        return limit;
    }
    if (x < -limit) {
        return -limit;
    }
    return x;
}

static inline void
dsd_sincosf(float phase, float* out_sin, float* out_cos) {
#if defined(__GNUC__) && !defined(__clang__) && !defined(_MSC_VER)
    __builtin_sincosf(phase, out_sin, out_cos);
#else
    *out_sin = sinf(phase);
    *out_cos = cosf(phase);
#endif
}

static inline void
dsd_sincosf_clamped_half_pi(float phase, float* out_sin, float* out_cos) {
    float x2 = phase * phase;
    *out_sin = phase
               * (1.0f
                  + x2
                        * (-0.16666666666666666667f
                           + x2
                                 * (0.00833333333333333333f
                                    + x2
                                          * (-0.00019841269841269841f
                                             + x2 * (0.00000275573192239859f + x2 * -0.00000002505210838544f)))));
    *out_cos = 1.0f
               + x2
                     * (-0.5f
                        + x2
                              * (0.04166666666666666667f
                                 + x2
                                       * (-0.00138888888888888889f
                                          + x2 * (0.00002480158730158730f + x2 * -0.00000027557319223986f))));
}

/* The range test is the whole guard: +-Inf fails it and goes to libm, and a NaN phase gives NaN on either path. */
static inline void
dsd_sincosf_wrapped_two_pi(float phase, float* out_sin, float* out_cos) {
    if (phase < -kTwoPi || phase > kTwoPi) {
        dsd_sincosf(phase, out_sin, out_cos);
        return;
    }

    if (phase > kPi) {
        phase -= kTwoPi;
    } else if (phase < -kPi) {
        phase += kTwoPi;
    }

    if (phase > (kPi / 2.0f)) {
        float sin_v = 0.0f;
        float cos_v = 0.0f;
        dsd_sincosf_clamped_half_pi(kPi - phase, &sin_v, &cos_v);
        *out_sin = sin_v;
        *out_cos = -cos_v;
        return;
    }
    if (phase < (-kPi / 2.0f)) {
        float sin_v = 0.0f;
        float cos_v = 0.0f;
        dsd_sincosf_clamped_half_pi(-kPi - phase, &sin_v, &cos_v);
        *out_sin = sin_v;
        *out_cos = -cos_v;
        return;
    }

    dsd_sincosf_clamped_half_pi(phase, out_sin, out_cos);
}

/*
 * Sample validation that holds under fast-math.
 *
 * The release presets build with -ffast-math, whose -ffinite-math-only lets the compiler assume that no float is Inf
 * or NaN: std::isfinite() and x != x fold to constants there, and Clang also folds a bit test of a float it computed
 * or took as an argument. So the Costas and Gardner loops check a sample where they load it, comparing the bits just
 * loaded from memory as integers, which no floating-point assumption reaches; the test is off the loops' carried
 * dependency chains. A sample that fails is replaced as bits, so an Inf or NaN never reaches a floating-point
 * operation.
 *
 * The bound is 2^60 rather than infinity. Below it, no product or sum of squares either loop forms comes near
 * FLT_MAX (2^128): the Costas rotation and |z|^2 stay under 2^123, and the Gardner interpolator, whose MMSE taps sum
 * to under 1.6 in magnitude, keeps its timing error and symbol magnitude under 2^124. Once the samples pass, nothing
 * the loops compute is Inf or NaN, so they need no check on a computed value. The chain delivers components near 1
 * (the RMS AGC bounds its output at 0.85 / sqrt(0.45)); only an Inf, a NaN or an absurdly large value fails.
 */
constexpr uint32_t kFloatMagnitudeMask = 0x7FFFFFFFu;
constexpr uint32_t kFloatExponentMask = 0x7F800000u;
constexpr uint32_t kSampleMagnitudeLimitBits = 0x5D800000u; /* 2^60 */

static inline uint32_t
stored_float_bits(const float* value) {
    uint32_t bits = 0;
    DSD_MEMCPY(&bits, value, sizeof(bits));
    return bits;
}

static inline bool
sample_bits_in_range(uint32_t bits) {
    return (bits & kFloatMagnitudeMask) < kSampleMagnitudeLimitBits;
}

/* Both components of an I/Q pair in range, tested together on the pair's bits: adding 2^31 - limit to a lane's 31-bit
 * magnitude sets the lane's top bit exactly when the magnitude reaches the limit, and no lane carries into the next. */
constexpr uint64_t kPairMagnitudeMask = 0x7FFFFFFF7FFFFFFFull;
constexpr uint64_t kPairLaneBias = (uint64_t)(0x80000000u - kSampleMagnitudeLimitBits) * 0x100000001ull;
constexpr uint64_t kPairLaneTops = 0x8000000080000000ull;

static inline bool
pair_bits_in_range(uint64_t bits) {
    return (((bits & kPairMagnitudeMask) + kPairLaneBias) & kPairLaneTops) == 0;
}

/* Loads an I/Q pair for the Gardner, each out-of-range component as 0. The pair test is the hot path; the
 * per-component pass runs only for a bad pair. */
static inline void
load_pair_components_or_zero(const float* sample, float* out_r, float* out_j) {
    float pair[2] = {sample[0], sample[1]};
    uint64_t bits = 0;
    DSD_MEMCPY(&bits, pair, sizeof(bits));
    if (!pair_bits_in_range(bits)) {
        uint32_t lanes[2] = {0, 0};
        DSD_MEMCPY(lanes, pair, sizeof(lanes));
        std::for_each(std::begin(lanes), std::end(lanes), [](uint32_t& lane) {
            if (!sample_bits_in_range(lane)) {
                lane = 0;
            }
        });
        DSD_MEMCPY(pair, lanes, sizeof(pair));
    }
    *out_r = pair[0];
    *out_j = pair[1];
}

/* Loads an I/Q pair for the Costas loop, both components 0 unless both are in range; returns whether they were. Two
 * scalar tests rather than pair_bits_in_range(): with the packed test here GCC emits a loop 10% slower. */
static inline bool
load_pair_or_zero(const float* sample, float* out_r, float* out_j) {
    uint32_t bits_r = stored_float_bits(sample);
    uint32_t bits_j = stored_float_bits(sample + 1);
    const bool in_range = sample_bits_in_range(bits_r) && sample_bits_in_range(bits_j);
    if (!in_range) {
        bits_r = 0;
        bits_j = 0;
    }
    DSD_MEMCPY(out_r, &bits_r, sizeof(*out_r));
    DSD_MEMCPY(out_j, &bits_j, sizeof(*out_j));
    return in_range;
}

/* For loop state persisted across blocks, read once per block. */
static inline bool
stored_float_is_finite(const float* value) {
    return (stored_float_bits(value) & kFloatExponentMask) != kFloatExponentMask;
}

/* A value the code just took as an argument or computed: under fast-math Clang treats such a float as never NaN or
   infinite and would fold a bit test on it, so the value goes through a volatile round trip first (fp_opaque.h). For
   per-block and per-setting values, not per-sample ones. */
static bool
computed_float_is_finite(float value) {
    const float opaque = dsd_fp_opaque_f(value);
    return stored_float_is_finite(&opaque);
}

static int
cqpsk_symbol_rate_hz(const demod_state* d) {
    if (!d || d->complex_rate <= 0 || d->ted_sps <= 0) {
        return 4800;
    }
    return (d->complex_rate + (d->ted_sps / 2)) / d->ted_sps;
}

/* The TETRA chain's Gardner gain when none was set. OP25's 0.025 is a P25 gain; behind the TETRA matched filter it
   recovered timing too slowly from a fast carrier pull-in and on real captures' sample clock errors (a 54 kHz capture
   250 ppm off decoded 73 BSCH at 0.025, 79 at 0.07), and decoded less at every rate from 36 to 144 kHz. */
static const float kTetraGardnerGain = 0.07f;

/* The Gardner gain once the loop has locked on a carrier the decoder proved P25 on this tune (a Phase 1 TSBK or a
   Phase 2 MAC PDU that passed its CRC). Slower than 0.018 and 0.025, it holds the timing a lock found instead of
   following simulcast's delay spread from symbol to symbol: on site A captures it decoded 4-8% more P25p1
   TSBKs, and more P25p2 frames with fewer R-S failures, than the gains it replaces; on single-site captures it decoded
   the same. On Phase 1 voice dwells it lagged the timing swing of the sites' beat and added IMBE errors with no frames
   to gain, so Phase 1 voice never proves the carrier (docs/code_map.md, the Gardner gain rule). Acquisition keeps
   0.025, as 0.01 would find timing too slowly. */
static const float kP25ProvenLockGain = 0.01f;

/* Whether @p rate_hz is a P25 CQPSK symbol rate, Phase 1's 4800 sym/s or Phase 2's 6000, within the rounding an integer
   samples-per-symbol leaves at the demod rate. The rate alone says nothing of the protocol (X2-TDMA runs at 4800): the
   decoder's proof does. */
static bool
cqpsk_rate_is_p25(int rate_hz) {
    return (rate_hz >= 4320 && rate_hz <= 5280) || (rate_hz >= 5400 && rate_hz <= 6600);
}

/* The lock condition the gain steps at: 240 processed symbols whose lock metric (@p lock_accum over @p lock_count)
   averages 0.05 or more. */
static bool
gardner_locked(float lock_accum, int lock_count) {
    if (lock_count < 240) {
        return false;
    }
    /* Below 0.05 is unlocked; anything else, as before the rule took a proof, is locked. */
    const float lock_metric = lock_accum / (float)lock_count;
    return !(lock_metric < 0.05f);
}

/* The Gardner gain: the requested one (ted_gain, else 0.025) until the lock condition holds (gardner_locked() over
   @p lock_accum and @p lock_count: every symbol since the timing loop last started over counts, so it is no run of 240
   locked ones, and a fade after a long lock is judged against that history). From there, while the decoder has proven
   P25 on the current tune (@p p25_proven) and the symbol rate is a P25 one, kP25ProvenLockGain; without that proof,
   0.018 at 5500 sym/s and above and the requested gain below, as before the proof existed. A set gain holds
   throughout. A block decides it from the lock at its start, so where a block starts decides when it moves; the TETRA
   chain, whose output must not depend on the cut, keeps its gain, a set one or kTetraGardnerGain (on TETRA captures
   the lowered one also decoded less), and an uplink session decides it every DSD_TETRA_UL_GAIN_SYMBOLS symbols instead
   (gardner_run_loop()). */
static float
op25_gardner_gain_mu_for_lock(const demod_state* d, float lock_accum, int lock_count, bool p25_proven) {
    const float requested = (d && d->ted_gain > 0.0f) ? d->ted_gain : 0.025f;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (!cfg) {
        dsd_neo_config_init();
        cfg = dsd_neo_get_config();
    }
    if ((d && d->ted_gain_is_set) || (cfg && cfg->ted_gain_is_set)) {
        return requested;
    }
    if (d && d->tetra_chain) {
        return kTetraGardnerGain;
    }

    const int rate_hz = cqpsk_symbol_rate_hz(d);
    const bool p25_lock_gain = p25_proven && cqpsk_rate_is_p25(rate_hz);
    if (rate_hz < 5500 && !p25_lock_gain) {
        return requested;
    }
    if (!gardner_locked(lock_accum, lock_count)) {
        return requested;
    }
    return p25_lock_gain ? kP25ProvenLockGain : 0.018f;
}

static float
op25_gardner_gain_mu_for_state(const demod_state* d, const ted_state_t* ted, bool p25_proven) {
    return op25_gardner_gain_mu_for_lock(d, ted ? ted->lock_accum : 0.0f, ted ? ted->lock_count : 0, p25_proven);
}

/* Whether the decoder has proven P25 on the current tuning generation (demod_state::p25_timing_proof): one atomic load
   per block, and the generation's only behind a proof. A proof of another generation, from before a tune, is none. */
static bool
gardner_p25_proven(const demod_state* d) {
    const uint64_t proof = d->p25_timing_proof.load(std::memory_order_acquire);
    return proof != 0U && proof == dsd_trunk_tuning_generation() + 1U;
}

/*
 * OP25 QPSK phase error detector.
 *
 * From costas_loop_cc_impl.cc phase_detector_4():
 *   return ((sample.real() > 0 ? 1.0 : -1.0) * sample.imag() -
 *           (sample.imag() > 0 ? 1.0 : -1.0) * sample.real());
 *
 * This expects the OP25 differential QPSK constellation at diagonal positions.
 */
static inline float
phase_detector_4(float real, float imag) {
    return ((real > 0.0f ? 1.0f : -1.0f) * imag - (imag > 0.0f ? 1.0f : -1.0f) * real);
}

constexpr float kCqpskCostasDetectorTargetMag = 0.85f * 0.85f;
constexpr float kCqpskCostasConfidenceFloorMag = 0.10f;
constexpr float kCqpskCostasConfidenceFullMag = 0.35f;
constexpr float kCqpskCostasConfidenceFloorMag2 = kCqpskCostasConfidenceFloorMag * kCqpskCostasConfidenceFloorMag;
constexpr float kCqpskCostasConfidenceFullMag2 = kCqpskCostasConfidenceFullMag * kCqpskCostasConfidenceFullMag;
constexpr float kCqpskCostasErrorSmoothAlpha = 0.25f;
constexpr float kCqpskCostasErrorSmoothAlphaMin = 0.10f;
constexpr float kCqpskCostasErrorKickDeltaLow = 0.02f;
constexpr float kCqpskCostasErrorKickDeltaHigh = 0.18f;
constexpr float kCqpskCostasErrorSmoothBootstrap = 1.0e-6f;

static inline float
smoothstep(float edge0, float edge1, float x) {
    if (x <= edge0) {
        return 0.0f;
    }
    if (x >= edge1) {
        return 1.0f;
    }
    float t = (x - edge0) / (edge1 - edge0);
    return t * t * (3.0f - 2.0f * t);
}

static inline float
cqpsk_costas_confidence_from_mag(float mag) {
    return smoothstep(kCqpskCostasConfidenceFloorMag, kCqpskCostasConfidenceFullMag, mag);
}

static inline float
cqpsk_costas_error_smooth_alpha(float error_raw, float error_smooth) {
    if (std::fabs(error_smooth) <= kCqpskCostasErrorSmoothBootstrap) {
        return kCqpskCostasErrorSmoothAlpha;
    }

    /* Treat abrupt discriminator disagreement as a phase kick and lower the
     * EMA gain; sustained error converges back through the smoothed state. */
    float kick =
        smoothstep(kCqpskCostasErrorKickDeltaLow, kCqpskCostasErrorKickDeltaHigh, std::fabs(error_raw - error_smooth));
    return kCqpskCostasErrorSmoothAlpha + (kCqpskCostasErrorSmoothAlphaMin - kCqpskCostasErrorSmoothAlpha) * kick;
}

/* For an in-range sample (see sample_bits_in_range()) mag2 is finite; any other goes out as 0 with no confidence. */
static inline float
normalize_costas_detector_sample(bool in_range, float real, float imag, float* out_real, float* out_imag) {
    if (!in_range) {
        *out_real = 0.0f;
        *out_imag = 0.0f;
        return 0.0f;
    }

    float mag2 = real * real + imag * imag;
    if (mag2 <= kCqpskCostasConfidenceFloorMag2) {
        *out_real = real;
        *out_imag = imag;
        return 0.0f;
    }

    float mag = sqrtf(mag2);
    float confidence = (mag2 >= kCqpskCostasConfidenceFullMag2) ? 1.0f : cqpsk_costas_confidence_from_mag(mag);

    /* mag > kCqpskCostasConfidenceFloorMag here, so the scale is finite and at most 7.3. */
    float scale = kCqpskCostasDetectorTargetMag / mag;
    *out_real = real * scale;
    *out_imag = imag * scale;
    return confidence;
}

static inline int
clampi(int value, int min_value, int max_value) {
    if (value < min_value) {
        return min_value;
    }
    if (value > max_value) {
        return max_value;
    }
    return value;
}

static inline float
clampf_range(float value, float min_value, float max_value) {
    if (value < min_value) {
        return min_value;
    }
    if (value > max_value) {
        return max_value;
    }
    return value;
}

static inline int
q14_from_ratio(float ratio, int max_q14) {
    const int scaled = (int)std::lrint(ratio * 16384.0f);
    return clampi(scaled, 0, max_q14);
}

static inline int
percent_from_count(int count, int total) {
    if (total <= 0) {
        return 0;
    }
    const int pct = (int)std::lrint((100.0 * (double)count) / (double)total);
    return clampi(pct, 0, 100);
}

struct gardner_loop_context_t {
    float* iq_in;
    float* iq_out;
    float* dl;
    int out_cap; /* floats iq_out holds */
    int nc;
    int i;
    int o;
    int dl_index;
    int twice_sps;
    float mu;
    float omega;
    float gain_mu;
    float gain_omega;
    float last_r;
    float last_j;
    float lock_accum;
    int lock_count;
};

struct costas_metrics_acc_t {
    float err_abs_acc;
    float err_raw_abs_acc;
    float confidence_acc;
    int zero_conf_count;
};

struct costas_loop_context_t {
    float phase;
    float freq;
    float alpha;
    float beta;
    float max_freq;
    float min_freq;
    float max_phase;
    float min_phase;
    float error_smooth;
    float last_error;
    /* On the TETRA chain: a phase past +-max_phase steps a quarter turn back (costas_process_symbol()). */
    int rail_step;
    costas_metrics_acc_t metrics;
};

struct fll_loop_context_t {
    float phase;
    float freq;
    float alpha;
    float beta;
    float max_freq;
    float min_freq;
    int n_taps;
    float* delay_r;
    float* delay_i;
    int delay_idx;
};

static inline int
gardner_need_reinit(const ted_state_t* ted, int sps, int* is_first_init) {
    const int first_init = (ted->omega_mid == 0.0f || ted->twice_sps < 2);
    if (is_first_init) {
        *is_first_init = first_init;
    }
    if (first_init) {
        return 1;
    }
    return (ted->sps > 0 && ted->sps != sps) ? 1 : 0;
}

static inline int
gardner_reinit_state(demod_state* d, ted_state_t* ted, int sps, int is_first_init, float* omega) {
    if (debug_cqpsk_enabled()) {
        DSD_FPRINTF(stderr, "[GARDNER] TED %s: sps=%d->%d old_omega=%.3f old_mu=%.3f (mu=%d for warmup)\n",
                    is_first_init ? "init" : "sps_change", ted->sps, sps, ted->omega, ted->mu, sps);
    }

    ted->mu = (float)sps;
    *omega = (float)sps;
    ted->omega = *omega;
    ted->omega_rel = 0.002f;
    ted->omega_mid = *omega;
    ted->omega_min = *omega * (1.0f - ted->omega_rel);
    ted->omega_max = *omega * (1.0f + ted->omega_rel);

    const int twice_sps_op25 = 2 * (int)ceilf(ted->omega_max);
    const int twice_sps_mmse = (int)ceilf(ted->omega_max / 2.0f) + DSD_MMSE_INTERP_TAPS + 1;
    const int twice_sps_required = (twice_sps_op25 > twice_sps_mmse) ? twice_sps_op25 : twice_sps_mmse;
    if (twice_sps_required > TED_DL_SIZE) {
        if (!g_warned_ted_dl_oversize) {
            DSD_FPRINTF(stderr, "[GARDNER] disabled: required delay line %d exceeds TED_DL_SIZE=%d (sps=%d)\n",
                        twice_sps_required, TED_DL_SIZE, sps);
            g_warned_ted_dl_oversize = true;
        }
        d->lp_len = 0;
        return 0;
    }

    ted->twice_sps = twice_sps_required;
    ted->dl_index = 0;
    ted->sps = sps;
    ted->ul_lookahead_live = 0;
    ted->dl[0] = 0.0f;
    ted->dl[1] = 0.0f;
    return 1;
}

static_assert(sizeof(demod_state::hb_workbuf) / sizeof(float) >= DSD_DEMOD_WORKBUF_LENGTH
                  && sizeof(demod_state::timing_buf) / sizeof(float) >= DSD_DEMOD_WORKBUF_LENGTH,
              "the Gardner writes either work buffer up to DSD_DEMOD_WORKBUF_LENGTH floats");

static inline void
gardner_init_loop_context(demod_state* d, ted_state_t* ted, float gain_mu, float gain_omega,
                          gardner_loop_context_t* ctx) {
    ctx->iq_in = d->lowpassed;
    /* The symbols go to the work buffer the samples are not in: a symbol the last block owed is written before this
       block's first sample is read, so writing over the input would overwrite that sample. The channel filter leaves
       its output in timing_buf after an odd half-band pass count. The buffer's capacity bounds the symbols, not the
       block's length: a one-pair block that pays an owed symbol must still read its sample. */
    ctx->iq_out = (d->lowpassed == d->timing_buf) ? d->hb_workbuf : d->timing_buf;
    ctx->out_cap = DSD_DEMOD_WORKBUF_LENGTH;
    ctx->dl = ted->dl;
    ctx->nc = d->lp_len >> 1;
    ctx->i = 0;
    ctx->o = 0;
    ctx->dl_index = ted->dl_index;
    ctx->twice_sps = ted->twice_sps;
    ctx->mu = ted->mu;
    ctx->omega = ted->omega;
    ctx->gain_mu = gain_mu;
    ctx->gain_omega = gain_omega;
    ctx->last_r = ted->last_r;
    ctx->last_j = ted->last_j;
    ctx->lock_accum = ted->lock_accum;
    ctx->lock_count = ted->lock_count;
}

static inline void
gardner_commit_loop_context(demod_state* d, ted_state_t* ted, const gardner_loop_context_t* ctx) {
    ted->mu = ctx->mu;
    ted->omega = ctx->omega;
    ted->dl_index = ctx->dl_index;
    ted->last_r = ctx->last_r;
    ted->last_j = ctx->last_j;
    ted->lock_accum = ctx->lock_accum;
    ted->lock_count = ctx->lock_count;

    if (ctx->o >= 2) {
        d->lowpassed = ctx->iq_out;
        d->lp_len = ctx->o;
    } else {
        d->lp_len = 0;
    }
}

static inline void
gardner_push_delay_sample(gardner_loop_context_t* ctx, float in_r, float in_j) {
    const size_t dl_i = (size_t)ctx->dl_index;
    const size_t dl_i2 = (size_t)ctx->dl_index + (size_t)ctx->twice_sps;
    ctx->dl[dl_i * 2] = in_r;
    ctx->dl[dl_i * 2 + 1] = in_j;
    ctx->dl[dl_i2 * 2] = in_r;
    ctx->dl[dl_i2 * 2 + 1] = in_j;
    ctx->dl_index++;
    if (ctx->dl_index >= ctx->twice_sps) {
        ctx->dl_index = 0;
    }
}

/* With kUplinkTiming each sample passes through the TETRA uplink look-ahead (tetra_uplink_timing.h) on its way into
   the delay line. */
template <bool kUplinkTiming>
static inline int
gardner_consume_until_ready(gardner_loop_context_t* ctx, dsd_tetra_ul_timing* ul) {
    while (ctx->mu > 1.0f && ctx->i < ctx->nc) {
        ctx->mu -= 1.0f;

        /* An out-of-range component (Inf, NaN or absurdly large: see sample_bits_in_range()) enters as 0. */
        float in_r = 0.0f;
        float in_j = 0.0f;
        load_pair_components_or_zero(ctx->iq_in + (size_t)ctx->i * 2, &in_r, &in_j);
        if (kUplinkTiming) {
            dsd_tetra_ul_timing_push(ul, in_r, in_j, &in_r, &in_j);
        } else {
            (void)ul;
        }

        gardner_push_delay_sample(ctx, in_r, in_j);
        ctx->i++;
    }
    return (ctx->i < ctx->nc) ? 1 : 0;
}

static inline void
gardner_compute_half_timing(float mu, float omega, int* half_sps, float* half_mu) {
    const float half_omega = omega / 2.0f;
    int hsps = (int)floorf(half_omega);
    float hmu = mu + half_omega - (float)hsps;
    if (hmu > 1.0f) {
        hmu -= 1.0f;
        hsps += 1;
    }
    if (hsps < 0) {
        hsps = 0;
    }
    *half_sps = hsps;
    *half_mu = hmu;
}

static inline int
gardner_interpolate_symbol(const gardner_loop_context_t* ctx, int half_sps, float half_mu, float* mid_r, float* mid_j,
                           float* sym_r, float* sym_j) {
    const int max_mid_idx = ctx->dl_index + DSD_MMSE_INTERP_TAPS - 1;
    const int max_sym_idx = ctx->dl_index + half_sps + DSD_MMSE_INTERP_TAPS - 1;
    if (max_mid_idx >= 2 * ctx->twice_sps || max_sym_idx >= 2 * ctx->twice_sps) {
        return 0;
    }

    dsd_mmse_interp_complex_8tap(ctx->dl + (size_t)ctx->dl_index * 2, ctx->mu, mid_r, mid_j);
    dsd_mmse_interp_complex_8tap(ctx->dl + (size_t)(ctx->dl_index + half_sps) * 2, half_mu, sym_r, sym_j);
    return 1;
}

/* Finite: every delay-line sample passed sample_bits_in_range(). */
static inline float
gardner_compute_symbol_error(float last_r, float last_j, float sym_r, float sym_j, float mid_r, float mid_j) {
    const float error_real = (last_r - sym_r) * mid_r;
    const float error_imag = (last_j - sym_j) * mid_j;
    const float symbol_error = error_real + error_imag;
    return clipf_limit(symbol_error, 1.0f);
}

static inline void
gardner_update_lock_accum(gardner_loop_context_t* ctx, float sym_r, float sym_j, float mid_r, float mid_j) {
    const float ie2 = sym_r * sym_r;
    const float io2 = mid_r * mid_r;
    const float qe2 = sym_j * sym_j;
    const float qo2 = mid_j * mid_j;
    const float yi = ((ie2 + io2) != 0.0f) ? (ie2 - io2) / (ie2 + io2) : 0.0f;
    const float yq = ((qe2 + qo2) != 0.0f) ? (qe2 - qo2) / (qe2 + qo2) : 0.0f;
    ctx->lock_accum += yi + yq;
    ctx->lock_count++;
}

static inline void
gardner_update_loop(gardner_loop_context_t* ctx, const ted_state_t* ted, float symbol_error, float sym_r, float sym_j) {
    const float sym_mag = sqrtf(sym_r * sym_r + sym_j * sym_j);
    ctx->omega += ctx->gain_omega * symbol_error * sym_mag;
    ctx->omega = ted->omega_mid + clipf_limit(ctx->omega - ted->omega_mid, ted->omega_rel);
    ctx->mu += ctx->omega + ctx->gain_mu * symbol_error;
}

/* The loop's fixed parameters, OP25's (costas_loop_cc_impl, built by p25_demodulator_dev.py as
   costas_loop_cc(0.008, 4, TWO_PI/4)): loop bandwidth 0.008 ("costas_alpha" there, which is the bandwidth, not the
   gain), critical damping sqrt(2)/2, and the frequency held to +-1.0 rad/symbol. The gains follow costas_loop_cc_impl's
   update_gains(), the formula of GNU Radio's control_loop:
     denom = 1 + 2*damping*loop_bw + loop_bw^2, alpha = 4*damping*loop_bw / denom, beta = 4*loop_bw^2 / denom */
static inline void
costas_init_if_needed(dsd_costas_loop_state_t* c) {
    if (c->initialized) {
        return;
    }
    const float loop_bw = 0.008f;
    const float damping = 0.70710678118654752440f;
    const float denom = 1.0f + 2.0f * damping * loop_bw + loop_bw * loop_bw;
    c->alpha = (4.0f * damping * loop_bw) / denom;
    c->beta = (4.0f * loop_bw * loop_bw) / denom;
    c->max_freq = 1.0f;
    c->min_freq = -1.0f;
    c->initialized = 1;
}

static inline void
costas_prepare_loop_context(const dsd_costas_loop_state_t* c, costas_loop_context_t* ctx) {
    ctx->max_phase = kPi / 2.0f;
    ctx->min_phase = -ctx->max_phase;
    ctx->phase = stored_float_is_finite(&c->phase) ? clampf_range(c->phase, ctx->min_phase, ctx->max_phase) : 0.0f;
    ctx->freq = c->freq;
    ctx->alpha = c->alpha;
    ctx->beta = c->beta;
    ctx->max_freq = c->max_freq;
    ctx->min_freq = c->min_freq;
    ctx->error_smooth = stored_float_is_finite(&c->error_smooth) ? c->error_smooth : 0.0f;
    ctx->last_error = 0.0f;
    ctx->rail_step = 0;
    ctx->metrics.err_abs_acc = 0.0f;
    ctx->metrics.err_raw_abs_acc = 0.0f;
    ctx->metrics.confidence_acc = 0.0f;
    ctx->metrics.zero_conf_count = 0;
}

/* A sample with an out-of-range component (Inf, NaN or absurdly large: see sample_bits_in_range()) is rotated as 0
 * and then dropped: it goes out as 0 and counts as a zero-confidence symbol, which holds the loop and restarts the
 * error smoothing. */
static inline void
costas_process_symbol(costas_loop_context_t* ctx, const float* sample, float* out_r, float* out_j) {
    float in_r = 0.0f;
    float in_j = 0.0f;
    const bool in_range = load_pair_or_zero(sample, &in_r, &in_j);

    float nco_r = 0.0f;
    float nco_j = 0.0f;
    dsd_sincosf_clamped_half_pi(-ctx->phase, &nco_j, &nco_r);

    const float rot_r = in_r * nco_r - in_j * nco_j;
    const float rot_j = in_r * nco_j + in_j * nco_r;

    float det_r = 0.0f;
    float det_j = 0.0f;
    const float confidence = normalize_costas_detector_sample(in_range, rot_r, rot_j, &det_r, &det_j);

    float error = 0.0f;
    float error_raw = 0.0f;
    if (confidence <= 0.0f) {
        ctx->error_smooth = 0.0f;
        ctx->metrics.zero_conf_count++;
    } else {
        error_raw = clipf_limit(phase_detector_4(det_r, det_j) * confidence, 1.0f);
        const float smooth_alpha = cqpsk_costas_error_smooth_alpha(error_raw, ctx->error_smooth);
        ctx->error_smooth += smooth_alpha * (error_raw - ctx->error_smooth);
        error = clipf_limit(ctx->error_smooth, 1.0f);
        ctx->metrics.confidence_acc += confidence;
    }

    ctx->last_error = error;
    ctx->metrics.err_abs_acc += fabsf(error);
    ctx->metrics.err_raw_abs_acc += fabsf(error_raw);

    ctx->freq += ctx->beta * error;
    ctx->phase += ctx->freq + ctx->alpha * error;
    if (ctx->rail_step) {
        /* The detector repeats every quarter turn, so a phase a quarter turn back is the same lock. Pinned at the rail
           instead, the loop sees the symmetric noise clipped and winds its frequency up to its own clamp: a fast carrier
           pull-in sweeps the differential rotation it tracks past the rail, and the loop never came back. */
        if (ctx->phase > ctx->max_phase) {
            ctx->phase -= kPi / 2.0f;
        } else if (ctx->phase < ctx->min_phase) {
            ctx->phase += kPi / 2.0f;
        }
    }
    ctx->phase = clampf_range(ctx->phase, ctx->min_phase, ctx->max_phase);
    ctx->freq = clampf_range(ctx->freq, ctx->min_freq, ctx->max_freq);

    *out_r = det_r;
    *out_j = det_j;
}

static inline void
costas_store_metrics(demod_state* d, const costas_metrics_acc_t* metrics, int pairs) {
    if (pairs <= 0) {
        d->costas_err_avg_q14 = 0;
        d->costas_err_raw_avg_q14 = 0;
        d->costas_conf_avg_q14 = 0;
        d->costas_zero_conf_pct = 0;
        return;
    }

    const float inv_pairs = 1.0f / (float)pairs;
    d->costas_err_avg_q14 = q14_from_ratio(metrics->err_abs_acc * inv_pairs, 32767);
    d->costas_err_raw_avg_q14 = q14_from_ratio(metrics->err_raw_abs_acc * inv_pairs, 32767);
    d->costas_conf_avg_q14 = q14_from_ratio(metrics->confidence_acc * inv_pairs, 16384);
    d->costas_zero_conf_pct = percent_from_count(metrics->zero_conf_count, pairs);
}

static inline void
costas_commit_loop(dsd_costas_loop_state_t* c, const costas_loop_context_t* ctx) {
    c->phase = ctx->phase;
    c->freq = ctx->freq;
    c->error = ctx->last_error;
    c->error_smooth = ctx->error_smooth;
}

/* The sample loop indexes the mirrored delay line at delay_idx and delay_idx + n_taps, so it needs the filter's tap
 * count within [3, FLL_BAND_EDGE_MAX_TAPS] and delay_idx within [0, n_taps). Every writer of the persisted state keeps
 * that, so a state outside it is corrupt rather than reachable; it is designed afresh instead of being indexed. */
static inline int
fll_delay_line_consistent(const dsd_fll_band_edge_state_t* f) {
    return f->n_taps >= 3 && f->n_taps <= FLL_BAND_EDGE_MAX_TAPS && f->delay_idx >= 0 && f->delay_idx < f->n_taps;
}

/* The parameters are fixed constants (dsd_fll_band_edge_params_for()), so any difference is a different chain. */
static inline int
fll_params_differ(const dsd_fll_band_edge_state_t* f, dsd_fll_band_edge_params p) {
    return (fabsf(f->rolloff - p.rolloff) > 1e-6f || fabsf(f->loop_bw_scale - p.loop_bw_scale) > 1e-6f) ? 1 : 0;
}

static inline int
fll_need_reinit(const dsd_fll_band_edge_state_t* f, int sps, dsd_fll_band_edge_params p, int* is_first_init) {
    const int first_init = !f->initialized;
    if (is_first_init) {
        *is_first_init = first_init;
    }
    if (first_init || !fll_delay_line_consistent(f)) {
        return 1;
    }
    return ((f->sps > 0 && f->sps != sps) || fll_params_differ(f, p)) ? 1 : 0;
}

/* GNU Radio control_loop::update_gains() at loop bandwidth loop_bw_scale * 2*pi/sps/350 (OP25's FLL bandwidth for a
 * scale of 1), critically damped. */
static void
fll_set_loop_gains(dsd_fll_band_edge_state_t* f, int sps, float loop_bw_scale) {
    const float loop_bw = kTwoPi / (float)sps / 350.0f * loop_bw_scale;
    const float damping = 0.70710678118654752440f;
    const float denom = 1.0f + 2.0f * damping * loop_bw + loop_bw * loop_bw;
    f->loop_bw = loop_bw;
    f->alpha = (4.0f * damping * loop_bw) / denom;
    f->beta = (4.0f * loop_bw * loop_bw) / denom;
}

/* The TETRA gears start over, acquiring (dsd_fll_band_edge_tetra_boundary()). */
static void
fll_tetra_gear_reset(dsd_fll_band_edge_state_t* f) {
    f->tetra_track = 0;
    f->tetra_have_ref = 0;
    f->tetra_ref_total = 0.0f;
    for (int k = 0; k < DSD_TETRA_FLL_LOCK_WINDOW; k++) {
        f->tetra_err[k] = 0.0f;
    }
    f->tetra_err_idx = 0;
    f->tetra_err_count = 0;
    f->tetra_lock_run = 0;
}

static void
fll_configure_loop_params(dsd_fll_band_edge_state_t* f, int sps, float loop_bw_scale) {
    fll_set_loop_gains(f, sps, loop_bw_scale);
    f->max_freq = 1.0f;
    f->min_freq = -1.0f;
    fll_tetra_gear_reset(f);
}

/* The one band-edge design both init paths run: filters at the parameters' rolloff with OP25's filter size 2*sps+1,
 * then the loop gains. It records sps and the parameters, which key the next redesign. State handling (phase, delay
 * line, frequency) stays with each caller.
 *
 * OP25 (p25_demodulator_dev.py line 403):
 *   self.fll = digital.fll_band_edge_cc(sps, excess_bw, 2*sps+1, TWO_PI/sps/350)
 * with excess_bw 0.2. Band-edge frequencies are SPS- and rolloff-dependent, ±(1+rolloff)/(2*sps), so a design for
 * other parameters gives garbage band-edge energy estimates. */
static void
fll_design(dsd_fll_band_edge_state_t* f, int sps, dsd_fll_band_edge_params p) {
    const int filter_size = 2 * sps + 1;
    fll_band_edge_design_filter(f, sps, p.rolloff, filter_size);
    fll_configure_loop_params(f, sps, p.loop_bw_scale);
    f->rolloff = p.rolloff;
    f->loop_bw_scale = p.loop_bw_scale;
}

static inline void
fll_reinit_state(const demod_state* d, dsd_fll_band_edge_state_t* f, int sps, dsd_fll_band_edge_params p,
                 int is_first_init) {
    /* Read before the redesign overwrites the state: they name the trigger in the debug log. */
    const int inconsistent = !is_first_init && !fll_delay_line_consistent(f);
    const int sps_change = f->sps != sps;
    const int filter_size = 2 * sps + 1;
    fll_design(f, sps, p);

    f->phase = 0.0f;
    if (is_first_init) {
        f->freq = 0.0f;
    }
    f->delay_idx = 0;
    fll_band_edge_clear_delay(f);

    if (debug_cqpsk_enabled()) {
        const float sample_rate = (float)(d->complex_rate > 0 ? d->complex_rate : 24000);
        const float freq_hz = f->freq * (sample_rate / kTwoPi);
        if (is_first_init) {
            DSD_FPRINTF(stderr, "[FLL] init: sps=%d filter_size=%d loop_bw=%.6f\n", sps, filter_size, f->loop_bw);
        } else if (inconsistent) {
            DSD_FPRINTF(stderr, "[FLL] inconsistent_state: sps=%d filter_size=%d freq=%.1fHz (preserved)\n", sps,
                        filter_size, freq_hz);
        } else if (sps_change) {
            DSD_FPRINTF(stderr, "[FLL] sps_change: sps=%d filter_size=%d freq=%.1fHz (preserved)\n", sps, filter_size,
                        freq_hz);
        } else {
            DSD_FPRINTF(stderr, "[FLL] params_change: sps=%d rolloff=%.2f loop_bw=%.6f freq=%.1fHz (preserved)\n", sps,
                        f->rolloff, f->loop_bw, freq_hz);
        }
    }
}

static inline void
fll_prepare_loop_context(dsd_fll_band_edge_state_t* f, fll_loop_context_t* ctx) {
    ctx->phase = f->phase;
    ctx->freq = f->freq;
    ctx->alpha = f->alpha;
    ctx->beta = f->beta;
    ctx->max_freq = f->max_freq;
    ctx->min_freq = f->min_freq;
    ctx->n_taps = f->n_taps;
    ctx->delay_r = f->delay_r;
    ctx->delay_i = f->delay_i;
    ctx->delay_idx = f->delay_idx;
}

static inline void
fll_convolve_band_edges(const dsd_fll_band_edge_state_t* f, const fll_loop_context_t* ctx, float newest_r,
                        float newest_i, float* lower_r, float* lower_i, float* upper_r, float* upper_i) {
    /* Accumulate the four real dot products once for both conjugate filters.
     * Independent sums let the compiler vectorize across taps; combining them
     * afterward halves the products and coefficient loads in the convolution.
     * The newest sample (tap 0) comes from the caller's registers, not the delay line it was just stored in: a
     * vectorized loop reading it back stalled on the store. The sums run in the same order either way. */
    float rr = 0.0f;
    float ii = 0.0f;
    float ri = 0.0f;
    float ir = 0.0f;
    rr += newest_r * f->taps_upper_r[0];
    ii += newest_i * f->taps_upper_i[0];
    ri += newest_r * f->taps_upper_i[0];
    ir += newest_i * f->taps_upper_r[0];

    const int delay_base = ctx->delay_idx + ctx->n_taps;
    for (int k = 1; k < ctx->n_taps; k++) {
        const int idx = delay_base - k;
        const float dr = ctx->delay_r[idx];
        const float di = ctx->delay_i[idx];

        rr += dr * f->taps_upper_r[k];
        ii += di * f->taps_upper_i[k];
        ri += dr * f->taps_upper_i[k];
        ir += di * f->taps_upper_r[k];
    }
    /* The lower filter is the complex conjugate of the upper filter. */
    *lower_r = rr + ii;
    *lower_i = ir - ri;
    *upper_r = rr - ii;
    *upper_i = ir + ri;
}

static inline float
fll_compute_error(float lower_r, float lower_i, float upper_r, float upper_i) {
    const float lower_mag2 = lower_r * lower_r + lower_i * lower_i;
    const float upper_mag2 = upper_r * upper_r + upper_i * upper_i;
    return clipf_limit(upper_mag2 - lower_mag2, 1.0f);
}

static inline void
fll_advance_loop(fll_loop_context_t* ctx, float error) {
    ctx->freq += ctx->beta * error;
    ctx->freq = clampf_range(ctx->freq, ctx->min_freq, ctx->max_freq);

    ctx->phase += ctx->freq + ctx->alpha * error;
    while (ctx->phase > kTwoPi) {
        ctx->phase -= kTwoPi;
    }
    while (ctx->phase < -kTwoPi) {
        ctx->phase += kTwoPi;
    }
}

static inline void
fll_process_sample(const dsd_fll_band_edge_state_t* f, fll_loop_context_t* ctx, float in_r, float in_i, float* out_r,
                   float* out_i) {
    float nco_r = 0.0f;
    float nco_i = 0.0f;
    dsd_sincosf_wrapped_two_pi(ctx->phase, &nco_i, &nco_r);

    *out_r = in_r * nco_r - in_i * nco_i;
    *out_i = in_r * nco_i + in_i * nco_r;

    ctx->delay_r[ctx->delay_idx] = *out_r;
    ctx->delay_i[ctx->delay_idx] = *out_i;
    ctx->delay_r[ctx->delay_idx + ctx->n_taps] = *out_r;
    ctx->delay_i[ctx->delay_idx + ctx->n_taps] = *out_i;

    float lower_r = 0.0f;
    float lower_i = 0.0f;
    float upper_r = 0.0f;
    float upper_i = 0.0f;
    fll_convolve_band_edges(f, ctx, *out_r, *out_i, &lower_r, &lower_i, &upper_r, &upper_i);

    ctx->delay_idx++;
    if (ctx->delay_idx == ctx->n_taps) {
        ctx->delay_idx = 0;
    }

    const float error = fll_compute_error(lower_r, lower_i, upper_r, upper_i);
    fll_advance_loop(ctx, error);
}

static inline void
fll_commit_loop(dsd_fll_band_edge_state_t* f, const fll_loop_context_t* ctx) {
    f->phase = ctx->phase;
    f->freq = ctx->freq;
    f->delay_idx = ctx->delay_idx;
}

} // namespace

/* An uplink session's Gardner gain, decided from the lock now (op25_gardner_gain_mu_for_lock()) and kept in @p ul
   until the next decision. */
static inline void
gardner_uplink_decide_gain(gardner_loop_context_t* ctx, const demod_state* d, dsd_tetra_ul_timing* ul) {
    /* An uplink session is TETRA's, which never proves P25. */
    ul->gain_mu = op25_gardner_gain_mu_for_lock(d, ctx->lock_accum, ctx->lock_count, false);
    ctx->gain_mu = ul->gain_mu;
    ctx->gain_omega = 0.1f * ul->gain_mu * ul->gain_mu;
}

/* The Gardner loop over a block. With kUplinkTiming the samples come through the TETRA uplink look-ahead, after each
   symbol the next strobe moves onto the grid of a burst its training placed (dsd_tetra_ul_timing_align()), and the
   gain is decided every DSD_TETRA_UL_GAIN_SYMBOLS symbols, not per block, so the symbols do not depend on the cut. */
template <bool kUplinkTiming>
static void
gardner_run_loop(gardner_loop_context_t* ctx_ptr, const demod_state* d, const ted_state_t* ted,
                 dsd_tetra_ul_timing* ul) {
    gardner_loop_context_t& ctx = *ctx_ptr;
    while (ctx.o < ctx.out_cap && ctx.i < ctx.nc) {
        if (!gardner_consume_until_ready<kUplinkTiming>(&ctx, ul)) {
            break;
        }

        int half_sps = 0;
        float half_mu = 0.0f;
        gardner_compute_half_timing(ctx.mu, ctx.omega, &half_sps, &half_mu);

        float mid_r = 0.0f;
        float mid_j = 0.0f;
        float sym_r = 0.0f;
        float sym_j = 0.0f;
        if (!gardner_interpolate_symbol(&ctx, half_sps, half_mu, &mid_r, &mid_j, &sym_r, &sym_j)) {
            ctx.mu += ctx.omega;
            continue;
        }

        const float symbol_error = gardner_compute_symbol_error(ctx.last_r, ctx.last_j, sym_r, sym_j, mid_r, mid_j);
        gardner_update_lock_accum(&ctx, sym_r, sym_j, mid_r, mid_j);
        gardner_update_loop(&ctx, ted, symbol_error, sym_r, sym_j);
        if (kUplinkTiming) {
            /* The next strobe reads x[3 + mu + omega/2] of the delay line once mu is consumed down to (0, 1]: from
               the next sample taken, that is -twice_sps + 3 + mu + omega/2 (gardner_compute_half_timing()). */
            const double next_strobe = (double)(3 - ctx.twice_sps) + (double)ctx.mu + 0.5 * (double)ctx.omega;
            float move = 0.0f;
            if (dsd_tetra_ul_timing_align(ul, next_strobe, ctx.omega, &move)) {
                ctx.mu += move;
            }
        }
        ctx.last_r = sym_r;
        ctx.last_j = sym_j;
        ctx.iq_out[ctx.o++] = sym_r;
        ctx.iq_out[ctx.o++] = sym_j;
        if (kUplinkTiming) {
            ul->symbols_out++;
            if (ul->symbols_out % DSD_TETRA_UL_GAIN_SYMBOLS == 0U) {
                gardner_uplink_decide_gain(&ctx, d, ul);
            }
        } else {
            (void)d;
        }
    }
}

/*
 * OP25-compatible Gardner timing recovery block.
 *
 * Direct port of OP25's gardner_cc_impl::general_work() from:
 *   op25/gr-op25_repeater/lib/gardner_cc_impl.cc
 *
 * This is PURE timing recovery - NO carrier tracking, NO NCO rotation.
 * The carrier is tracked separately by the downstream Costas loop.
 *
 * Signal flow:
 *   Input: AGC'd complex samples at sample rate
 *   Processing:
 *     1. Push samples to circular delay line
 *     2. When mu accumulates past 1.0, interpolate symbol and mid-symbol
 *     3. Compute Gardner error: (last - current) * mid
 *     4. Update omega and mu
 *     5. Update lock detector (Yair Linn method)
 *   Output: Symbol-rate complex samples (timing corrected, NOT carrier corrected)
 *
 * Separation from the carrier-recovery stage:
 *   - NO NCO rotation applied to input samples
 *   - NO phase error computation or Costas tracking
 *   - Output is raw symbols, not carrier-corrected
 *
 * Blocks (issue #572): every block, however short, runs through the state kept
 * in ted_state (mu, omega, the delay line, the last symbol). A symbol comes out
 * once mu has run down and one more sample is in, which may be in the next
 * block, so a stream gives the same symbols however it is cut; a block can make
 * none. Only the adaptive gain is decided per block.
 */
/* Every burst the Gardner aligns in one block waits for the carrier loop (dsd_tetra_ul_timing_align()). A block holds
   at most DSD_DEMOD_WORKBUF_LENGTH / 2 samples, so at 2 samples a symbol fewer control uplink bursts (103 symbols)
   than the queue holds, one more waiting from the block before included. */
static_assert((DSD_TETRA_UL_CARRIERS - 1) * 103 * DSD_TETRA_UL_MIN_SPS >= DSD_DEMOD_WORKBUF_LENGTH / 2,
              "the uplink carrier queue holds every burst of the largest block");

extern "C" void
op25_gardner_cc(struct demod_state* d) {
    if (!d || !d->lowpassed || d->lp_len < 2 || !d->cqpsk_enable) {
        return;
    }

    ted_state_t* ted = &d->ted_state;
    const int sps = dsd_cqpsk_timing_sps(d);
    float omega = ted->omega;
    int is_first_init = 0;
    if (gardner_need_reinit(ted, sps, &is_first_init) && !gardner_reinit_state(d, ted, sps, is_first_init, &omega)) {
        return;
    }

    const float gain_mu = op25_gardner_gain_mu_for_state(d, ted, gardner_p25_proven(d));
    d->ted_effective_gain = gain_mu;
    const float gain_omega = 0.1f * gain_mu * gain_mu;

    gardner_loop_context_t ctx;
    gardner_init_loop_context(d, ted, gain_mu, gain_omega, &ctx);
    ctx.omega = omega;

    if (dsd_demod_tetra_uplink_timing_runs(d, sps)) {
        dsd_tetra_ul_timing* ul = &d->tetra_ul_timing;
        const int direct = d->tetra_uplink ? 0 : 1;
        if (!ted->ul_lookahead_live || ul->sps != sps || ul->direct != direct) {
            /* The delay line starts over with the look-ahead: what it held came before whatever started the look-ahead
               over (a dropped block, a retune, a reset, a direct mode carrier's first DSB) and would land after it. A
               flush left it all zeros. */
            DSD_MEMSET(ted->dl, 0, sizeof(ted->dl));
            if (direct) {
                dsd_tetra_ul_timing_reset_direct(ul, sps);
            } else {
                dsd_tetra_ul_timing_reset(ul, sps);
            }
            ted->ul_lookahead_live = 1;
        }
        /* The gain the last decision left, or the first decision, at the reset. */
        if (ul->gain_mu > 0.0f) {
            ctx.gain_mu = ul->gain_mu;
            ctx.gain_omega = 0.1f * ul->gain_mu * ul->gain_mu;
        } else {
            gardner_uplink_decide_gain(&ctx, d, ul);
        }
        gardner_run_loop<true>(&ctx, d, ted, ul);
        d->ted_effective_gain = ctx.gain_mu;
    } else {
        ted->ul_lookahead_live = 0;
        gardner_run_loop<false>(&ctx, d, ted, nullptr);
    }

    gardner_commit_loop_context(d, ted, &ctx);
}

/*
 * External differential phasor.
 *
 * y[n] = x[n] * conj(x[n-1])
 *
 * From OP25's p25_demodulator_dev.py line 408:
 *   self.diffdec = digital.diff_phasor_cc()
 *
 * This is applied AFTER Gardner timing recovery, producing raw differential
 * phase symbols for the Costas loop.
 */
extern "C" void
op25_diff_phasor_cc(struct demod_state* d) {
    if (!d || !d->lowpassed || d->lp_len < 2) {
        return;
    }

    const int pairs = d->lp_len >> 1;
    float* iq = d->lowpassed;

    float prev_r = d->cqpsk_diff_prev_r;
    float prev_j = d->cqpsk_diff_prev_j;

    for (int n = 0; n < pairs; n++) {
        const size_t nn = (size_t)n;
        float cur_r = iq[nn * 2];
        float cur_j = iq[nn * 2 + 1];

        /* y = x * conj(prev) = (cur_r + j*cur_j) * (prev_r - j*prev_j) */
        float out_r = cur_r * prev_r + cur_j * prev_j;
        float out_j = cur_j * prev_r - cur_r * prev_j;

        iq[nn * 2] = out_r;
        iq[nn * 2 + 1] = out_j;

        prev_r = cur_r;
        prev_j = cur_j;
    }

    d->cqpsk_diff_prev_r = prev_r;
    d->cqpsk_diff_prev_j = prev_j;
}

/* The Costas loop over a block's symbols. With kUplinkCarrier (a TETRA uplink session's burst timing,
   tetra_uplink_timing.h) the loop takes a burst's rotation, measured on its training, at the burst's first symbol,
   with its frequency and error smoothing started over. */
template <bool kUplinkCarrier>
static void
costas_run_loop(costas_loop_context_t* ctx, float* iq, int pairs, dsd_tetra_ul_timing* ul) {
    for (int n = 0; n < pairs; n++) {
        const size_t nn = (size_t)n;
        float out_r = 0.0f;
        float out_j = 0.0f;
        if (kUplinkCarrier) {
            float phase = 0.0f;
            if (dsd_tetra_ul_timing_carrier(ul, &phase)) {
                ctx->phase = phase;
                ctx->freq = 0.0f;
                ctx->error_smooth = 0.0f;
            }
        } else {
            (void)ul;
        }
        costas_process_symbol(ctx, iq + nn * 2, &out_r, &out_j);
        iq[nn * 2] = out_r;
        iq[nn * 2 + 1] = out_j;
    }
}

/*
 * OP25-compatible Costas loop at symbol rate.
 *
 * Direct port of OP25's costas_loop_cc_impl::work() from:
 *   op25/gr-op25_repeater/lib/costas_loop_cc_impl.cc
 *
 * This operates on DIFFERENTIALLY DECODED symbols (after diff_phasor_cc).
 * The phase detector expects OP25 differential QPSK symbols at diagonal
 * positions. dsd-neo normalizes reliable phasor magnitudes before detection,
 * weights loop updates by raw phasor magnitude, and smooths discriminator
 * error so noisy simulcast symbols do not kick the loop as hard.
 *
 * Signal flow:
 *   Input: Symbol-rate differential phasors from diff_phasor_cc
 *   Processing:
 *     1. NCO rotation: out = in * exp(-j*phase)
 *     2. Phase error detection (QPSK detector)
 *     3. Loop filter update (PI controller)
 *     4. Phase limiting to ±π/2
 *   Output: Carrier-corrected differential phasors
 *
 * The loop parameters are OP25's, fixed (costas_init_if_needed()).
 */
extern "C" void
op25_costas_loop_cc(struct demod_state* d) {
    if (!d || !d->lowpassed || d->lp_len < 2 || !d->cqpsk_enable) {
        return;
    }

    dsd_costas_loop_state_t* c = &d->costas_state;
    costas_init_if_needed(c);

    const int pairs = d->lp_len >> 1;
    float* iq = d->lowpassed;

    costas_loop_context_t ctx;
    costas_prepare_loop_context(c, &ctx);
    ctx.rail_step = d->tetra_chain ? 1 : 0;
    /* Both instantiations get the session's timing, so neither hands the carrier read a null pointer; the plain loop
       never reads it. */
    if (d->ted_state.ul_lookahead_live) {
        costas_run_loop<true>(&ctx, iq, pairs, &d->tetra_ul_timing);
    } else {
        costas_run_loop<false>(&ctx, iq, pairs, &d->tetra_ul_timing);
    }

    costas_commit_loop(c, &ctx);
    costas_store_metrics(d, &ctx.metrics, pairs);
}

/*
 * Design band-edge filters for FLL.
 *
 * Direct port of GNU Radio's fll_band_edge_cc_impl::design_filter().
 *
 * The band-edge filters are the derivatives of the pulse shaping filter
 * at the band edges. For raised-cosine, this is a sine wave at the rolloff
 * transition, extended to a half-wave which is equivalent to the sum of
 * two sinc functions in time.
 *
 * Parameters:
 *   sps: samples per symbol
 *   rolloff: excess bandwidth (0.0 to 1.0, typically 0.2 for P25)
 *   n_taps: number of filter taps (OP25 uses 2*sps+1)
 */
static void
fll_band_edge_design_filter(dsd_fll_band_edge_state_t* f, int sps, float rolloff, int n_taps) {
    if (n_taps > FLL_BAND_EDGE_MAX_TAPS) {
        n_taps = FLL_BAND_EDGE_MAX_TAPS;
    }
    if (n_taps < 3) {
        n_taps = 3;
    }

    f->n_taps = n_taps;
    f->sps = sps;

    /* GNU Radio fll_band_edge_cc_impl::design_filter() exact port:
     *
     * The baseband filter is built using:
     *   M = round(filter_size / samps_per_sym)
     *   k = -M + i * 2.0 / samps_per_sym
     *   tap = sinc(rolloff * k - 0.5) + sinc(rolloff * k + 0.5)
     *
     * Then normalized by power, and modulated to band edges:
     *   freq = (-N + i) / (2.0 * samps_per_sym) where N = (filter_size - 1) / 2
     *   lower = tap * exp(-j * 2π * (1 + rolloff) * freq)
     *   upper = tap * exp(+j * 2π * (1 + rolloff) * freq)
     *
     * Taps are stored in REVERSE order for the FIR implementation.
     */

    float M = roundf((float)n_taps / (float)sps);
    int N = (n_taps - 1) / 2;

    /* Build baseband filter taps - use stack array since n_taps <= FLL_BAND_EDGE_MAX_TAPS */
    float bb[FLL_BAND_EDGE_MAX_TAPS];
    float power = 0.0f;

    for (int i = 0; i < n_taps; i++) {
        /* k = -M + i * 2.0 / samps_per_sym */
        float k = -M + (float)i * 2.0f / (float)sps;

        /* sinc(rolloff * k - 0.5) + sinc(rolloff * k + 0.5) */
        float arg_m = rolloff * k - 0.5f;
        float arg_p = rolloff * k + 0.5f;

        float sinc_m, sinc_p;
        if (fabsf(arg_m) < 1e-6f) {
            sinc_m = 1.0f;
        } else {
            sinc_m = sinf(kPi * arg_m) / (kPi * arg_m);
        }
        if (fabsf(arg_p) < 1e-6f) {
            sinc_p = 1.0f;
        } else {
            sinc_p = sinf(kPi * arg_p) / (kPi * arg_p);
        }

        bb[i] = sinc_m + sinc_p;
        power += bb[i] * bb[i];
    }

    /* Normalize by power (GNU Radio fll_band_edge_cc_impl::design_filter()).
     *
     * Note: GNU Radio divides by the sum of squares (power), not sqrt(power).
     * This affects the band-edge error magnitude and thus the effective loop gain. */
    if (power > 0.0f) {
        float norm = 1.0f / power;
        for (int i = 0; i < n_taps; i++) {
            bb[i] *= norm;
        }
    }

    /* Create band-edge filters by modulating to upper and lower band edges.
     * GNU Radio stores taps in REVERSE order, so we do the same.
     * freq = (-N + i) / (2.0 * samps_per_sym)
     * phase = 2π * (1 + rolloff) * freq
     */
    for (int i = 0; i < n_taps; i++) {
        float freq = (float)(-N + i) / (2.0f * (float)sps);
        float phase = kTwoPi * (1.0f + rolloff) * freq;

        /* Store the upper band edge in reverse order, and its exact conjugate
         * for the lower edge. The convolution shares their real dot products. */
        size_t rev_idx = (size_t)(n_taps - 1 - i);
        f->taps_upper_r[rev_idx] = bb[i] * cosf(phase);
        f->taps_upper_i[rev_idx] = bb[i] * sinf(phase);
        f->taps_lower_r[rev_idx] = f->taps_upper_r[rev_idx];
        f->taps_lower_i[rev_idx] = -f->taps_upper_i[rev_idx];
    }

    f->initialized = 1;
}

extern "C" dsd_fll_band_edge_params
dsd_fll_band_edge_params_for(int tetra_chain) {
    dsd_fll_band_edge_params p;
    if (tetra_chain) {
        /* The TETRA pulse's rolloff; 4x the loop bandwidth, since behind the matched filter the band edges carry less
         * energy and the default loop pulls in too slowly. */
        p.rolloff = 0.35f;
        p.loop_bw_scale = 4.0f;
    } else {
        p.rolloff = 0.2f; /* OP25 _def_excess_bw */
        p.loop_bw_scale = 1.0f;
    }
    return p;
}

/* The DSD_NEO_DEBUG_CQPSK line for an FLL init: which of first init, sps change, parameter change or same-design retune
 * reset it is. */
static void
fll_log_init(const dsd_fll_band_edge_state_t* f, int sps, dsd_fll_band_edge_params p, int is_first_init,
             int is_sps_change, int is_params_change) {
    if (is_first_init) {
        DSD_FPRINTF(stderr, "[FLL-INIT] first init sps=%d\n", sps);
    } else if (is_sps_change) {
        DSD_FPRINTF(stderr, "[FLL-INIT] sps change %d->%d (freq preserved)\n", f->sps, sps);
    } else if (is_params_change) {
        DSD_FPRINTF(stderr,
                    "[FLL-INIT] params change sps=%d rolloff %.2f->%.2f loop_bw x%.0f->x%.0f (freq preserved)\n", sps,
                    f->rolloff, p.rolloff, f->loop_bw_scale, p.loop_bw_scale);
    } else {
        DSD_FPRINTF(stderr, "[FLL-INIT] retune reset sps=%d (freq preserved)\n", sps);
    }
}

/*
 * Initialize FLL band-edge filter for a given samples-per-symbol and design parameters.
 *
 * Designs the band-edge filters and sets loop parameters upfront, avoiding
 * the lazy initialization in op25_fll_band_edge_cc() that can cause poor
 * acquisition on the first few sample blocks after cold start or retune.
 *
 * This should be called during demod_reset_on_retune() when CQPSK is enabled
 * and the SPS is known.
 *
 * The initializer preserves the frequency estimate so callers can retain it
 * across same-frequency resets, SPS changes and parameter changes. Hardware retune
 * policy remains the caller's responsibility; rtl_sdr_fm clears the estimate or
 * restores a seed learned on the target frequency before invoking this initializer.
 */
extern "C" void
dsd_fll_band_edge_init_params(dsd_fll_band_edge_state_t* f, int sps, dsd_fll_band_edge_params p) {
    if (!f || sps < 1 || !(p.rolloff > 0.0f && p.rolloff <= 1.0f) || !(p.loop_bw_scale > 0.0f)) {
        return;
    }

    int is_first_init = !f->initialized;
    int is_sps_change = f->initialized && f->sps != sps && f->sps > 0;
    int is_params_change = f->initialized && !is_sps_change && fll_params_differ(f, p);

    /* Debug: log FLL init when DSD_NEO_DEBUG_CQPSK=1 */
    if (debug_cqpsk_enabled()) {
        fll_log_init(f, sps, p, is_first_init, is_sps_change, is_params_change);
    }

    /* Redesign filters only on first init or when SPS or the parameters change.
     * On a same-design retune, keep existing filters but reset phase/delay.
     *
     * GNU Radio's set_samples_per_symbol() redesigns filters but preserves
     * the frequency estimate: the LO offset (tracked by freq) is independent
     * of the symbol rate and of the filter design. */
    if (is_first_init || is_sps_change || is_params_change) {
        fll_design(f, sps, p);
    }

    /* State reset behavior - preserve the caller-provided frequency seed, then
     * reset phase and delay.
     *
     * OP25 rx.py set_freq() calls demod.reset() which only resets the Costas
     * loop, not the FLL. OP25 commonly performs channel selection within a
     * wider continuously sampled RF stream, where the receiver oscillator term
     * remains shared.
     *
     * dsd-neo also supports narrow hardware CC/VC retunes. Those hops can move
     * between transmitters or exciters with different residual offsets, so the
     * retune layer explicitly clears the seed on an RF frequency change. This
     * function deliberately does not override that policy decision.
     *
     * Reset:
     *   - Phase: new samples have no phase relationship to old
     *   - Delay lines: must be cleared when filters are redesigned
     *   - Frequency: preserved exactly as seeded by the caller
     *   - The TETRA gears: acquiring again, at the design's gains
     */
    f->phase = 0.0f;
    /* f->freq is caller-owned retune policy state. */
    f->delay_idx = 0;
    fll_band_edge_clear_delay(f);
    if (f->tetra_track) {
        fll_set_loop_gains(f, f->sps, f->loop_bw_scale);
    }
    fll_tetra_gear_reset(f);
}

extern "C" int
dsd_cqpsk_timing_sps(const struct demod_state* d) {
    return (d && d->ted_sps > 0) ? d->ted_sps : 5;
}

/* The P25 parameters, for callers without a demod to read the chain from. */
extern "C" void
dsd_fll_band_edge_init(dsd_fll_band_edge_state_t* f, int sps) {
    dsd_fll_band_edge_init_params(f, sps, dsd_fll_band_edge_params_for(0));
}

/* The TETRA tracking mixer and the combined carrier estimate (costas.h). The carrier estimate is pre_freq + freq: the
 * mixer ahead of the channel filter carries up to its bound, and the FLL tracks the residual within its own clamp. */

extern "C" float
dsd_fll_band_edge_total_freq(const dsd_fll_band_edge_state_t* f) {
    return f ? f->pre_freq + f->freq : 0.0f;
}

/* A bound that is not a positive finite value means no mixer. */
static float
tetra_premix_limit_or_zero(float pre_limit) {
    return (computed_float_is_finite(pre_limit) && pre_limit > 0.0f) ? pre_limit : 0.0f;
}

extern "C" void
dsd_fll_band_edge_split_total(dsd_fll_band_edge_state_t* f, float total, float pre_limit) {
    if (!f) {
        return;
    }
    if (!computed_float_is_finite(total)) {
        f->pre_freq = 0.0f;
        f->freq = 0.0f;
        return;
    }
    const float limit = tetra_premix_limit_or_zero(pre_limit);
    const float pre = clampf_range(total, -limit, limit);
    f->pre_freq = pre;
    f->freq = clampf_range(total - pre, f->min_freq, f->max_freq);
}

extern "C" void
dsd_fll_band_edge_fold(dsd_fll_band_edge_state_t* f) {
    if (!f) {
        return;
    }
    float total = f->freq + f->pre_freq;
    if (!computed_float_is_finite(total)) {
        total = 0.0f;
    }
    f->freq = clampf_range(total, f->min_freq, f->max_freq);
    f->pre_freq = 0.0f;
    f->pre_re = 1.0f;
    f->pre_im = 0.0f;
}

extern "C" void
dsd_fll_band_edge_transfer(dsd_fll_band_edge_state_t* f, float pre_limit) {
    if (!f) {
        return;
    }
    const float pre = f->pre_freq;
    const float freq = f->freq;
    const float total = pre + freq;
    if (!computed_float_is_finite(total)) {
        return; /* a corrupt estimate stays where it is; the next reset clears it */
    }
    const float limit = tetra_premix_limit_or_zero(pre_limit);
    const float want = clampf_range(total, -limit, limit);
    f->freq = freq - (want - pre);
    f->pre_freq = want;
}

/* The TETRA FLL's gears (dsd_fll_band_edge_tetra_boundary()). The tracking loop narrows in octave steps from the
   design's 4x OP25's bandwidth to a quarter of it, one step every kTetraFllStepEvery sub-blocks, so each narrower loop
   starts from an estimate the one before it had already averaged: locked straight from the wide loop, the narrow one
   inherited the wide loop's jitter (tens of Hz) and took seconds to remove it. A quarter: behind the matched filter
   the band-edge estimate wanders with the bursts' content (on the 72 kHz real-air call about 120 Hz over seconds while
   the carrier holds within 3 Hz), and the steady estimate's spread was 62 Hz at 4x, 40 Hz at 1x and 12 Hz at a
   quarter, decoding the same. The lock tests are in band-edge error summed over DSD_TETRA_FLL_LOCK_WINDOW sub-blocks
   per sample per symbol. */
static const int kTetraFllTrackSteps = 4; /* 4x -> 2x, 1x, 0.5x, 0.25x */
static const int kTetraFllStepEvery = 4;
static const float kTetraFllLockBelow = 8.0f;
static const float kTetraFllUnlockAbove = 15.0f;
static const int kTetraFllLockRun = 8;

/* The loop gains at gear @p step: the design's bandwidth halved @p step times. */
static void
fll_tetra_set_gear(dsd_fll_band_edge_state_t* f, int step) {
    float scale = f->loop_bw_scale;
    for (int k = 0; k < step; k++) {
        scale *= 0.5f;
    }
    fll_set_loop_gains(f, f->sps, scale);
    f->tetra_track = step;
    f->tetra_lock_run = 0;
}

/* Takes the boundary's step into the error window. Returns 1 with the window's summed magnitude in *size once the window
   is full; the first boundary after a reset only takes its reference. */
static int
fll_tetra_window_take(dsd_fll_band_edge_state_t* f, float total, float* size) {
    if (!f->tetra_have_ref || !stored_float_is_finite(&f->tetra_ref_total)) {
        f->tetra_ref_total = total;
        f->tetra_have_ref = 1;
        return 0;
    }
    const float err = (total - f->tetra_ref_total) / (f->beta * (float)f->sps);
    f->tetra_ref_total = total;
    if (f->tetra_err_idx < 0 || f->tetra_err_idx >= DSD_TETRA_FLL_LOCK_WINDOW) {
        f->tetra_err_idx = 0; /* not reachable: the index stays within the window */
    }
    f->tetra_err[f->tetra_err_idx] = err;
    f->tetra_err_idx = (f->tetra_err_idx + 1) % DSD_TETRA_FLL_LOCK_WINDOW;
    if (f->tetra_err_count < DSD_TETRA_FLL_LOCK_WINDOW) {
        f->tetra_err_count++;
        return 0;
    }
    float sum = 0.0f;
    for (int k = 0; k < DSD_TETRA_FLL_LOCK_WINDOW; k++) {
        sum += f->tetra_err[k];
    }
    *size = fabsf(sum);
    return 1;
}

extern "C" void
dsd_fll_band_edge_tetra_boundary(dsd_fll_band_edge_state_t* f) {
    if (!f || !f->initialized || f->sps < 1 || !(f->beta > 0.0f)) {
        return;
    }
    const float total = f->pre_freq + f->freq;
    float size = 0.0f;
    if (!computed_float_is_finite(total) || !fll_tetra_window_take(f, total, &size)) {
        return;
    }
    if (f->tetra_track <= 0) {
        f->tetra_lock_run = size < kTetraFllLockBelow ? f->tetra_lock_run + 1 : 0;
        if (f->tetra_lock_run >= kTetraFllLockRun) {
            fll_tetra_set_gear(f, 1);
        }
    } else if (size > kTetraFllUnlockAbove) {
        fll_tetra_set_gear(f, 0);
    } else if (f->tetra_track < kTetraFllTrackSteps && ++f->tetra_lock_run >= kTetraFllStepEvery) {
        fll_tetra_set_gear(f, f->tetra_track + 1);
    }
}

extern "C" void
dsd_tetra_premix_block(dsd_fll_band_edge_state_t* f, float* iq, int pairs) {
    if (!f || !iq || pairs <= 0) {
        return;
    }
    if (!stored_float_is_finite(&f->pre_freq)) {
        f->pre_freq = 0.0f;
        f->pre_re = 1.0f;
        f->pre_im = 0.0f;
        return;
    }
    /* The phasor is renormalized once per call (a block, or a piece of one), here, so the stored float's rounding
     * never accumulates into a gain; a zeroed phasor (a state never reset) or a corrupt one starts from (1, 0). Within
     * the call the
     * recurrence runs in double: a float recurrence drifts in magnitude and phase by ~1e-7 per sample, which over a
     * long block would leave the -60 dB the mixer must hold. */
    double pr = 1.0;
    double pi = 0.0;
    if (stored_float_is_finite(&f->pre_re) && stored_float_is_finite(&f->pre_im)) {
        const double mag2 = (double)f->pre_re * (double)f->pre_re + (double)f->pre_im * (double)f->pre_im;
        if (mag2 > 0.25 && mag2 < 4.0) {
            const double inv = 1.0 / std::sqrt(mag2);
            pr = (double)f->pre_re * inv;
            pi = (double)f->pre_im * inv;
        }
    }
    /* exp(+j * pre_freq), the FLL NCO's sign (fll_process_sample() multiplies by exp(+j * phase), phase advancing by
     * freq): both estimates are minus the carrier offset, so pre_freq + freq is one estimate and a carrier at
     * -pre_freq comes out at DC. */
    const double step_r = std::cos((double)f->pre_freq);
    const double step_i = std::sin((double)f->pre_freq);
    for (int n = 0; n < pairs; n++) {
        const size_t nn = (size_t)n;
        const double xr = (double)iq[nn * 2];
        const double xi = (double)iq[nn * 2 + 1];
        iq[nn * 2] = (float)(xr * pr - xi * pi);
        iq[nn * 2 + 1] = (float)(xr * pi + xi * pr);
        const double next_r = pr * step_r - pi * step_i;
        pi = pr * step_i + pi * step_r;
        pr = next_r;
    }
    f->pre_re = (float)pr;
    f->pre_im = (float)pi;
}

extern "C" void
dsd_tetra_premix_skip(dsd_fll_band_edge_state_t* f, int pairs) {
    if (!f || pairs <= 0) {
        return;
    }
    if (!stored_float_is_finite(&f->pre_freq)) {
        f->pre_freq = 0.0f;
        f->pre_re = 1.0f;
        f->pre_im = 0.0f;
        return;
    }
    double pr = 1.0;
    double pi = 0.0;
    if (stored_float_is_finite(&f->pre_re) && stored_float_is_finite(&f->pre_im)) {
        const double mag2 = (double)f->pre_re * (double)f->pre_re + (double)f->pre_im * (double)f->pre_im;
        if (mag2 > 0.25 && mag2 < 4.0) {
            const double inv = 1.0 / std::sqrt(mag2);
            pr = (double)f->pre_re * inv;
            pi = (double)f->pre_im * inv;
        }
    }
    const double angle = std::fmod((double)f->pre_freq * (double)pairs, 2.0 * 3.14159265358979323846);
    const double step_r = std::cos(angle);
    const double step_i = std::sin(angle);
    f->pre_re = (float)(pr * step_r - pi * step_i);
    f->pre_im = (float)(pr * step_i + pi * step_r);
}

extern "C" float
dsd_tetra_pre_limit_rad(int rate_out) {
    if (rate_out <= 0) {
        return 0.0f;
    }
    return (float)(2.0 * 3.14159265358979323846 * (double)DSD_TETRA_PREMIX_LIMIT_HZ / (double)rate_out);
}

/*
 * OP25-compatible FLL band-edge frequency lock loop.
 *
 * Direct port of GNU Radio's digital.fll_band_edge_cc as used in OP25:
 *   self.fll = digital.fll_band_edge_cc(sps, excess_bw, 2*sps+1, TWO_PI/sps/350)
 *
 * The FLL operates BEFORE timing recovery to correct coarse frequency offset.
 * This is critical for initial acquisition after channel retunes.
 */
extern "C" void
op25_fll_band_edge_cc(struct demod_state* d) {
    if (!d || !d->lowpassed || d->lp_len < 2 || !d->cqpsk_enable) {
        return;
    }

    dsd_fll_band_edge_state_t* f = &d->fll_band_edge_state;
    const int sps = dsd_cqpsk_timing_sps(d);

    const dsd_fll_band_edge_params params = dsd_fll_band_edge_params_for(d->tetra_chain);
    int is_first_init = 0;
    if (fll_need_reinit(f, sps, params, &is_first_init)) {
        fll_reinit_state(d, f, sps, params, is_first_init);
    }

    const int pairs = d->lp_len >> 1;
    float* iq = d->lowpassed;

    fll_loop_context_t ctx;
    fll_prepare_loop_context(f, &ctx);

    for (int n = 0; n < pairs; n++) {
        const size_t nn = (size_t)n;
        const float in_r = iq[nn * 2];
        const float in_i = iq[nn * 2 + 1];
        float out_r = 0.0f;
        float out_i = 0.0f;
        fll_process_sample(f, &ctx, in_r, in_i, &out_r, &out_i);
        iq[nn * 2] = out_r;
        iq[nn * 2 + 1] = out_i;
    }

    fll_commit_loop(f, &ctx);

    /* Debug: Log FLL band-edge state when DSD_NEO_DEBUG_CQPSK=1 */
    {
        static int call_count = 0;
        if (debug_cqpsk_enabled() && (++call_count % 50) == 0) {
            static float prev_freq = 0.0f;
            /* Convert freq rad/sample to Hz: f_hz = freq * Fs / (2π) */
            float Fs = (float)d->complex_rate;
            float freq_hz = ctx.freq * Fs / kTwoPi;
            float delta_freq_hz = (ctx.freq - prev_freq) * Fs / kTwoPi;
            prev_freq = ctx.freq;
            /* Estimate "locked" heuristic: freq change is small */
            const char* lock_status = (fabsf(delta_freq_hz) < 10.0f) ? "locked" : "tracking";
            DSD_FPRINTF(stderr, "[FLL-BE] freq:%.1fHz delta:%.2fHz phase:%.3f alpha:%.6f beta:%.9f (%s)\n", freq_hz,
                        delta_freq_hz, ctx.phase, f->alpha, f->beta, lock_status);
        }
    }
}
