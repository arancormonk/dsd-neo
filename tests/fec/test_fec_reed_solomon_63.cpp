// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * ReedSolomon_63<TT>, the codec behind the P25 Phase 1 (TT 4, 6, 8) and Phase 2 (TT 14) Reed-Solomon codes.
 *
 * Every word is parity-first: position i is the coefficient of x^i, parity 0..2t-1, data from 2t on. The reference
 * encoder below divides by the generator polynomial with its own shift-and-reduce GF(64) product, so nothing it says
 * about a codeword comes from the codec's tables.
 */

#include <algorithm>
#include <dsd-neo/fec/ReedSolomon.hpp>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <utility>
#include "dsd-neo/core/safe_api.h"

namespace {

enum { N = 63 };

/* splitmix64: the same stream for a seed on every platform. */
struct Rng {
    uint64_t state;

    uint64_t
    operator()() {
        state += 0x9E3779B97F4A7C15ULL;
        uint64_t z = state;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }

    int
    below(int n) {
        return (int)((*this)() % (uint64_t)n);
    }
};

int
ref_mul(int a, int b) {
    int product = 0;
    for (int bit = 0; bit < 6; bit++) {
        if (((b >> bit) & 1) != 0) {
            product ^= a << bit;
        }
    }
    for (int bit = 10; bit >= 6; bit--) {
        if (((product >> bit) & 1) != 0) {
            product ^= 0x43 << (bit - 6); /* x^6 + x + 1 */
        }
    }
    return product;
}

/* Parity word[0..2t-1] of the data word[2t..62], roots alpha^1..alpha^2t. */
void
ref_encode(int t, int* word) {
    int generator[29] = {1};
    int root = 1;
    for (int i = 1; i <= 2 * t; i++) {
        root = ref_mul(root, 2);
        for (int j = i; j > 0; j--) {
            generator[j] = ref_mul(generator[j], root) ^ generator[j - 1];
        }
        generator[0] = ref_mul(generator[0], root);
    }
    int rest[N];
    std::copy(word, word + N, rest);
    std::fill(rest, rest + (ptrdiff_t)2 * t, 0);
    for (int i = N - 1; i >= 2 * t; i--) {
        const int factor = rest[i];
        for (int j = 0; factor != 0 && j <= 2 * t; j++) {
            rest[i - (2 * t) + j] ^= ref_mul(factor, generator[j]);
        }
    }
    std::copy(rest, rest + (ptrdiff_t)2 * t, word);
}

void
random_codeword(int t, Rng& rng, int* word) {
    std::fill(word, word + N, 0);
    for (int i = 2 * t; i < N; i++) {
        word[i] = rng.below(64);
    }
    ref_encode(t, word);
}

/* Positions 0..62 in random order. */
void
shuffled_positions(Rng& rng, int* positions) {
    for (int i = 0; i < N; i++) {
        positions[i] = i;
    }
    for (int i = N - 1; i > 0; i--) {
        std::swap(positions[i], positions[rng.below(i + 1)]);
    }
}

int
fail(int t, const char* what, int a, int b) {
    DSD_FPRINTF(stderr, "RS(63,%d): %s (%d, %d)\n", N - (2 * t), what, a, b);
    return 1;
}

bool
same(const int* a, const int* b) {
    return std::equal(a, a + N, b);
}

template <int TT>
int
test_encode(const ReedSolomon_63<TT>& rs, Rng& rng) {
    int rc = 0;
    for (int trial = 0; trial < 200; trial++) {
        int want[N];
        random_codeword(TT, rng, want);
        int got[N];
        std::copy(want, want + N, got);
        std::fill(got, got + (ptrdiff_t)2 * TT, 63); /* stale parity is overwritten */
        rs.encode(got);
        if (!same(got, want)) {
            rc |= fail(TT, "encode", trial, 0);
        }
    }
    return rc;
}

/* Every split of 2 * errors + erasures <= 2t decodes, the erased symbols wrong or right, at positions that take in both
   ends of the word. No erasures at all is one of the splits. */
template <int TT>
int
test_every_split(const ReedSolomon_63<TT>& rs, Rng& rng) {
    int rc = 0;
    for (int errors = 0; errors <= TT; errors++) {
        for (int erased = 0; (2 * errors) + erased <= 2 * TT; erased++) {
            for (int trial = 0; trial < 12; trial++) {
                int sent[N];
                random_codeword(TT, rng, sent);
                int positions[N];
                shuffled_positions(rng, positions);
                if (trial < 2 && errors + erased > 0) {
                    const int end = (trial == 0) ? 0 : N - 1;
                    std::swap(*std::find(positions, positions + N, end), positions[rng.below(errors + erased)]);
                }
                int received[N];
                std::copy(sent, sent + N, received);
                for (int i = 0; i < errors + erased; i++) {
                    const bool wrong = i >= erased || (trial % 3) != 0;
                    received[positions[i]] ^= wrong ? 1 + rng.below(63) : 0;
                }
                int out[N];
                const int* list = (erased > 0) ? positions : NULL;
                if (rs.decode_with_erasures(received, out, list, erased) != 0 || !same(out, sent)) {
                    rc |= fail(TT, "split does not decode", errors, erased);
                }
                std::fill(out, out + N, -1);
                if (erased == 0 && (rs.decode(received, out) != 0 || !same(out, sent))) {
                    rc |= fail(TT, "hard decode", errors, trial);
                }
            }
        }
    }
    return rc;
}

/* A decode is a codeword, by the reference encoder, within 2 * errors + erasures <= 2t of the received word; a refusal
   gives the received word back. */
int
check_verdict(int t, const int* received, const int* out, int status, const int* erasures, int n_erasures) {
    if (status != 0) {
        return same(out, received) ? 0 : fail(t, "a refused word changed", n_erasures, 0);
    }
    int codeword[N];
    std::copy(out, out + N, codeword);
    ref_encode(t, codeword);
    if (!same(codeword, out)) {
        return fail(t, "decoded to no codeword", n_erasures, 0);
    }
    int errors = 0;
    for (int i = 0; i < N; i++) {
        const bool erased = std::find(erasures, erasures + n_erasures, i) != erasures + n_erasures;
        errors += (out[i] != received[i] && !erased) ? 1 : 0;
    }
    return ((2 * errors) + n_erasures <= 2 * t) ? 0 : fail(t, "decoded past the radius", errors, n_erasures);
}

template <int TT>
int
test_past_the_radius(const ReedSolomon_63<TT>& rs, Rng& rng) {
    int rc = 0;
    for (int trial = 0; trial < 6000; trial++) {
        int received[N];
        random_codeword(TT, rng, received);
        int positions[N];
        shuffled_positions(rng, positions);
        const int erased = rng.below((2 * TT) + 1);
        const int errors = (trial % 2 == 0) ? (((2 * TT) - erased) / 2) + 1 : N - erased; /* one too many, or noise */
        for (int i = 0; i < erased + errors; i++) {
            received[positions[i]] ^= rng.below(64);
        }
        /* Into a buffer of its own, then in place, with the list and with an empty one, then hard. */
        for (int run = 0; run < 6; run++) {
            const int n = (run < 2) ? erased : 0;
            int out[N];
            std::fill(out, out + N, -1);
            if (run % 2 == 1) {
                std::copy(received, received + N, out);
            }
            const int* in = (run % 2 == 1) ? out : received;
            const int status = (run < 4) ? rs.decode_with_erasures(in, out, positions, n) : rs.decode(in, out);
            rc |= check_verdict(TT, received, out, status, positions, n);
        }
    }
    return rc;
}

template <int TT>
int
test_invalid_arguments(const ReedSolomon_63<TT>& rs, Rng& rng) {
    int rc = 0;
    int word[N];
    random_codeword(TT, rng, word);
    static const int kInvalid[4][2] = {{5, 5}, {-1, 5}, {5, 63}, {63, -1}};
    for (int wrong = 0; wrong < 2; wrong++) { /* a clean word, which any valid list accepts, then a wrong symbol */
        word[5] ^= wrong;
        for (const auto& list : kInvalid) {
            int out[N] = {0};
            if (rs.decode_with_erasures(word, out, list, 2) != 1 || !same(out, word)) {
                rc |= fail(TT, "invalid erasure list", list[0], list[1]);
            }
        }
    }
    int positions[N];
    shuffled_positions(rng, positions);
    int out[N];
    std::fill(out, out + N, -1);
    int untouched[N];
    std::copy(out, out + N, untouched);
    if (rs.decode_with_erasures(word, out, positions, (2 * TT) + 1) != 1
        || rs.decode_with_erasures(word, out, positions, -1) != 1 || rs.decode_with_erasures(word, out, NULL, 1) != 1
        || rs.decode_with_erasures(NULL, out, positions, 1) != 1
        || rs.decode_with_erasures(word, NULL, positions, 1) != 1 || !same(out, untouched)) {
        rc |= fail(TT, "invalid argument accepted, or the output written", 0, 0);
    }
    return rc;
}

/* Syndromes 1..2t-1 are zero and the last is not: the locator's degree would jump past its row at the last step. The
   word is prod (x - alpha^i) for i = 1..2t-1. The sanitizer build caught a write past the row here. */
template <int TT>
int
test_discrepancy_at_the_last_step(const ReedSolomon_63<TT>& rs) {
    int word[N] = {1};
    int root = 1;
    for (int i = 1; i < 2 * TT; i++) {
        root = ref_mul(root, 2);
        for (int j = i; j > 0; j--) {
            word[j] = ref_mul(word[j], root) ^ word[j - 1];
        }
        word[0] = ref_mul(word[0], root);
    }
    int out[N] = {0};
    if (rs.decode(word, out) != 1 || !same(out, word)) {
        return fail(TT, "discrepancy at the last step", word[0], word[1]);
    }
    return 0;
}

template <int TT>
int
test_code(uint64_t seed) {
    const ReedSolomon_63<TT> rs;
    Rng rng{seed};
    int rc = test_encode(rs, rng);
    rc |= test_every_split(rs, rng);
    rc |= test_past_the_radius(rs, rng);
    rc |= test_invalid_arguments(rs, rng);
    rc |= test_discrepancy_at_the_last_step(rs);
    return rc;
}

} // namespace

int
main(void) {
    int rc = test_code<4>(0x6304ULL);
    rc |= test_code<6>(0x6306ULL);
    rc |= test_code<8>(0x6308ULL);
    rc |= test_code<14>(0x6314ULL);
    return rc;
}
