// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The DMR RAS keyed check under the default access key (dmr_ras_mac.h): the permutation the key selects, the eight
 * distinct RAS CSBKs of a Capacity Max control channel (system 2101, the received 10 data and 2 CRC octets), and
 * made-up PI header, voice LC header, data header and terminator LC vectors. */

#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/safe_api.h>
#include <stdint.h>
#include <stdio.h>
#include "dmr_ras_mac.h"

static int
check(int ok, const char* expression, const char* tag, int line) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL line %d (%s): %s\n", line, tag, expression);
    }
    return !ok;
}

#define CHECK(tag, expression) (failed |= check((expression), #expression, (tag), __LINE__))

/* As received: every one fails the standard CRC (mask A5A5) and carries R = 4. */
static const uint8_t k_capmax_csbks[8][12] = {
    {0x99, 0x00, 0x09, 0x00, 0xF6, 0x84, 0x07, 0x00, 0x00, 0x00, 0x00, 0xC8}, // C_ALOHA, FID 0x00
    {0x99, 0x10, 0x09, 0x00, 0xF6, 0x84, 0x05, 0x00, 0x00, 0x00, 0x16, 0xA3}, // C_ALOHA, FID 0x10
    {0xA8, 0x00, 0x34, 0x20, 0x56, 0x84, 0x07, 0xC0, 0x00, 0x49, 0x8C, 0xB4},
    {0xA8, 0x00, 0x34, 0x20, 0x76, 0x84, 0x07, 0xC0, 0x00, 0x60, 0xA3, 0x86},
    {0xA8, 0x00, 0x34, 0x20, 0x96, 0x84, 0x07, 0xC0, 0x00, 0x26, 0xC1, 0x17},
    {0xA8, 0x00, 0x34, 0x20, 0xB6, 0x84, 0x07, 0xC0, 0x00, 0x25, 0xAC, 0x8E},
    {0xA8, 0x00, 0x34, 0x21, 0x56, 0x84, 0x07, 0xC0, 0x00, 0x51, 0xD6, 0x54},
    {0xA8, 0x00, 0x34, 0x21, 0x96, 0x84, 0x07, 0xC0, 0x00, 0x40, 0xEE, 0xC9},
};

/* Made-up vectors, not from any system, with check fields computed by an independent reference implementation of the
   keyed check (written from the algorithm and confirmed on received bursts):
   - PI header: ALG 0x21, MFID 0x10, key 5, MI 0x12345678, group 2002; mask 6969;
   - voice LC headers: group 2002 from 1001, service options 0x00 and 0x40, and a Motorola one (FID 0x10), group 3003
     from 4004; mask 969696;
   - the same PI and clear voice LC, and the first CSBK, keyed with another key (0x0123456789ABCD). */
static const uint8_t k_pi[12] = {0x21, 0x10, 0x05, 0x12, 0x34, 0x56, 0x78, 0x00, 0x07, 0xD2, 0xDB, 0xB9};
static const uint8_t k_vlc_clear[12] = {0x00, 0x00, 0x00, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0x27, 0xAB, 0x0B};
static const uint8_t k_vlc_enc[12] = {0x00, 0x00, 0x40, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0xA7, 0x75, 0xDC};
static const uint8_t k_vlc_moto[12] = {0x00, 0x10, 0x00, 0x00, 0x0B, 0xBB, 0x00, 0x0F, 0xA4, 0x33, 0x81, 0x06};
static const uint8_t k_pi_other_key[12] = {0x21, 0x10, 0x05, 0x12, 0x34, 0x56, 0x78, 0x00, 0x07, 0xD2, 0xAE, 0x0E};
static const uint8_t k_vlc_other_key[12] = {0x00, 0x00, 0x00, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0x9C, 0xF5, 0x49};
static const uint8_t k_csbk_other_key[12] = {0x99, 0x00, 0x09, 0x00, 0xF6, 0x84, 0x07, 0x00, 0x00, 0x00, 0xC1, 0x7F};

/* Made-up data headers (mask CCCC) between 1001 and 2002, SAP 4, one of each format the standard defines, then the
   confirmed one as a reserved (4, 12) and a proprietary (15, MFID 0x10) format and keyed with the other key; and
   terminator LCs (mask 999999): a voice terminator (group 2002 from 1001) and a data terminator (TD_LC) of FID 0x00,
   the voice one under the Motorola and FID 0x08 FIDs, and under the other key. Same reference implementation. */
static const struct {
    const char* tag;
    uint8_t bytes[12];
    int verifies;
} k_headers[] = {
    {"UDT header", {0x00, 0x00, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x01, 0x01, 0x54, 0x85}, 1},
    {"response header", {0x01, 0x40, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0x00, 0x0D, 0x87, 0x6D}, 1},
    {"unconfirmed header", {0x02, 0x40, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x83, 0x00, 0xA1, 0xDD}, 1},
    {"confirmed header", {0x43, 0x40, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x83, 0x58, 0xC7, 0x97}, 1},
    {"short data defined header", {0x0D, 0x40, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x02, 0x01, 0xB2, 0x1B}, 1},
    {"short data raw header", {0x0E, 0x40, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x02, 0x01, 0x00, 0x59}, 1},
    {"reserved DPF 4 header", {0x44, 0x40, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x83, 0x58, 0x35, 0x51}, 0},
    {"reserved DPF 12 header", {0x4C, 0x40, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x83, 0x58, 0x9C, 0xF0}, 0},
    {"proprietary header", {0x0F, 0x10, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x83, 0x58, 0x09, 0xB5}, 0},
    {"header other key", {0x43, 0x40, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x83, 0x58, 0x4A, 0x78}, 0},
};

static const struct {
    const char* tag;
    uint8_t bytes[12];
    int verifies;
} k_terminators[] = {
    {"voice terminator", {0x00, 0x00, 0x00, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0x28, 0xA4, 0x04}, 1},
    {"data terminator", {0x30, 0x00, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x08, 0x43, 0xB4, 0x95}, 1},
    {"Motorola terminator", {0x00, 0x10, 0x00, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0xA3, 0x16, 0x83}, 0},
    {"FID 0x08 terminator", {0x00, 0x08, 0x00, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0x33, 0x22, 0xFE}, 0},
    {"terminator other key", {0x00, 0x00, 0x00, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0x93, 0xFA, 0x46}, 0},
};

static uint32_t
field16(const uint8_t bytes[12], uint16_t mask) {
    return (((uint32_t)bytes[10] << 8) | bytes[11]) ^ mask;
}

static uint32_t
field24(const uint8_t bytes[12], uint32_t mask) {
    return (((uint32_t)bytes[9] << 16) | ((uint32_t)bytes[10] << 8) | bytes[11]) ^ mask;
}

/* The permutation, derived again from the key's low 32 bits: a ring of positions, step seed mod (positions left) from
   the current place, take and remove that position, go on from the one that followed it. */
static int
test_permutation(void) {
    int failed = 0;
    const uint32_t seed = (uint32_t)(DMR_RAS_MAC_DEFAULT_KEY & 0xFFFFFFFFU);
    uint8_t ring[104];
    for (size_t i = 0; i < sizeof ring; i++) {
        ring[i] = (uint8_t)i;
    }
    size_t left = sizeof ring;
    size_t place = 0;
    for (size_t i = 0; i < 104U; i++) {
        const size_t at = (place + seed % left) % left;
        CHECK("permutation", dmr_ras_mac_default_order[i] == ring[at]);
        DSD_MEMMOVE(&ring[at], &ring[at + 1U], left - at - 1U);
        left--;
        place = left > 0U ? at % left : 0U;
    }
    return failed;
}

static int
test_capmax_csbks(void) {
    int failed = 0;
    for (size_t i = 0; i < 8U; i++) {
        uint8_t bits[80];
        dsd_unpack_bytes_to_bits(k_capmax_csbks[i], 10U, bits, sizeof bits, 10U);
        CHECK("standard CRC fails", dsd_crc_ccitt16_bits(bits, 80U) != field16(k_capmax_csbks[i], 0xA5A5U));
        CHECK("keyed check", dmr_ras_mac_type0(k_capmax_csbks[i]) == field16(k_capmax_csbks[i], 0xA5A5U));
        CHECK("CSBK verifies", dmr_ras_mac_verifies(0x03, k_capmax_csbks[i], field16(k_capmax_csbks[i], 0xA5A5U)));
        // Under another burst type's mask, or as a type the keyed check does not cover, it does not; nor as a data
        // header, whose format these octets would make a reserved one (DPF 9, 8).
        CHECK("as a data header", !dmr_ras_mac_verifies(0x06, k_capmax_csbks[i], field16(k_capmax_csbks[i], 0xA5A5U)));
        CHECK("PI mask", !dmr_ras_mac_verifies(0x00, k_capmax_csbks[i], field16(k_capmax_csbks[i], 0x6969U)));
        static const uint8_t uncovered[] = {0x04, 0x05, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xEB};
        for (size_t t = 0; t < sizeof uncovered; t++) {
            CHECK("uncovered type",
                  !dmr_ras_mac_verifies(uncovered[t], k_capmax_csbks[i], field16(k_capmax_csbks[i], 0xA5A5U)));
        }
        // Any one payload bit changed: the check is a CRC over a reordering of the same bits.
        for (size_t bit = 0; bit < 80U; bit++) {
            uint8_t flipped[12];
            DSD_MEMCPY(flipped, k_capmax_csbks[i], sizeof flipped);
            flipped[bit / 8U] ^= (uint8_t)(0x80U >> (bit % 8U));
            CHECK("flipped payload bit", !dmr_ras_mac_verifies(0x03, flipped, field16(flipped, 0xA5A5U)));
        }
        // Any one check bit changed.
        for (unsigned bit = 0; bit < 16U; bit++) {
            CHECK("flipped check bit",
                  !dmr_ras_mac_verifies(0x03, k_capmax_csbks[i], field16(k_capmax_csbks[i], 0xA5A5U) ^ (1U << bit)));
        }
    }
    return failed;
}

static int
test_made_up_vectors(void) {
    int failed = 0;
    CHECK("PI verifies", dmr_ras_mac_verifies(0x00, k_pi, field16(k_pi, 0x6969U)));
    CHECK("PI as CSBK mask", !dmr_ras_mac_verifies(0x00, k_pi, field16(k_pi, 0xA5A5U)));
    CHECK("clear VLC verifies", dmr_ras_mac_verifies(0x01, k_vlc_clear, field24(k_vlc_clear, 0x969696U)));
    CHECK("encrypted VLC verifies", dmr_ras_mac_verifies(0x01, k_vlc_enc, field24(k_vlc_enc, 0x969696U)));
    CHECK("Motorola VLC verifies", dmr_ras_mac_verifies(0x01, k_vlc_moto, field24(k_vlc_moto, 0x969696U)));
    CHECK("VLC type 1 value", dmr_ras_mac_type1(k_vlc_clear) == 0xB13D9DU);
    // Received as a terminator, a voice LC header's check field is unmasked with the terminator's mask.
    CHECK("VLC as terminator", !dmr_ras_mac_verifies(0x02, k_vlc_clear, field24(k_vlc_clear, 0x999999U)));
    CHECK("VLC under terminator mask", !dmr_ras_mac_verifies(0x01, k_vlc_clear, field24(k_vlc_clear, 0x999999U)));
    CHECK("PI other key", !dmr_ras_mac_verifies(0x00, k_pi_other_key, field16(k_pi_other_key, 0x6969U)));
    CHECK("VLC other key", !dmr_ras_mac_verifies(0x01, k_vlc_other_key, field24(k_vlc_other_key, 0x969696U)));
    CHECK("CSBK other key", !dmr_ras_mac_verifies(0x03, k_csbk_other_key, field16(k_csbk_other_key, 0xA5A5U)));
    for (size_t bit = 0; bit < 72U; bit++) {
        uint8_t flipped[12];
        DSD_MEMCPY(flipped, k_vlc_clear, sizeof flipped);
        flipped[bit / 8U] ^= (uint8_t)(0x80U >> (bit % 8U));
        CHECK("VLC flipped LC bit", !dmr_ras_mac_verifies(0x01, flipped, field24(flipped, 0x969696U)));
    }
    // A matching check on another vendor's FID (or a PI of another MFID) is not promoted.
    static const uint8_t other_fids[] = {0x08, 0x0A, 0x68};
    for (size_t i = 0; i < sizeof other_fids; i++) {
        uint8_t csbk[12];
        uint8_t vlc[12];
        uint8_t pi[12];
        DSD_MEMCPY(csbk, k_capmax_csbks[1], sizeof csbk);
        DSD_MEMCPY(vlc, k_vlc_clear, sizeof vlc);
        DSD_MEMCPY(pi, k_pi, sizeof pi);
        csbk[1] = vlc[1] = pi[1] = other_fids[i];
        CHECK("CSBK other FID", !dmr_ras_mac_verifies(0x03, csbk, dmr_ras_mac_type0(csbk)));
        CHECK("VLC other FID", !dmr_ras_mac_verifies(0x01, vlc, dmr_ras_mac_type1(vlc)));
        CHECK("PI other MFID", !dmr_ras_mac_verifies(0x00, pi, dmr_ras_mac_type0(pi)));
    }
    uint8_t pi00[12];
    DSD_MEMCPY(pi00, k_pi, sizeof pi00);
    pi00[1] = 0x00;
    CHECK("PI MFID 0x00", !dmr_ras_mac_verifies(0x00, pi00, dmr_ras_mac_type0(pi00)));
    CHECK("NULL payload", !dmr_ras_mac_verifies(0x03, NULL, 0U));
    CHECK("NULL type 0", dmr_ras_mac_type0(NULL) == 0U);
    CHECK("NULL type 1", dmr_ras_mac_type1(NULL) == 0U);
    return failed;
}

/* Data headers and terminator LCs (issue #1139): the formats and FID the gate admits verify, the others do not, and
   no field under another burst type's mask or with one payload or check bit changed does. */
static int
test_headers_and_terminators(void) {
    int failed = 0;
    for (size_t i = 0; i < sizeof k_headers / sizeof k_headers[0]; i++) {
        const uint8_t* b = k_headers[i].bytes;
        CHECK(k_headers[i].tag, dmr_ras_mac_verifies(0x06, b, field16(b, 0xCCCCU)) == k_headers[i].verifies);
        CHECK(k_headers[i].tag, !dmr_ras_mac_verifies(0x06, b, field16(b, 0xA5A5U)));
        CHECK(k_headers[i].tag, !dmr_ras_mac_verifies(0x03, b, field16(b, 0xA5A5U)));
        if (!k_headers[i].verifies) {
            continue;
        }
        for (size_t bit = 0; bit < 96U; bit++) {
            uint8_t flipped[12];
            DSD_MEMCPY(flipped, b, sizeof flipped);
            flipped[bit / 8U] ^= (uint8_t)(0x80U >> (bit % 8U));
            CHECK("header flipped bit", !dmr_ras_mac_verifies(0x06, flipped, field16(flipped, 0xCCCCU)));
        }
    }
    for (size_t i = 0; i < sizeof k_terminators / sizeof k_terminators[0]; i++) {
        const uint8_t* b = k_terminators[i].bytes;
        CHECK(k_terminators[i].tag, dmr_ras_mac_verifies(0x02, b, field24(b, 0x999999U)) == k_terminators[i].verifies);
        CHECK(k_terminators[i].tag, !dmr_ras_mac_verifies(0x02, b, field24(b, 0x969696U)));
        CHECK(k_terminators[i].tag, !dmr_ras_mac_verifies(0x01, b, field24(b, 0x969696U)));
        if (!k_terminators[i].verifies) {
            continue;
        }
        for (size_t bit = 0; bit < 96U; bit++) {
            uint8_t flipped[12];
            DSD_MEMCPY(flipped, b, sizeof flipped);
            flipped[bit / 8U] ^= (uint8_t)(0x80U >> (bit % 8U));
            CHECK("terminator flipped bit", !dmr_ras_mac_verifies(0x02, flipped, field24(flipped, 0x999999U)));
        }
    }
    CHECK("terminator type 1 value", dmr_ras_mac_type1(k_terminators[0].bytes) == dmr_ras_mac_type1(k_vlc_clear));
    return failed;
}

int
main(void) {
    int failed = 0;
    failed |= test_permutation();
    failed |= test_capmax_csbks();
    failed |= test_made_up_vectors();
    failed |= test_headers_and_terminators();
    if (failed == 0) {
        printf("DMR_RAS_MAC: OK\n");
    }
    return failed;
}
