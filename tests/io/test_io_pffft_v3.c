// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The embedded FFT's 4-lane AVX2/FMA transforms (pffft-neo's src/pffft_v3_tu.c, compiled by cmake/Pffft.cmake).
 * Production code reaches pffft only through src/io/radio/rtl_fft_cache.h; this test uses pffft-neo's internal test
 * API on purpose, to see which code the build holds:
 *  - wherever pffft.c builds the 8-lane backend's CPU probe, the unit compiled its copy, unless FMA is disabled
 *    (Debug builds);
 *  - where the CPU runs a forced 8-lane setup, it has the copy too;
 *  - forced setups of the copy give a correct ordered forward transform.
 * DSD_TEST_REQUIRE_PFFFT_V3=1 makes the transform checks mandatory (CI's x86-64-v3 jobs).
 */

#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

// nosemgrep: dsd-neo.no-direct-third-party-include -- the test checks pffft itself, beside its internal API.
#include "pffft.h"
#include "pffft_internal.h"

static int failures = 0;

#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (0)

static int
fma_disabled(void) {
#if defined(PFFFT_DISABLE_FMA) || defined(PFFFT_DISABLE_V3)
    return 1;
#else
    return 0;
#endif
}

/* Check (a): the unit holds the copy exactly where pffft-neo's own build would compile it. */
static int
check_unit_built(void) {
    const int probe = pffft_internal_x86_probe();
#ifdef PFFFT_V3_TU
    const int built = pffft_internal_v3_unit_built();
    const int expected = fma_disabled() ? 0 : probe;
    CHECK(built == expected, "pffft_v3_tu.c compiled %d, expected %d (8-lane probe %d, FMA disabled %d)", built,
          expected, probe, fma_disabled());
    return built;
#else
    /* Without the unit, only builds without the 8-lane backend, or without FMA, are expected. */
    CHECK(probe == 0 || fma_disabled(), "the 8-lane backend is built but pffft_v3_tu.c is not");
    return 0;
#endif
}

static double
relative_rms(const float* got, const double* want, int floats) {
    double error = 0.0;
    double reference = 0.0;
    for (int i = 0; i < floats; ++i) {
        const double d = (double)got[i] - want[i];
        error += d * d;
        reference += want[i] * want[i];
    }
    return sqrt(error / reference);
}

static int
all_finite(const float* values, int floats) {
    for (int i = 0; i < floats; ++i) {
        if (!isfinite(values[i])) {
            return 0;
        }
    }
    return 1;
}

static void
fill_input(float* in, int n) {
    for (int i = 0; i < n; ++i) {
        const size_t k = 2u * (size_t)i;
        in[k] = (float)(0.3 * cos(0.37 * i) + 0.1 * sin(2.1 * i));
        in[k + 1] = (float)(0.2 * sin(0.53 * i) - 0.1 * cos(1.3 * i));
    }
}

/* An ordered forward transform in place with a work buffer, as FftSetupCache::forward() runs it. */
static void
forward(PFFFT_Setup* setup, const float* in, float* out, float* work, int n) {
    for (int i = 0; i < 2 * n; ++i) {
        out[i] = in[i];
    }
    pffft_transform_ordered(setup, out, out, work, PFFFT_FORWARD);
}

/* The DFT of in, in double precision, ordered as pffft_transform_ordered() gives a complex transform. */
static void
reference_dft(const float* in, double* out, int n) {
    const double pi = 3.14159265358979323846;
    for (int f = 0; f < n; ++f) {
        double re = 0.0;
        double im = 0.0;
        for (int t = 0; t < n; ++t) {
            const double phase = -2.0 * pi * (double)(((long long)f * t) % n) / (double)n;
            const double c = cos(phase);
            const double s = sin(phase);
            const size_t k = 2u * (size_t)t;
            re += in[k] * c - in[k + 1] * s;
            im += in[k] * s + in[k + 1] * c;
        }
        out[2u * (size_t)f] = re;
        out[2u * (size_t)f + 1u] = im;
    }
}

/* Check (c) at one size: a forced setup of the copy exists exactly when available, runs the copy, and its transform
   is correct. Below 4096 points against the DFT; above, against the 4-lane setup without the copy. */
static void
check_transform(int n, int available) {
    const int floats = 2 * n;
    PFFFT_Setup* v3 = pffft_internal_new_setup(n, PFFFT_COMPLEX, PFFFT_BACKEND_NATIVE | PFFFT_BACKEND_V3);
    CHECK((v3 != NULL) == (available != 0), "n=%d: forced setup %s, copy available %d", n, v3 ? "made" : "refused",
          available);
    if (v3 == NULL) {
        return;
    }
    CHECK(pffft_internal_v3_passes(v3) == 1, "n=%d: the forced setup does not run the copy", n);
    float* in = (float*)pffft_aligned_malloc(sizeof(float) * (size_t)floats);
    float* out = (float*)pffft_aligned_malloc(sizeof(float) * (size_t)floats);
    float* work = (float*)pffft_aligned_malloc(sizeof(float) * (size_t)floats);
    double* want = (double*)malloc(sizeof(double) * (size_t)floats);
    if (in == NULL || out == NULL || work == NULL || want == NULL) {
        CHECK(0, "n=%d: out of memory", n);
    } else {
        fill_input(in, n);
        forward(v3, in, out, work, n);
        CHECK(all_finite(out, floats), "n=%d: non-finite output", n);
        if (n <= 2048) {
            reference_dft(in, want, n);
            const double error = relative_rms(out, want, floats);
            CHECK(error < 1e-6, "n=%d: relative RMS error %.3g against the DFT", n, error);
        } else {
            PFFFT_Setup* native =
                pffft_internal_new_setup(n, PFFFT_COMPLEX, PFFFT_BACKEND_NATIVE | PFFFT_BACKEND_NO_V3);
            CHECK(native != NULL, "n=%d: no native setup", n);
            if (native != NULL) {
                float* base = (float*)pffft_aligned_malloc(sizeof(float) * (size_t)floats);
                CHECK(base != NULL, "n=%d: out of memory", n);
                if (base != NULL) {
                    forward(native, in, base, work, n);
                    for (int i = 0; i < floats; ++i) {
                        want[i] = base[i];
                    }
                    const double error = relative_rms(out, want, floats);
                    CHECK(error < 4.0 * FLT_EPSILON * 16.0, "n=%d: relative RMS %.3g from the native setup", n, error);
                    pffft_aligned_free(base);
                }
                pffft_destroy_setup(native);
            }
        }
    }
    free(want);
    pffft_aligned_free(work);
    pffft_aligned_free(out);
    pffft_aligned_free(in);
    pffft_destroy_setup(v3);
}

int
main(void) {
    const char* require = getenv("DSD_TEST_REQUIRE_PFFFT_V3");
    const int required = require != NULL && require[0] == '1' && require[1] == '\0';
    int ran = 0;

    const int built = check_unit_built();
    const int available = pffft_internal_v3_available();
    if (built) {
        /* Check (b): the forced 8-lane setup keeps the probe's instruction-set checks and skips its model and size
           tables, so a CPU that runs it has AVX2 and FMA, and the copy. */
        PFFFT_Setup* w8 = pffft_internal_new_setup(128, PFFFT_REAL, PFFFT_BACKEND_W8);
        if (w8 != NULL) {
            CHECK(available, "the CPU runs the 8-lane backend but the 4-lane FMA copy is not available");
            pffft_destroy_setup(w8);
        }
        static const int sizes[] = {64, 128, 256, 1024, 2048, 65536};
        for (size_t k = 0; k < sizeof(sizes) / sizeof(sizes[0]); ++k) {
            check_transform(sizes[k], available);
        }
        ran = available;
    } else {
#ifdef PFFFT_V3_TU
        /* With the unit in the build, pffft.c has no other copy (PFFFT_V3_INCLUDED needs it left out). */
        CHECK(!available, "the 4-lane FMA copy is available but the unit did not compile it");
#endif
    }
    printf("unit built %d, available %d, transforms checked %d\n", built, available, ran);
    CHECK(ran || !required, "DSD_TEST_REQUIRE_PFFFT_V3=1 but the 4-lane FMA transforms were not checked");
    return failures == 0 ? 0 : 1;
}
