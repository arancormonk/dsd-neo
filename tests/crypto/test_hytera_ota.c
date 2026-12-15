// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Hytera OTA Encrypt on 96-bit signalling bursts (<dsd-neo/crypto/hytera_ota.h>), against the known-key vectors
 * published in dsd-fme issue #373 (key 00..01) and dsd-fme's hytera_ota_unit_testing() ciphertexts (key
 * 17BFE59B29A06136FB7D3811FD1A4904), both public test keys. Each decrypted burst passes its ETSI check (RS(12,9) or
 * CRC-CCITT with the data type's mask) and each on-air one fails it; encryption gives back the on-air octets. A wrong
 * key or data type fails the check.
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/crypto/hytera_ota.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dmr_rs_test_encoder.h"

static int g_failed;

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            DSD_FPRINTF(stderr, "FAIL line %d: %s\n", __LINE__, #cond);                                                \
            g_failed = 1;                                                                                              \
        }                                                                                                              \
    } while (0)

static const uint8_t k_key1[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
static const uint8_t k_key2[16] = {0x17, 0xBF, 0xE5, 0x9B, 0x29, 0xA0, 0x61, 0x36,
                                   0xFB, 0x7D, 0x38, 0x11, 0xFD, 0x1A, 0x49, 0x04};

static int
hex_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static int
hex12(const char* hex, uint8_t out[12]) {
    for (size_t i = 0; i < 12U; i++) {
        const int hi = hex_nibble(hex[2U * i]);
        const int lo = hex_nibble(hex[2U * i + 1U]);
        if (hi < 0 || lo < 0) {
            return 0;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return hex[24] == '\0';
}

/* CRC-CCITT over the first ten octets, as the DMR burst decoder computes it (init 0, inverted). */
static uint16_t
crc_ccitt80(const uint8_t b[12]) {
    uint16_t crc = 0U;
    for (unsigned int k = 0U; k < 80U; k++) {
        const unsigned int bit = ((unsigned int)b[k / 8U] >> (7U - k % 8U)) & 1U;
        if ((((unsigned int)crc >> 15) & 1U) ^ bit) {
            crc = (uint16_t)((crc << 1) ^ 0x1021U);
        } else {
            crc = (uint16_t)(crc << 1);
        }
    }
    return (uint16_t)(crc ^ 0xFFFFU);
}

/* The burst's standard check with the data type's mask: RS(12,9) for a voice LC header (0x969696) or terminator
   (0x999999), CRC-CCITT for PI (0x6969), CSBK (0xA5A5) and data header (0xCCCC). */
static int
burst_check_passes(uint8_t type, const uint8_t b[12]) {
    if (type == 1U || type == 2U) {
        uint8_t par[3];
        dmr_test_encode_rs_12_9(b, par);
        const uint8_t mask = type == 1U ? 0x96U : 0x99U;
        return (uint8_t)(par[0] ^ mask) == b[9] && (uint8_t)(par[1] ^ mask) == b[10]
               && (uint8_t)(par[2] ^ mask) == b[11];
    }
    uint16_t mask = 0U;
    switch (type) {
        case 0: mask = 0x6969U; break;
        case 3: mask = 0xA5A5U; break;
        case 6: mask = 0xCCCCU; break;
        default: return 0;
    }
    return (uint16_t)(crc_ccitt80(b) ^ mask) == (uint16_t)(((unsigned int)b[10] << 8) | b[11]);
}

typedef struct {
    const uint8_t* key;
    uint8_t type;
    const char* air;
    const char* plain;
} vector;

static const vector k_vectors[] = {
    /* dsd-fme issue #373, key 00..01 */
    {k_key1, 3U, "8D1457798E2A2050F8269143", "BD00C0160000010003E85900"},
    {k_key1, 3U, "7392E576C53360FA48F3223F", "BD00C0150000010003E88182"},
    {k_key1, 6U, "0020A10E8819AA8601C9E105", "82950000010003E88700C7EE"},
    {k_key1, 6U, "BB6083A61F2726018C582255", "3F6801020000000000003EF3"},
    {k_key1, 1U, "32486461F9F4158408F1D095", "0010400000010003E803C100"},
    {k_key1, 0U, "71CDD802D115446728927A5F", "2110019932DC7E0000018BB6"},
    {k_key1, 2U, "BD16405A14DDA570C3CD5225", "0010400000010003E80CCE0F"},
    /* dsd-fme hytera_ota_unit_testing(), key 17BF..4904 */
    {k_key2, 0U, "2CA5F7B049C350664CF09E4E", "211003786B922F0003E878FF"},
    {k_key2, 1U, "DE4998491FE4DA822D5D5568", "0000000003E800038452CF72"},
    {k_key2, 2U, "012F658C3F2A70A8D4766A95", "0000000003E80003845DC07D"},
    {k_key2, 3U, "1053505ED9B4FF091B36A5C3", "BD00C0100003E8000384CC40"},
    {k_key2, 6U, "CBA5DA41F9FB252CA859FF89", "82310003E800038481001CBB"},
};

static void
test_schedules(void) {
    static const uint8_t rot1[12] = {2, 2, 2, 2, 5, 4, 0, 6, 7, 0, 2, 4};
    static const uint8_t rot2[12] = {4, 0, 2, 0, 7, 4, 5, 6, 5, 7, 7, 1};
    static const uint8_t mask1[16] = {0x03, 0x3C, 0x4E, 0x28, 0x44, 0x4D, 0x07, 0xBD,
                                      0x98, 0x7E, 0x15, 0x59, 0x95, 0x33, 0xDA, 0x9C};
    static const uint8_t mask2[16] = {0x71, 0x86, 0x1A, 0xA7, 0x57, 0x22, 0x83, 0xC5,
                                      0xBF, 0x21, 0x79, 0xBA, 0x1D, 0x3F, 0xEF, 0x06};
    dsd_hytera_ota_schedule s;
    CHECK(dsd_hytera_ota_schedule_init(k_key1, &s) == 0);
    CHECK(memcmp(s.check_mask, mask1, sizeof mask1) == 0);
    CHECK(memcmp(s.byte_rot, rot1, sizeof rot1) == 0);
    CHECK(s.block_rot == 43U);
    CHECK(dsd_hytera_ota_schedule_init(k_key2, &s) == 0);
    CHECK(memcmp(s.check_mask, mask2, sizeof mask2) == 0);
    CHECK(memcmp(s.byte_rot, rot2, sizeof rot2) == 0);
    CHECK(s.block_rot == 5U);
    CHECK(dsd_hytera_ota_schedule_init(NULL, &s) == -1);
    CHECK(dsd_hytera_ota_schedule_init(k_key1, NULL) == -1);
}

static void
test_vectors(void) {
    for (size_t i = 0; i < sizeof k_vectors / sizeof k_vectors[0]; i++) {
        const vector* v = &k_vectors[i];
        uint8_t air[12] = {0};
        uint8_t plain[12] = {0};
        uint8_t out[12] = {0};
        CHECK(hex12(v->air, air) && hex12(v->plain, plain));
        CHECK(!burst_check_passes(v->type, air));
        CHECK(burst_check_passes(v->type, plain));
        CHECK(dsd_hytera_ota_decrypt96(v->key, v->type, air, out) == 0);
        if (memcmp(out, plain, sizeof out) != 0) {
            DSD_FPRINTF(stderr, "vector %zu: decrypt mismatch\n", i);
            g_failed = 1;
        }
        CHECK(dsd_hytera_ota_encrypt96(v->key, v->type, plain, out) == 0);
        if (memcmp(out, air, sizeof out) != 0) {
            DSD_FPRINTF(stderr, "vector %zu: encrypt mismatch\n", i);
            g_failed = 1;
        }
        /* The other key, and every other data type, give output that fails the check: the vector's own type's, and the
           type it was decrypted as, where that type has a check here (0, 1, 2, 3 and 6). */
        const uint8_t* other = v->key == k_key1 ? k_key2 : k_key1;
        CHECK(dsd_hytera_ota_decrypt96(other, v->type, air, out) == 0);
        CHECK(!burst_check_passes(v->type, out));
        for (uint8_t t = 0U; t < 16U; t++) {
            if (t == v->type) {
                continue;
            }
            CHECK(dsd_hytera_ota_decrypt96(v->key, t, air, out) == 0);
            CHECK(!burst_check_passes(v->type, out));
            CHECK(!burst_check_passes(t, out));
        }
    }
}

/* The cipher is the same for every data type: a round trip holds for each of 0..15. */
static void
test_round_trip_every_type(void) {
    static const uint8_t p[12] = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0, 0x0F, 0x1E, 0x2D, 0x3C};
    for (uint8_t t = 0U; t < 16U; t++) {
        uint8_t c[12];
        uint8_t back[12];
        CHECK(dsd_hytera_ota_encrypt96(k_key2, t, p, c) == 0);
        CHECK(memcmp(c, p, sizeof c) != 0);
        CHECK(dsd_hytera_ota_decrypt96(k_key2, t, c, back) == 0);
        CHECK(memcmp(back, p, sizeof back) == 0);
    }
}

static void
test_refusals(void) {
    uint8_t in[12] = {0};
    uint8_t out[12];
    DSD_MEMSET(out, 0xEE, sizeof out);
    CHECK(dsd_hytera_ota_decrypt96(k_key1, 16U, in, out) == -1);
    CHECK(out[0] == 0U && out[11] == 0U);
    DSD_MEMSET(out, 0xEE, sizeof out);
    CHECK(dsd_hytera_ota_encrypt96(NULL, 1U, in, out) == -1);
    CHECK(out[0] == 0U && out[11] == 0U);
    CHECK(dsd_hytera_ota_decrypt96(k_key1, 1U, NULL, out) == -1);
    CHECK(dsd_hytera_ota_decrypt96(k_key1, 1U, in, NULL) == -1);
}

int
main(void) {
    test_schedules();
    test_vectors();
    test_round_trip_every_type();
    test_refusals();
    if (g_failed == 0) {
        (void)printf("HYTERA_OTA: OK\n");
    }
    return g_failed;
}
