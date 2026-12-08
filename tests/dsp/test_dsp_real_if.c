// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The real IF to complex baseband converter (issue #947): the filter's design on its float taps, tone orientation and
   gain upright and inverted, the image and the input's DC in the stopband, passband flatness, the output against a
   double-precision model of the mix and filter (at frame 0 and far into a stream), exact quarter-rate factors,
   block-cut invariance, seeks and resets, lanes, and the refusals. The rate / IF pairs cover each mixer path:
   48000/12000 (quarter rate), 44100/12000 and 96000/12000 (a table), 48000/12001 (a factor computed per frame). */

#include <dsd-neo/dsp/real_if.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/safe_api.h"

static int g_failures = 0;

#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            DSD_FPRINTF(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                                   \
            DSD_FPRINTF(stderr, __VA_ARGS__);                                                                          \
            DSD_FPRINTF(stderr, "\n");                                                                                 \
            g_failures++;                                                                                              \
        }                                                                                                              \
    } while (0)

static const double kPi = 3.14159265358979323846;

/* The outputs each tone measurement windows, after the filter has filled. */
#define MEASURE_N ((size_t)8192)

/* A frame far into a stream: 2^40 + 12345. */
#define FAR_FRAME ((uint64_t)1 << 40 | 12345U)

typedef struct {
    uint32_t fs;
    uint32_t if_hz;
} rate_pair;

static const rate_pair kPairs[] = {
    {48000U, 12000U},
    {44100U, 12000U},
    {96000U, 12000U},
    {48000U, 12001U},
};

#define PAIR_COUNT (sizeof(kPairs) / sizeof(kPairs[0]))

/* A real tone on the two lanes: amp cos(2 pi hz n / fs + phi), scaled per lane. */
typedef struct {
    int64_t hz;
    double amp;
    double phi;
    float left;
    float right;
} lane_tone;

static double
db(double ratio) {
    return 20.0 * log10(ratio > 1e-300 ? ratio : 1e-300);
}

/* 2 pi hz n / fs reduced exactly: an integer frequency repeats every fs frames. */
static double
cycle_angle(uint64_t n, uint32_t fs, int64_t hz) {
    const int64_t fs64 = (int64_t)fs;
    const uint64_t f_mod = (uint64_t)(((hz % fs64) + fs64) % fs64);
    const uint64_t k = ((n % fs) * f_mod) % fs;
    return 2.0 * kPi * (double)k / (double)fs;
}

static uint64_t
mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/* Noise in [-1, 1) that depends on the absolute frame alone, so any stretch of the stream can be rebuilt. */
static void
fill_noise(float* lanes, uint64_t start, size_t frames) {
    for (size_t i = 0; i < frames; i++) {
        for (unsigned lane = 0; lane < 2U; lane++) {
            const uint64_t h = mix64((start + i) * 2U + lane);
            lanes[2U * i + lane] = (float)((double)(h >> 40) / 8388608.0 - 1.0);
        }
    }
}

static void
fill_tone(float* lanes, uint64_t start, size_t frames, uint32_t fs, const lane_tone* tone) {
    for (size_t i = 0; i < frames; i++) {
        const float v = (float)(tone->amp * cos(cycle_angle(start + i, fs, tone->hz) + tone->phi));
        lanes[2U * i] = v * tone->left;
        lanes[2U * i + 1U] = v * tone->right;
    }
}

static void*
xcalloc(size_t count, size_t size) {
    void* p = calloc(count, size);
    if (!p) {
        DSD_FPRINTF(stderr, "out of memory\n");
        exit(2);
    }
    return p;
}

static dsd_real_if*
make(uint32_t fs, uint32_t if_hz, int inverted, dsd_real_if_lane lane) {
    dsd_real_if_params params = {fs, if_hz, inverted, lane};
    dsd_real_if_status status = DSD_REAL_IF_ERR_ARGS;
    dsd_real_if* conv = dsd_real_if_create(&params, &status);
    if (!conv || status != DSD_REAL_IF_OK) {
        DSD_FPRINTF(stderr, "create %u/%u failed: %s\n", fs, if_hz, dsd_real_if_status_text(status));
        exit(2);
    }
    return conv;
}

/* The magnitude of the Blackman-Harris windowed correlation of the outputs against e^(j 2 pi hz n / fs). */
static double
correlate(const float* iq, size_t count, uint64_t start, uint32_t fs, int64_t hz) {
    double re = 0.0;
    double im = 0.0;
    double wsum = 0.0;
    for (size_t i = 0; i < count; i++) {
        const double x = 2.0 * kPi * (double)i / (double)(count - 1U);
        const double w = 0.35875 - 0.48829 * cos(x) + 0.14128 * cos(2.0 * x) - 0.01168 * cos(3.0 * x);
        const double a = cycle_angle(start + i, fs, hz);
        const double c = cos(a);
        const double s = sin(a);
        re += w * ((double)iq[2U * i] * c + (double)iq[2U * i + 1U] * s);
        im += w * ((double)iq[2U * i + 1U] * c - (double)iq[2U * i] * s);
        wsum += w;
    }
    return sqrt(re * re + im * im) / wsum;
}

/* Run a tone from frame 0 through a fresh converter and return the MEASURE_N outputs after the filter has filled. */
static float*
run_tone(dsd_real_if* conv, const lane_tone* tone, uint64_t* out_start) {
    const uint32_t fs = dsd_real_if_get_params(conv)->sample_rate_hz;
    const size_t fill = (size_t)dsd_real_if_preroll_frames(conv);
    const size_t total = fill + MEASURE_N;
    float* lanes = (float*)xcalloc(2U * total, sizeof(float));
    float* out = (float*)xcalloc(2U * total, sizeof(float));
    dsd_real_if_reset(conv, 0U);
    fill_tone(lanes, 0U, total, fs, tone);
    CHECK(dsd_real_if_process(conv, lanes, total, out) == total, "process count");
    float* measured = (float*)xcalloc(2U * MEASURE_N, sizeof(float));
    DSD_MEMCPY(measured, &out[2U * fill], sizeof(float) * 2U * MEASURE_N);
    free(lanes);
    free(out);
    *out_start = (uint64_t)fill;
    return measured;
}

static double
max_magnitude(const float* iq, size_t count) {
    double peak = 0.0;
    for (size_t i = 0; i < count; i++) {
        const double mag = hypot((double)iq[2U * i], (double)iq[2U * i + 1U]);
        peak = mag > peak ? mag : peak;
    }
    return peak;
}

/* The amplitude response of N taps at hz, summed directly in double. */
static double
response_at(const float* taps, int n, double fs, double hz) {
    double re = 0.0;
    double im = 0.0;
    for (int i = 0; i < n; i++) {
        const double a = 2.0 * kPi * hz * (double)i / fs;
        re += (double)taps[i] * cos(a);
        im -= (double)taps[i] * sin(a);
    }
    return sqrt(re * re + im * im);
}

/* The design on the float taps: odd, symmetric, DC gain 1, and the stopband and ripple on a 1 Hz grid. */
static void
test_design(void) {
    for (size_t p = 0; p < PAIR_COUNT; p++) {
        const rate_pair pr = kPairs[p];
        dsd_real_if* conv = make(pr.fs, pr.if_hz, 0, DSD_REAL_IF_LANE_MIX);
        const int n = dsd_real_if_taps(conv);
        const float* taps = dsd_real_if_filter_taps(conv);
        const double fs = (double)pr.fs;
        const double m = dsd_real_if_margin_hz(pr.fs, pr.if_hz);
        const double t = dsd_real_if_transition_hz(pr.fs, pr.if_hz);
        CHECK((n & 1) == 1 && n >= dsd_real_if_estimated_taps(pr.fs, pr.if_hz) && n <= DSD_REAL_IF_MAX_TAPS,
              "%u/%u: %d taps", pr.fs, pr.if_hz, n);
        CHECK(dsd_real_if_preroll_frames(conv) == (uint32_t)(n - 1), "preroll");
        double sum = 0.0;
        for (int i = 0; i < n; i++) {
            sum += (double)taps[i];
            CHECK(fabs((double)taps[i] - (double)taps[n - 1 - i]) < 1e-12, "tap %d not symmetric", i);
        }
        CHECK(fabs(sum - 1.0) < 1e-5, "DC gain %.9f", sum);
        /* Every whole Hz, plus the band edges m - t, m and fs / 2 themselves. */
        double worst_stop = fmax(response_at(taps, n, fs, m), response_at(taps, n, fs, fs / 2.0));
        double worst_ripple = fabs(db(response_at(taps, n, fs, m - t)));
        for (uint32_t f = 0U; f <= pr.fs / 2U; f++) {
            const double hz = (double)f;
            if (hz >= m) {
                worst_stop = fmax(worst_stop, response_at(taps, n, fs, hz));
            } else if (hz <= m - t) {
                worst_ripple = fmax(worst_ripple, fabs(db(response_at(taps, n, fs, hz))));
            }
        }
        DSD_FPRINTF(stderr, "%u/%u: %d taps, stopband %.2f dB, ripple %.4f dB\n", pr.fs, pr.if_hz, n, -db(worst_stop),
                    worst_ripple);
        CHECK(-db(worst_stop) >= DSD_REAL_IF_STOPBAND_DB, "%u/%u stopband %.2f dB", pr.fs, pr.if_hz, -db(worst_stop));
        CHECK(worst_ripple <= DSD_REAL_IF_RIPPLE_DB, "%u/%u ripple %.4f dB", pr.fs, pr.if_hz, worst_ripple);
        dsd_real_if_destroy(conv);
    }
}

/* One tone at f_IF + d: out at +d upright and -d inverted, at the input's amplitude, with nothing at the mirror or the
   image. */
static void
check_tone_orientation(rate_pair pr, int64_t d, int inverted) {
    dsd_real_if* conv = make(pr.fs, pr.if_hz, inverted, DSD_REAL_IF_LANE_MIX);
    const lane_tone tone = {(int64_t)pr.if_hz + d, 0.5, 0.7, 1.0f, 1.0f};
    uint64_t start = 0U;
    float* out = run_tone(conv, &tone, &start);
    const int64_t want = inverted ? -d : d;
    const int64_t image = inverted ? 2 * (int64_t)pr.if_hz + d : -(2 * (int64_t)pr.if_hz + d);
    const double a_want = correlate(out, MEASURE_N, start, pr.fs, want);
    const double a_mirror = correlate(out, MEASURE_N, start, pr.fs, -want);
    const double a_image = correlate(out, MEASURE_N, start, pr.fs, image);
    CHECK(fabs(db(a_want / tone.amp)) <= 0.1, "%u/%u d=%lld inv=%d: gain %.4f dB", pr.fs, pr.if_hz, (long long)d,
          inverted, db(a_want / tone.amp));
    CHECK(db(a_mirror / a_want) <= -DSD_REAL_IF_STOPBAND_DB, "%u/%u d=%lld inv=%d: mirror %.2f dB", pr.fs, pr.if_hz,
          (long long)d, inverted, db(a_mirror / a_want));
    CHECK(db(a_image / a_want) <= -DSD_REAL_IF_STOPBAND_DB, "%u/%u d=%lld inv=%d: image %.2f dB", pr.fs, pr.if_hz,
          (long long)d, inverted, db(a_image / a_want));
    free(out);
    dsd_real_if_destroy(conv);
}

static void
test_tone_orientation(void) {
    static const int64_t kOffsets[] = {2000, -3000};
    for (size_t p = 0; p < PAIR_COUNT; p++) {
        for (size_t o = 0; o < 2U; o++) {
            check_tone_orientation(kPairs[p], kOffsets[o], 0);
            check_tone_orientation(kPairs[p], kOffsets[o], 1);
        }
    }
}

/* Tones across +-(m - t) come out within the ripple of the input's amplitude. */
static void
test_passband_flatness(void) {
    for (size_t p = 0; p < PAIR_COUNT; p++) {
        const rate_pair pr = kPairs[p];
        const double edge = dsd_real_if_margin_hz(pr.fs, pr.if_hz) - dsd_real_if_transition_hz(pr.fs, pr.if_hz);
        dsd_real_if* conv = make(pr.fs, pr.if_hz, 0, DSD_REAL_IF_LANE_MIX);
        for (int j = -4; j <= 4; j++) {
            const int64_t d = (int64_t)((double)j * edge / 4.0);
            const lane_tone tone = {(int64_t)pr.if_hz + d, 0.25, 0.0, 1.0f, 1.0f};
            uint64_t start = 0U;
            float* out = run_tone(conv, &tone, &start);
            const double gain = db(correlate(out, MEASURE_N, start, pr.fs, d) / tone.amp);
            CHECK(fabs(gain) <= DSD_REAL_IF_RIPPLE_DB, "%u/%u d=%lld: gain %.4f dB", pr.fs, pr.if_hz, (long long)d,
                  gain);
            free(out);
        }
        dsd_real_if_destroy(conv);
    }
}

/* The input's DC lands at -f_IF after the mix (twice its level), in the stopband. */
static void
test_dc_rejection(void) {
    for (size_t p = 0; p < PAIR_COUNT; p++) {
        const rate_pair pr = kPairs[p];
        dsd_real_if* conv = make(pr.fs, pr.if_hz, 0, DSD_REAL_IF_LANE_MIX);
        const lane_tone dc = {0, 0.5, 0.0, 1.0f, 1.0f};
        uint64_t start = 0U;
        float* out = run_tone(conv, &dc, &start);
        const double peak = max_magnitude(out, MEASURE_N);
        CHECK(db(peak / (2.0 * dc.amp)) <= -DSD_REAL_IF_STOPBAND_DB, "%u/%u: DC at %.2f dB", pr.fs, pr.if_hz,
              db(peak / (2.0 * dc.amp)));
        free(out);
        dsd_real_if_destroy(conv);
    }
}

/* The header's model in double: lane, mix by 2 e^(-j 2 pi f_IF n / fs) with the phase from n mod fs, the filter over a
   history that is zero before @p start, and the conjugate when inverted. */
static void
reference_at(const dsd_real_if* conv, const float* lanes, uint64_t start, size_t idx, double* out) {
    const dsd_real_if_params* prm = dsd_real_if_get_params(conv);
    const float* taps = dsd_real_if_filter_taps(conv);
    const size_t n = (size_t)dsd_real_if_taps(conv);
    double re = 0.0;
    double im = 0.0;
    for (size_t i = 0; i < n && i <= idx; i++) {
        const size_t j = idx - i;
        const double l = (double)lanes[2U * j];
        const double r = (double)lanes[2U * j + 1U];
        double x = (l + r) / 2.0;
        if (prm->lane == DSD_REAL_IF_LANE_LEFT) {
            x = l;
        } else if (prm->lane == DSD_REAL_IF_LANE_RIGHT) {
            x = r;
        }
        const double a = cycle_angle(start + j, prm->sample_rate_hz, (int64_t)prm->if_hz);
        re += (double)taps[i] * 2.0 * x * cos(a);
        im -= (double)taps[i] * 2.0 * x * sin(a);
    }
    out[0] = re;
    out[1] = prm->inverted ? -im : im;
}

/* Whether @p v is finite, read from its exponent bits: a NaN would pass any error bound (its comparisons are false),
   and under -ffast-math isfinite() may fold to true. */
static int
finite_bits(float v) {
    uint32_t bits = 0x7F800000U;
    DSD_MEMCPY(&bits, &v, sizeof bits);
    return (bits & 0x7F800000U) != 0x7F800000U;
}

static double
reference_error(dsd_real_if* conv, uint64_t start, size_t frames) {
    float* lanes = (float*)xcalloc(2U * frames, sizeof(float));
    float* out = (float*)xcalloc(2U * frames, sizeof(float));
    fill_noise(lanes, start, frames);
    dsd_real_if_reset(conv, start);
    CHECK(dsd_real_if_next_frame(conv) == start, "next frame after reset");
    dsd_real_if_process(conv, lanes, frames, out);
    CHECK(dsd_real_if_next_frame(conv) == start + frames, "next frame after process");
    double worst = 0.0;
    for (size_t i = 0; i < frames; i++) {
        double ref[2];
        reference_at(conv, lanes, start, i, ref);
        CHECK(finite_bits(out[2U * i]) && finite_bits(out[2U * i + 1U]), "a finite output");
        const double err = hypot((double)out[2U * i] - ref[0], (double)out[2U * i + 1U] - ref[1]);
        worst = err > worst ? err : worst;
    }
    free(lanes);
    free(out);
    return worst;
}

/* Every output, from the filling frames on, matches the double model at frame 0 and far into a stream. */
static void
test_reference_model(void) {
    static const uint64_t kStarts[] = {0U, 1U, FAR_FRAME, 0xFFFFFFFF00000000ULL + 777U};
    static const dsd_real_if_lane kLanes[] = {DSD_REAL_IF_LANE_MIX, DSD_REAL_IF_LANE_LEFT, DSD_REAL_IF_LANE_RIGHT};
    for (size_t p = 0; p < PAIR_COUNT; p++) {
        const rate_pair pr = kPairs[p];
        for (int inverted = 0; inverted < 2; inverted++) {
            dsd_real_if* conv = make(pr.fs, pr.if_hz, inverted, kLanes[(p + (size_t)inverted) % 3U]);
            const size_t frames = (size_t)dsd_real_if_preroll_frames(conv) + 600U;
            for (size_t s = 0; s < sizeof(kStarts) / sizeof(kStarts[0]); s++) {
                const double err = reference_error(conv, kStarts[s], frames);
                CHECK(err <= 2e-5, "%u/%u inv=%d start=%llu: error %.3g", pr.fs, pr.if_hz, inverted,
                      (unsigned long long)kStarts[s], err);
            }
            dsd_real_if_destroy(conv);
        }
    }
}

/* At fs = 4 f_IF the factors are exactly 2, -2j, -2, +2j: an impulse at frame 4k + 1 gives I = 0 and Q = -2 h. */
static void
test_quarter_rate_exact(void) {
    for (int inverted = 0; inverted < 2; inverted++) {
        dsd_real_if* conv = make(48000U, 12000U, inverted, DSD_REAL_IF_LANE_LEFT);
        const size_t n = (size_t)dsd_real_if_taps(conv);
        const float* taps = dsd_real_if_filter_taps(conv);
        const size_t frames = n + 8U;
        float* lanes = (float*)xcalloc(2U * frames, sizeof(float));
        float* out = (float*)xcalloc(2U * frames, sizeof(float));
        lanes[2] = 0.5f; /* the left lane of frame 1 */
        dsd_real_if_reset(conv, FAR_FRAME * 4U);
        dsd_real_if_process(conv, lanes, frames, out);
        const double q_sign = inverted ? 1.0 : -1.0;
        double worst = 0.0;
        int i_not_zero = 0;
        for (size_t i = 1; i < n + 1U; i++) {
            /* The literal factors make I exactly zero (either sign), where cos(pi/2) would leave ~6e-17 of the tap. */
            uint32_t i_bits = 1U;
            DSD_MEMCPY(&i_bits, &out[2U * i], sizeof i_bits);
            i_not_zero += (i_bits & 0x7FFFFFFFU) != 0U;
            const double dq = fabs((double)out[2U * i + 1U] - q_sign * (double)taps[i - 1U]);
            worst = fmax(worst, dq);
        }
        CHECK(i_not_zero == 0, "quarter rate inv=%d: %d I samples not exactly 0", inverted, i_not_zero);
        CHECK(worst <= 1e-9, "quarter rate inv=%d: worst %.3g", inverted, worst);
        free(lanes);
        free(out);
        dsd_real_if_destroy(conv);
    }
}

static int
same_bits(const float* a, const float* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        uint32_t x = 0U;
        uint32_t y = 0U;
        DSD_MEMCPY(&x, &a[i], sizeof(x));
        DSD_MEMCPY(&y, &b[i], sizeof(y));
        if (x != y) {
            return 0;
        }
    }
    return 1;
}

/* The same frames cut into random calls, including empty and one-frame calls, give the same bits as one call. */
static void
test_chunking(void) {
    const size_t frames = 6000U;
    float* lanes = (float*)xcalloc(2U * frames, sizeof(float));
    float* whole = (float*)xcalloc(2U * frames, sizeof(float));
    float* cut = (float*)xcalloc(2U * frames, sizeof(float));
    fill_noise(lanes, 0U, frames);
    uint64_t rng = 0x5eedU;
    for (size_t p = 0; p < PAIR_COUNT; p++) {
        dsd_real_if* conv = make(kPairs[p].fs, kPairs[p].if_hz, (int)(p & 1U), DSD_REAL_IF_LANE_MIX);
        CHECK(dsd_real_if_process(conv, lanes, frames, whole) == frames, "one call");
        dsd_real_if_reset(conv, 0U);
        size_t done = 0U;
        unsigned call = 0U;
        while (done < frames) {
            rng = mix64(rng);
            /* Every fifth call is empty and every fifth takes one frame; the rest take up to 299. */
            size_t chunk = (size_t)(rng % 300U);
            if (call % 5U < 2U) {
                chunk = call % 5U;
            }
            chunk = chunk > frames - done ? frames - done : chunk;
            CHECK(dsd_real_if_process(conv, &lanes[2U * done], chunk, &cut[2U * done]) == chunk, "chunk count");
            done += chunk;
            call++;
        }
        CHECK(dsd_real_if_next_frame(conv) == (uint64_t)frames, "next frame after chunks");
        CHECK(same_bits(whole, cut, 2U * frames), "%u/%u: chunked output differs", kPairs[p].fs, kPairs[p].if_hz);
        dsd_real_if_destroy(conv);
    }
    free(lanes);
    free(whole);
    free(cut);
}

/* Output from frame f_start for count frames, after a reset at frame reset_at and the frames before f_start. */
static float*
run_from(dsd_real_if* conv, uint64_t reset_at, uint64_t f_start, size_t count) {
    const size_t lead = (size_t)(f_start - reset_at);
    const size_t total = lead + count;
    float* lanes = (float*)xcalloc(2U * total, sizeof(float));
    float* out = (float*)xcalloc(2U * total, sizeof(float));
    fill_noise(lanes, reset_at, total);
    dsd_real_if_reset(conv, reset_at);
    dsd_real_if_process(conv, lanes, lead, out);
    dsd_real_if_process(conv, &lanes[2U * lead], count, &out[2U * lead]);
    float* tail = (float*)xcalloc(2U * count, sizeof(float));
    DSD_MEMCPY(tail, &out[2U * lead], sizeof(float) * 2U * count);
    free(lanes);
    free(out);
    return tail;
}

/* A seek that resets at max(0, F - preroll) and discards up to F gives the continuous run's bits from F on. */
static void
test_seek(void) {
    static const uint64_t kTargets[] = {0U, 50U, 1000U, 4321U, FAR_FRAME};
    for (size_t p = 0; p < PAIR_COUNT; p++) {
        dsd_real_if* conv = make(kPairs[p].fs, kPairs[p].if_hz, (int)(p & 1U), DSD_REAL_IF_LANE_MIX);
        const uint64_t pre = dsd_real_if_preroll_frames(conv);
        for (size_t t = 0; t < sizeof(kTargets) / sizeof(kTargets[0]); t++) {
            const uint64_t f = kTargets[t];
            const uint64_t continuous_at = f >= 3U * pre + 17U ? f - 3U * pre - 17U : 0U;
            const uint64_t seek_at = f >= pre ? f - pre : 0U;
            float* a = run_from(conv, continuous_at, f, 500U);
            float* b = run_from(conv, seek_at, f, 500U);
            CHECK(same_bits(a, b, 1000U), "%u/%u: seek to %llu differs", kPairs[p].fs, kPairs[p].if_hz,
                  (unsigned long long)f);
            free(a);
            free(b);
        }
        dsd_real_if_destroy(conv);
    }
}

/* A reset clears everything: a converter that ran first gives a fresh one's bits after a reset to the same frame. */
static void
test_reset_clears(void) {
    for (size_t p = 0; p < PAIR_COUNT; p++) {
        dsd_real_if* fresh = make(kPairs[p].fs, kPairs[p].if_hz, 0, DSD_REAL_IF_LANE_MIX);
        dsd_real_if* used = make(kPairs[p].fs, kPairs[p].if_hz, 0, DSD_REAL_IF_LANE_MIX);
        float* junk = run_from(used, 3U, 1234U, 777U);
        free(junk);
        const uint64_t f0 = FAR_FRAME - dsd_real_if_preroll_frames(fresh);
        float* a = run_from(fresh, f0, f0, 900U);
        float* b = run_from(used, f0, f0, 900U);
        CHECK(same_bits(a, b, 1800U), "%u/%u: reset left state behind", kPairs[p].fs, kPairs[p].if_hz);
        free(a);
        free(b);
        dsd_real_if_destroy(fresh);
        dsd_real_if_destroy(used);
    }
}

static double
lane_tone_level(dsd_real_if_lane lane, float left, float right, double* out_peak) {
    dsd_real_if* conv = make(48000U, 12000U, 0, lane);
    const lane_tone tone = {14000, 0.5, 0.2, left, right};
    uint64_t start = 0U;
    float* out = run_tone(conv, &tone, &start);
    const double level = correlate(out, MEASURE_N, start, 48000U, 2000);
    *out_peak = max_magnitude(out, MEASURE_N);
    free(out);
    dsd_real_if_destroy(conv);
    return level;
}

/* LEFT and RIGHT take one lane, MIX their mean: a right-only tone is silent on LEFT and 6.02 dB down on MIX, and
   opposite lanes cancel on MIX. */
static void
test_lanes(void) {
    double peak = 0.0;
    (void)lane_tone_level(DSD_REAL_IF_LANE_LEFT, 0.0f, 1.0f, &peak);
    CHECK(peak <= 1e-12, "LEFT with a right-only tone: %.3g", peak);
    const double right = lane_tone_level(DSD_REAL_IF_LANE_RIGHT, 0.0f, 1.0f, &peak);
    CHECK(fabs(db(right / 0.5)) <= 0.1, "RIGHT: %.4f dB", db(right / 0.5));
    const double mix = lane_tone_level(DSD_REAL_IF_LANE_MIX, 0.0f, 1.0f, &peak);
    CHECK(fabs(db(mix / right) - db(0.5)) <= 0.01, "MIX against RIGHT: %.4f dB", db(mix / right));
    (void)lane_tone_level(DSD_REAL_IF_LANE_MIX, 1.0f, -1.0f, &peak);
    CHECK(peak <= 1e-12, "MIX with opposite lanes: %.3g", peak);
    const double left = lane_tone_level(DSD_REAL_IF_LANE_LEFT, 1.0f, 0.0f, &peak);
    CHECK(fabs(db(left / right)) <= 1e-6, "LEFT against RIGHT: %.6f dB", db(left / right));
}

static void
expect_status(uint32_t fs, uint32_t if_hz, dsd_real_if_status want) {
    const dsd_real_if_status got = dsd_real_if_check(fs, if_hz);
    CHECK(got == want, "check %u/%u: %d, want %d", fs, if_hz, (int)got, (int)want);
    dsd_real_if_params params = {fs, if_hz, 0, DSD_REAL_IF_LANE_MIX};
    dsd_real_if_status status = DSD_REAL_IF_ERR_NOMEM;
    dsd_real_if* conv = dsd_real_if_create(&params, &status);
    CHECK((conv != NULL) == (want == DSD_REAL_IF_OK), "create %u/%u", fs, if_hz);
    CHECK(status == want, "create %u/%u: %d, want %d", fs, if_hz, (int)status, (int)want);
    dsd_real_if_destroy(conv);
}

static void
test_check_and_create(void) {
    expect_status(0U, 12000U, DSD_REAL_IF_ERR_ARGS);
    expect_status(48000U, 0U, DSD_REAL_IF_ERR_IF_RANGE);
    expect_status(48000U, 24000U, DSD_REAL_IF_ERR_IF_RANGE);
    expect_status(48000U, 30000U, DSD_REAL_IF_ERR_IF_RANGE);
    expect_status(24000U, 12000U, DSD_REAL_IF_ERR_IF_RANGE);
    /* m = 6000, t = 1000: a usable band of 10 kHz. */
    CHECK(fabs(dsd_real_if_usable_hz(24000U, 6000U) - 10000.0) < 1e-9, "24000/6000 usable band");
    expect_status(24000U, 6000U, DSD_REAL_IF_OK);
    /* m = 4000, t = 666.7: 6.67 kHz usable. */
    expect_status(16000U, 4000U, DSD_REAL_IF_ERR_NARROW);
    expect_status(48000U, 3000U, DSD_REAL_IF_ERR_NARROW);
    expect_status(48000U, 20500U, DSD_REAL_IF_ERR_NARROW);
    /* t = 2000 at 3.2 MHz needs thousands of taps. */
    CHECK(dsd_real_if_estimated_taps(3200000U, 12000U) > DSD_REAL_IF_MAX_TAPS, "3.2 MHz estimate");
    expect_status(3200000U, 12000U, DSD_REAL_IF_ERR_TOO_LONG);
    expect_status(192000U, 12000U, DSD_REAL_IF_OK);
    for (size_t p = 0; p < PAIR_COUNT; p++) {
        expect_status(kPairs[p].fs, kPairs[p].if_hz, DSD_REAL_IF_OK);
    }

    dsd_real_if_status status = DSD_REAL_IF_OK;
    CHECK(dsd_real_if_create(NULL, &status) == NULL && status == DSD_REAL_IF_ERR_ARGS, "NULL params");
    dsd_real_if_params bad_lane = {48000U, 12000U, 0, (dsd_real_if_lane)3};
    CHECK(dsd_real_if_create(&bad_lane, &status) == NULL && status == DSD_REAL_IF_ERR_ARGS, "unknown lane");
    dsd_real_if_params bad_pair = {48000U, 0U, 0, (dsd_real_if_lane)7};
    CHECK(dsd_real_if_create(&bad_pair, NULL) == NULL, "NULL status pointer");
    dsd_real_if_params good = {48000U, 12000U, 1, DSD_REAL_IF_LANE_RIGHT};
    dsd_real_if* conv = dsd_real_if_create(&good, NULL);
    CHECK(conv != NULL, "create without a status pointer");
    const dsd_real_if_params* got = dsd_real_if_get_params(conv);
    CHECK(got && got->sample_rate_hz == 48000U && got->if_hz == 12000U && got->inverted == 1
              && got->lane == DSD_REAL_IF_LANE_RIGHT,
          "params kept");
    CHECK(dsd_real_if_next_frame(conv) == 0U, "starts at frame 0");
    dsd_real_if_destroy(conv);
}

static void
test_nulls_and_text(void) {
    dsd_real_if_destroy(NULL);
    dsd_real_if_reset(NULL, 5U);
    CHECK(dsd_real_if_get_params(NULL) == NULL, "params NULL");
    CHECK(dsd_real_if_taps(NULL) == 0, "taps NULL");
    CHECK(dsd_real_if_preroll_frames(NULL) == 0U, "preroll NULL");
    CHECK(dsd_real_if_next_frame(NULL) == 0U, "next frame NULL");
    CHECK(dsd_real_if_filter_taps(NULL) == NULL, "filter taps NULL");
    float lanes[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float out[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    CHECK(dsd_real_if_process(NULL, lanes, 2U, out) == 0U, "process NULL converter");
    dsd_real_if* conv = make(48000U, 12000U, 0, DSD_REAL_IF_LANE_MIX);
    CHECK(dsd_real_if_process(conv, NULL, 2U, out) == 0U, "process NULL input");
    CHECK(dsd_real_if_process(conv, lanes, 2U, NULL) == 0U, "process NULL output");
    CHECK(dsd_real_if_process(conv, lanes, 0U, out) == 0U, "process no frames");
    CHECK(dsd_real_if_next_frame(conv) == 0U, "refused calls take no frames");
    dsd_real_if_destroy(conv);
    static const dsd_real_if_status kAll[] = {
        DSD_REAL_IF_OK,           DSD_REAL_IF_ERR_ARGS,  DSD_REAL_IF_ERR_IF_RANGE, DSD_REAL_IF_ERR_NARROW,
        DSD_REAL_IF_ERR_TOO_LONG, DSD_REAL_IF_ERR_NOMEM, DSD_REAL_IF_ERR_DESIGN,
    };
    const size_t count = sizeof(kAll) / sizeof(kAll[0]);
    for (size_t i = 0; i < count; i++) {
        const char* text = dsd_real_if_status_text(kAll[i]);
        CHECK(text && text[0] != '\0', "status %d has no text", (int)kAll[i]);
        for (size_t j = 0; j < i; j++) {
            CHECK(strcmp(text, dsd_real_if_status_text(kAll[j])) != 0, "statuses %d and %d share a text", (int)kAll[i],
                  (int)kAll[j]);
        }
    }
}

int
main(void) {
    test_design();
    test_tone_orientation();
    test_passband_flatness();
    test_dc_rejection();
    test_reference_model();
    test_quarter_rate_exact();
    test_chunking();
    test_seek();
    test_reset_clears();
    test_lanes();
    test_check_and_create();
    test_nulls_and_text();
    if (g_failures) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "DSP_REAL_IF: all passed\n");
    return 0;
}
