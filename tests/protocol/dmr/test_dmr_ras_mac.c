// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The DMR RAS keyed check under the default access key (dmr_ras_mac.h): the permutation the key selects, the eight
 * distinct RAS CSBKs of a Capacity Max control channel (system 2101, the received 10 data and 2 CRC octets), and
 * made-up PI header and voice LC header vectors. */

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
        // Under another burst type's mask, or as a type the keyed check does not cover, it does not.
        CHECK("PI mask", !dmr_ras_mac_verifies(0x00, k_capmax_csbks[i], field16(k_capmax_csbks[i], 0x6969U)));
        static const uint8_t uncovered[] = {0x02, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xEB};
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
    CHECK("VLC as terminator", !dmr_ras_mac_verifies(0x02, k_vlc_clear, field24(k_vlc_clear, 0x969696U)));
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

int
main(void) {
    int failed = 0;
    failed |= test_permutation();
    failed |= test_capmax_csbks();
    failed |= test_made_up_vectors();
    if (failed == 0) {
        printf("DMR_RAS_MAC: OK\n");
    }
    return failed;
}
