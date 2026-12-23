// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static int
expect_int(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: expected %d, got %d\n", label, want, got);
        return 1;
    }
    return 0;
}

static int
expect_ambe_rows(const char* label, char got[4][24], const char* const want[4]) {
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 24; col++) {
            int expected = want[row][col] - '0';
            int actual = got[row][col] & 1;
            if (actual != expected) {
                DSD_FPRINTF(stderr, "%s: row %d col %d expected %d, got %d\n", label, row, col, expected, actual);
                return 1;
            }
        }
    }
    return 0;
}

static int
expect_char_frame(const char* label, const char got[49], const char want[49]) {
    for (int i = 0; i < 49; i++) {
        int actual = ((unsigned char)got[i]) & 1U;
        int expected = ((unsigned char)want[i]) & 1U;
        if (actual != expected) {
            DSD_FPRINTF(stderr, "%s: bit %d expected %d, got %d\n", label, i, expected, actual);
            return 1;
        }
    }
    return 0;
}

static int
expect_frame_string(const char* label, const char got[49], const char* want) {
    for (int i = 0; i < 49; i++) {
        int actual = ((unsigned char)got[i]) & 1U;
        int expected = want[i] - '0';
        if (actual != expected) {
            DSD_FPRINTF(stderr, "%s: bit %d expected %d, got %d\n", label, i, expected, actual);
            return 1;
        }
    }
    return 0;
}

static void
fill_default_silence(char frame[49]) {
    static const uint64_t k_ambe_default_silence = 0xF801A99F8CE080ULL;
    for (int i = 0; i < 49; i++) {
        frame[i] = (char)((k_ambe_default_silence >> (55 - i)) & 1U);
    }
}

static void
fill_zero_tail(char frame[49]) {
    for (int i = 0; i < 24; i++) {
        frame[i] = (char)((i + 1) & 1U);
    }
    for (int i = 24; i < 44; i++) {
        frame[i] = 0;
    }
    for (int i = 44; i < 49; i++) {
        frame[i] = (char)(i & 1U);
    }
}

static void
load_voice_frame(char frame[49]) {
    for (int i = 0; i < 49; i++) {
        frame[i] = (char)((i * 7 + 1) & 1);
    }
}

static void
load_tyt16_fixture(char frame[4][24]) {
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 24; col++) {
            frame[row][col] = (char)(((row * 7) + (col * 3) + 1) & 1);
        }
    }
}

static int
test_tyt16_codeword_keystream_vectors(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    state.tyt_bp_key = 0xBEEFU;
    state.H = 0x1234567890ULL; /* a Hytera key beside it is no part of it */

    char first_frame[4][24];
    load_tyt16_fixture(first_frame);
    tyt16_ambe2_codeword_keystream(&state, first_frame, 0);
    static const char* const expect_first[4] = {"010101110011001100110011", "101110111010101010101011",
                                                "010101110110101010101010", "101010101010100101010101"};

    char later_frame[4][24];
    load_tyt16_fixture(later_frame);
    tyt16_ambe2_codeword_keystream(&state, later_frame, 1);
    static const char* const expect_later[4] = {"010101001100110011001100", "111011101110101010101011",
                                                "010111011100101010101010", "101010101010100101010101"};

    int rc = 0;
    rc |= expect_ambe_rows("tyt16 first frame", first_frame, expect_first);
    rc |= expect_ambe_rows("tyt16 later frame", later_frame, expect_later);
    return rc;
}

static int
test_tyt_ap_128_apply_vector(void) {
    static const char expect[] = "1001100011110001111101001011001100111110001000101";
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    tyt_ap_pc4_keystream_creation(&state, "736B9A9C5645288B 243AD5CB8701EF8A", 0);

    char frame[49];
    load_voice_frame(frame);

    int rc = 0;
    rc |= expect_int("tyt ap 128 flag", state.tyt_ap, 1);
    rc |= expect_int("tyt ap 128 apply", tyt_ap_pc4_apply_frame49(&state, frame), 1);
    rc |= expect_frame_string("tyt ap 128 vector", frame, expect);
    return rc;
}

static int
test_tyt_ap_256_apply_vector(void) {
    static const char expect[] = "1011101011000001010000101111011100101110010000001";
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    tyt_ap_pc4_keystream_creation(&state, "0123456789ABCDEF FEDCBA9876543210 1111222233334444 5555666677778888", 0);

    char frame[49];
    load_voice_frame(frame);

    int rc = 0;
    rc |= expect_int("tyt ap 256 flag", state.tyt_ap, 1);
    rc |= expect_int("tyt ap 256 apply", tyt_ap_pc4_apply_frame49(&state, frame), 1);
    rc |= expect_frame_string("tyt ap 256 vector", frame, expect);
    return rc;
}

static int
test_tyt_ap_256_trailing_zero_chunks_apply_vector(void) {
    static const char expect[] = "1011101110001000011000010101111001110001111001101";
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    tyt_ap_pc4_keystream_creation(&state, "0123456789ABCDEF FEDCBA9876543210 0000000000000000 0000000000000000", 0);

    char frame[49];
    load_voice_frame(frame);

    int rc = 0;
    rc |= expect_int("tyt ap 256 zero chunks flag", state.tyt_ap, 1);
    rc |= expect_int("tyt ap 256 zero chunks apply", tyt_ap_pc4_apply_frame49(&state, frame), 1);
    rc |= expect_frame_string("tyt ap 256 zero chunks vector", frame, expect);
    return rc;
}

static int
test_tyt_ap_rejects_malformed_keys(void) {
    int rc = 0;

    static dsd_state bad_char_state;
    DSD_MEMSET(&bad_char_state, 0, sizeof(bad_char_state));
    bad_char_state.tyt_ap = 1;
    char bad_char_input[] = "736B9A9C5645288B 243AD5CB8701EF8Z";
    tyt_ap_pc4_keystream_creation(&bad_char_state, bad_char_input, 0);
    rc |= expect_int("tyt ap bad hex disables flag", bad_char_state.tyt_ap, 0);

    static dsd_state bad_length_state;
    DSD_MEMSET(&bad_length_state, 0, sizeof(bad_length_state));
    bad_length_state.tyt_ap = 1;
    char bad_length_input[] = "736B9A9C5645288B";
    tyt_ap_pc4_keystream_creation(&bad_length_state, bad_length_input, 0);
    rc |= expect_int("tyt ap bad length disables flag", bad_length_state.tyt_ap, 0);

    return rc;
}

static int
test_tyt_ep_aes_vector(void) {
    static const char expect[] = "1011001001101010000010100100011111101111000001100";
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    tyt_ep_aes_keystream_creation(&state, "736B9A9C5645288B 243AD5CB8701EF8A", 0);

    char frame[49];
    load_voice_frame(frame);

    int rc = 0;
    rc |= expect_int("tyt ep flag", state.tyt_ep, 1);
    rc |= expect_int("tyt ep apply", tyt_ep_aes_apply_frame49(&state, frame), 1);
    rc |= expect_frame_string("tyt ep aes vector", frame, expect);
    return rc;
}

static int
test_tyt_ap_apply_skips_silence_and_zero_tail(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    state.tyt_ap = 1;

    int rc = 0;
    char inactive[49];
    for (int i = 0; i < 49; i++) {
        inactive[i] = (char)((i + 1) & 1U);
    }
    char inactive_original[49];
    DSD_MEMCPY(inactive_original, inactive, sizeof(inactive_original));
    static dsd_state inactive_state;
    DSD_MEMSET(&inactive_state, 0, sizeof(inactive_state));
    rc |= expect_int("tyt ap null state", tyt_ap_pc4_apply_frame49(NULL, inactive), 0);
    rc |= expect_int("tyt ap null frame", tyt_ap_pc4_apply_frame49(&state, NULL), 0);
    rc |= expect_int("tyt ap inactive state", tyt_ap_pc4_apply_frame49(&inactive_state, inactive), 0);
    rc |= expect_char_frame("tyt ap inactive frame", inactive, inactive_original);

    char silence[49];
    fill_default_silence(silence);
    char original_silence[49];
    DSD_MEMCPY(original_silence, silence, sizeof(original_silence));
    rc |= expect_int("tyt ap skip silence applied", tyt_ap_pc4_apply_frame49(&state, silence), 0);
    rc |= expect_char_frame("tyt ap skip silence frame", silence, original_silence);

    char zero_tail[49];
    fill_zero_tail(zero_tail);
    char original_zero_tail[49];
    DSD_MEMCPY(original_zero_tail, zero_tail, sizeof(original_zero_tail));
    rc |= expect_int("tyt ap skip zero-tail applied", tyt_ap_pc4_apply_frame49(&state, zero_tail), 0);
    rc |= expect_char_frame("tyt ap skip zero-tail frame", zero_tail, original_zero_tail);
    return rc;
}

static int
test_tyt_ep_apply_skips_silence_and_zero_tail(void) {
    static const char active_expect[] = "1011001001101010000010100100011111101111000001100";
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    tyt_ep_aes_keystream_creation(&state, "736B9A9C5645288B 243AD5CB8701EF8A", 0);

    int rc = 0;
    char inactive[49];
    for (int i = 0; i < 49; i++) {
        inactive[i] = (char)((i + 1) & 1U);
    }
    char inactive_original[49];
    DSD_MEMCPY(inactive_original, inactive, sizeof(inactive_original));
    static dsd_state inactive_state;
    DSD_MEMSET(&inactive_state, 0, sizeof(inactive_state));
    rc |= expect_int("tyt ep null state", tyt_ep_aes_apply_frame49(NULL, inactive), 0);
    rc |= expect_int("tyt ep null frame", tyt_ep_aes_apply_frame49(&state, NULL), 0);
    rc |= expect_int("tyt ep inactive state", tyt_ep_aes_apply_frame49(&inactive_state, inactive), 0);
    rc |= expect_char_frame("tyt ep inactive frame", inactive, inactive_original);

    char silence[49];
    fill_default_silence(silence);
    char original_silence[49];
    DSD_MEMCPY(original_silence, silence, sizeof(original_silence));
    rc |= expect_int("tyt ep skip silence applied", tyt_ep_aes_apply_frame49(&state, silence), 0);
    rc |= expect_char_frame("tyt ep skip silence frame", silence, original_silence);

    char zero_tail[49];
    fill_zero_tail(zero_tail);
    char original_zero_tail[49];
    DSD_MEMCPY(original_zero_tail, zero_tail, sizeof(original_zero_tail));
    rc |= expect_int("tyt ep skip zero-tail applied", tyt_ep_aes_apply_frame49(&state, zero_tail), 0);
    rc |= expect_char_frame("tyt ep skip zero-tail frame", zero_tail, original_zero_tail);

    char active[49];
    load_voice_frame(active);
    rc |= expect_int("tyt ep active applied", tyt_ep_aes_apply_frame49(&state, active), 1);
    rc |= expect_frame_string("tyt ep active frame", active, active_expect);
    return rc;
}

/* The working EP key of test_tyt_ep_aes_vector() and its frame vector. */
static const char k_ap256_text[] = "0123456789ABCDEF FEDCBA9876543210 1111222233334444 5555666677778888";
static const char k_ep_key[] = "736B9A9C5645288B 243AD5CB8701EF8A";
static const char k_ep_vector[] = "1011001001101010000010100100011111101111000001100";
static const char k_ap128_vector[] = "1001100011110001111101001011001100111110001000101";

/* A zeroed decoder state on the heap, which the test frees; NULL, reported, when it cannot be allocated. */
static dsd_state*
new_state(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (state == NULL) {
        DSD_FPRINTF(stderr, "FAIL: state allocation\n");
    }
    return state;
}

/* The EP frame output of @p state for the test voice frame, in @p out; returns what the apply returned. */
static int
ep_frame_of(const dsd_state* state, char out[49]) {
    load_voice_frame(out);
    return tyt_ep_aes_apply_frame49(state, out);
}

/* -5 takes exactly 32 hex digits in any run layout, digits 1-16 the first word and 17-32 the second: every layout of
   the working key loads the working key (#1037). */
static int
test_tyt_ep_run_layouts_load_all_32_digits(void) {
    static char long_lead[1200];
    DSD_MEMSET(long_lead, ' ', sizeof long_lead);
    DSD_MEMCPY(long_lead + sizeof long_lead - sizeof k_ep_key, k_ep_key, sizeof k_ep_key);
    const char* layouts[] = {
        "736B9A9C5645288B243AD5CB8701EF8A",        "736B9A9C 5645288B 243AD5CB 8701EF8A",
        "736B9 A9C5645288B243AD5CB8701EF8A",       "0x736B9A9C5645288B 0x243AD5CB8701EF8A",
        " \t736b9a9c5645288b 243ad5cb8701ef8a \n", long_lead, /* past the 1023 bytes a copy once kept */
    };
    dsd_state* state = new_state();
    if (state == NULL) {
        return 1;
    }
    int rc = 0;
    for (size_t i = 0; i < sizeof layouts / sizeof layouts[0]; i++) {
        DSD_MEMSET(state, 0, sizeof(*state));
        tyt_ep_aes_keystream_creation(state, layouts[i], 0);
        char frame[49];
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "tyt ep layout %zu flag", i);
        rc |= expect_int(label, state->tyt_ep, 1);
        DSD_SNPRINTF(label, sizeof label, "tyt ep layout %zu vector", i);
        rc |= expect_int(label, ep_frame_of(state, frame), 1);
        rc |= expect_frame_string(label, frame, k_ep_vector);
    }
    free(state);
    return rc;
}

/* 31 zeros then 1, in one run, is the second word's 1, as in two runs. */
static int
test_tyt_ep_31_zeros_and_one(void) {
    dsd_state* one_run = new_state();
    dsd_state* two_runs = new_state();
    if (one_run == NULL || two_runs == NULL) {
        free(one_run);
        free(two_runs);
        return 1;
    }
    tyt_ep_aes_keystream_creation(one_run, "00000000000000000000000000000001", 0);
    char one_frame[49];
    int rc = expect_int("tyt ep 31 zeros + 1 applied", ep_frame_of(one_run, one_frame), 1);
    tyt_ep_aes_keystream_creation(two_runs, "0000000000000000 0000000000000001", 0);
    char two_frame[49];
    rc |= expect_int("tyt ep two runs applied", ep_frame_of(two_runs, two_frame), 1);
    rc |= expect_char_frame("tyt ep 31 zeros + 1 is the second word's 1", one_frame, two_frame);

    /* 17 digits then 15: digit 17 starts the second word. */
    tyt_ep_aes_keystream_creation(one_run, "FFFFFFFFFFFFFFFFF 000000000000000", 0);
    rc |= expect_int("tyt ep 17 + 15 applied", ep_frame_of(one_run, one_frame), 1);
    tyt_ep_aes_keystream_creation(two_runs, "FFFFFFFFFFFFFFFF F000000000000000", 0);
    rc |= expect_int("tyt ep 16 + 16 applied", ep_frame_of(two_runs, two_frame), 1);
    rc |= expect_char_frame("tyt ep 17 + 15 is 16 + 16", one_frame, two_frame);
    free(one_run);
    free(two_runs);
    return rc;
}

/* What is not 32 hex digits loads nothing: the legacy loader turns EP off and the earlier keystream stays unused. */
static int
test_tyt_ep_refuses_other_text(void) {
    static const char* const bad[] = {
        "zz",
        "",
        "   ",
        "736B9A9C5645288B",
        "736B9A9C5645288B243AD5CB8701EF8",
        "736B9A9C5645288B243AD5CB8701EF8A0",
        "-1 -1",
        "+736B9A9C5645288B 243AD5CB8701EF8A",
        "0x",
        "736B9A9C5645288B 243AD5CB8701EF8A extra",
        "736B9A9C5645288B-243AD5CB8701EF8A",
        "736B9A9C5645288B 243AD5CB8701EF8A 736B9A9C5645288B 243AD5CB8701EF8A",
    };
    dsd_state* state = new_state();
    if (state == NULL) {
        return 1;
    }
    int rc = 0;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        DSD_MEMSET(state, 0, sizeof(*state));
        tyt_ep_aes_keystream_creation(state, k_ep_key, 0);
        tyt_ep_aes_keystream_creation(state, bad[i], 0);
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "tyt ep refuses value %zu", i);
        rc |= expect_int(label, state->tyt_ep, 0);
        /* The earlier keystream is untouched: armed again by hand, it still gives the working vector. */
        state->tyt_ep = 1;
        char frame[49];
        DSD_SNPRINTF(label, sizeof label, "tyt ep keystream kept after value %zu", i);
        rc |= expect_int(label, ep_frame_of(state, frame), 1);
        rc |= expect_frame_string(label, frame, k_ep_vector);
    }
    free(state);
    return rc;
}

/* The frame vector of the all-zero EP key: the bits of the test voice frame after ep_frame_of() on a state loaded
   with that key, printed once from this file's own helpers with the loader as it stands and copied here. It differs
   from k_ep_vector and from the unencrypted frame, so a load that left the earlier keystream in place fails it. */
static const char k_ep_zero_vector[] = "1000001111110011000101000011101110110110010010110";

/* An all-zero EP key is a key like any other: loaded over a different key, it replaces that key's keystream. */
static int
test_tyt_ep_all_zero_key_loads(void) {
    dsd_state* state = new_state();
    if (state == NULL) {
        return 1;
    }
    tyt_ep_aes_keystream_creation(state, k_ep_key, 0);
    char frame[49];
    int rc = expect_int("tyt ep seed applied", ep_frame_of(state, frame), 1);
    rc |= expect_frame_string("tyt ep seed vector", frame, k_ep_vector);

    tyt_ep_aes_keystream_creation(state, "00000000000000000000000000000000", 0);
    rc |= expect_int("tyt ep all-zero flag", state->tyt_ep, 1);
    rc |= expect_int("tyt ep all-zero applied", ep_frame_of(state, frame), 1);
    rc |= expect_frame_string("tyt ep all-zero vector", frame, k_ep_zero_vector);
    free(state);
    return rc;
}

/* A TYT AP frame does not touch the EP keystream: EP, then an AP key and an AP frame, then EP gives its vector. */
static int
test_tyt_ep_survives_pc4_frame(void) {
    dsd_state* state = new_state();
    if (state == NULL) {
        return 1;
    }
    tyt_ep_aes_keystream_creation(state, k_ep_key, 0);
    char frame[49];
    int rc = expect_int("ep before pc4 applied", ep_frame_of(state, frame), 1);
    rc |= expect_frame_string("ep before pc4 vector", frame, k_ep_vector);

    tyt_ap_pc4_keystream_creation(state, k_ep_key, 0);
    char ap_frame[49];
    load_voice_frame(ap_frame);
    rc |= expect_int("pc4 frame applied", tyt_ap_pc4_apply_frame49(state, ap_frame), 1);
    rc |= expect_frame_string("pc4 frame vector", ap_frame, k_ap128_vector);

    rc |= expect_int("ep after pc4 applied", ep_frame_of(state, frame), 1);
    rc |= expect_frame_string("ep after pc4 vector", frame, k_ep_vector);
    free(state);
    return rc;
}

/* The checked EP loader: OK and the key, or INVALID with the flag and the keystream as they were. */
static int
test_tyt_ep_checked_loader(void) {
    dsd_state* state = new_state();
    if (state == NULL) {
        return 1;
    }
    int rc = expect_int("ep checked null state", tyt_ep_aes_key_load_checked(NULL, k_ep_key, 0), DSD_KEY_LOAD_INVALID);
    rc |= expect_int("ep checked null input", tyt_ep_aes_key_load_checked(state, NULL, 0), DSD_KEY_LOAD_INVALID);
    rc |= expect_int("ep checked null input flag", state->tyt_ep, 0);
    rc |= expect_int("ep checked valid", tyt_ep_aes_key_load_checked(state, k_ep_key, 0), DSD_KEY_LOAD_OK);
    rc |= expect_int("ep checked valid flag", state->tyt_ep, 1);

    static const char* const bad[] = {"zz", "736B9A9C5645288B", "-1 -1",
                                      "736B9A9C5645288B 243AD5CB8701EF8A 736B9A9C5645288B 243AD5CB8701EF8A"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "ep checked refuses value %zu", i);
        rc |= expect_int(label, tyt_ep_aes_key_load_checked(state, bad[i], 0), DSD_KEY_LOAD_INVALID);
        DSD_SNPRINTF(label, sizeof label, "ep checked keeps the key after value %zu", i);
        rc |= expect_int(label, state->tyt_ep, 1);
        char frame[49];
        rc |= expect_int(label, ep_frame_of(state, frame), 1);
        rc |= expect_frame_string(label, frame, k_ep_vector);
    }
    free(state);
    return rc;
}

/* The checked PC4 loader: every parser refusal (a bad length included) is INVALID and changes nothing, here or in
   the process-wide schedule another state decrypts with. */
static int
test_tyt_ap_checked_loader(void) {
    dsd_state* keyed = new_state();
    dsd_state* other = new_state();
    if (keyed == NULL || other == NULL) {
        free(keyed);
        free(other);
        return 1;
    }
    int rc = expect_int("ap checked null state", tyt_ap_pc4_key_load_checked(NULL, k_ep_key, 0), DSD_KEY_LOAD_INVALID);
    rc |= expect_int("ap checked null input", tyt_ap_pc4_key_load_checked(keyed, NULL, 0), DSD_KEY_LOAD_INVALID);
    rc |= expect_int("ap checked 128", tyt_ap_pc4_key_load_checked(keyed, k_ep_key, 0), DSD_KEY_LOAD_OK);
    rc |= expect_int("ap checked 128 flag", keyed->tyt_ap, 1);

    static const char* const bad[] = {
        "736B9A9C5645288B 243AD5CB8701EF8Z",                                  /* not hex */
        "736B9A9C5645288B",                                                   /* 16 digits */
        "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF01", /* 66 digits */
        "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF",                   /* 48 digits */
        "",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char label[64];
        other->tyt_ap = 1;
        DSD_SNPRINTF(label, sizeof label, "ap checked refuses value %zu", i);
        rc |= expect_int(label, tyt_ap_pc4_key_load_checked(other, bad[i], 0), DSD_KEY_LOAD_INVALID);
        DSD_SNPRINTF(label, sizeof label, "ap checked leaves the flag after value %zu", i);
        rc |= expect_int(label, other->tyt_ap, 1);
        tyt_ap_pc4_keystream_creation(other, bad[i], 0);
        DSD_SNPRINTF(label, sizeof label, "ap legacy clears its own flag after value %zu", i);
        rc |= expect_int(label, other->tyt_ap, 0);
        char frame[49];
        load_voice_frame(frame);
        DSD_SNPRINTF(label, sizeof label, "ap schedule kept after value %zu", i);
        rc |= expect_int(label, tyt_ap_pc4_apply_frame49(keyed, frame), 1);
        rc |= expect_frame_string(label, frame, k_ap128_vector);
    }

    static const char expect256[] = "1011101011000001010000101111011100101110010000001";
    rc |= expect_int("ap checked 256", tyt_ap_pc4_key_load_checked(keyed, k_ap256_text, 0), DSD_KEY_LOAD_OK);
    char frame[49];
    load_voice_frame(frame);
    rc |= expect_int("ap checked 256 applied", tyt_ap_pc4_apply_frame49(keyed, frame), 1);
    rc |= expect_frame_string("ap checked 256 vector", frame, expect256);
    free(keyed);
    free(other);
    return rc;
}

/* A refusal prints nothing from the checked loader and one value-free line from the legacy one. */
static int
test_tyt_refusal_output(void) {
    dsd_state* state = new_state();
    if (state == NULL) {
        return 1;
    }
    int rc = 0;
    char err[512];
    dsd_test_capture_stderr cap;
    rc |= expect_int("capture checked", dsd_test_capture_stderr_begin(&cap, "tyt_checked_refusal"), 0);
    (void)tyt_ep_aes_key_load_checked(state, "7A7A7A zz", 0);
    (void)tyt_ap_pc4_key_load_checked(state, "7A7A7A zz", 0);
    (void)dsd_test_capture_stderr_end(&cap);
    rc |= expect_int("read checked", dsd_test_capture_stderr_read(&cap, err, sizeof err), 0);
    rc |= expect_int("checked refusals print nothing", err[0] == '\0', 1);

    rc |= expect_int("capture legacy", dsd_test_capture_stderr_begin(&cap, "tyt_legacy_refusal"), 0);
    tyt_ep_aes_keystream_creation(state, "7A7A7A zz", 0);
    (void)dsd_test_capture_stderr_end(&cap);
    rc |= expect_int("read legacy", dsd_test_capture_stderr_read(&cap, err, sizeof err), 0);
    static const char kWant[] =
        "DMR TYT EP (AES-128) key parse failed: must be 32 hex digits (spaces and 0x allowed)\n";
    if (strcmp(err, kWant) != 0) {
        DSD_FPRINTF(stderr, "tyt ep legacy refusal: got \"%s\"\n", err);
        rc |= 1;
    }
    free(state);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_tyt16_codeword_keystream_vectors();
    rc |= test_tyt_ap_128_apply_vector();
    rc |= test_tyt_ap_256_apply_vector();
    rc |= test_tyt_ap_256_trailing_zero_chunks_apply_vector();
    rc |= test_tyt_ap_rejects_malformed_keys();
    rc |= test_tyt_ep_aes_vector();
    rc |= test_tyt_ap_apply_skips_silence_and_zero_tail();
    rc |= test_tyt_ep_apply_skips_silence_and_zero_tail();
    rc |= test_tyt_ep_run_layouts_load_all_32_digits();
    rc |= test_tyt_ep_31_zeros_and_one();
    rc |= test_tyt_ep_refuses_other_text();
    rc |= test_tyt_ep_all_zero_key_loads();
    rc |= test_tyt_ep_survives_pc4_frame();
    rc |= test_tyt_ep_checked_loader();
    rc |= test_tyt_ap_checked_loader();
    rc |= test_tyt_refusal_output();
    return rc;
}
