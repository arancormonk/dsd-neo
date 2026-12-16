// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The DMR vendor key grammar (vendor_key_grammar.h, issue #1037). This executable is built from the grammar source and
 * this file alone, without the crypto library: it links only if the grammar needs no other crypto object.
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/crypto/vendor_key_grammar.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_failures;

/* Synthetic test vectors: 32, 48, 64 and 66 hex digits. */
static const char k_vec_32[] = "736B9A9C5645288B243AD5CB8701EF8A";
static const char k_vec_48[] = "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF";
static const char k_vec_64[] = "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF";
static const char k_vec_66[] = "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF01";

static void
check(int ok, const char* label) {
    if (!ok) {
        g_failures++;
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
    }
}

static void
check_str(const char* got, const char* want, const char* label) {
    if (got == NULL || strcmp(got, want) != 0) {
        g_failures++;
        DSD_FPRINTF(stderr, "FAIL: %s: got \"%s\" want \"%s\"\n", label, got ? got : "(null)", want);
    }
}

static void
test_phrases(void) {
    check_str(dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_TYT_EP), "32 hex digits (spaces and 0x allowed)", "EP");
    check_str(dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_TYT_AP), "32 or 64 hex digits", "TYT AP");
    check_str(dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_RETEVIS_AP), "32 or 64 hex digits", "Retevis AP");
    check_str(dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_KENWOOD), "a whole number from 0 to 32767", "Kenwood");
    check_str(dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_ANYTONE_BP), "a hex value from 0 to FFFF", "Anytone");
    check_str(dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_TYT_BP), "a hex value from 0 to FFFF", "TYT BP");
    check_str(dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_STATIC), "bits:hex[:offset[:step]]", "static");
    check_str(dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_KIND_COUNT), "a valid key", "unknown kind");
}

static void
expect_ep(const char* text, uint64_t w0, uint64_t w1, const char* label) {
    uint64_t words[2] = {0U, 0U};
    check(dsd_vendor_key_parse_tyt_ep(text, words) == 0 && words[0] == w0 && words[1] == w1, label);
}

static void
test_tyt_ep(void) {
    const uint64_t a = 0x736B9A9C5645288BULL;
    const uint64_t b = 0x243AD5CB8701EF8AULL;
    expect_ep("736B9A9C5645288B 243AD5CB8701EF8A", a, b, "EP two runs");
    expect_ep("736B9A9C5645288B243AD5CB8701EF8A", a, b, "EP one run");
    expect_ep("736B9A9C 5645288B 243AD5CB 8701EF8A", a, b, "EP four 8-digit runs");
    expect_ep("736B9 A9C5645288B243AD5CB8701EF8A", a, b, "EP unequal runs 5 + 27");
    expect_ep("736B9A9C5645288B243AD5CB8 701EF8A", a, b, "EP unequal runs 25 + 7");
    expect_ep("0x736B9A9C5645288B 0X243AD5CB8701EF8A", a, b, "EP 0x before each run");
    expect_ep(" \t736b9a9c5645288b 243ad5cb8701ef8a\r\n", a, b, "EP surrounding white space, lower case");
    expect_ep("00000000000000000000000000000001", 0U, 1U, "EP 31 zeros then 1");
    expect_ep("FFFFFFFFFFFFFFFFF 000000000000000", UINT64_MAX, 0xF000000000000000ULL, "EP 17 + 15 digits");
    expect_ep("00000000000000000000000000000000", 0U, 0U, "EP all zero");

    static const char* const bad[] = {
        "",
        "   ",
        "zz",
        "736B9A9C5645288B",
        "736B9A9C5645288B243AD5CB8701EF8",
        "736B9A9C5645288B243AD5CB8701EF8A0",
        "736B9A9C5645288B 243AD5CB8701EF8A 736B9A9C5645288B 243AD5CB8701EF8A",
        "-1 -1",
        "+736B9A9C5645288B 243AD5CB8701EF8A",
        "-736B9A9C5645288B 243AD5CB8701EF8A",
        "0x",
        "0x 736B9A9C5645288B243AD5CB8701EF8A",
        "736B9A9C5645288B-243AD5CB8701EF8A",
        "736B9A9C5645288B 243AD5CB8701EF8A x",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        uint64_t words[2] = {0U, 0U};
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "EP refuses value %zu", i);
        check(dsd_vendor_key_parse_tyt_ep(bad[i], words) == -1, label);
    }
    uint64_t words[2] = {0U, 0U};
    check(dsd_vendor_key_parse_tyt_ep(NULL, words) == -1, "EP refuses NULL");
    check(dsd_vendor_key_parse_tyt_ep("736B9A9C5645288B 243AD5CB8701EF8A", NULL) == -1, "EP refuses NULL output");
}

static void
expect_u16(int (*parse)(const char*, uint16_t*), const char* text, int ok, uint16_t want, const char* label) {
    uint16_t value = 0xA5A5U;
    const int rc = parse(text, &value);
    if (ok) {
        check(rc == 0 && value == want, label);
    } else {
        check(rc == -1 && value == 0xA5A5U, label);
    }
}

static void
test_kenwood(void) {
    static const struct {
        const char* text;
        int ok;
        uint16_t value;
    } rows[] = {
        {"0", 1, 0U},
        {"1", 1, 1U},
        {"32767", 1, 32767U},
        {" \t32767 \n", 1, 32767U},
        {"000000000000032767", 1, 32767U},
        {"32768", 0, 0U},
        {"65535", 0, 0U},
        {"4294967295", 0, 0U},
        {"99999999999999999999999", 0, 0U},
        {"", 0, 0U},
        {"   ", 0, 0U},
        {"-1", 0, 0U},
        {"-0", 0, 0U},
        {"+1", 0, 0U},
        {"1 2", 0, 0U},
        {"0x10", 0, 0U},
        {"12a", 0, 0U},
        {"1.5", 0, 0U},
    };

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "Kenwood \"%s\"", rows[i].text);
        expect_u16(dsd_vendor_key_parse_kenwood, rows[i].text, rows[i].ok, rows[i].value, label);
    }
    uint16_t value = 0U;
    check(dsd_vendor_key_parse_kenwood(NULL, &value) == -1, "Kenwood refuses NULL");
    check(dsd_vendor_key_parse_kenwood("1", NULL) == -1, "Kenwood refuses NULL output");
}

static void
test_hex16(void) {
    static const struct {
        const char* text;
        int ok;
        uint16_t value;
    } rows[] = {
        {"0", 1, 0U},
        {"FFFF", 1, 0xFFFFU},
        {"ffff", 1, 0xFFFFU},
        {"0000FFFF", 1, 0xFFFFU},         /* 8 digits, zero-padded */
        {"00000FFFF", 1, 0xFFFFU},        /* 9 digits */
        {"000000000000FFFF", 1, 0xFFFFU}, /* 16 digits */
        {"0000000000000000000000000000000000001", 1, 1U},
        {"0x2345", 1, 0x2345U},
        {"0X2345", 1, 0x2345U},
        {"0x0000FFFF", 1, 0xFFFFU},
        {" 12", 1, 0x12U},
        {"12 ", 1, 0x12U},
        {"\t12\n", 1, 0x12U},
        {"10000", 0, 0U},
        {"12345", 0, 0U},
        {"0x12345", 0, 0U},
        {"FFFFFFFF", 0, 0U},
        {"", 0, 0U},
        {"   ", 0, 0U},
        {"0x", 0, 0U},
        {"0x 12", 0, 0U},
        {"-1", 0, 0U},
        {"+1", 0, 0U},
        {"1 2", 0, 0U},
        {"12g", 0, 0U},
        {"x12", 0, 0U},
    };

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "hex16 \"%s\"", rows[i].text);
        expect_u16(dsd_vendor_key_parse_hex16, rows[i].text, rows[i].ok, rows[i].value, label);
    }
    uint16_t value = 0U;
    check(dsd_vendor_key_parse_hex16(NULL, &value) == -1, "hex16 refuses NULL");
    check(dsd_vendor_key_parse_hex16("1", NULL) == -1, "hex16 refuses NULL output");
}

static void
test_static_reasons(void) {
    static const struct {
        const char* text;
        int reason;
    } rows[] = {
        {"", DSD_STATIC_KS_EMPTY},
        {"49", DSD_STATIC_KS_SHAPE},
        {"   ", DSD_STATIC_KS_SHAPE},
        {"8:F0:1:2:3", DSD_STATIC_KS_TOO_MANY_FIELDS},
        {"8:F0:1:2:", DSD_STATIC_KS_TOO_MANY_FIELDS},
        {"0:AA", DSD_STATIC_KS_LENGTH},
        {"883:AA", DSD_STATIC_KS_LENGTH},
        {"49x:F0", DSD_STATIC_KS_LENGTH},
        {"8:F0:bad", DSD_STATIC_KS_OFFSET},
        {"8:F0:0x10:3", DSD_STATIC_KS_OFFSET},
        {"8:F0:2:3x", DSD_STATIC_KS_STEP},
        {"8:GG", DSD_STATIC_KS_BAD_HEX},
        /* Every ':' field that is there holds something (B13): the fields keep their places, none is skipped. */
        {":", DSD_STATIC_KS_EMPTY_FIELD},
        {"8::", DSD_STATIC_KS_EMPTY_FIELD},
        {" :F0", DSD_STATIC_KS_EMPTY_FIELD},
        {":8:AA", DSD_STATIC_KS_EMPTY_FIELD},
        {"8::AA:3", DSD_STATIC_KS_EMPTY_FIELD},
        {"8:AA:", DSD_STATIC_KS_EMPTY_FIELD},
        {"8:AA: ", DSD_STATIC_KS_EMPTY_FIELD},
        {"8:AA:3: ", DSD_STATIC_KS_EMPTY_FIELD},
        {"8:AA::3", DSD_STATIC_KS_EMPTY_FIELD},
        {"8:F0: :3", DSD_STATIC_KS_EMPTY_FIELD},
        {"8: :2", DSD_STATIC_KS_EMPTY_FIELD},
        {"49:123456789ABC80::3", DSD_STATIC_KS_EMPTY_FIELD},
        {"16:F0", DSD_STATIC_KS_HEX_SHORT},
        {"8:F0", DSD_STATIC_KS_OK},
        {" 8 : F 0 ", DSD_STATIC_KS_OK},
    };

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        dsd_static_ks_spec spec;
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "static \"%s\" reason", rows[i].text);
        check(dsd_static_ks_spec_parse(rows[i].text, &spec) == rows[i].reason, label);
    }

    /* 882 bits need 111 bytes; 112 are allowed, 113 are not. */
    char longest[4 + (113 * 2) + 1];
    DSD_MEMCPY(longest, "882:", 4);
    DSD_MEMSET(longest + 4, 'A', (size_t)111 * 2U);
    longest[4 + (111 * 2)] = '\0';
    dsd_static_ks_spec spec;
    check(dsd_static_ks_spec_parse(longest, &spec) == DSD_STATIC_KS_OK && spec.bit_count == 882U
              && spec.byte_count == 111U,
          "static 882 bits from 111 bytes");
    DSD_MEMSET(longest + 4, 'A', (size_t)112 * 2U);
    longest[4 + (112 * 2)] = '\0';
    check(dsd_static_ks_spec_parse(longest, &spec) == DSD_STATIC_KS_OK && spec.byte_count == 112U, "static 112 bytes");
    DSD_MEMSET(longest + 4, 'A', (size_t)113 * 2U);
    longest[4 + (113 * 2)] = '\0';
    check(dsd_static_ks_spec_parse(longest, &spec) == DSD_STATIC_KS_BAD_HEX, "static 113 bytes refused");

    check(dsd_static_ks_spec_parse(NULL, &spec) == DSD_STATIC_KS_EMPTY, "static NULL is empty");
    check(dsd_static_ks_spec_parse("8:F0", NULL) == DSD_STATIC_KS_INTERNAL, "static NULL output");

    check(dsd_static_ks_spec_parse("8:F0:2:3", &spec) == DSD_STATIC_KS_OK && spec.bit_count == 8U
              && spec.byte_count == 1U && spec.bytes[0] == 0xF0U && spec.frame_mode == 1 && spec.frame_off == 2U
              && spec.frame_step == 3U,
          "static window");
    check(dsd_static_ks_spec_parse("8:F0:2", &spec) == DSD_STATIC_KS_OK && spec.frame_step == 1U,
          "static default step 49 modulo the length");
    check(dsd_static_ks_spec_parse("49:123456789ABC8", &spec) == DSD_STATIC_KS_OK && spec.byte_count == 7U
              && spec.bytes[6] == 0x80U && spec.frame_mode == 0,
          "static odd final digit is a high nibble");
    check(dsd_static_ks_spec_parse(" 8 : F0 : 2 : 3 ", &spec) == DSD_STATIC_KS_OK && spec.frame_mode == 1
              && spec.frame_off == 2U && spec.frame_step == 3U,
          "static fields trimmed in place");
    check(dsd_static_ks_spec_parse("8:F 0", &spec) == DSD_STATIC_KS_OK && spec.bytes[0] == 0xF0U,
          "static inner blanks in the hex");
}

/* B14: a spec is read whole or refused by its own length (511 bytes at most), never cut to its first 511. */
static void
test_static_length(void) {
    char text[600];
    dsd_static_ks_spec spec;

    /* "8:F0", blanks inside the hex field, ":5": 511 bytes, read whole (the offset is the last thing in it). */
    DSD_MEMSET(text, 0, sizeof text);
    DSD_MEMCPY(text, "8:F0", 4);
    DSD_MEMSET(text + 4, ' ', 509U - 4U);
    DSD_MEMCPY(text + 509, ":5", 2);
    check(strlen(text) == 511U, "static 511-byte fixture");
    check(dsd_static_ks_spec_parse(text, &spec) == DSD_STATIC_KS_OK && spec.frame_mode == 1 && spec.frame_off == 5U,
          "static 511 bytes read whole");

    /* One blank more: 512 bytes. Cut to 511 it read as "8:F0" with no offset; whole, it is refused. */
    DSD_MEMSET(text, 0, sizeof text);
    DSD_MEMCPY(text, "8:F0", 4);
    DSD_MEMSET(text + 4, ' ', 510U - 4U);
    DSD_MEMCPY(text + 510, ":5", 2);
    check(strlen(text) == 512U, "static 512-byte fixture");
    check(dsd_static_ks_spec_parse(text, &spec) == DSD_STATIC_KS_TOO_LONG, "static 512 bytes refused");

    DSD_MEMSET(text, 'A', sizeof text - 1U);
    text[sizeof text - 1U] = '\0';
    check(dsd_static_ks_spec_parse(text, &spec) == DSD_STATIC_KS_TOO_LONG, "static 599 bytes refused");
    int reason = 0;
    check(dsd_vendor_key_check(DSD_VENDOR_KEY_STATIC, text, &reason) == -1 && reason == DSD_STATIC_KS_TOO_LONG,
          "check static too long");
}

static void
test_static_reason_texts(void) {
    static const char* const texts[DSD_STATIC_KS_REASON_COUNT] = {
        "",
        "keystream spec is empty",
        "expected bits:hex[:offset[:step]]",
        "too many ':' fields (max 4)",
        "length must be decimal 1..882 bits",
        "offset must be decimal bits",
        "step must be decimal bits",
        "step requires offset",
        "missing keystream hex bytes",
        "invalid hex bytes for keystream",
        "hex bytes shorter than requested bit length",
        "internal parser argument error",
        "a ':' field is empty",
        "longer than 511 characters",
    };
    for (int i = 0; i < DSD_STATIC_KS_REASON_COUNT; i++) {
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "static reason %d text", i);
        check_str(dsd_static_ks_reason_text(i), texts[i], label);
    }
    check_str(dsd_static_ks_reason_text(DSD_STATIC_KS_REASON_COUNT), "invalid keystream spec", "unknown reason");
    check_str(dsd_static_ks_reason_text(-1), "invalid keystream spec", "negative reason");
}

/* The one-call check: each kind, valid and refused, the static reason, and the input never written. */
static void
test_check(void) {
    static const struct {
        dsd_vendor_key_kind kind;
        const char* text;
        int rc;
        int reason;
    } rows[] = {
        {DSD_VENDOR_KEY_TYT_EP, k_vec_32, 0, 0},
        {DSD_VENDOR_KEY_TYT_EP, "zz", -1, 0},
        {DSD_VENDOR_KEY_TYT_AP, k_vec_32, 0, 0},
        {DSD_VENDOR_KEY_TYT_AP, k_vec_64, 0, 0},
        {DSD_VENDOR_KEY_TYT_AP, k_vec_48, -1, 0},
        {DSD_VENDOR_KEY_RETEVIS_AP, "736B9A9C5645288B 243AD5CB8701EF8A", 0, 0},
        {DSD_VENDOR_KEY_RETEVIS_AP, k_vec_66, -1, 0},
        {DSD_VENDOR_KEY_KENWOOD, " 0 ", 0, 0},
        {DSD_VENDOR_KEY_KENWOOD, "32768", -1, 0},
        {DSD_VENDOR_KEY_ANYTONE_BP, "0000FFFF", 0, 0},
        {DSD_VENDOR_KEY_ANYTONE_BP, "12345", -1, 0},
        {DSD_VENDOR_KEY_TYT_BP, "12 ", 0, 0},
        {DSD_VENDOR_KEY_TYT_BP, "-1", -1, 0},
        {DSD_VENDOR_KEY_STATIC, " 8 : F0 : 2 ", 0, DSD_STATIC_KS_OK},
        {DSD_VENDOR_KEY_STATIC, "49", -1, DSD_STATIC_KS_SHAPE},
        {DSD_VENDOR_KEY_STATIC, "8:F0:2:3x", -1, DSD_STATIC_KS_STEP},
        {DSD_VENDOR_KEY_STATIC, "8:AA::3", -1, DSD_STATIC_KS_EMPTY_FIELD},
        {DSD_VENDOR_KEY_KIND_COUNT, "1", -1, 0},
    };

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        char copy[128];
        DSD_SNPRINTF(copy, sizeof copy, "%s", rows[i].text);
        int reason = 99;
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "check kind %d \"%s\"", (int)rows[i].kind, rows[i].text);
        check(dsd_vendor_key_check(rows[i].kind, copy, &reason) == rows[i].rc && reason == rows[i].reason, label);
        DSD_SNPRINTF(label, sizeof label, "check kind %d \"%s\" leaves the input", (int)rows[i].kind, rows[i].text);
        check(strcmp(copy, rows[i].text) == 0, label);
        DSD_SNPRINTF(label, sizeof label, "check kind %d \"%s\" without a reason", (int)rows[i].kind, rows[i].text);
        check(dsd_vendor_key_check(rows[i].kind, copy, NULL) == rows[i].rc, label);
    }
    int reason = 99;
    check(dsd_vendor_key_check(DSD_VENDOR_KEY_KENWOOD, NULL, &reason) == -1 && reason == 0, "check NULL text");
    check(dsd_vendor_key_check(DSD_VENDOR_KEY_STATIC, NULL, &reason) == -1 && reason == DSD_STATIC_KS_EMPTY,
          "check NULL static text");
}

int
main(void) {
    test_phrases();
    test_tyt_ep();
    test_kenwood();
    test_hex16();
    test_static_reasons();
    test_static_length();
    test_static_reason_texts();
    test_check();
    if (g_failures == 0) {
        printf("VENDOR_KEY_GRAMMAR: OK\n");
    }
    return g_failures == 0 ? 0 : 1;
}
