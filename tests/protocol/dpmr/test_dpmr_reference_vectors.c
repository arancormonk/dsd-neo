// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Conformance of the dPMR CCH pipeline against external reference vectors.
 *
 * Every stage here was inherited from the dsd-fme fork and had only ever been checked
 * against itself: the CRC-7 test pinned values the implementation produced, and the
 * voice-bridge test stubs Hamming_12_8_decode() so its CRC assertion holds on any
 * polynomial. Nothing would have failed had the taps, bit order, interleave direction
 * or parity matrix been wrong -- which mattered, because the CCH CRC-7 passes on no
 * superframe of the committed dpmr I/Q fixture (#407).
 *
 * The vectors in fixtures/dpmr_reference_vectors.h come from an independent model of
 * the ETSI TS 102 658 encode direction, cross-derived from DSDcc. This test decodes
 * them with the real FEC linked in, first stage by stage so a failure names the stage,
 * then end to end through processdPMRvoice() itself.
 */

#include <assert.h>
#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/protocol/dpmr/dpmr.h>
#include <dsd-neo/protocol/dpmr/dpmr_data.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../test_support/scan_activity_capture.h"
#include "dpmr_internal.h"
#include "dpmr_reference_vectors.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

/* Trunk scan activity reports (issue #890), recorded. */
DSD_TEST_SCAN_ACTIVITY_DEFINE_HOOK()

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

/* One decoder for every case, on the heap (AGENTS.md: dsd_state and dsd_opts are heap-allocated; one dsd_state is about
   2 MiB): each case clears it before use, so none sees another's. */
static dsd_opts* g_opts;
static dsd_state* g_state;

/* Clear the decoder for a case. The call store build's real call store keeps its state in a state extension, which a
   clear alone would leak: it is freed first. */
static void
reset_state(dsd_state* state) {
#ifdef DPMR_TEST_REAL_CALL_STORE
    dsd_state_ext_free_all(state);
#endif
    DSD_MEMSET(state, 0, sizeof(*state));
}

/* The dibit stream processdPMRvoice() reads, and how far into it we are. A frame body is
   copied in rather than pointed at: callers build one on their own stack, and nothing at
   file scope may hold an address that outlives them. */
static uint8_t g_dibits[sizeof(DPMR_REF_FRAMES[0].body_dibits)];
static size_t g_dibit_count;
static size_t g_dibit_pos;
static size_t g_mbe_calls;

int
get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state, int* out_analog_signal) {
    (void)opts;
    (void)state;
    if (out_analog_signal != NULL) {
        *out_analog_signal = 0;
    }
    if (g_dibit_pos >= g_dibit_count) {
        return 0;
    }
    return (int)g_dibits[g_dibit_pos++];
}

/* Nonzero: each dibit of the body carries its own two confidences (body_confidence()); else both bits weigh 255. */
static int g_soft_pattern;
static size_t g_soft_reads;

/* The confidence of bit @p low (0 the high bit, 1 the low bit) of body dibit @p pos: within any 36 dibits running
   every bit its own value. */
static uint8_t
body_confidence(size_t pos, int low) {
    return (uint8_t)(1U + ((pos % 127U) * 2U) + (unsigned)low);
}

int
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    const size_t pos = g_dibit_pos;
    const int dibit = get_dibit_and_analog_signal(opts, state, NULL);
    g_soft_reads++;
    if (out_soft != NULL) {
        const int high_mag = g_soft_pattern ? body_confidence(pos, 0) : 255;
        const int low_mag = g_soft_pattern ? body_confidence(pos, 1) : 255;
        out_soft->llr[0] = (int16_t)((dibit & 2) ? high_mag : -high_mag);
        out_soft->llr[1] = (int16_t)((dibit & 1) ? low_mag : -low_mag);
        out_soft->reliability = (uint8_t)(high_mag < low_mag ? high_mag : low_mag);
    }
    return dibit;
}

/* The frames the vocoder took, by entry point: hard (bits alone) or soft (each bit with its confidence), the soft ones
   kept whole in the order they came. */
static size_t g_hard_mbe_calls;
static size_t g_soft_mbe_calls;
static dsd_vocoder_soft_bit g_soft_frames[8][4][24];

void
processMbeFrame(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, char imbe_fr[8][23], char ambe_fr[4][24],
                char imbe7100_fr[7][24]) {
    assert(protocol == DSD_VOICE_PROTOCOL_DPMR);
    (void)opts;
    (void)state;
    (void)imbe_fr;
    (void)ambe_fr;
    (void)imbe7100_fr;
    g_hard_mbe_calls++;
    g_mbe_calls++;
}

void
processMbeFrameSoft(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, dsd_vocoder_soft_bit imbe_fr[8][23],
                    dsd_vocoder_soft_bit ambe_fr[4][24], dsd_vocoder_soft_bit imbe7100_fr[7][24]) {
    assert(protocol == DSD_VOICE_PROTOCOL_DPMR);
    assert(imbe_fr == NULL && imbe7100_fr == NULL && ambe_fr != NULL);
    (void)opts;
    (void)state;
    if (g_soft_mbe_calls < 8U) {
        DSD_MEMCPY(g_soft_frames[g_soft_mbe_calls], ambe_fr, sizeof(g_soft_frames[0]));
    }
    g_soft_mbe_calls++;
    g_mbe_calls++;
}

/* These cases load no key and read no Scramble register. */
void
dsd_mbe_nxdn_scramble_skip_voice_frame(dsd_state* state) {
    (void)state;
}

/* The capture close a colour code change makes (dpmr_end_call_on_colour_change()): counted, nothing to close. */
static int g_capture_closes;

void
dsd_mbe_out_close_protocol(dsd_opts* opts, dsd_state* state, int slot_mask, int synctype) {
    (void)opts;
    (void)state;
    (void)slot_mask;
    (void)synctype;
    g_capture_closes++;
}

#ifndef DPMR_TEST_REAL_CALL_STORE /* the call store build links the real receive context (core/receive.c) */
#include <dsd-neo/core/receive.h>

/* As core/receive.c does: the owner generic output paths judge while dPMR plays through NXDN's decoder. */
dsd_receive_context
dsd_receive_context_begin(dsd_state* state, int protocol) {
    const dsd_receive_context saved = {state->receive_context_protocol, state->receive_context_active};
    state->receive_context_protocol = protocol;
    state->receive_context_active = 1;
    return saved;
}

void
dsd_receive_context_end(dsd_state* state, dsd_receive_context saved) {
    state->receive_context_protocol = saved.protocol;
    state->receive_context_active = saved.active;
}
#endif

void
playSynthesizedVoiceMS(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

static int g_failures;

static void
expect_int(const char* tag, long got, long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %ld want %ld\n", tag, got, want);
        g_failures++;
    }
}

static void
expect_bits(const char* tag, const uint8_t* got, const uint8_t* want, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if ((got[i] & 1U) != (want[i] & 1U)) {
            DSD_FPRINTF(stderr, "%s[%zu]: got %u want %u\n", tag, i, (unsigned)got[i], (unsigned)want[i]);
            g_failures++;
            return;
        }
    }
}

static int
is_lower_hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

static void
expect_commit_id(const char* tag, const char* value) {
    const size_t length = strlen(value);
    if (length != 40U) {
        DSD_FPRINTF(stderr, "%s: commit id is %zu characters, want 40\n", tag, length);
        g_failures++;
        return;
    }
    for (size_t i = 0U; i < length; i++) {
        if (!is_lower_hex_digit(value[i])) {
            DSD_FPRINTF(stderr, "%s: commit id character %zu is not lower-case hex\n", tag, i);
            g_failures++;
            return;
        }
    }
}

/* The fixture's provenance, and the one thing it assumes about the tree it is testing. */
static void
test_reference_vector_metadata(void) {
    /* The vectors are only ground truth if they say which DSDcc they were cross-derived
       from; a regeneration that lost or truncated that is not a fixture we can trust. */
    expect_commit_id("dsdcc-commit", DPMR_REF_DSDCC_COMMIT);

    /* Every frame below is decoded as if FS2 had just been matched, so the sync the fixture
       generated against has to be the sync dsd_frame_sync.c matches on. */
    expect_int("fs2-sync-length", (long)strlen(DPMR_FRAME_SYNC_2), 12);
    for (uint32_t i = 0; i < 12U; i++) {
        char tag[64];
        DSD_SNPRINTF(tag, sizeof(tag), "fs2-dibit-%u", i);
        expect_int(tag, (long)(DPMR_FRAME_SYNC_2[i] - '0'), (long)DPMR_REF_FS2_DIBITS[i]);
    }
}

/* Descramble the reference keystream out of a buffer, or back into one. */
static void
apply_keystream(const uint8_t* in, uint8_t* out, size_t count) {
    for (size_t i = 0; i < count; i++) {
        out[i] = (uint8_t)((in[i] ^ DPMR_REF_SCRAMBLER_KEYSTREAM[i]) & 1U);
    }
}

static void
test_scrambler_matches_the_reference_keystream(void) {
    uint8_t zeros[72];
    uint8_t masked[72];
    DSD_MEMSET(zeros, 0, sizeof(zeros));
    DSD_MEMSET(masked, 0, sizeof(masked));

    uint32_t lfsr = DPMR_REF_SCRAMBLER_SEED;
    dpmr_scrambled_pmr_bits(&lfsr, zeros, masked, 72U);

    expect_bits("scrambler-keystream", masked, DPMR_REF_SCRAMBLER_KEYSTREAM, 72U);
    expect_int("scrambler-final-state", (long)lfsr, (long)DPMR_REF_SCRAMBLER_FINAL_STATE);

    /* Masking twice with the same seed is the identity: the scrambler is its own inverse. */
    uint8_t restored[72];
    lfsr = DPMR_REF_SCRAMBLER_SEED;
    dpmr_scrambled_pmr_bits(&lfsr, masked, restored, 72U);
    expect_bits("scrambler-round-trip", restored, zeros, 72U);
}

static void
test_deinterleave_matches_the_reference_permutation(void) {
    uint8_t input[72];
    uint8_t output[72];
    for (uint32_t i = 0; i < 72U; i++) {
        input[i] = (uint8_t)(i & 1U);
        output[i] = 0U;
    }

    /* Index identity: bit i of the deinterleaved buffer is bit DPMR_REF_INTERLEAVE_INDEX[i]
       of the on-air buffer. Checked over a basis so a permutation error cannot cancel out. */
    for (uint32_t bit = 0; bit < 72U; bit++) {
        DSD_MEMSET(input, 0, sizeof(input));
        input[bit] = 1U;
        dpmr_deinterleave_6x12(input, output);
        for (uint32_t i = 0; i < 72U; i++) {
            const uint8_t want = (DPMR_REF_INTERLEAVE_INDEX[i] == bit) ? 1U : 0U;
            if (output[i] != want) {
                DSD_FPRINTF(stderr, "deinterleave-basis[%u][%u]: got %u want %u\n", bit, i, (unsigned)output[i],
                            (unsigned)want);
                g_failures++;
                return;
            }
        }
    }
}

static void
test_hamming_decodes_the_reference_codewords(void) {
    for (int v = 0; v < DPMR_REF_HAMMING_VECTOR_COUNT; v++) {
        const dpmr_ref_hamming_vector* vector = &DPMR_REF_HAMMING_VECTORS[v];
        uint8_t rx[12];
        uint8_t decoded[8];
        char tag[64];

        /* A clean codeword decodes to its data, untouched. */
        DSD_MEMCPY(rx, vector->codeword, sizeof(rx));
        DSD_MEMSET(decoded, 0xFF, sizeof(decoded));
        DSD_SNPRINTF(tag, sizeof(tag), "hamming-clean-%d", v);
        expect_int(tag, Hamming_12_8_decode(rx, decoded, 1) ? 1 : 0, 1);
        DSD_SNPRINTF(tag, sizeof(tag), "hamming-clean-data-%d", v);
        expect_bits(tag, decoded, vector->data, sizeof(decoded));

        /* And a single bit error in any position is corrected back to it. */
        for (uint32_t position = 0; position < 12U; position++) {
            DSD_MEMCPY(rx, vector->codeword, sizeof(rx));
            rx[position] ^= 1U;
            DSD_MEMSET(decoded, 0xFF, sizeof(decoded));
            DSD_SNPRINTF(tag, sizeof(tag), "hamming-correct-%d-%u", v, position);
            expect_int(tag, Hamming_12_8_decode(rx, decoded, 1) ? 1 : 0, 1);
            DSD_SNPRINTF(tag, sizeof(tag), "hamming-correct-data-%d-%u", v, position);
            expect_bits(tag, decoded, vector->data, sizeof(decoded));
        }
    }

    /* Sweep every syndrome the decoder can see. Flipping parity bit k of a valid codeword
       sets syndrome bit k, so the four parity positions reach all 16 syndromes directly.
       Exactly 13 must be accepted -- the zero syndrome plus the 12 placeable single-bit
       errors -- and the remaining three refused. That 13/16 is the arithmetic behind #407:
       a random block passes about 81% of the time, so the Hamming flags carry no weight on
       their own, and it is the CRC below that has to do the work.

       A mixed-data codeword is the base so that where the decoder places the error is
       observable: correcting a position below 8 shows up as a flipped data bit, and that is
       what pins the reference syndrome-to-position table down. */
    const dpmr_ref_hamming_vector* base = &DPMR_REF_HAMMING_VECTORS[4];
    int accepted = 0;
    for (uint32_t syndrome = 0; syndrome < 16U; syndrome++) {
        uint8_t rx[12];
        uint8_t decoded[8];
        DSD_MEMCPY(rx, base->codeword, sizeof(rx));
        for (uint32_t bit = 0; bit < 4U; bit++) {
            if ((syndrome >> (3U - bit)) & 1U) {
                rx[8U + bit] ^= 1U;
            }
        }
        DSD_MEMSET(decoded, 0xFF, sizeof(decoded));
        const bool correctable = Hamming_12_8_decode(rx, decoded, 1);

        /* The position the reference says this syndrome names, or -1 for none. */
        int position = -1;
        for (uint32_t p = 0; p < 12U; p++) {
            if (DPMR_REF_HAMMING_SYNDROME_BY_POSITION[p] == syndrome) {
                position = (int)p;
            }
        }
        int want_uncorrectable = 0;
        for (int u = 0; u < 3; u++) {
            if (DPMR_REF_HAMMING_UNCORRECTABLE_SYNDROMES[u] == syndrome) {
                want_uncorrectable = 1;
            }
        }
        char tag[64];
        /* The two reference tables have to agree: every syndrome but zero either names a
           position or is one of the three the code cannot place. */
        DSD_SNPRINTF(tag, sizeof(tag), "hamming-syndrome-placeable-%u", syndrome);
        expect_int(tag, position >= 0 ? 1 : 0, (syndrome != 0U && !want_uncorrectable) ? 1 : 0);

        DSD_SNPRINTF(tag, sizeof(tag), "hamming-syndrome-%u", syndrome);
        expect_int(tag, correctable ? 1 : 0, want_uncorrectable ? 0 : 1);
        if (correctable) {
            accepted++;
        }

        /* And where it placed it: the named data bit flips and nothing else moves --
           including on the syndromes it refuses, which must not corrupt the data either. */
        uint8_t want_data[8];
        DSD_MEMCPY(want_data, base->data, sizeof(want_data));
        if (position >= 0 && position < 8) {
            want_data[position] ^= 1U;
        }
        DSD_SNPRINTF(tag, sizeof(tag), "hamming-syndrome-corrects-%u", syndrome);
        expect_bits(tag, decoded, want_data, sizeof(want_data));
    }
    expect_int("hamming-accepted-syndromes", accepted, 13);
}

static void
test_crc7_matches_the_reference_vectors(void) {
    for (int v = 0; v < DPMR_REF_CRC_VECTOR_COUNT; v++) {
        const dpmr_ref_crc_vector* vector = &DPMR_REF_CRC_VECTORS[v];
        char tag[64];
        DSD_SNPRINTF(tag, sizeof(tag), "crc7-vector-%d", v);
        expect_int(tag, dpmr_crc7(vector->payload, 41U), vector->crc);

        /* The defining property: the remainder over message||crc is zero. Nothing in the
           tree checked this before, so a wrong seed or a missing final inversion could not
           have been told from a right one. */
        uint8_t augmented[48];
        DSD_MEMCPY(augmented, vector->payload, sizeof(vector->payload));
        for (uint32_t bit = 0; bit < 7U; bit++) {
            augmented[41U + bit] = (uint8_t)((vector->crc >> (6U - bit)) & 1U);
        }
        DSD_SNPRINTF(tag, sizeof(tag), "crc7-append-property-%d", v);
        expect_int(tag, dpmr_crc7(augmented, 48U), 0);

        /* And the bit order the decoder reads the transmitted CRC back in. */
        DSD_SNPRINTF(tag, sizeof(tag), "crc7-extract-%d", v);
        expect_int(tag, dpmr_extract_cch_crc(augmented), vector->crc);
    }
}

/* Decode one CCH half the way dpmr_decode_cch_frames() does, using only the reference
   keystream and the real FEC, so a stage failure is attributable before the loopback. */
static void
decode_cch_half(const uint8_t on_air[72], uint8_t decoded48[48], bool hamming_ok[6]) {
    uint8_t descrambled[72];
    uint8_t deinterleaved[72];
    apply_keystream(on_air, descrambled, 72U);
    dpmr_deinterleave_6x12(descrambled, deinterleaved);
    for (uint32_t block = 0; block < 6U; block++) {
        hamming_ok[block] = Hamming_12_8_decode(&deinterleaved[(size_t)block * 12U], &decoded48[(size_t)block * 8U], 1);
    }
}

static void
test_cch_stages_decode_the_reference_frames(void) {
    for (int f = 0; f < DPMR_REF_FRAME_COUNT; f++) {
        const dpmr_ref_frame* frame = &DPMR_REF_FRAMES[f];
        /* Frame body layout, in dibits: CCH #0 at 0 (36), the first TCH group (144), the
           channel code at 180 (12), CCH #1 at 192 (36), the second TCH group (144). */
        static const size_t k_half_offset[2] = {0U, 192U};

        for (int half = 0; half < 2; half++) {
            uint8_t on_air[72];
            for (uint32_t i = 0; i < 36U; i++) {
                const uint8_t dibit = frame->body_dibits[k_half_offset[half] + i];
                on_air[(size_t)i * 2U] = (uint8_t)((dibit >> 1) & 1U);
                on_air[((size_t)i * 2U) + 1U] = (uint8_t)(dibit & 1U);
            }

            uint8_t decoded48[48];
            bool hamming_ok[6];
            DSD_MEMSET(decoded48, 0, sizeof(decoded48));
            decode_cch_half(on_air, decoded48, hamming_ok);

            char tag[96];
            for (uint32_t block = 0; block < 6U; block++) {
                DSD_SNPRINTF(tag, sizeof(tag), "%s-half%d-hamming-block%u", frame->name, half, block);
                expect_int(tag, hamming_ok[block] ? 1 : 0, 1);
            }
            DSD_SNPRINTF(tag, sizeof(tag), "%s-half%d-decoded-bits", frame->name, half);
            expect_bits(tag, decoded48, frame->cch_decoded[half], 48U);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-half%d-crc-extract", frame->name, half);
            expect_int(tag, dpmr_extract_cch_crc(decoded48), frame->crc[half]);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-half%d-crc-compute", frame->name, half);
            expect_int(tag, dpmr_crc7(decoded48, 41U), frame->crc[half]);
        }
    }
}

/* Run a full frame body through the real decoder. */
static void
run_frame(dsd_opts* opts, dsd_state* state, const uint8_t* body, size_t count) {
    if (count > sizeof(g_dibits)) {
        DSD_FPRINTF(stderr, "run-frame: %zu dibits does not fit one %zu-dibit frame body\n", count, sizeof(g_dibits));
        g_failures++;
        return;
    }
    DSD_MEMCPY(g_dibits, body, count);
    g_dibit_count = count;
    g_dibit_pos = 0;
    g_mbe_calls = 0;
    g_hard_mbe_calls = 0;
    g_soft_mbe_calls = 0;
    g_soft_reads = 0;
    DSD_MEMSET(g_soft_frames, 0, sizeof(g_soft_frames));
    processdPMRvoice(opts, state);
}

/* Where AMBE frame @p frame (0..7) begins in a frame body: CCH 36, TCH 144, CC 12, CCH 36, TCH 144 (TS 102 658 Figure
   4.8). */
static size_t
voice_frame_start(int frame) {
    return frame < 4 ? 36U + (36U * (size_t)frame) : 228U + (36U * (size_t)(frame - 4));
}

/* Issue #1123: each of the eight AMBE frames of a reference frame reaches the vocoder soft, every bit in its
   interleave cell (TIA-102.BABA-1 Annex H, the order the hard reader used) with its own dibit's confidence for that
   bit, the unreached cells bit 0 at confidence 0; no frame goes hard, and only the 288 voice dibits are read soft. */
static void
test_reference_frames_reach_the_vocoder_soft(void) {
    dsd_opts* opts = g_opts;
    dsd_state* state = g_state;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(state);
    state->synctype = DSD_SYNC_DPMR_FS2_POS;
    g_soft_pattern = 1;

    const dpmr_ref_frame* frame = &DPMR_REF_FRAMES[0];
    run_frame(opts, state, frame->body_dibits, sizeof(frame->body_dibits));
    g_soft_pattern = 0;

    expect_int("soft-ref-hard-frames", (long)g_hard_mbe_calls, 0);
    expect_int("soft-ref-soft-frames", (long)g_soft_mbe_calls, 8);
    expect_int("soft-ref-soft-reads", (long)g_soft_reads, 288);
    for (int f = 0; f < 8 && (size_t)f < g_soft_mbe_calls; f++) {
        dsd_vocoder_soft_bit want[4][24];
        DSD_MEMSET(want, 0, sizeof(want));
        for (int i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
            const size_t pos = voice_frame_start(f) + (size_t)i;
            const int dibit = frame->body_dibits[pos];
            const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
            want[map->high_row][map->high_col].bit = (uint8_t)((dibit >> 1) & 1);
            want[map->high_row][map->high_col].reliability = body_confidence(pos, 0);
            want[map->low_row][map->low_col].bit = (uint8_t)(dibit & 1);
            want[map->low_row][map->low_col].reliability = body_confidence(pos, 1);
            expect_int("soft-ref-raw-high", state->dPMRVoiceFS2Frame.RawVoiceBit[f][(size_t)i * 2], (dibit >> 1) & 1);
            expect_int("soft-ref-raw-low", state->dPMRVoiceFS2Frame.RawVoiceBit[f][((size_t)i * 2) + 1], dibit & 1);
        }
        for (int row = 0; row < 4; row++) {
            for (int col = 0; col < 24; col++) {
                char tag[64];
                DSD_SNPRINTF(tag, sizeof(tag), "soft-ref-frame-%d-cell-%d-%d-bit", f, row, col);
                expect_int(tag, g_soft_frames[f][row][col].bit, want[row][col].bit);
                DSD_SNPRINTF(tag, sizeof(tag), "soft-ref-frame-%d-cell-%d-%d-confidence", f, row, col);
                expect_int(tag, g_soft_frames[f][row][col].reliability, want[row][col].reliability);
            }
        }
    }
}

static void
test_reference_frames_decode_through_process_dpmr_voice(void) {
    dsd_opts* opts = g_opts;
    dsd_state* state = g_state;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(state);
    state->synctype = DSD_SYNC_DPMR_FS2_POS;

    for (int f = 0; f < DPMR_REF_FRAME_COUNT; f++) {
        const dpmr_ref_frame* frame = &DPMR_REF_FRAMES[f];
        char tag[96];

        run_frame(opts, state, frame->body_dibits, sizeof(frame->body_dibits));

        DSD_SNPRINTF(tag, sizeof(tag), "%s-dibits-consumed", frame->name);
        expect_int(tag, (long)g_dibit_pos, 372);

        for (uint32_t i = 0; i < NB_OF_DPMR_VOICE_FRAME_TO_DECODE; i++) {
            /* The check this whole issue turns on. */
            DSD_SNPRINTF(tag, sizeof(tag), "%s-crc-ok-%u", frame->name, i);
            expect_int(tag, (long)state->dPMRVoiceFS2Frame.CCHDataCrcOk[i], 1);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-hamming-ok-%u", frame->name, i);
            expect_int(tag, (long)state->dPMRVoiceFS2Frame.CCHDataHammingOk[i], 1);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-crc-value-%u", frame->name, i);
            expect_int(tag, (long)state->dPMRVoiceFS2Frame.CCHDataCRC[i], frame->crc[i]);
            /* The whole 48-bit block, so the fields nothing else asserts are covered too. */
            DSD_SNPRINTF(tag, sizeof(tag), "%s-cch-bits-%u", frame->name, i);
            expect_bits(tag, state->dPMRVoiceFS2Frame.CCHData[i], frame->cch_decoded[i], 48U);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-frame-number-%u", frame->name, i);
            expect_int(tag, (long)state->dPMRVoiceFS2Frame.FrameNumbering[i], frame->frame_number[i]);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-comm-mode-%u", frame->name, i);
            expect_int(tag, (long)state->dPMRVoiceFS2Frame.CommunicationMode[i], frame->communication_mode[i]);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-version-%u", frame->name, i);
            expect_int(tag, (long)state->dPMRVoiceFS2Frame.Version[i], frame->version[i]);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-comms-format-%u", frame->name, i);
            expect_int(tag, (long)state->dPMRVoiceFS2Frame.CommsFormat[i], frame->comms_format[i]);
        }

        DSD_SNPRINTF(tag, sizeof(tag), "%s-colour-code", frame->name);
        expect_int(tag, (int)state->dPMRVoiceFS2Frame.ColorCode[0], DPMR_REF_COLOUR_CODE);
        DSD_SNPRINTF(tag, sizeof(tag), "%s-voice-frames", frame->name);
        expect_int(tag, (long)g_mbe_calls, 8);
    }

    /* Frame numbers 0/1 published the called party, 2/3 the calling party. */
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof(call));
    expect_int("call-present", dsd_call_state_get(state, 0U, &call) > 0, 1);
    expect_int("called-id", strcmp(call.target_text, DPMR_REF_FRAMES[0].id_string), 0);
    expect_int("calling-id", strcmp(call.source_text, DPMR_REF_FRAMES[1].id_string), 0);
}

static void
test_a_corrected_bit_error_still_passes_and_two_do_not(void) {
    dsd_opts* opts = g_opts;
    dsd_state* state = g_state;
    uint8_t body[372];

    /* One flipped on-air bit inside the first CCH half: Hamming places it, CRC still passes. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(state);
    state->synctype = DSD_SYNC_DPMR_FS2_POS;
    DSD_MEMCPY(body, DPMR_REF_FRAMES[0].body_dibits, sizeof(body));
    body[3] ^= 1U; /* low bit of dibit 3, i.e. on-air bit 7 of CCH half 0 */
    run_frame(opts, state, body, sizeof(body));
    expect_int("one-error-crc-ok", (long)state->dPMRVoiceFS2Frame.CCHDataCrcOk[0], 1);
    expect_int("one-error-hamming-ok", (long)state->dPMRVoiceFS2Frame.CCHDataHammingOk[0], 1);
    expect_bits("one-error-cch-bits", state->dPMRVoiceFS2Frame.CCHData[0], DPMR_REF_FRAMES[0].cch_decoded[0], 48U);

    /* The interleave sends the bits of one Hamming block six apart on air, so two flips
       six on-air bits apart land in the same codeword and defeat it -- which is the point
       of interleaving, and why the CRC is what stands behind it. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(state);
    state->synctype = DSD_SYNC_DPMR_FS2_POS;
    DSD_MEMCPY(body, DPMR_REF_FRAMES[0].body_dibits, sizeof(body));
    body[0] ^= 2U; /* on-air bit 0 -> block 0 */
    body[3] ^= 2U; /* on-air bit 6 -> block 0 */
    run_frame(opts, state, body, sizeof(body));
    expect_int("two-errors-crc-fails", (long)state->dPMRVoiceFS2Frame.CCHDataCrcOk[0], 0);
    /* The second half was untouched and must be unaffected. */
    expect_int("two-errors-other-half-ok", (long)state->dPMRVoiceFS2Frame.CCHDataCrcOk[1], 1);
}

/* Issue #890: a frame whose two CCH halves passed their CRC-7 as a bound pair reports the call to trunk scan's policy
   table with its service and scrambling from the checked Communications Mode and Version and no party (dPMR has no
   group bit every call carries), but names no station: a call no checked header opened is anonymous. A frame with a
   failed half reports nothing. A checked Communications_Start header reports both stations by their raw 24-bit air
   interface IDs; another message type reports nothing. */
static void
test_checked_frames_and_headers_report_to_trunk_scan(void) {
    dsd_opts* opts = g_opts;
    dsd_state* state = g_state;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(state);
    state->synctype = DSD_SYNC_DPMR_FS2_POS;
    for (int f = 0; f < 2; f++) {
        dsd_test_scan_activity_reset();
        run_frame(opts, state, DPMR_REF_FRAMES[f].body_dibits, sizeof(DPMR_REF_FRAMES[f].body_dibits));
        const dsd_trunk_scan_activity_identity* id = &g_test_scan_activity.last;
        expect_int(f == 0 ? "called pair reports" : "calling pair reports", g_test_scan_activity.count, 1);
        expect_int("a dPMR report", DSD_SYNC_IS_DPMR(g_test_scan_activity.protocol), 1);
        expect_int("no header: no station known",
                   id->known & (DSD_SCAN_ACTIVITY_KNOWN_TARGET | DSD_SCAN_ACTIVITY_KNOWN_SOURCE), 0);
        expect_int("no party", id->known & DSD_SCAN_ACTIVITY_KNOWN_PARTY, 0);
        expect_int("service and scrambling known",
                   id->known & (DSD_SCAN_ACTIVITY_KNOWN_DATA | DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED),
                   DSD_SCAN_ACTIVITY_KNOWN_DATA | DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED);
        expect_int("voice", id->data_call, 0);
        expect_int("scrambling by the Version", id->encrypted, DPMR_REF_FRAMES[f].version[0] == 3U);
    }
    uint8_t body[372];
    DSD_MEMCPY(body, DPMR_REF_FRAMES[0].body_dibits, sizeof(body));
    body[0] ^= 2U;
    body[3] ^= 2U;
    dsd_test_scan_activity_reset();
    run_frame(opts, state, body, sizeof(body));
    expect_int("a failed half reports nothing", g_test_scan_activity.count, 0);

    dpmr_header header;
    DSD_MEMSET(&header, 0, sizeof(header));
    header.message_type = DPMR_MT_COMMUNICATIONS_START;
    header.called_id = 0x123456U;
    header.calling_id = 0x654321U;
    header.mode = 2U; /* data */
    header.version = 3U;
    header.color_code = -1;
    dsd_test_scan_activity_reset();
    dpmr_process_header(opts, state, &header, 0);
    expect_int("a Communications_Start header reports", g_test_scan_activity.count, 1);
    expect_int("both stations",
               g_test_scan_activity.last.target == 0x123456U && g_test_scan_activity.last.source == 0x654321U
                   && (g_test_scan_activity.last.known & DSD_SCAN_ACTIVITY_KNOWN_TARGET)
                   && (g_test_scan_activity.last.known & DSD_SCAN_ACTIVITY_KNOWN_SOURCE),
               1);
    expect_int("a data call", g_test_scan_activity.last.data_call, 1);
    expect_int("scrambled", g_test_scan_activity.last.encrypted, 1);
    header.message_type = DPMR_MT_ACK;
    dsd_test_scan_activity_reset();
    dpmr_process_header(opts, state, &header, 0);
    expect_int("another message type reports nothing", g_test_scan_activity.count, 0);
    header.message_type = DPMR_MT_COMMUNICATIONS_START;
    header.mode = 6U; /* reserved: no call */
    dpmr_process_header(opts, state, &header, 0);
    expect_int("a reserved mode reports nothing", g_test_scan_activity.count, 0);
}

/* The two stations a reference frame pair names: frame 0's called station, frame 1's calling one. */
static void
reference_frame_stations(uint32_t* called, uint32_t* calling) {
    dsd_opts* opts = g_opts;
    dsd_state* state = g_state;
    for (int f = 0; f < 2; f++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        reset_state(state);
        state->synctype = DSD_SYNC_DPMR_FS2_POS;
        run_frame(opts, state, DPMR_REF_FRAMES[f].body_dibits, sizeof(DPMR_REF_FRAMES[f].body_dibits));
        *(f == 0 ? called : calling) = state->dPMRVoiceFS2Frame.BoundIdValue & 0xFFFFFFU;
    }
}

/* What the last report said of each station: 1 known with @p want, 0 unknown. */
static void
expect_stations(const char* tag, int target_known, uint32_t target, int source_known, uint32_t source) {
    const dsd_trunk_scan_activity_identity* id = &g_test_scan_activity.last;
    char what[96];
    DSD_SNPRINTF(what, sizeof(what), "%s: target known", tag);
    expect_int(what, (id->known & DSD_SCAN_ACTIVITY_KNOWN_TARGET) != 0U, target_known);
    DSD_SNPRINTF(what, sizeof(what), "%s: source known", tag);
    expect_int(what, (id->known & DSD_SCAN_ACTIVITY_KNOWN_SOURCE) != 0U, source_known);
    if (target_known) {
        DSD_SNPRINTF(what, sizeof(what), "%s: target", tag);
        expect_int(what, (long)id->target, (long)target);
    }
    if (source_known) {
        DSD_SNPRINTF(what, sizeof(what), "%s: source", tag);
        expect_int(what, (long)id->source, (long)source);
    }
}

/* Issue #890: a dPMR call's stations, for its scan reports and the call the policy reads, come only from the checked
   Communications_Start header that opened it. Its 0/1 and 2/3 pairs confirm it and report it with both of the header's
   stations; a pair naming another station than the header begins another call, anonymous; so is a call a frame opens
   after the last one ended (a sync loss), and every call no header opened. A verified colour code change (a frame with
   a checked half on another code) ends the open call explicitly, with its stations, before the frame is judged. */
static void
test_stations_come_only_from_the_calls_header(void) {
    uint32_t called = 0U;
    uint32_t calling = 0U;
    reference_frame_stations(&called, &calling);
    dsd_opts* opts = g_opts;
    dsd_state* state = g_state;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(state);
    state->synctype = DSD_SYNC_DPMR_FS2_POS;
    dsd_call_snapshot call;

    dpmr_header header;
    DSD_MEMSET(&header, 0, sizeof(header));
    header.message_type = DPMR_MT_COMMUNICATIONS_START;
    header.called_id = called;
    header.calling_id = calling;
    header.mode = 0U;
    header.color_code = DPMR_REF_COLOUR_CODE;
    dsd_test_scan_activity_reset();
    dpmr_process_header(opts, state, &header, 0);
    expect_stations("header", 1, called, 1, calling);
    DSD_MEMSET(&call, 0, sizeof(call));
    expect_int("header call", dsd_call_state_get(state, 0U, &call) > 0, 1);
    expect_int("header call target id", (long)call.ota_target_id, (long)called);
    expect_int("header call source id", (long)call.ota_source_id, (long)calling);
    expect_int("header call keeps its dial strings", call.target_text[0] != '\0' && call.source_text[0] != '\0', 1);
    const uint64_t header_epoch = call.epoch;

    for (int f = 0; f < 2; f++) {
        dsd_test_scan_activity_reset();
        run_frame(opts, state, DPMR_REF_FRAMES[f].body_dibits, sizeof(DPMR_REF_FRAMES[f].body_dibits));
        expect_int("pair reports", g_test_scan_activity.count, 1);
        expect_stations(f == 0 ? "called pair after the header" : "calling pair after the header", 1, called, 1,
                        calling);
    }
    DSD_MEMSET(&call, 0, sizeof(call));
    (void)dsd_call_state_get(state, 0U, &call);
    expect_int("pairs go on with the header's call", call.epoch == header_epoch, 1);

    /* A header naming another called station: its called pair (the reference one) is another call, anonymous. */
    dpmr_scrambling_reset(state);
    header.called_id = called ^ 0x000202U;
    dpmr_process_header(opts, state, &header, 0);
    header.called_id = called;
    dsd_test_scan_activity_reset();
    run_frame(opts, state, DPMR_REF_FRAMES[0].body_dibits, sizeof(DPMR_REF_FRAMES[0].body_dibits));
    expect_stations("a pair naming another station", 0, 0U, 0, 0U);
    DSD_MEMSET(&call, 0, sizeof(call));
    (void)dsd_call_state_get(state, 0U, &call);
    expect_int("that pair's call has no ids", call.ota_target_id == 0U && call.ota_source_id == 0U, 1);

    /* The call ended (a sync loss closed it) and the next frame's pair opens another call: anonymous. */
    dpmr_scrambling_reset(state);
    dpmr_process_header(opts, state, &header, 0);
    (void)dsd_call_state_end_ex(state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS);
    dsd_test_scan_activity_reset();
    run_frame(opts, state, DPMR_REF_FRAMES[1].body_dibits, sizeof(DPMR_REF_FRAMES[1].body_dibits));
    expect_stations("the call after an ended one", 0, 0U, 0, 0U);

    /* A verified colour code change: a header on colour code 13, then the reference frames on 12, the caller the same.
       The header's call ends explicitly before the frame is judged; the frame's call is another, anonymous. */
    dpmr_confirm_reset(state);
    header.color_code = DPMR_REF_COLOUR_CODE + 1;
    dpmr_process_header(opts, state, &header, 0);
    DSD_MEMSET(&call, 0, sizeof(call));
    (void)dsd_call_state_get(state, 0U, &call);
    const uint64_t code13_epoch = call.epoch;
    g_capture_closes = 0;
    dsd_test_scan_activity_reset();
    run_frame(opts, state, DPMR_REF_FRAMES[1].body_dibits, sizeof(DPMR_REF_FRAMES[1].body_dibits));
    expect_stations("calling pair on another colour code", 0, 0U, 0, 0U);
    DSD_MEMSET(&call, 0, sizeof(call));
    expect_int("another colour code: a call", dsd_call_state_get(state, 0U, &call) > 0, 1);
    expect_int("another colour code: another call", call.epoch != code13_epoch, 1);
    expect_int("another colour code: no ids", call.ota_target_id == 0U && call.ota_source_id == 0U, 1);
    expect_int("another colour code: its own code", state->dpmr_color_code, DPMR_REF_COLOUR_CODE);
    expect_int("another colour code: the capture closed", g_capture_closes, 1);
}

#ifdef DPMR_TEST_REAL_CALL_STORE /* the stubs model no reacquisition */
#include <dsd-neo/core/events.h>

/* The event layer's hook (dsd_event_sync_slot()), which the call store build defines here: whether any sync while armed
   saw the slot's call carry a number, as the staged history row and the recording export would read it. */
static int g_sync_armed;
static int g_sync_saw_numbers;

void
dsd_event_sync_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    dsd_call_snapshot call;
    if (g_sync_armed && dsd_call_state_get(state, slot, &call) > 0
        && (call.ota_target_id != 0U || call.ota_source_id != 0U || call.policy_target_id != 0U)) {
        g_sync_saw_numbers = 1;
    }
}

enum { DPMR_TEST_DECODE_T0_MS = 1000000 };

/* Issue #890, on the production call store: after a sync loss ends a dPMR call, the call store reacquires it within
   its window. The ended call's numbers are no header of this reception: the same radio's next transmission whose
   header was missed would be judged by the old destination. The reopened epoch is seeded with its texts but no
   numbers, so no reader sees them, the event layer's sync for the reopening frame included; its pairs report
   anonymous; a header that goes on with it names them again. The decode clock is fixed, so the gap the reacquisition
   window judges is the test's own (80 ms, one frame), not the scheduler's. */
static void
test_reacquired_call_is_anonymous(void) {
    dsd_decode_clock_use_test((uint64_t)DPMR_TEST_DECODE_T0_MS * 1000000ULL);
    uint32_t called = 0U;
    uint32_t calling = 0U;
    reference_frame_stations(&called, &calling);
    dsd_opts* opts = g_opts;
    dsd_state* state = g_state;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(state);
    state->synctype = DSD_SYNC_DPMR_FS2_POS;
    dpmr_header header;
    DSD_MEMSET(&header, 0, sizeof(header));
    header.message_type = DPMR_MT_COMMUNICATIONS_START;
    header.called_id = called;
    header.calling_id = calling;
    header.mode = 0U;
    header.color_code = DPMR_REF_COLOUR_CODE;
    dpmr_process_header(opts, state, &header, 0);
    dsd_test_scan_activity_reset();
    run_frame(opts, state, DPMR_REF_FRAMES[0].body_dibits, sizeof(DPMR_REF_FRAMES[0].body_dibits));
    expect_stations("pair of the header's call", 1, called, 1, calling);
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof(call));
    (void)dsd_call_state_get(state, 0U, &call);
    const uint64_t header_epoch = call.epoch;

    (void)dsd_call_state_end_ex(state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS);
    dsd_decode_clock_test_set_ns(((uint64_t)DPMR_TEST_DECODE_T0_MS + 80U) * 1000000ULL);
    dsd_test_scan_activity_reset();
    g_sync_armed = 1;
    g_sync_saw_numbers = 0;
    run_frame(opts, state, DPMR_REF_FRAMES[1].body_dibits, sizeof(DPMR_REF_FRAMES[1].body_dibits));
    g_sync_armed = 0;
    expect_int("reacquired: no sync saw the ended call's numbers", g_sync_saw_numbers, 0);
    DSD_MEMSET(&call, 0, sizeof(call));
    expect_int("reacquired: a call", dsd_call_state_get(state, 0U, &call) > 0, 1);
    expect_int("reacquired: the store reopened the ended call",
               call.epoch != header_epoch && dsd_call_snapshot_transmission(&call) == header_epoch, 1);
    expect_int("reacquired: no numbers", call.ota_target_id == 0U && call.ota_source_id == 0U, 1);
    expect_int("reacquired: its texts kept", call.target_text[0] != '\0' && call.source_text[0] != '\0', 1);
    expect_stations("reacquired pair", 0, 0U, 0, 0U);

    /* A header that goes on with the reacquired call names its stations again. */
    dpmr_process_header(opts, state, &header, 1);
    DSD_MEMSET(&call, 0, sizeof(call));
    (void)dsd_call_state_get(state, 0U, &call);
    expect_int("header after the reacquisition: its numbers",
               call.ota_target_id == called && call.ota_source_id == calling, 1);
    dsd_test_scan_activity_reset();
    run_frame(opts, state, DPMR_REF_FRAMES[0].body_dibits, sizeof(DPMR_REF_FRAMES[0].body_dibits));
    expect_stations("pair after that header", 1, called, 1, calling);
    dsd_decode_clock_use_system();
}
#endif

int
main(void) {
    g_opts = (dsd_opts*)calloc(1U, sizeof(*g_opts));
    g_state = (dsd_state*)calloc(1U, sizeof(*g_state));
    if (g_opts == NULL || g_state == NULL) {
        free(g_state);
        free(g_opts);
        DSD_FPRINTF(stderr, "fixture allocation failed\n");
        return 1;
    }
    Hamming_12_8_init();

    test_reference_vector_metadata();
    test_scrambler_matches_the_reference_keystream();
    test_deinterleave_matches_the_reference_permutation();
    test_hamming_decodes_the_reference_codewords();
    test_crc7_matches_the_reference_vectors();
    test_cch_stages_decode_the_reference_frames();
    test_reference_frames_decode_through_process_dpmr_voice();
    test_reference_frames_reach_the_vocoder_soft();
    test_a_corrected_bit_error_still_passes_and_two_do_not();
    test_checked_frames_and_headers_report_to_trunk_scan();
    test_stations_come_only_from_the_calls_header();
#ifdef DPMR_TEST_REAL_CALL_STORE
    test_reacquired_call_is_anonymous();
#endif
    reset_state(g_state);
    free(g_state);
    free(g_opts);

    if (g_failures == 0) {
#ifdef DPMR_TEST_REAL_CALL_STORE
        printf("DPMR_CALL_STORE: OK\n");
#else
        printf("DPMR_REFERENCE_VECTORS: OK\n");
#endif
    }
    return g_failures == 0 ? 0 : 1;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
