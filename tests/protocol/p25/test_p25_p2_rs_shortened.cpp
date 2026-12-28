// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * P25 Phase 2 FACCH and SACCH as shortened, punctured RS(63,35) codes (issue #804).
 *
 * FACCH leaves RS(63,35) symbols 0..8 out as known zeros (shortened) and does not send 54..62 (punctured): an
 * RS(45,26,20) code that corrects 9 symbol errors once the 9 punctured symbols are erased. SACCH leaves out 0..4 and
 * 57..62: RS(52,30,23), 11 errors. The decoders used to erase the shortened symbols as well, which cut FACCH to 5
 * errors and SACCH to 8 and let about 1.2e-3 of random FACCH words pass, each one by "correcting" a symbol that is
 * zero on air.
 *
 * Every word here is built in full RS(63,35) coordinates: index i holds RS symbol i, so the shortened symbols are
 * sym[0..pad-1], the payload sym[pad..34], the sent parity sym[35..] and the punctured parity the rest. The test
 * carries its own RS(63,35) encoder (GF(64) on x^6+x+1, roots alpha^1..alpha^28) to check
 * the wrapper encoders against the unshortened code and to build words that only the unshortened code accepts.
 * The ESS (RS(63,35) shortened by 19) is checked for the same correction-count unit.
 */

#include <algorithm>
#include <dsd-neo/fec/p25p2_fec.h>
#include <exception>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <utility>
#include <vector>
#include "dsd-neo/core/safe_api.h"

namespace {

struct AcchFormat {
    const char* name;
    int pad;         // shortened symbols, RS index 0..pad-1
    int n_payload;   // payload hexbits, RS index pad..34
    int n_parity;    // sent parity hexbits, RS index 35..35+n_parity-1
    int correctable; // symbol errors the code corrects with the punctured symbols erased
    int (*decode)(int*, int*, const int*, int);
    int (*decode_fixed)(int*, int*);
    void (*encode)(const int*, int*);
};

const AcchFormat kFacch = {"FACCH", 9, 26, 19, 9, p25p2_rs_facch, p25p2_rs_facch_fixed, p25p2_rs_facch_encode};
const AcchFormat kSacch = {"SACCH", 5, 30, 22, 11, p25p2_rs_sacch, p25p2_rs_sacch_fixed, p25p2_rs_sacch_encode};

const int kFacchPunctured[9] = {54, 55, 56, 57, 58, 59, 60, 61, 62};
const int kSacchPunctured[6] = {57, 58, 59, 60, 61, 62};

using Word = std::vector<uint8_t>; // 63 symbols in full RS(63,35) coordinates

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
};

struct Gf64 {
    uint8_t exp[126];
    uint8_t log[64];
    uint8_t gen[29]; // RS(63,35) generator polynomial, highest degree first (gen[0] == 1)
};

uint8_t
gf_mul(const Gf64& gf, uint8_t a, uint8_t b) {
    if (a == 0 || b == 0) {
        return 0;
    }
    return gf.exp[gf.log[a] + gf.log[b]];
}

const Gf64&
gf64(void) {
    static const Gf64 gf = []() {
        Gf64 g = {};
        unsigned x = 1;
        for (int i = 0; i < 63; i++) {
            g.exp[i] = (uint8_t)x;
            g.exp[i + 63] = (uint8_t)x;
            g.log[x] = (uint8_t)i;
            x <<= 1;
            if ((x & 0x40U) != 0) {
                x ^= 0x43U;
            }
        }
        g.gen[0] = 1;
        for (int root = 1; root <= 28; root++) {
            for (int k = root; k > 0; k--) {
                g.gen[k] ^= gf_mul(g, g.gen[k - 1], g.exp[root]);
            }
        }
        return g;
    }();
    return gf;
}

/* Systematic encode of the unshortened code: sym[0..34] data in, sym[35..62] parity out. */
void
reference_encode(Word* sym) {
    const Gf64& gf = gf64();
    Word work = *sym;
    std::fill(work.begin() + 35, work.end(), (uint8_t)0);
    for (int i = 0; i < 35; i++) {
        uint8_t coef = work[(size_t)i];
        for (int j = 0; coef != 0 && j <= 28; j++) {
            work[(size_t)i + (size_t)j] ^= gf_mul(gf, coef, gf.gen[j]);
        }
    }
    std::copy(work.begin() + 35, work.end(), sym->begin() + 35);
}

struct Bits {
    int payload[180];
    int parity[132];
};

int
fail(const char* tag, const AcchFormat& f, int trial, int got) {
    DSD_FPRINTF(stderr, "%s %s: trial %d got %d\n", f.name, tag, trial, got);
    return 1;
}

const int*
punctured_list(const AcchFormat& f, int* count) {
    if (f.pad == kFacch.pad) {
        *count = 9;
        return kFacchPunctured;
    }
    *count = 6;
    return kSacchPunctured;
}

void
symbols_to_bits(const uint8_t* sym, int n, int* bits) {
    for (int i = 0; i < n; i++) {
        for (int b = 0; b < 6; b++) {
            bits[(i * 6) + b] = (sym[i] >> (5 - b)) & 1;
        }
    }
}

void
bits_to_symbols(const int* bits, int n, uint8_t* sym) {
    for (int i = 0; i < n; i++) {
        uint8_t s = 0;
        for (int b = 0; b < 6; b++) {
            s = (uint8_t)((s << 1) | (bits[(i * 6) + b] & 1));
        }
        sym[i] = s;
    }
}

Bits
word_bits(const AcchFormat& f, const Word& w) {
    Bits bits = {};
    symbols_to_bits(&w[(size_t)f.pad], f.n_payload, bits.payload);
    symbols_to_bits(&w[35], f.n_parity, bits.parity);
    return bits;
}

/* A codeword of the shortened code, built with the wrapper encoder (punctured symbols left zero). */
Word
random_codeword(const AcchFormat& f, Rng& rng) {
    Word w(63, 0);
    for (int i = f.pad; i < 35; i++) {
        w[(size_t)i] = (uint8_t)(rng() & 0x3F);
    }
    Bits bits = word_bits(f, w);
    f.encode(bits.payload, bits.parity);
    bits_to_symbols(bits.parity, f.n_parity, &w[35]);
    return w;
}

/* XOR a nonzero value into n distinct sent symbols. */
void
corrupt(const AcchFormat& f, Word* w, int n, Rng& rng) {
    std::vector<int> positions;
    for (int i = f.pad; i < 35 + f.n_parity; i++) {
        positions.push_back(i);
    }
    for (size_t i = positions.size() - 1; i > 0; i--) {
        std::swap(positions[i], positions[(size_t)(rng() % (i + 1))]);
    }
    for (int e = 0; e < n; e++) {
        (*w)[(size_t)positions[(size_t)e]] ^= (uint8_t)(1 + (rng() % 63));
    }
}

bool
payload_matches(const AcchFormat& f, const int* payload, const Word& w) {
    Bits want = word_bits(f, w);
    for (int i = 0; i < f.n_payload * 6; i++) {
        if (payload[i] != want.payload[i]) {
            return false;
        }
    }
    return true;
}

int
decode_with_list(const AcchFormat& f, const Word& rx, const int* erasures, int n_erasures, Bits* out) {
    *out = word_bits(f, rx);
    return f.decode(out->payload, out->parity, erasures, n_erasures);
}

int
decode_fixed(const AcchFormat& f, const Word& rx, Bits* out) {
    int n = 0;
    const int* list = punctured_list(f, &n);
    return decode_with_list(f, rx, list, n, out);
}

/* n errors are corrected exactly, and the return value counts exactly those n sent symbols. */
int
expect_corrects(const AcchFormat& f, int n_errors, uint64_t seed) {
    Rng rng{seed};
    int rc = 0;
    for (int trial = 0; trial < 200; trial++) {
        Word cw = random_codeword(f, rng);
        Word rx = cw;
        corrupt(f, &rx, n_errors, rng);
        Bits out;
        int ec = decode_fixed(f, rx, &out);
        if (ec != n_errors) {
            rc |= fail("correction count", f, trial, ec);
        }
        if (!payload_matches(f, out.payload, cw)) {
            rc |= fail("payload", f, trial, ec);
        }
    }
    return rc;
}

int
expect_fails(const AcchFormat& f, int n_errors, uint64_t seed) {
    Rng rng{seed};
    int rc = 0;
    for (int trial = 0; trial < 200; trial++) {
        Word rx = random_codeword(f, rng);
        corrupt(f, &rx, n_errors, rng);
        Bits out;
        int ec = decode_fixed(f, rx, &out);
        if (ec >= 0) {
            rc |= fail("beyond the code's reach", f, trial, ec);
        }
    }
    return rc;
}

/* A codeword of the unshortened code with one nonzero shortened symbol; on air that symbol reads zero. */
Word
pad_violation_word(const AcchFormat& f, Rng& rng) {
    Word full(63, 0);
    for (int i = f.pad; i < 35; i++) {
        full[(size_t)i] = (uint8_t)(rng() & 0x3F);
    }
    full[(size_t)(rng() % (uint64_t)f.pad)] = (uint8_t)(1 + (rng() % 63));
    reference_encode(&full);
    Word w(63, 0);
    std::copy(full.begin() + f.pad, full.begin() + 35 + f.n_parity, w.begin() + f.pad);
    return w;
}

int
test_encoders_match_unshortened_code(void) {
    Rng rng{0x804101ULL};
    int rc = 0;
    for (const AcchFormat* f : {&kFacch, &kSacch}) {
        for (int trial = 0; trial < 100; trial++) {
            Word cw = random_codeword(*f, rng);
            Word full = cw;
            reference_encode(&full);
            for (int i = 0; i < f->n_parity; i++) {
                if (cw[35U + (size_t)i] != full[35U + (size_t)i]) {
                    rc |= fail("encoder parity", *f, trial, i);
                    break;
                }
            }
        }
    }
    return rc;
}

int
test_clean_codeword_reports_no_corrections(void) {
    Rng rng{0x804102ULL};
    int rc = 0;
    for (const AcchFormat* f : {&kFacch, &kSacch}) {
        for (int trial = 0; trial < 50; trial++) {
            Word cw = random_codeword(*f, rng);
            Bits out;
            int ec = decode_fixed(*f, cw, &out);
            if (ec != 0 || !payload_matches(*f, out.payload, cw)) {
                rc |= fail("clean codeword", *f, trial, ec);
            }
        }
    }
    return rc;
}

int
test_facch_corrects_nine_symbol_errors(void) {
    return expect_corrects(kFacch, 9, 0x804103ULL);
}

int
test_facch_ten_errors_fail(void) {
    return expect_fails(kFacch, 10, 0x804104ULL);
}

int
test_sacch_corrects_eleven_symbol_errors(void) {
    return expect_corrects(kSacch, 11, 0x804105ULL);
}

int
test_sacch_twelve_errors_fail(void) {
    return expect_fails(kSacch, 12, 0x804106ULL);
}

int
test_pad_correction_rejected(void) {
    Rng rng{0x804107ULL};
    int rc = 0;
    for (const AcchFormat* f : {&kFacch, &kSacch}) {
        for (int trial = 0; trial < 100; trial++) {
            Word rx = pad_violation_word(*f, rng);
            Bits sent = word_bits(*f, rx);
            Bits out;
            int ec = decode_fixed(*f, rx, &out);
            if (ec >= 0) {
                rc |= fail("pad correction accepted", *f, trial, ec);
            }
            Bits fixed_out = sent;
            ec = f->decode_fixed(fixed_out.payload, fixed_out.parity);
            if (ec >= 0) {
                rc |= fail("pad correction accepted (fixed entry)", *f, trial, ec);
            }
            for (int i = 0; i < f->n_payload * 6; i++) {
                if (out.payload[i] != sent.payload[i] || fixed_out.payload[i] != sent.payload[i]) {
                    rc |= fail("failed decode changed the payload", *f, trial, i);
                    break;
                }
            }
        }
    }
    return rc;
}

/* The pre-#804 lists erased the shortened symbols too; those (and out-of-range) entries must change nothing. */
int
test_shortened_indices_in_erasure_list_ignored(void) {
    static const int kFacchLegacy[20] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 54, 55, 56, 57, 58, 59, 60, 61, 62, -1, 63};
    static const int kSacchLegacy[13] = {0, 1, 2, 3, 4, 57, 58, 59, 60, 61, 62, -1, 63};
    Rng rng{0x804108ULL};
    int rc = 0;
    for (const AcchFormat* f : {&kFacch, &kSacch}) {
        const int* legacy = (f == &kFacch) ? kFacchLegacy : kSacchLegacy;
        int n_legacy = (f == &kFacch) ? 20 : 13;
        for (int trial = 0; trial < 100; trial++) {
            Word cw = random_codeword(*f, rng);
            Word rx = cw;
            corrupt(*f, &rx, f->correctable, rng);
            Bits out;
            int ec = decode_with_list(*f, rx, legacy, n_legacy, &out);
            if (ec != f->correctable || !payload_matches(*f, out.payload, cw)) {
                rc |= fail("legacy list, t errors", *f, trial, ec);
            }
            ec = decode_with_list(*f, pad_violation_word(*f, rng), legacy, n_legacy, &out);
            if (ec >= 0) {
                rc |= fail("legacy list, pad violation", *f, trial, ec);
            }
        }
    }
    return rc;
}

int
test_fixed_entry_matches_vector_entry(void) {
    Rng rng{0x804109ULL};
    int rc = 0;
    for (const AcchFormat* f : {&kFacch, &kSacch}) {
        for (int trial = 0; trial < 1000; trial++) {
            Word rx = random_codeword(*f, rng);
            corrupt(*f, &rx, (int)(rng() % (uint64_t)(f->correctable + 4)), rng);
            Bits by_list;
            int ec_list = decode_fixed(*f, rx, &by_list);
            Bits by_fixed = word_bits(*f, rx);
            int ec_fixed = f->decode_fixed(by_fixed.payload, by_fixed.parity);
            if (ec_list != ec_fixed) {
                rc |= fail("fixed entry return", *f, trial, ec_fixed);
            }
            for (int i = 0; i < f->n_payload * 6; i++) {
                if (by_list.payload[i] != by_fixed.payload[i]) {
                    rc |= fail("fixed entry payload", *f, trial, i);
                    break;
                }
            }
        }
    }
    return rc;
}

/*
 * The ESS (RS(44,16,29): RS(63,35) shortened by 19, every symbol sent, indices 0..43) reports the symbols its decode
 * changed, the unit of FACCH and SACCH: an erasure that held the right value is not a correction.
 */
int
test_ess_counts_changed_symbols(void) {
    static const int kErrors[3] = {1, 20, 30};              // wrong, not erased
    static const int kWrongErased[2] = {8, 35};             // wrong and erased
    static const int kErasures[6] = {8, 35, 5, 10, 25, 40}; // 5, 10, 25 and 40 hold the right value
    Rng rng{0x80410AULL};
    int rc = 0;
    for (int trial = 0; trial < 50; trial++) {
        Word full(63, 0);
        for (int i = 19; i < 35; i++) {
            full[(size_t)i] = (uint8_t)(rng() & 0x3F);
        }
        reference_encode(&full);
        Word rx = full;
        for (int pos : kErrors) {
            rx[19U + (size_t)pos] ^= (uint8_t)(1 + (rng() % 63));
        }
        for (int pos : kWrongErased) {
            rx[19U + (size_t)pos] ^= (uint8_t)(1 + (rng() % 63));
        }
        int payload[96];
        int parity[168];
        symbols_to_bits(&rx[19], 16, payload);
        symbols_to_bits(&rx[35], 28, parity);
        int ec = p25p2_rs_ess(payload, parity, kErasures, 6);
        int want[96];
        symbols_to_bits(&full[19], 16, want);
        bool exact = true;
        for (int i = 0; i < 96; i++) {
            exact = exact && payload[i] == want[i];
        }
        if (ec != 5 || !exact) {
            DSD_FPRINTF(stderr, "ESS changed-symbol count: trial %d got %d want 5 (payload %s)\n", trial, ec,
                        exact ? "exact" : "wrong");
            rc = 1;
        }
    }
    return rc;
}

/* One ESS word (indices 0..43) through p25p2_rs_ess(); whether the payload came back as @p want. */
int
decode_ess(const uint8_t* rx, const int* erasures, int n_erasures, const uint8_t* want, bool* exact) {
    int payload[96];
    int parity[168];
    int want_bits[96];
    symbols_to_bits(rx, 16, payload);
    symbols_to_bits(rx + 16, 28, parity);
    symbols_to_bits(want, 16, want_bits);
    const int ec = p25p2_rs_ess(payload, parity, erasures, n_erasures);
    *exact = std::equal(payload, payload + 96, want_bits);
    return ec;
}

/* The ESS radius, 2 x errors + erasures <= 28: every split of it decodes, and an ESS past it that lies near a codeword
   (a decoder that ran past the radius reached it) fails and leaves the payload alone. */
int
test_ess_radius(void) {
    /* 19 erased symbols and 5 errors outside them, 29 against the 28 parity symbols. */
    static const int kFarPosition[5] = {25, 26, 27, 28, 29};
    static const uint8_t kFarError[5] = {1, 1, 1, 2, 47};
    Rng rng{0x80410BULL};
    int rc = 0;
    for (int trial = 0; trial < 50; trial++) {
        Word full(63, 0);
        for (int i = 19; i < 35; i++) {
            full[(size_t)i] = (uint8_t)(rng() & 0x3F);
        }
        reference_encode(&full);
        const uint8_t* sent = &full[19];
        bool exact = false;

        for (int errors = 0; errors <= 14; errors++) {
            uint8_t rx[44];
            std::copy(sent, sent + 44, rx);
            const int n_erased = 28 - (2 * errors);
            int erased[28] = {0};
            const int first = (int)(rng() % 44);
            for (int i = 0; i < n_erased + errors;
                 i++) { // consecutive symbols, wrapping: all wrong, the first ones erased
                const int position = (first + i) % 44;
                rx[position] ^= (uint8_t)(1 + (rng() % 63));
                if (i < n_erased) {
                    erased[i] = position;
                }
            }
            const int ec = decode_ess(rx, erased, n_erased, sent, &exact);
            if (ec != n_erased + errors || !exact) {
                DSD_FPRINTF(stderr, "ESS radius: trial %d, %d errors and %d erasures: got %d (payload %s)\n", trial,
                            errors, n_erased, ec, exact ? "exact" : "wrong");
                rc = 1;
            }
        }

        uint8_t outside[44];
        std::copy(sent, sent + 44, outside);
        int erased[19];
        for (int i = 0; i < 19; i++) {
            outside[i] ^= 1;
            erased[i] = i;
        }
        for (int i = 0; i < 5; i++) {
            outside[kFarPosition[i]] ^= kFarError[i];
        }
        const int ec = decode_ess(outside, erased, 19, outside, &exact);
        if (ec >= 0 || !exact) {
            DSD_FPRINTF(stderr, "ESS past the radius: trial %d got %d (payload %s)\n", trial, ec,
                        exact ? "as received" : "changed");
            rc = 1;
        }
    }
    return rc;
}

/* The ESS's hard decode, with no erasure list: up to 14 symbol errors. */
int
test_ess_without_erasures(void) {
    Rng rng{0x80410DULL};
    int rc = 0;
    for (int trial = 0; trial < 50; trial++) {
        Word full(63, 0);
        for (int i = 19; i < 35; i++) {
            full[(size_t)i] = (uint8_t)(rng() & 0x3F);
        }
        reference_encode(&full);
        for (int errors = 0; errors <= 14; errors++) {
            uint8_t rx[44];
            std::copy(&full[19], &full[19] + 44, rx);
            const int first = (int)(rng() % 44);
            for (int i = 0; i < errors; i++) {
                rx[(first + (3 * i)) % 44] ^= (uint8_t)(1 + (rng() % 63));
            }
            bool exact = false;
            const int ec = decode_ess(rx, nullptr, 0, &full[19], &exact);
            if (ec != errors || !exact) {
                DSD_FPRINTF(stderr, "ESS without erasures: trial %d, %d errors: got %d (payload %s)\n", trial, errors,
                            ec, exact ? "exact" : "wrong");
                rc = 1;
            }
        }
    }
    return rc;
}

/* An ESS whose nearest codeword has a nonzero shortened symbol, the last one before the payload included: that symbol is
   zero on air, so the decode fails and leaves the payload alone. */
int
test_ess_pad_correction_rejected(void) {
    Rng rng{0x80410EULL};
    int rc = 0;
    for (int pad_symbol = 0; pad_symbol < 19; pad_symbol++) {
        Word full(63, 0);
        for (int i = 19; i < 35; i++) {
            full[(size_t)i] = (uint8_t)(rng() & 0x3F);
        }
        full[(size_t)pad_symbol] = (uint8_t)(1 + (rng() % 63));
        reference_encode(&full);
        full[(size_t)(19 + (pad_symbol % 16))] ^= 0x15; /* a payload error too: correcting it would show */
        bool exact = false;
        const int ec = decode_ess(&full[19], nullptr, 0, &full[19], &exact);
        if (ec >= 0 || !exact) {
            DSD_FPRINTF(stderr, "ESS pad correction accepted: symbol %d got %d (payload %s)\n", pad_symbol, ec,
                        exact ? "as received" : "changed");
            rc = 1;
        }
    }
    return rc;
}

/* Out-of-range and repeated entries of an ESS erasure list take none of its 28 places. */
int
test_ess_erasure_list_filtered(void) {
    Rng rng{0x80410CULL};
    int rc = 0;
    for (int trial = 0; trial < 50; trial++) {
        Word full(63, 0);
        for (int i = 19; i < 35; i++) {
            full[(size_t)i] = (uint8_t)(rng() & 0x3F);
        }
        reference_encode(&full);
        uint8_t rx[44];
        std::copy(&full[19], &full[19] + 44, rx);
        int erased[33] = {-1, 44, 63, 0, 0};
        for (int i = 0; i < 28; i++) {
            rx[i] ^= (uint8_t)(1 + (rng() % 63));
            erased[5 + i] = i;
        }
        bool exact = false;
        const int ec = decode_ess(rx, erased, 33, &full[19], &exact);
        if (ec != 28 || !exact) {
            DSD_FPRINTF(stderr, "ESS erasure list: trial %d got %d (payload %s)\n", trial, ec,
                        exact ? "exact" : "wrong");
            rc = 1;
        }
    }
    return rc;
}

/* Received words (found by a Monte Carlo of the frame decoder's soft-erasure ladder on random words) on which an
   earlier decoder reported a success that was no codeword: the payload it returned re-encoded to a codeword 19 or more
   sent symbols away from the received word, outside 2 x errors + erasures <= 28, though it located few enough errors
   to pass that bound. No codeword lies within the radius of these words (Berlekamp-Massey finds one that does), so
   the decode must fail and leave the payload alone. */
struct NonCodewordVector {
    const AcchFormat* format;
    uint8_t data[30];   // payload symbols, RS index pad..34
    uint8_t parity[22]; // sent parity symbols, RS index 35..
    int erasures[13];   // full RS(63,35) indices
    int n_erasures;
};

const NonCodewordVector kNonCodewords[] = {
    {&kFacch,
     {0x0B, 0x2D, 0x0C, 0x07, 0x3E, 0x32, 0x2F, 0x00, 0x1F, 0x21, 0x19, 0x13, 0x1D,
      0x19, 0x1A, 0x2A, 0x03, 0x2D, 0x14, 0x0C, 0x1C, 0x35, 0x3A, 0x16, 0x2D, 0x26},
     {0x2D, 0x03, 0x2A, 0x0C, 0x23, 0x11, 0x04, 0x2B, 0x15, 0x01, 0x0E, 0x24, 0x26, 0x08, 0x3F, 0x3A, 0x28, 0x1A, 0x25},
     {54, 55, 56, 57, 58, 59, 60, 61, 62, 42},
     10},
    {&kFacch,
     {0x38, 0x10, 0x27, 0x2A, 0x24, 0x1E, 0x39, 0x0E, 0x3A, 0x06, 0x17, 0x2F, 0x01,
      0x3C, 0x09, 0x05, 0x12, 0x0E, 0x34, 0x05, 0x3A, 0x32, 0x3D, 0x01, 0x07, 0x2B},
     {0x26, 0x18, 0x13, 0x0D, 0x33, 0x10, 0x2A, 0x10, 0x21, 0x1E, 0x3E, 0x34, 0x26, 0x3A, 0x04, 0x32, 0x10, 0x35, 0x24},
     {54, 55, 56, 57, 58, 59, 60, 61, 62, 26, 30, 14, 49},
     13},
    {&kSacch,
     {0x16, 0x15, 0x05, 0x20, 0x09, 0x13, 0x3E, 0x21, 0x1E, 0x14, 0x32, 0x0D, 0x28, 0x30, 0x3B,
      0x1B, 0x08, 0x2A, 0x0E, 0x13, 0x15, 0x3A, 0x36, 0x19, 0x08, 0x2C, 0x37, 0x14, 0x3A, 0x2A},
     {0x12, 0x0F, 0x30, 0x25, 0x2D, 0x0B, 0x34, 0x0E, 0x11, 0x3E, 0x27,
      0x0B, 0x11, 0x34, 0x05, 0x1C, 0x32, 0x28, 0x3E, 0x21, 0x34, 0x01},
     {57, 58, 59, 60, 61, 62, 52, 34},
     8},
    {&kSacch,
     {0x12, 0x2F, 0x3F, 0x08, 0x2E, 0x2D, 0x25, 0x15, 0x0E, 0x27, 0x12, 0x27, 0x13, 0x13, 0x31,
      0x28, 0x1E, 0x36, 0x13, 0x0E, 0x12, 0x17, 0x34, 0x19, 0x37, 0x2B, 0x25, 0x2E, 0x36, 0x1D},
     {0x12, 0x0B, 0x3D, 0x13, 0x0B, 0x0D, 0x2F, 0x1B, 0x30, 0x0F, 0x20,
      0x38, 0x22, 0x1D, 0x3F, 0x1B, 0x3A, 0x23, 0x25, 0x18, 0x07, 0x20},
     {57, 58, 59, 60, 61, 62, 30, 8, 45, 44, 9, 32},
     12},
};

int
test_non_codeword_decode_rejected(void) {
    int rc = 0;
    int trial = 0;
    for (const NonCodewordVector& v : kNonCodewords) {
        const AcchFormat& f = *v.format;
        Bits rx = {};
        symbols_to_bits(v.data, f.n_payload, rx.payload);
        symbols_to_bits(v.parity, f.n_parity, rx.parity);
        Bits out = rx;
        const int got = f.decode(out.payload, out.parity, v.erasures, v.n_erasures);
        if (got >= 0) {
            rc |= fail("non-codeword decode rejected", f, trial, got);
        }
        if (!std::equal(rx.payload, rx.payload + (ptrdiff_t)f.n_payload * 6, out.payload)) {
            rc |= fail("non-codeword decode leaves the payload", f, trial, got);
        }
        trial++;
    }
    return rc;
}

/* Wrongly descrambled bursts look random; the full RS check now rejects nearly all of them (base: ~240 passes). */
int
test_random_words_rarely_pass(void) {
    Rng rng{0x804804ULL};
    int passes = 0;
    for (int trial = 0; trial < 200000; trial++) {
        int payload[156];
        int parity[114];
        for (int& bit : payload) {
            bit = (int)(rng() & 1);
        }
        for (int& bit : parity) {
            bit = (int)(rng() & 1);
        }
        if (p25p2_rs_facch_fixed(payload, parity) >= 0) {
            passes++;
        }
    }
    if (passes > 2) {
        DSD_FPRINTF(stderr, "FACCH random words: %d of 200000 passed\n", passes);
        return 1;
    }
    return 0;
}

} // namespace

int
main(void) try {
    int rc = 0;
    rc |= test_encoders_match_unshortened_code();
    rc |= test_clean_codeword_reports_no_corrections();
    rc |= test_facch_corrects_nine_symbol_errors();
    rc |= test_facch_ten_errors_fail();
    rc |= test_sacch_corrects_eleven_symbol_errors();
    rc |= test_sacch_twelve_errors_fail();
    rc |= test_pad_correction_rejected();
    rc |= test_shortened_indices_in_erasure_list_ignored();
    rc |= test_fixed_entry_matches_vector_entry();
    rc |= test_ess_counts_changed_symbols();
    rc |= test_ess_radius();
    rc |= test_ess_without_erasures();
    rc |= test_ess_pad_correction_rejected();
    rc |= test_ess_erasure_list_filtered();
    rc |= test_non_codeword_decode_rejected();
    rc |= test_random_words_rarely_pass();
    return rc;
} catch (const std::exception& e) {
    DSD_FPRINTF(stderr, "Unhandled exception: %s\n", e.what());
    return 1;
} catch (...) {
    DSD_FPRINTF(stderr, "Unhandled exception\n");
    return 1;
}
