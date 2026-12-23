// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/vendor_key_grammar.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

static int
expect_eq_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_eq_u8(const char* tag, unsigned got, unsigned want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got 0x%02X want 0x%02X\n", tag, got, want);
        return 1;
    }
    return 0;
}

static unsigned
bits_to_u8(const uint8_t* bits, int start) {
    unsigned v = 0U;
    for (int i = 0; i < 8; i++) {
        v = (v << 1) | (unsigned)(bits[start + i] & 1U);
    }
    return v;
}

static int
expect_eq_frame(const char* tag, const char got[49], const char want[49]) {
    for (int i = 0; i < 49; i++) {
        unsigned actual = ((unsigned char)got[i]) & 1U;
        unsigned expected = ((unsigned char)want[i]) & 1U;
        if (actual != expected) {
            DSD_FPRINTF(stderr, "%s: bit %d got %u want %u\n", tag, i, actual, expected);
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

/* Everything a Kenwood, Anytone or static (XOR) key can write. */
typedef struct {
    uint8_t bits[2][882];
    int counter[2];
    int ken_sc;
    int any_bp;
    int straight_ks;
    int straight_mod;
    int frame_mode;
    int frame_off;
    int frame_step;
} StaticKeyState;

static void
take_static(const dsd_state* st, StaticKeyState* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    DSD_MEMCPY(out->bits, st->static_ks_bits, sizeof out->bits);
    DSD_MEMCPY(out->counter, st->static_ks_counter, sizeof out->counter);
    out->ken_sc = st->ken_sc;
    out->any_bp = st->any_bp;
    out->straight_ks = st->straight_ks;
    out->straight_mod = st->straight_mod;
    out->frame_mode = st->straight_frame_mode;
    out->frame_off = st->straight_frame_off;
    out->frame_step = st->straight_frame_step;
}

static int
same_static(const StaticKeyState* a, const StaticKeyState* b) {
    return memcmp(a->bits, b->bits, sizeof a->bits) == 0 && memcmp(a->counter, b->counter, sizeof a->counter) == 0
           && a->ken_sc == b->ken_sc && a->any_bp == b->any_bp && a->straight_ks == b->straight_ks
           && a->straight_mod == b->straight_mod && a->frame_mode == b->frame_mode && a->frame_off == b->frame_off
           && a->frame_step == b->frame_step;
}

/* A keyed state: a distinctive pattern in every static keystream bit, both counters, every flag and field. */
static void
seed_keyed(dsd_state* st) {
    for (int slot = 0; slot < 2; slot++) {
        for (int i = 0; i < 882; i++) {
            st->static_ks_bits[slot][i] = (uint8_t)(((i * 3) + slot) % 5 == 0);
        }
    }
    st->static_ks_counter[0] = 11;
    st->static_ks_counter[1] = 22;
    st->ken_sc = 1;
    st->any_bp = 1;
    st->straight_ks = 1;
    st->straight_mod = 40;
    st->straight_frame_mode = 1;
    st->straight_frame_off = 3;
    st->straight_frame_step = 7;
}

/* -9 takes 0..32767 (the register holds 15 bits); -A 0..FFFF with any number of leading zeros (#1037). Through the
   legacy loaders: a refused value turns its key off, an accepted one on. */
static int
test_legacy_vendor_key_grammar(dsd_state* st) {
    static const struct {
        const char* value;
        int kenwood; /* 1: -9, 0: -A */
        int loads;
    } rows[] = {
        {"0", 1, 1},         {"32767", 1, 1},
        {" 32767 ", 1, 1},   {"000032767", 1, 1},
        {"32768", 1, 0},     {"4294967295", 1, 0},
        {"-1", 1, 0},        {"+1", 1, 0},
        {"1 2", 1, 0},       {"0x10", 1, 0},
        {"FFFF", 0, 1},      {"0000FFFF", 0, 1},
        {"00000FFFF", 0, 1}, {"000000000000FFFF", 0, 1},
        {" 0x12 ", 0, 1},    {"0x12345", 0, 0},
        {"12345", 0, 0},     {"FFFFFFFF", 0, 0},
        {"10000", 0, 0},     {"-1", 0, 0},
        {"+1", 0, 0},        {"0x", 0, 0},
        {"1 2", 0, 0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        char label[96];
        if (rows[i].kenwood) {
            st->ken_sc = 1 - rows[i].loads;
            ken_dmr_scrambler_keystream_creation(st, rows[i].value, 0);
            DSD_SNPRINTF(label, sizeof label, "kenwood \"%s\"", rows[i].value);
            rc |= expect_eq_int(label, st->ken_sc, rows[i].loads);
        } else {
            st->any_bp = 1 - rows[i].loads;
            anytone_bp_keystream_creation(st, rows[i].value, 0);
            DSD_SNPRINTF(label, sizeof label, "anytone \"%s\"", rows[i].value);
            rc |= expect_eq_int(label, st->any_bp, rows[i].loads);
        }
    }

    /* -9 0 is a key: an all-zero keystream. */
    DSD_MEMSET(st->static_ks_bits, 1, sizeof(st->static_ks_bits));
    ken_dmr_scrambler_keystream_creation(st, "0", 0);
    int ones = 0;
    for (int slot = 0; slot < 2; slot++) {
        for (int i = 0; i < 882; i++) {
            ones += st->static_ks_bits[slot][i];
        }
    }
    rc |= expect_eq_int("kenwood 0 is an all-zero keystream", ones, 0);
    return rc;
}

/* The checked Kenwood, Anytone and static loaders: a refusal on a keyed state changes nothing (no flag, bit beyond or
   within the write extent, counter or field). */
static int
test_checked_static_loaders(dsd_state* st) {
    StaticKeyState before;
    StaticKeyState after;
    int rc = 0;

    static const char* const bad_ken[] = {"32768", "zz", "", "-1"};
    static const char* const bad_any[] = {"0x12345", "zz", "", "+1"};
    static const char* const bad_xor[] = {"49", "0:AA", "8:F0:2x:3", "8:F0:1:2:3", ""};
    for (size_t i = 0; i < sizeof bad_ken / sizeof bad_ken[0]; i++) {
        seed_keyed(st);
        take_static(st, &before);
        rc |= expect_eq_int("kenwood checked refusal", ken_dmr_scrambler_key_load_checked(st, bad_ken[i], 0),
                            DSD_KEY_LOAD_INVALID);
        take_static(st, &after);
        rc |= expect_eq_int("kenwood checked refusal changes nothing", same_static(&before, &after), 1);
    }
    for (size_t i = 0; i < sizeof bad_any / sizeof bad_any[0]; i++) {
        seed_keyed(st);
        take_static(st, &before);
        rc |= expect_eq_int("anytone checked refusal", anytone_bp_key_load_checked(st, bad_any[i], 0),
                            DSD_KEY_LOAD_INVALID);
        take_static(st, &after);
        rc |= expect_eq_int("anytone checked refusal changes nothing", same_static(&before, &after), 1);
    }
    for (size_t i = 0; i < sizeof bad_xor / sizeof bad_xor[0]; i++) {
        seed_keyed(st);
        take_static(st, &before);
        int reason = -1;
        rc |= expect_eq_int("xor checked refusal", straight_mod_xor_key_load_checked(st, bad_xor[i], 0, &reason),
                            DSD_KEY_LOAD_INVALID);
        rc |= expect_eq_int("xor checked refusal has a reason", reason > 0, 1);
        take_static(st, &after);
        rc |= expect_eq_int("xor checked refusal changes nothing", same_static(&before, &after), 1);
    }
    rc |= expect_eq_int("kenwood checked null state", ken_dmr_scrambler_key_load_checked(NULL, "1", 0),
                        DSD_KEY_LOAD_INVALID);
    rc |= expect_eq_int("anytone checked null state", anytone_bp_key_load_checked(NULL, "1", 0), DSD_KEY_LOAD_INVALID);
    int reason = -1;
    rc |= expect_eq_int("xor checked null input", straight_mod_xor_key_load_checked(st, NULL, 0, &reason),
                        DSD_KEY_LOAD_INVALID);
    rc |= expect_eq_int("xor checked null input reason", reason, DSD_STATIC_KS_EMPTY);
    rc |= expect_eq_int("xor checked reason shape", (straight_mod_xor_key_load_checked(st, "49", 0, &reason), reason),
                        DSD_STATIC_KS_SHAPE);
    rc |= expect_eq_int("xor checked reason offset",
                        (straight_mod_xor_key_load_checked(st, "8:F0:2x:3", 0, &reason), reason), DSD_STATIC_KS_OFFSET);
    rc |= expect_eq_int("xor checked valid after a refusal",
                        straight_mod_xor_key_load_checked(st, "8:F0:2:3", 0, &reason), DSD_KEY_LOAD_OK);
    rc |= expect_eq_int("xor checked valid clears the reason", reason, DSD_STATIC_KS_OK);

    return rc;
}

/* The three keys that share the static keystream (issue #991), each with a value and one its loader refuses. */
typedef struct {
    int mode; /* DMR_STATIC_KS_* */
    const char* name;
    const char* value;
    const char* bad;
    const char* notice; /* its own load notice, redacted */
} SharedKey;

static const SharedKey k_shared_keys[] = {
    {DMR_STATIC_KS_KENWOOD, "Kenwood scrambler keystream", "12345", "32768",
     "DMR Kenwood 15-bit scrambler key loaded with forced application: [redacted]\n"},
    {DMR_STATIC_KS_ANYTONE, "Anytone BP keystream", "0x2345", "12345",
     "DMR Anytone Basic 16-bit key loaded with forced application: [redacted]\n"},
    {DMR_STATIC_KS_STRAIGHT, "XOR keystream", "8:F0:2:3", "8:F0:2x:3",
     "AMBE Straight XOR 8-bit keystream loaded: [redacted] with Frame Align (offset=2, step=3) with Forced "
     "Application \n"},
};

enum { SHARED_KEYS = sizeof k_shared_keys / sizeof k_shared_keys[0] };

static int
load_shared(dsd_state* st, int mode, const char* value) {
    switch (mode) {
        case DMR_STATIC_KS_KENWOOD: return ken_dmr_scrambler_key_load_checked(st, value, 0);
        case DMR_STATIC_KS_ANYTONE: return anytone_bp_key_load_checked(st, value, 0);
        default: return straight_mod_xor_key_load_checked(st, value, 0, NULL);
    }
}

/* @p mode alone in force (DMR_STATIC_KS_NONE for none), over the distinctive bits and counters of seed_keyed(). */
static void
seed_mode(dsd_state* st, int mode) {
    seed_keyed(st);
    st->ken_sc = mode == DMR_STATIC_KS_KENWOOD;
    st->any_bp = mode == DMR_STATIC_KS_ANYTONE;
    if (mode != DMR_STATIC_KS_STRAIGHT) {
        st->straight_ks = 0;
        st->straight_mod = 0;
        st->straight_frame_mode = 0;
        st->straight_frame_off = 0;
        st->straight_frame_step = 0;
    }
}

/* Issue #991: whatever was in force, a load leaves exactly what it leaves on a fresh state: the other two keys off,
   the bits past its own extent and both counters clear. The replacement is said once, before the load notice, and
   never on a reload of the same key; a refusal prints nothing and changes nothing. */
static int
test_one_shared_key_at_a_time(dsd_state* st) {
    int rc = 0;
    dsd_state* fresh = (dsd_state*)calloc(1, sizeof *fresh);
    if (fresh == NULL) {
        return 1;
    }
    for (int k = 0; k < SHARED_KEYS; k++) {
        const SharedKey* key = &k_shared_keys[k];
        StaticKeyState want;
        StaticKeyState got;
        DSD_MEMSET(fresh, 0, sizeof *fresh);
        rc |= expect_eq_int("shared key loads on a fresh state", load_shared(fresh, key->mode, key->value),
                            DSD_KEY_LOAD_OK);
        rc |= expect_eq_int("its mode", (int)dmr_static_ks_mode(fresh), key->mode);
        take_static(fresh, &want);
        for (int active = -1; active < SHARED_KEYS; active++) {
            const SharedKey* was = active < 0 ? NULL : &k_shared_keys[active];
            char label[160];
            char text[512];
            char notice[512];
            dsd_test_capture_stderr cap;

            seed_mode(st, was ? was->mode : DMR_STATIC_KS_NONE);
            StaticKeyState before;
            take_static(st, &before);
            rc |= expect_eq_int("capture refusal", dsd_test_capture_stderr_begin(&cap, "shared_key_refusal"), 0);
            const int refused = load_shared(st, key->mode, key->bad);
            (void)dsd_test_capture_stderr_end(&cap);
            rc |= expect_eq_int("read refusal", dsd_test_capture_stderr_read(&cap, text, sizeof text), 0);
            take_static(st, &got);
            DSD_SNPRINTF(label, sizeof label, "%s refused over %s: nothing changes, nothing printed", key->name,
                         was ? was->name : "none");
            rc |= expect_eq_int(label, refused == DSD_KEY_LOAD_INVALID && same_static(&before, &got) && text[0] == '\0',
                                1);

            rc |= expect_eq_int("capture load", dsd_test_capture_stderr_begin(&cap, "shared_key_load"), 0);
            const int loaded = load_shared(st, key->mode, key->value);
            (void)dsd_test_capture_stderr_end(&cap);
            rc |= expect_eq_int("read load", dsd_test_capture_stderr_read(&cap, text, sizeof text), 0);
            take_static(st, &got);
            DSD_SNPRINTF(label, sizeof label, "%s over %s: as on a fresh state", key->name, was ? was->name : "none");
            rc |= expect_eq_int(label, loaded == DSD_KEY_LOAD_OK && same_static(&want, &got), 1);
            notice[0] = '\0';
            if (was != NULL && was != key) {
                DSD_SNPRINTF(notice, sizeof notice,
                             "DMR %s replaces the %s: only one of -9, -A and -S applies at a time\n", key->name,
                             was->name);
            }
            const size_t used = strlen(notice);
            DSD_SNPRINTF(notice + used, sizeof notice - used, "%s", key->notice);
            if (strcmp(text, notice) != 0) {
                DSD_FPRINTF(stderr, "%s notices: got \"%s\" want \"%s\"\n", label, text, notice);
                rc = 1;
            }
        }
    }
    free(fresh);
    rc |= expect_eq_int("no state, no mode", (int)dmr_static_ks_mode(NULL), DMR_STATIC_KS_NONE);
    return rc;
}

/* Interoperability vector: 49-bit voice frames of one Kenwood radio, key 11111, each as received scrambled and as the
   same radio sent it with the scrambler off. A frame's keystream starts at bit 49 * its superframe position. */
static int
test_kenwood_interoperability(dsd_state* st) {
    static const struct {
        int pos;
        uint64_t air;
        uint64_t clear;
    } rows[] = {
        {2, 0x3DDE2585AD6E80ULL, 0xE802D94FA7D280ULL},
        {6, 0xB2C27DA680F100ULL, 0xE809A31E476380ULL},
        {17, 0xCC646D49706500ULL, 0xE802B41FA79380ULL},
    };

    int rc = 0;
    DSD_MEMSET(st, 0, sizeof *st);
    rc |= expect_eq_int("kenwood vector key", ken_dmr_scrambler_key_load_checked(st, "11111", 0), DSD_KEY_LOAD_OK);
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        for (int slot = 0; slot < 2; slot++) {
            char frame[49];
            char want[49];
            for (int b = 0; b < 49; b++) {
                frame[b] = (char)((rows[i].air >> (55 - b)) & 1U);
                want[b] = (char)((rows[i].clear >> (55 - b)) & 1U);
            }
            st->static_ks_counter[slot] = 49 * rows[i].pos;
            rc |= expect_eq_int("kenwood vector applied", ken_dmr_scrambler_apply_frame49(st, slot, frame), 1);
            rc |= expect_eq_frame("kenwood vector frame", frame, want);
        }
    }
    return rc;
}

/* B13/B14: a ':' field that is there but empty, and a spec longer than 511 bytes, are refused. The checked loader
   changes nothing on a keyed state and names the reason; the legacy loader turns the static keystream off. Before,
   the fields closed up (8::AA:3 read as 8:AA:3) and a long spec was cut to its first 511 bytes. */
static int
test_static_empty_field_and_length(dsd_state* st) {
    static const char* const empty_fields[] = {
        ":8:AA", "8::AA:3", "8:AA:", "8:AA: ", "8:AA:3: ", "8:AA::3", "8:F0: :3", "49:123456789ABC80::3"};
    StaticKeyState before;
    StaticKeyState after;
    int rc = 0;
    char label[96];
    for (size_t i = 0; i < sizeof empty_fields / sizeof empty_fields[0]; i++) {
        seed_keyed(st);
        take_static(st, &before);
        int reason = -1;
        DSD_SNPRINTF(label, sizeof label, "xor \"%s\" refused", empty_fields[i]);
        rc |= expect_eq_int(label, straight_mod_xor_key_load_checked(st, empty_fields[i], 0, &reason),
                            DSD_KEY_LOAD_INVALID);
        DSD_SNPRINTF(label, sizeof label, "xor \"%s\" reason", empty_fields[i]);
        rc |= expect_eq_int(label, reason, DSD_STATIC_KS_EMPTY_FIELD);
        take_static(st, &after);
        DSD_SNPRINTF(label, sizeof label, "xor \"%s\" changes nothing", empty_fields[i]);
        rc |= expect_eq_int(label, same_static(&before, &after), 1);

        straight_mod_xor_keystream_creation(st, empty_fields[i], 0);
        DSD_SNPRINTF(label, sizeof label, "legacy xor \"%s\" turns the keystream off", empty_fields[i]);
        rc |= expect_eq_int(label, st->straight_ks, 0);
    }

    /* 512 bytes: "8:F0", blanks inside the hex field, ":5". Cut to 511 it loaded as 8:F0 with no frame offset. */
    char* text = (char*)calloc(1, 600);
    if (text == NULL) {
        return 1;
    }
    DSD_MEMCPY(text, "8:F0", 4);
    DSD_MEMSET(text + 4, ' ', 510U - 4U);
    DSD_MEMCPY(text + 510, ":5", 2);
    seed_keyed(st);
    take_static(st, &before);
    int reason = -1;
    rc |= expect_eq_int("xor 512 bytes refused", straight_mod_xor_key_load_checked(st, text, 0, &reason),
                        DSD_KEY_LOAD_INVALID);
    rc |= expect_eq_int("xor 512 bytes reason", reason, DSD_STATIC_KS_TOO_LONG);
    take_static(st, &after);
    rc |= expect_eq_int("xor 512 bytes changes nothing", same_static(&before, &after), 1);
    straight_mod_xor_keystream_creation(st, text, 0);
    rc |= expect_eq_int("legacy xor 512 bytes turns the keystream off", st->straight_ks, 0);

    /* 511 bytes (one blank fewer) loads, the offset that ends it included. */
    DSD_MEMSET(text, 0, 600);
    DSD_MEMCPY(text, "8:F0", 4);
    DSD_MEMSET(text + 4, ' ', 509U - 4U);
    DSD_MEMCPY(text + 509, ":5", 2);
    rc |=
        expect_eq_int("xor 511 bytes loads", straight_mod_xor_key_load_checked(st, text, 0, &reason), DSD_KEY_LOAD_OK);
    rc |=
        expect_eq_int("xor 511 bytes keeps its offset", st->straight_frame_mode == 1 && st->straight_frame_off == 5, 1);
    free(text);
    return rc;
}

/* A checked refusal prints nothing; a legacy one prints one value-free line. */
static int
test_refusal_output(dsd_state* st) {
    int rc = 0;
    char err[512];
    dsd_test_capture_stderr cap;
    rc |= expect_eq_int("capture checked", dsd_test_capture_stderr_begin(&cap, "vendor_checked_refusal"), 0);
    (void)ken_dmr_scrambler_key_load_checked(st, "98765", 0);
    (void)anytone_bp_key_load_checked(st, "98765", 0);
    (void)straight_mod_xor_key_load_checked(st, "8:98765X", 0, NULL);
    (void)dsd_test_capture_stderr_end(&cap);
    rc |= expect_eq_int("read checked", dsd_test_capture_stderr_read(&cap, err, sizeof err), 0);
    rc |= expect_eq_int("checked refusals print nothing", err[0] == '\0', 1);

    rc |= expect_eq_int("capture legacy", dsd_test_capture_stderr_begin(&cap, "vendor_legacy_refusal"), 0);
    ken_dmr_scrambler_keystream_creation(st, "98765", 0);
    anytone_bp_keystream_creation(st, "98765", 0);
    (void)dsd_test_capture_stderr_end(&cap);
    rc |= expect_eq_int("read legacy", dsd_test_capture_stderr_read(&cap, err, sizeof err), 0);
    static const char kWant[] = "DMR Kenwood scrambler key parse failed: must be a whole number from 0 to 32767\n"
                                "DMR Anytone BP key parse failed: must be a hex value from 0 to FFFF\n";
    if (strcmp(err, kWant) != 0) {
        DSD_FPRINTF(stderr, "legacy refusal output: got \"%s\"\n", err);
        rc |= 1;
    }
    return rc;
}

/*
 * Provide a local parser stub required by straight_mod_xor_keystream_creation.
 * This test only needs uppercase/lowercase contiguous hex parsing.
 */
uint16_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
parse_raw_user_string(const char* input, uint8_t* output, size_t out_cap) {
    if (!input || !output || out_cap == 0) {
        return 0;
    }
    size_t in_len = strlen(input);
    size_t out_idx = 0;
    size_t i = 0;
    while (i < in_len && out_idx < out_cap) {
        char hi = input[i++];
        char lo = (i < in_len) ? input[i++] : '0';
        char oct[3] = {hi, lo, '\0'};
        output[out_idx++] = (uint8_t)strtoul(oct, NULL, 16);
    }
    if ((in_len & 1U) != 0U && out_idx > 0) {
        output[out_idx - 1] = (uint8_t)(output[out_idx - 1] << 4);
    }
    return (uint16_t)out_idx;
}

int
main(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (!st) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        return 1;
    }

    {
        /* A key that does not parse is refused, never loaded as 0. */
        char bad_bp[] = "0xZZ";
        anytone_bp_keystream_creation(st, bad_bp, 0);
        rc |= expect_eq_int("anytone-bad-refused", st->any_bp, 0);
        char empty_bp[] = "  ";
        anytone_bp_keystream_creation(st, empty_bp, 0);
        rc |= expect_eq_int("anytone-empty-refused", st->any_bp, 0);
        char bad_ken[] = "12a";
        ken_dmr_scrambler_keystream_creation(st, bad_ken, 0);
        rc |= expect_eq_int("kenwood-bad-refused", st->ken_sc, 0);
        char huge_ken[] = "4294967296";
        ken_dmr_scrambler_keystream_creation(st, huge_ken, 0);
        rc |= expect_eq_int("kenwood-overflow-refused", st->ken_sc, 0);
    }

    {
        /* A value past FFFF is refused, never cut to its low 16 bits (#1037). */
        char wide[] = "0x12345";
        anytone_bp_keystream_creation(st, wide, 0);
        rc |= expect_eq_int("anytone-wide-refused", st->any_bp, 0);
        rc |= expect_eq_u8("anytone-wide-no-bits", bits_to_u8(st->static_ks_bits[0], 0), 0x00U);

        char arg[] = "0x2345";
        anytone_bp_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("anytone-enabled", st->any_bp, 1);
        rc |= expect_eq_u8("anytone-byte0", bits_to_u8(st->static_ks_bits[0], 0), 0xDBU);
        rc |= expect_eq_u8("anytone-byte1", bits_to_u8(st->static_ks_bits[0], 8), 0xBDU);
        rc |= expect_eq_u8("anytone-slot1-byte0", bits_to_u8(st->static_ks_bits[1], 0), 0xDBU);
    }

    {
        char zero_tail[49];
        fill_zero_tail(zero_tail);
        char original_zero_tail[49];
        DSD_MEMCPY(original_zero_tail, zero_tail, sizeof(original_zero_tail));
        st->static_ks_counter[1] = 7;
        rc |= expect_eq_int("anytone skip zero-tail applied", anytone_bp_apply_frame49(st, 1, zero_tail), 0);
        rc |= expect_eq_int("anytone skip zero-tail counter", st->static_ks_counter[1], 56);
        rc |= expect_eq_frame("anytone skip zero-tail frame", zero_tail, original_zero_tail);

        char active[49];
        for (int i = 0; i < 49; i++) {
            active[i] = (char)(i & 1U);
        }
        active[24] = 1;
        rc |= expect_eq_int("anytone active applied", anytone_bp_apply_frame49(st, 1, active), 1);
        rc |= expect_eq_int("anytone active counter", st->static_ks_counter[1], 105);
        rc |= expect_eq_frame("anytone active frame", active, "1110100010001110111010000000111011101000100011101");
    }

    DSD_MEMSET(st->static_ks_bits, 0, sizeof(st->static_ks_bits));
    {
        char arg[] = "1";
        ken_dmr_scrambler_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("kenwood-enabled", st->ken_sc, 1);
        rc |= expect_eq_u8("kenwood-seed-byte0", bits_to_u8(st->static_ks_bits[0], 0), 0x80U);
        rc |= expect_eq_u8("kenwood-slot1-byte0", bits_to_u8(st->static_ks_bits[1], 0), 0x80U);
    }

    {
        char silence[49];
        fill_default_silence(silence);
        char original_silence[49];
        DSD_MEMCPY(original_silence, silence, sizeof(original_silence));
        st->static_ks_counter[0] = 0;
        rc |= expect_eq_int("kenwood skip silence applied", ken_dmr_scrambler_apply_frame49(st, 0, silence), 0);
        rc |= expect_eq_int("kenwood skip silence counter", st->static_ks_counter[0], 49);
        rc |= expect_eq_frame("kenwood skip silence frame", silence, original_silence);

        char active[49];
        for (int i = 0; i < 49; i++) {
            active[i] = (char)(i & 1U);
        }
        active[24] = 1;
        rc |= expect_eq_int("kenwood active applied", ken_dmr_scrambler_apply_frame49(st, 0, active), 1);
        rc |= expect_eq_int("kenwood active counter", st->static_ks_counter[0], 98);
        rc |= expect_eq_frame("kenwood active frame", active, "0101010110100101010101111111010101011001100101010");
    }

    st->straight_ks = 1;
    st->straight_mod = 77;
    {
        char arg[] = "0:AA";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("len-zero-disabled", st->straight_ks, 0);
        rc |= expect_eq_int("len-zero-mod", st->straight_mod, 0);
    }

    st->straight_ks = 1;
    st->straight_mod = 55;
    {
        char arg[] = "999:AA";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("len-too-large-disabled", st->straight_ks, 0);
        rc |= expect_eq_int("len-too-large-mod", st->straight_mod, 0);
    }

    st->straight_ks = 1;
    st->straight_mod = 11;
    {
        char arg[] = "49";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("malformed-disabled", st->straight_ks, 0);
        rc |= expect_eq_int("malformed-mod", st->straight_mod, 0);
    }

    st->straight_ks = 1;
    st->straight_mod = 11;
    {
        char arg[] = "49x:F0";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("len-partial-disabled", st->straight_ks, 0);
        rc |= expect_eq_int("len-partial-mod", st->straight_mod, 0);
    }

    DSD_MEMSET(st->static_ks_bits, 0, sizeof(st->static_ks_bits));
    {
        char arg[] = "49:123456789ABC80";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("valid-enabled", st->straight_ks, 1);
        rc |= expect_eq_int("valid-mod", st->straight_mod, 49);
        rc |= expect_eq_u8("slot0-first-byte", bits_to_u8(st->static_ks_bits[0], 0), 0x12U);
        rc |= expect_eq_u8("slot0-second-byte", bits_to_u8(st->static_ks_bits[0], 8), 0x34U);
        rc |= expect_eq_u8("slot1-first-byte", bits_to_u8(st->static_ks_bits[1], 0), 0x12U);
        rc |= expect_eq_int("slot0-bit48", st->static_ks_bits[0][48], 1);
        rc |= expect_eq_int("slot1-bit48", st->static_ks_bits[1][48], 1);
    }

    // Optional frame alignment parsing: explicit offset + step.
    {
        char arg[] = "8:F0:2:3";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("frame-mode-enabled", st->straight_ks, 1);
        rc |= expect_eq_int("frame-mode-flag", st->straight_frame_mode, 1);
        rc |= expect_eq_int("frame-mode-off", st->straight_frame_off, 2);
        rc |= expect_eq_int("frame-mode-step", st->straight_frame_step, 3);
    }

    // Offset-only syntax defaults step to 49 bits per frame (then modulo len).
    {
        char arg[] = "8:F0:2";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("frame-default-step-enabled", st->straight_ks, 1);
        rc |= expect_eq_int("frame-default-step-flag", st->straight_frame_mode, 1);
        rc |= expect_eq_int("frame-default-step-val", st->straight_frame_step, 1); // 49 % 8
    }

    // Malformed frame alignment fields disable the feature.
    st->straight_ks = 1;
    st->straight_mod = 8;
    {
        char arg[] = "8:F0:bad";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("bad-offset-disabled", st->straight_ks, 0);
        rc |= expect_eq_int("bad-offset-mod", st->straight_mod, 0);
    }
    st->straight_ks = 1;
    st->straight_mod = 8;
    {
        char arg[] = "8:F0:2x:3";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("bad-offset-partial-disabled", st->straight_ks, 0);
        rc |= expect_eq_int("bad-offset-partial-mod", st->straight_mod, 0);
    }
    st->straight_ks = 1;
    st->straight_mod = 8;
    {
        char arg[] = "8:F0:0x10:3";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("bad-offset-hex-disabled", st->straight_ks, 0);
        rc |= expect_eq_int("bad-offset-hex-mod", st->straight_mod, 0);
    }
    st->straight_ks = 1;
    st->straight_mod = 8;
    {
        char arg[] = "8:F0:2:3x";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("bad-step-partial-disabled", st->straight_ks, 0);
        rc |= expect_eq_int("bad-step-partial-mod", st->straight_mod, 0);
    }
    st->straight_ks = 1;
    st->straight_mod = 8;
    {
        char arg[] = "8:F0:1:2:3";
        straight_mod_xor_keystream_creation(st, arg, 0);
        rc |= expect_eq_int("extra-fields-disabled", st->straight_ks, 0);
        rc |= expect_eq_int("extra-fields-mod", st->straight_mod, 0);
    }

    // Continuous mode: modulo-N stream across frames.
    {
        char arg[] = "8:F0";
        char frame0[49];
        char frame1[49];
        DSD_MEMSET(frame0, 0, sizeof(frame0));
        DSD_MEMSET(frame1, 0, sizeof(frame1));
        frame0[24] = 1;
        frame1[24] = 1;
        straight_mod_xor_keystream_creation(st, arg, 0);
        straight_mod_xor_apply_frame49(st, 0, frame0);
        straight_mod_xor_apply_frame49(st, 0, frame1);
        rc |= expect_eq_u8("continuous-frame0-byte0", bits_to_u8((const uint8_t*)frame0, 0), 0xF0U);
        rc |= expect_eq_u8("continuous-frame1-byte0", bits_to_u8((const uint8_t*)frame1, 0), 0xE1U);
        rc |= expect_eq_int("continuous-counter", st->static_ks_counter[0], 98);

        char silence[49];
        fill_default_silence(silence);
        char original_silence[49];
        DSD_MEMCPY(original_silence, silence, sizeof(original_silence));
        straight_mod_xor_apply_frame49(st, 0, silence);
        rc |= expect_eq_frame("continuous-skip-silence-frame", silence, original_silence);
        rc |= expect_eq_int("continuous-skip-silence-counter", st->static_ks_counter[0], 147);
    }

    // Frame mode: each AMBE frame starts at offset + n*step (mod len).
    {
        char arg[] = "8:F0:2:3";
        char frame0[49];
        char frame1[49];
        char frame2[49];
        char frame_slot1[49];
        DSD_MEMSET(frame0, 0, sizeof(frame0));
        DSD_MEMSET(frame1, 0, sizeof(frame1));
        DSD_MEMSET(frame2, 0, sizeof(frame2));
        DSD_MEMSET(frame_slot1, 0, sizeof(frame_slot1));
        frame0[24] = 1;
        frame1[24] = 1;
        frame2[24] = 1;
        frame_slot1[24] = 1;
        straight_mod_xor_keystream_creation(st, arg, 0);
        straight_mod_xor_apply_frame49(st, 0, frame0);
        straight_mod_xor_apply_frame49(st, 0, frame1);
        straight_mod_xor_apply_frame49(st, 0, frame2);
        straight_mod_xor_apply_frame49(st, 1, frame_slot1);
        rc |= expect_eq_u8("frame-mode-f0", bits_to_u8((const uint8_t*)frame0, 0), 0xC3U); // start 2
        rc |= expect_eq_u8("frame-mode-f1", bits_to_u8((const uint8_t*)frame1, 0), 0x1EU); // start 5
        rc |= expect_eq_u8("frame-mode-f2", bits_to_u8((const uint8_t*)frame2, 0), 0xF0U); // start 0
        rc |= expect_eq_u8("frame-mode-slot1", bits_to_u8((const uint8_t*)frame_slot1, 0),
                           0xC3U); // independent slot counter
        rc |= expect_eq_int("frame-mode-counter-slot0", st->static_ks_counter[0], 3);
        rc |= expect_eq_int("frame-mode-counter-slot1", st->static_ks_counter[1], 1);

        char zero_tail[49];
        fill_zero_tail(zero_tail);
        char original_zero_tail[49];
        DSD_MEMCPY(original_zero_tail, zero_tail, sizeof(original_zero_tail));
        straight_mod_xor_apply_frame49(st, 0, zero_tail);
        rc |= expect_eq_frame("frame-mode-skip-zero-tail-frame", zero_tail, original_zero_tail);
        rc |= expect_eq_int("frame-mode-skip-zero-tail-counter", st->static_ks_counter[0], 4);
    }

    // Large frame counters must not wrap 32-bit multiply in frame alignment.
    {
        char arg[] = "49:123456789ABC80:2:48";
        char frame0[49];
        DSD_MEMSET(frame0, 0, sizeof(frame0));
        frame0[24] = 1;
        straight_mod_xor_keystream_creation(st, arg, 0);
        st->static_ks_counter[0] = 1000000000;
        straight_mod_xor_apply_frame49(st, 0, frame0);

        rc |= expect_eq_frame("frame-mode-overflow-safe", frame0, "1010111100100010010001100000101011001111000100110");
        rc |= expect_eq_int("frame-mode-overflow-counter", st->static_ks_counter[0], 1000000001);
    }

    /* #1037: the load notice is a diagnostic (a keystream can be set while decoding, with a decoded line open), and
       its frame-align and forced-application parts continue it. */
    {
        char arg[] = "49:123456789ABC80:2:3";
        char err[256];
        dsd_test_capture_stderr cap;
        rc |= expect_eq_int("xor notice capture", dsd_test_capture_stderr_begin(&cap, "straight_ks_notice"), 0);
        DSD_FPRINTF(stderr, "open");
        straight_mod_xor_keystream_creation(st, arg, 0);
        (void)dsd_test_capture_stderr_end(&cap);
        rc |= expect_eq_int("xor notice read", dsd_test_capture_stderr_read(&cap, err, sizeof err), 0);
        static const char kWant[] = "open\nAMBE Straight XOR 49-bit keystream loaded: [redacted] with Frame Align "
                                    "(offset=2, step=3) with Forced Application \n";
        if (strcmp(err, kWant) != 0) {
            DSD_FPRINTF(stderr, "xor notice: got \"%s\" want \"%s\"\n", err, kWant);
            rc |= 1;
        }
    }

    rc |= test_legacy_vendor_key_grammar(st);
    rc |= test_checked_static_loaders(st);
    rc |= test_one_shared_key_at_a_time(st);
    rc |= test_static_empty_field_and_length(st);
    rc |= test_refusal_output(st);
    rc |= test_kenwood_interoperability(st);

    if (rc == 0) {
        printf("CORE_STRAIGHT_KEYSTREAM_VALIDATION: OK\n");
    }
    free(st);
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
