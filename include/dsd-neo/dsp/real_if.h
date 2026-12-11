// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Real IF to complex baseband (issue #947): a receiver's IF output (the Icom 12 kHz IF) as complex I/Q.
 *
 * A receiver's IF output is a real signal: the channel sits around f_IF (12 kHz on Icom radios) in a sound-card stream
 * at fs. Per frame, in order:
 *
 * 1. Lane: the caller hands two float lanes per frame, L then R (a one-channel source repeats its sample in both).
 *    DSD_REAL_IF_LANE_MIX takes (L + R) / 2, LEFT and RIGHT one lane.
 * 2. Mix: x * 2 * e^(-j 2 pi f_IF n / fs). Frame 0 has phase 0, and the phase of frame n depends on n alone (an integer
 *    phase index, so it never drifts). At fs = 4 f_IF the factors are exactly 1, -j, -1, +j. The gain of 2 makes a
 *    full-scale real tone a full-scale complex one.
 * 3. Low-pass: a Kaiser-windowed sinc with real taps, run on I and Q. With m = min(f_IF, fs/2 - f_IF) and transition
 *    t = min(2000 Hz, m / 6), the passband runs to m - t (ripple within DSD_REAL_IF_RIPPLE_DB) and the stopband starts at
 *    m (at least DSD_REAL_IF_STOPBAND_DB down, checked on the float taps). After the mix the image of the wanted signal
 *    sits at -2 f_IF (mod fs) and the input's DC at -f_IF, both in the stopband.
 * 4. Orientation: an inverted IF (the IC-7610's, say) is conjugated, so an RF offset +d comes out at +d either way.
 *
 * The output is complex at fs (no decimation). The usable band is 2 (m - t): 20 kHz at 48 kHz with a 12 kHz IF.
 *
 * State (phase index, filter history) carries across calls, so the output does not depend on how the frames were cut
 * into calls. dsd_real_if_reset() starts over at an absolute frame. A seek to frame F that must give the same output as
 * a continuous run resets at S = max(0, F - dsd_real_if_preroll_frames()), runs frames S..F-1 through
 * dsd_real_if_process() and discards that output, then continues from F.
 */

#ifndef DSD_NEO_DSP_REAL_IF_H
#define DSD_NEO_DSP_REAL_IF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DSD_REAL_IF_DEFAULT_HZ        12000U
#define DSD_REAL_IF_STOPBAND_DB       70.0
#define DSD_REAL_IF_RIPPLE_DB         0.1
#define DSD_REAL_IF_MAX_TAPS          1023
#define DSD_REAL_IF_MIN_USABLE_HZ     8000U
#define DSD_REAL_IF_MAX_TRANSITION_HZ 2000.0

/** Which lane of the two a frame carries feeds the mixer. */
typedef enum {
    DSD_REAL_IF_LANE_MIX = 0, /* (L + R) / 2 */
    DSD_REAL_IF_LANE_LEFT = 1,
    DSD_REAL_IF_LANE_RIGHT = 2,
} dsd_real_if_lane;

typedef struct {
    uint32_t sample_rate_hz; /* fs, the frame rate */
    uint32_t if_hz;          /* f_IF, the channel's centre in the real stream */
    int inverted;            /* nonzero: the IF's spectrum is inverted against RF */
    dsd_real_if_lane lane;
} dsd_real_if_params;

/** Why a rate / IF pair cannot be converted. */
typedef enum {
    DSD_REAL_IF_OK = 0,
    DSD_REAL_IF_ERR_ARGS = -1,     /* a zero rate, or an unknown lane */
    DSD_REAL_IF_ERR_IF_RANGE = -2, /* f_IF is 0 or at or above fs / 2 */
    DSD_REAL_IF_ERR_NARROW = -3,   /* the usable band 2 (m - t) is below DSD_REAL_IF_MIN_USABLE_HZ */
    DSD_REAL_IF_ERR_TOO_LONG = -4, /* the filter would need more than DSD_REAL_IF_MAX_TAPS taps */
    DSD_REAL_IF_ERR_NOMEM = -5,
    DSD_REAL_IF_ERR_DESIGN = -6, /* no tap count up to the limit met the stopband and ripple */
} dsd_real_if_status;

/** m = min(f_IF, fs/2 - f_IF), in Hz; 0 when f_IF is outside (0, fs/2). */
static inline double
dsd_real_if_margin_hz(uint32_t sample_rate_hz, uint32_t if_hz) {
    if (sample_rate_hz == 0U || if_hz == 0U || 2.0 * (double)if_hz >= (double)sample_rate_hz) {
        return 0.0;
    }
    const double upper = (double)sample_rate_hz / 2.0 - (double)if_hz;
    return (double)if_hz < upper ? (double)if_hz : upper;
}

/** The transition width t = min(DSD_REAL_IF_MAX_TRANSITION_HZ, m / 6), in Hz. */
static inline double
dsd_real_if_transition_hz(uint32_t sample_rate_hz, uint32_t if_hz) {
    const double m = dsd_real_if_margin_hz(sample_rate_hz, if_hz);
    const double t = m / 6.0;
    return t < DSD_REAL_IF_MAX_TRANSITION_HZ ? t : DSD_REAL_IF_MAX_TRANSITION_HZ;
}

/** The usable complex band 2 (m - t), in Hz. */
static inline double
dsd_real_if_usable_hz(uint32_t sample_rate_hz, uint32_t if_hz) {
    const double m = dsd_real_if_margin_hz(sample_rate_hz, if_hz);
    return 2.0 * (m - dsd_real_if_transition_hz(sample_rate_hz, if_hz));
}

/**
 * The Kaiser estimate of the tap count for DSD_REAL_IF_STOPBAND_DB plus the design margin at transition t (odd, at
 * least 3). The design starts there and may grow (dsd_real_if_create()). A pure function, so code that cannot link the
 * DSP library (the replay inspection) can refuse an impossible pair the same way.
 */
static inline int
dsd_real_if_estimated_taps(uint32_t sample_rate_hz, uint32_t if_hz) {
    const double t = dsd_real_if_transition_hz(sample_rate_hz, if_hz);
    if (t <= 0.0) {
        return 0;
    }
    /* Kaiser: N = (A - 7.95) / (2.285 * 2 pi t / fs) + 1, for A = the stopband target plus 5 dB of margin. */
    const double a_db = DSD_REAL_IF_STOPBAND_DB + 5.0;
    const double dw = 2.0 * 3.14159265358979323846 * t / (double)sample_rate_hz;
    const double estimate = (a_db - 7.95) / (2.285 * dw) + 1.0;
    const double n = estimate > 1.0e6 ? 1.0e6 : estimate;
    int taps = (int)n + 1;
    if ((taps & 1) == 0) {
        taps++;
    }
    return taps < 3 ? 3 : taps;
}

/**
 * Check a rate / IF pair without building anything: DSD_REAL_IF_OK, or the reason it cannot be converted (judged on
 * the estimate; dsd_real_if_create() may still fail with DSD_REAL_IF_ERR_DESIGN).
 */
static inline dsd_real_if_status
dsd_real_if_check(uint32_t sample_rate_hz, uint32_t if_hz) {
    if (sample_rate_hz == 0U) {
        return DSD_REAL_IF_ERR_ARGS;
    }
    if (dsd_real_if_margin_hz(sample_rate_hz, if_hz) <= 0.0) {
        return DSD_REAL_IF_ERR_IF_RANGE;
    }
    if (dsd_real_if_usable_hz(sample_rate_hz, if_hz) < (double)DSD_REAL_IF_MIN_USABLE_HZ) {
        return DSD_REAL_IF_ERR_NARROW;
    }
    if (dsd_real_if_estimated_taps(sample_rate_hz, if_hz) > DSD_REAL_IF_MAX_TAPS) {
        return DSD_REAL_IF_ERR_TOO_LONG;
    }
    return DSD_REAL_IF_OK;
}

/** A short English reason for @p status. Inline, so code that cannot link the DSP library can report it too. */
static inline const char*
dsd_real_if_status_text(dsd_real_if_status status) {
    switch (status) {
        case DSD_REAL_IF_OK: return "ok";
        case DSD_REAL_IF_ERR_ARGS: return "the sample rate is 0 or the lane is unknown";
        case DSD_REAL_IF_ERR_IF_RANGE: return "the IF is not between 0 Hz and half the sample rate";
        case DSD_REAL_IF_ERR_NARROW:
            return "the IF is too close to 0 Hz or to half the sample rate to leave 8 kHz of channel";
        case DSD_REAL_IF_ERR_TOO_LONG:
            return "the filter would need more than 1023 taps (the sample rate is too high for the IF's room)";
        case DSD_REAL_IF_ERR_NOMEM: return "out of memory";
        case DSD_REAL_IF_ERR_DESIGN: return "no filter up to 1023 taps met the stopband and ripple";
        default: break;
    }
    return "unknown";
}

typedef struct dsd_real_if dsd_real_if;

/**
 * Build a converter. Returns NULL with the reason in @p out_status (when not NULL) for an impossible pair, an unknown
 * lane, or no memory. The filter is designed and checked here; the converter starts at frame 0.
 */
dsd_real_if* dsd_real_if_create(const dsd_real_if_params* params, dsd_real_if_status* out_status);

void dsd_real_if_destroy(dsd_real_if* conv);

/** The parameters the converter was built with. */
const dsd_real_if_params* dsd_real_if_get_params(const dsd_real_if* conv);

/** The filter's tap count N. */
int dsd_real_if_taps(const dsd_real_if* conv);

/** Frames a seek must run through before its first output frame for continuous-run output: N - 1. */
uint32_t dsd_real_if_preroll_frames(const dsd_real_if* conv);

/** Start over at absolute frame @p frame: the filter history is cleared and the next frame gets that frame's phase. */
void dsd_real_if_reset(dsd_real_if* conv, uint64_t frame);

/** The absolute index of the next frame dsd_real_if_process() takes. */
uint64_t dsd_real_if_next_frame(const dsd_real_if* conv);

/**
 * Convert @p frames frames of interleaved lanes (L0, R0, L1, R1, ...) into @p frames complex samples at @p out_iq
 * (I0, Q0, I1, Q1, ...). @p in_lanes and @p out_iq may not overlap. Lanes are taken as they are: the caller applies its
 * own input contract (non-finite values, clamping) before. Returns @p frames, or 0 for a NULL argument.
 */
size_t dsd_real_if_process(dsd_real_if* conv, const float* in_lanes, size_t frames, float* out_iq);

/** The filter's taps (N of them), for a model of the noise the converter shapes (the squelches' reader model). */
const float* dsd_real_if_filter_taps(const dsd_real_if* conv);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_DSP_REAL_IF_H */
