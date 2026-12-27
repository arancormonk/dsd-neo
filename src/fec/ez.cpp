// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*-------------------------------------------------------------------------------
 * ez.cpp
 * P25 Phase 2 Reed-Solomon codes and ISCH map lookup
 *
 * original copyrights for portions used below (OP25)
 *
 * LWVMOBILE
 * 2022-09 DSD-FME Florida Man Edition
 *-----------------------------------------------------------------------------*/

#include <climits>
#include <dsd-neo/fec/ReedSolomon.hpp>
#include <dsd-neo/fec/ez.h>
#include <dsd-neo/fec/p25p2_isch.h>
#include <dsd-neo/platform/posix_compat.h>
#include <stddef.h>
#include <stdint.h>
#include <unordered_map>
#include <utility>

namespace {

using Rs28Codec = ReedSolomon_63<14>;

const Rs28Codec&
rs28_codec(void) {
    static const Rs28Codec codec;
    return codec;
}

enum {
    RS28_LOAD = 35,  /* RS(63,35) data symbols */
    RS28_ROOTS = 28, /* RS(63,35) parity symbols */
    RS28_SIZE = 63,
};

/*
 * ESS, FACCH and SACCH are RS(63,35) codes, shortened at the front; FACCH and SACCH are also punctured at the back. In
 * full RS(63,35) coordinates the shortened symbols 0..pad-1 are zero and never sent, the payload is pad..34, the sent
 * parity is 35..35+n_parity-1 and the remaining parity is punctured (not sent). The codec's word is parity-first: full
 * symbol f is word[62 - f], so the pad is its top end.
 */
struct Rs28Layout {
    int pad;
    int n_payload;
    int n_parity;
};

const Rs28Layout kEssLayout = {19, 16, 28};
const Rs28Layout kFacchLayout = {9, 26, 19};
const Rs28Layout kSacchLayout = {5, 30, 22};

void
bits_to_hexbits(const int* bits, int n_hexbits, uint8_t* out) {
    for (int i = 0; i < n_hexbits; i++) {
        uint8_t hexbit = 0;
        for (int j = 0; j < 6; j++) {
            hexbit = (uint8_t)((hexbit << 1) | (bits[(i * 6) + j] & 1));
        }
        out[i] = hexbit;
    }
}

void
hexbits_to_bits(const uint8_t* hexbits, int n_hexbits, int* bits) {
    for (int i = 0; i < n_hexbits; i++) {
        for (int j = 0; j < 6; j++) {
            bits[(i * 6) + j] = (hexbits[i] >> (5 - j)) & 1;
        }
    }
}

int
count_changed(const uint8_t* before, const uint8_t* after, int n) {
    int changed = 0;
    for (int i = 0; i < n; i++) {
        changed += (before[i] != after[i]) ? 1 : 0;
    }
    return changed;
}

/*
 * Erasures as word positions, @p first being the caller's index of the first payload symbol: the pad for full RS(63,35)
 * coordinates, 0 for the ESS's own. Shortened symbols are known, so a shortened, out-of-range or repeated position is
 * dropped. The first RS28_ROOTS positions left are kept.
 */
int
rs28_word_erasures(const Rs28Layout& layout, const int* erasures, int n_erasures, int first, int* positions) {
    int n = 0;
    for (int i = 0; erasures != nullptr && i < n_erasures && n < RS28_ROOTS; i++) {
        if (erasures[i] < first || erasures[i] - first >= RS28_SIZE - layout.pad) {
            continue;
        }
        const int position = RS28_SIZE - 1 - layout.pad - (erasures[i] - first);
        int repeated = 0;
        for (int j = 0; j < n; j++) {
            repeated |= (positions[j] == position) ? 1 : 0;
        }
        if (!repeated) {
            positions[n++] = position;
        }
    }
    return n;
}

/* The punctured parity symbols, as word positions. */
int
rs28_punctured_erasures(const Rs28Layout& layout, int* positions) {
    const int n = RS28_ROOTS - layout.n_parity;
    for (int i = 0; i < n; i++) {
        positions[i] = i;
    }
    return n;
}

/*
 * Decode one shortened codeword with erasures given as word positions. On success the payload bits take the corrected
 * payload and the return value is the number of sent symbols (payload and parity) the decode changed; on failure
 * nothing is written and the return value is < 0.
 *
 * Callers take a passing decode as proof of the burst. The codec returns only a codeword within
 * 2 * errors + erasures <= 28 of the received word, the radius inside which a codeword is unique, and one that would
 * change a shortened symbol, zero on air, is refused here.
 */
int
rs28_decode(const Rs28Layout& layout, int* payload, const int* parity, const int* positions, int n_positions) {
    const int n_sent = layout.n_payload + layout.n_parity;
    const int top = RS28_SIZE - 1 - layout.pad; /* the word position of the first payload symbol */
    uint8_t received[RS28_SIZE] = {0};
    bits_to_hexbits(payload, layout.n_payload, received);
    bits_to_hexbits(parity, layout.n_parity, received + layout.n_payload);

    int word[RS28_SIZE] = {0};
    for (int i = 0; i < n_sent; i++) {
        word[top - i] = received[i];
    }
    int decoded[RS28_SIZE] = {0};
    if (rs28_codec().decode_with_erasures(word, decoded, positions, n_positions) != 0
        || Rs28Codec::changes_never_sent(decoded, RS28_SIZE - layout.pad)) {
        return -1;
    }

    uint8_t corrected[RS28_SIZE] = {0};
    for (int i = 0; i < n_sent; i++) {
        corrected[i] = (uint8_t)decoded[top - i];
    }
    hexbits_to_bits(corrected, layout.n_payload, payload);
    return count_changed(received, corrected, n_sent);
}

int
rs28_decode_list(const Rs28Layout& layout, int* payload, const int* parity, const int* erasures, int n_erasures,
                 int first) {
    int positions[RS28_ROOTS] = {0};
    const int n = rs28_word_erasures(layout, erasures, n_erasures, first, positions);
    return rs28_decode(layout, payload, parity, positions, n);
}

int
rs28_decode_fixed(const Rs28Layout& layout, int* payload, const int* parity) {
    int positions[RS28_ROOTS] = {0};
    const int n = rs28_punctured_erasures(layout, positions);
    return rs28_decode(layout, payload, parity, positions, n);
}

void
rs28_encode(const Rs28Layout& layout, const int* payload, int* parity) {
    uint8_t symbols[RS28_LOAD] = {0};
    bits_to_hexbits(payload, layout.n_payload, symbols);
    int word[RS28_SIZE] = {0};
    for (int i = 0; i < layout.n_payload; i++) {
        word[RS28_SIZE - 1 - layout.pad - i] = symbols[i];
    }
    rs28_codec().encode(word);
    uint8_t parity_hb[RS28_ROOTS] = {0};
    for (int i = 0; i < layout.n_parity; i++) {
        parity_hb[i] = (uint8_t)word[RS28_ROOTS - 1 - i];
    }
    hexbits_to_bits(parity_hb, layout.n_parity, parity);
}

} // namespace

/**
 * Reed-Solomon correction of an ESS section: RS(44,16,29), RS(63,35) shortened by 19 with every parity symbol sent.
 *
 * @param payload   96-bit payload array (ESS_B, symbols 0..15).
 * @param parity    168-bit parity array (ESS_A, symbols 16..43).
 * @param erasures  Erasure positions in ESS symbols (0..43); out-of-range and repeated ones are ignored, and the first
 *                  28 left are used.
 * @param n_erasures Number of erasures.
 * @return Number of symbols corrected (erasures that held the right value not counted), or < 0 on failure.
 */
int
ez_rs28_ess(int payload[96], int parity[168], const int* erasures, int n_erasures) {
    return rs28_decode_list(kEssLayout, payload, parity, erasures, n_erasures, 0);
}

/**
 * Reed-Solomon correction of a FACCH section: RS(63,35) shortened by 9 (0..8) and punctured by 9 (54..62).
 *
 * @param payload   156-bit payload array (RS symbols 9..34).
 * @param parity    114-bit sent parity array (RS symbols 35..53).
 * @param erasures  Erasure positions in full RS(63,35) coordinates; shortened ones (0..8) are ignored.
 * @param n_erasures Number of erasures.
 * @return Number of sent symbols corrected, or < 0 on failure.
 */
int
ez_rs28_facch(int payload[156], int parity[114], const int* erasures, int n_erasures) {
    return rs28_decode_list(kFacchLayout, payload, parity, erasures, n_erasures, kFacchLayout.pad);
}

/**
 * Reed-Solomon correction of a SACCH section: RS(63,35) shortened by 5 (0..4) and punctured by 6 (57..62).
 *
 * @param payload   180-bit payload array (RS symbols 5..34).
 * @param parity    132-bit sent parity array (RS symbols 35..56).
 * @param erasures  Erasure positions in full RS(63,35) coordinates; shortened ones (0..4) are ignored.
 * @param n_erasures Number of erasures.
 * @return Number of sent symbols corrected, or < 0 on failure.
 */
int
ez_rs28_sacch(int payload[180], int parity[132], const int* erasures, int n_erasures) {
    return rs28_decode_list(kSacchLayout, payload, parity, erasures, n_erasures, kSacchLayout.pad);
}

int
ez_rs28_facch_fixed(int payload[156], int parity[114]) {
    return rs28_decode_fixed(kFacchLayout, payload, parity);
}

int
ez_rs28_sacch_fixed(int payload[180], int parity[132]) {
    return rs28_decode_fixed(kSacchLayout, payload, parity);
}

void
ez_rs28_facch_encode(const int payload[156], int parity[114]) {
    rs28_encode(kFacchLayout, payload, parity);
}

void
ez_rs28_sacch_encode(const int payload[180], int parity[132]) {
    rs28_encode(kSacchLayout, payload, parity);
}

namespace {

enum {
    P2_SUPERFRAME_BITS = 4320, /* the scrambling sequence restarts every superframe */
    P2_TIMESLOT_BITS = 360,
    P2_SEQUENCE_START = 20, /* a timeslot's burst bit 0 takes sequence bit 20 + 360 * T */
    P2_CODE_BITS = 44,
};

/* Where a burst carries its codeword bits, in order (payload, then sent parity): runs of consecutive burst bits around
   the DUID and, for FACCH, the gap at 138..179. The layouts p25p2_frame.c gathers FACCH and SACCH by. */
struct BitRun {
    int first;
    int count;
};

const BitRun kFacchRuns[] = {{2, 72}, {76, 62}, {180, 22}, {202, 42}, {246, 72}};
const BitRun kSacchRuns[] = {{2, 72}, {76, 108}, {184, 60}, {246, 72}};

/*
 * The superframe sequence as masks over the code: sequence bit j is the parity of (code & masks[j]). The scrambler
 * (p25p2_generate_scramble_bits()) is a Fibonacci LFSR, x^44 + x^34 + x^20 + x^15 + x^9 + x^4 + 1, loaded with the code
 * and read from its bit 43; each register bit is tracked as the code bits it XORs.
 */
void
seed_sequence_masks(uint64_t* masks) {
    uint64_t reg[P2_CODE_BITS];
    for (int i = 0; i < P2_CODE_BITS; i++) {
        reg[i] = 1ULL << i;
    }
    for (int j = 0; j < P2_SUPERFRAME_BITS; j++) {
        masks[j] = reg[43];
        const uint64_t feedback = reg[33] ^ reg[19] ^ reg[14] ^ reg[8] ^ reg[3] ^ reg[43];
        for (int i = P2_CODE_BITS - 1; i > 0; i--) {
            reg[i] = reg[i - 1];
        }
        reg[0] = feedback;
    }
}

void
seed_set_bit(uint64_t* row, int bit) {
    row[bit / 64] |= 1ULL << (bit % 64);
}

int
seed_get_bit(const uint64_t* row, int bit) {
    return (int)((row[bit / 64] >> (bit % 64)) & 1ULL);
}

/* The check rows of one code: parity bit i of a codeword is the XOR of the payload bits whose unit payload encodes to a
   parity with bit i set, so that XOR plus parity bit i is 0. */
void
seed_check_rows(ez_p25p2_seed_tables* tables, int kind, const Rs28Layout& layout) {
    const int n_payload = layout.n_payload * 6;
    const int n_parity = layout.n_parity * 6;
    int parity[RS28_ROOTS * 6] = {0};
    for (int j = 0; j < n_payload; j++) {
        int unit[RS28_LOAD * 6] = {0};
        unit[j] = 1;
        rs28_encode(layout, unit, parity);
        for (int i = 0; i < n_parity; i++) {
            if (parity[i] != 0) {
                seed_set_bit(tables->check[kind][i], j);
            }
        }
    }
    for (int i = 0; i < n_parity; i++) {
        seed_set_bit(tables->check[kind][i], n_payload + i);
    }
}

void
seed_burst_bits(ez_p25p2_seed_tables* tables, int kind, const BitRun* runs, size_t n_runs) {
    int k = 0;
    for (size_t r = 0; r < n_runs; r++) {
        for (int i = 0; i < runs[r].count; i++) {
            tables->burst_bit[kind][k++] = (uint16_t)(runs[r].first + i);
        }
    }
}

/* The seed rows of one code: what each check row XORs of the scrambling bits, at every superframe slot. */
void
seed_code_rows(ez_p25p2_seed_tables* tables, int kind, const uint64_t* masks) {
    const int n_bits = tables->payload_bits[kind] + tables->checks[kind];
    for (int t = 0; t < EZ_P25P2_SEED_SLOTS; t++) {
        const int start = P2_SEQUENCE_START + (P2_TIMESLOT_BITS * t);
        for (int i = 0; i < tables->checks[kind]; i++) {
            uint64_t row = 0;
            for (int k = 0; k < n_bits; k++) {
                if (seed_get_bit(tables->check[kind][i], k) != 0) {
                    row ^= masks[(start + tables->burst_bit[kind][k]) % P2_SUPERFRAME_BITS];
                }
            }
            tables->seed[kind][t][i] = row;
        }
    }
}

void
seed_tables_kind(ez_p25p2_seed_tables* tables, int kind, const Rs28Layout& layout, const BitRun* runs, size_t n_runs,
                 const uint64_t* masks) {
    tables->payload_bits[kind] = layout.n_payload * 6;
    tables->checks[kind] = layout.n_parity * 6;
    seed_burst_bits(tables, kind, runs, n_runs);
    seed_check_rows(tables, kind, layout);
    seed_code_rows(tables, kind, masks);
}

} // namespace

const ez_p25p2_seed_tables*
ez_p25p2_seed_tables_get(void) {
    static const ez_p25p2_seed_tables* tables = []() noexcept -> const ez_p25p2_seed_tables* {
        try {
            ez_p25p2_seed_tables* built = new ez_p25p2_seed_tables();
            seed_sequence_masks(built->sequence);
            seed_tables_kind(built, EZ_P25P2_SEED_FACCH, kFacchLayout, kFacchRuns,
                             sizeof(kFacchRuns) / sizeof(kFacchRuns[0]), built->sequence);
            seed_tables_kind(built, EZ_P25P2_SEED_SACCH, kSacchLayout, kSacchRuns,
                             sizeof(kSacchRuns) / sizeof(kSacchRuns[0]), built->sequence);
            return built;
        } catch (...) {
            return nullptr;
        }
    }();
    return tables;
}

/* One-time initialized ISCH lookup table (P25 (40,9,16) codewords, <dsd-neo/fec/p25p2_isch.h>) */
static inline const std::unordered_map<uint64_t, int>&
isch_table() {
    static const std::unordered_map<uint64_t, int> m = []() {
        std::unordered_map<uint64_t, int> built;
        for (int i = 0; i < DSD_P25P2_I_ISCH_CODEWORDS; i++) {
            built.emplace(dsd_p25p2_i_isch_codewords[i], i);
        }
        built.emplace(DSD_P25P2_S_ISCH, -2); // S-ISCH
        return built;
    }();
    return m;
}

//I-ISCH Lookup, borrowed from OP25 (now w/ error correction)
int
isch_lookup(uint64_t isch) {
    const auto& m = isch_table();
    auto it = m.find(isch);
    if (it != m.end()) {
        return it->second; // exact match
    }
    // No exact match: find smallest Hamming distance, correct up to 7 bits
    int decoded = -2;
    int popmin = 40;
    for (const auto& kv : m) {
        int popct = dsd_popcount64(isch ^ kv.first);
        if ((popct <= 7) && (popct < popmin)) {
            decoded = kv.second;
            popmin = popct;
        }
    }
    return decoded;
}

static int
isch_weighted_mismatch_cost(uint64_t received, uint64_t candidate, const uint8_t reliab40[40]) {
    int cost = 0;
    uint64_t diff = received ^ candidate;
    for (int i = 0; i < 40; i++) {
        uint64_t mask = 1ULL << (39 - i);
        if ((diff & mask) != 0) {
            cost += (int)reliab40[i];
        }
    }
    return cost;
}

int
isch_lookup_soft(uint64_t isch, const uint8_t reliab40[40]) {
    const auto& m = isch_table();
    auto it = m.find(isch);
    if (it != m.end()) {
        return it->second; // exact hard matches remain authoritative
    }
    if (reliab40 == 0) {
        return isch_lookup(isch);
    }

    int decoded = -2;
    int best_cost = INT_MAX;
    int best_popct = 40;
    for (const auto& kv : m) {
        int popct = dsd_popcount64(isch ^ kv.first);
        if (popct > 7) {
            continue;
        }
        int cost = isch_weighted_mismatch_cost(isch, kv.first, reliab40);
        if (cost < best_cost || (cost == best_cost && popct < best_popct)
            || (cost == best_cost && popct == best_popct && kv.second < decoded)) {
            decoded = kv.second;
            best_cost = cost;
            best_popct = popct;
        }
    }
    return decoded;
}
