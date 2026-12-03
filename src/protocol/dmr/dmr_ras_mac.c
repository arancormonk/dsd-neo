// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The DMR RAS keyed check under the default access key (dmr_ras_mac.h). */

#include "dmr_ras_mac.h"

#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/fec/rs_12_9.h>
#include <stddef.h>
#include <stdint.h>

enum { RAS_MAC_OCTETS = 13, RAS_MAC_BITS = RAS_MAC_OCTETS * 8 };

/* Selected by the key's low 32 bits S = 0xBC4AE2EC: the positions 0..103 stand in a ring; from the current place, step
   S mod (positions left) further, take that position as the next output bit and remove it, and go on from the position
   that followed it. Fixed by the fixed key, so it is a table; the unit test derives it again. */
const uint8_t dmr_ras_mac_default_order[RAS_MAC_BITS] = {
    28, 76, 87, 82, 45, 47, 99,  44, 23, 29, 49, 38, 75,  17, 94, 70, 86, 72, 14, 68, 60, 9,   50, 26,  88, 1,
    37, 85, 93, 77, 18, 56, 100, 90, 34, 13, 81, 19, 69,  55, 24, 10, 0,  65, 74, 58, 96, 103, 35, 102, 16, 46,
    3,  22, 52, 51, 7,  42, 12,  61, 89, 78, 59, 32, 41,  15, 30, 11, 97, 95, 27, 33, 67, 48,  63, 21,  98, 39,
    53, 2,  20, 66, 8,  83, 4,   36, 84, 57, 31, 64, 101, 25, 71, 79, 6,  43, 91, 80, 62, 54,  73, 5,   40, 92};

/* @p data's @p data_len octets, then the key's top octets to make 13, reordered by the key's permutation. */
static void
ras_mac_permuted_bits(const uint8_t* data, size_t data_len, uint8_t bits[RAS_MAC_BITS]) {
    uint8_t input[RAS_MAC_OCTETS];
    for (size_t i = 0; i < RAS_MAC_OCTETS; i++) {
        input[i] = i < data_len ? data[i] : (uint8_t)(DMR_RAS_MAC_DEFAULT_KEY >> (48U - 8U * (i - data_len)));
    }
    for (size_t i = 0; i < RAS_MAC_BITS; i++) {
        const uint8_t from = dmr_ras_mac_default_order[i];
        bits[i] = (uint8_t)((input[from / 8U] >> (7U - from % 8U)) & 1U);
    }
}

uint16_t
dmr_ras_mac_type0(const uint8_t* data) {
    if (data == NULL) {
        return 0U;
    }
    uint8_t bits[RAS_MAC_BITS];
    ras_mac_permuted_bits(data, 10U, bits);
    return dsd_crc_ccitt16_bits(bits, RAS_MAC_BITS);
}

uint32_t
dmr_ras_mac_type1(const uint8_t* lc) {
    if (lc == NULL) {
        return 0U;
    }
    uint8_t bits[RAS_MAC_BITS];
    uint8_t octets[RAS_MAC_OCTETS];
    uint8_t parity[RS_12_9_CHECKSUMSIZE];
    ras_mac_permuted_bits(lc, 9U, bits);
    dsd_pack_bits_to_bytes(bits, sizeof bits, octets, sizeof octets, RAS_MAC_OCTETS);
    if (rs_12_9_shortened_parity(octets, sizeof octets, parity) == 0) {
        return 0U;
    }
    return ((uint32_t)parity[0] << 16) | ((uint32_t)parity[1] << 8) | (uint32_t)parity[2];
}

int
dmr_ras_mac_verifies(uint8_t databurst, const uint8_t* payload, uint32_t received_check) {
    if (payload == NULL) {
        return 0;
    }
    // Octet 1 is the PI header's MFID and the CSBK's or LC's FID: the check is known on Motorola's PI and on standard
    // and Motorola CSBKs and voice LCs only.
    const uint8_t fid = payload[1];
    switch (databurst) {
        case 0x00: // Motorola PI header
            return fid == 0x10 && received_check == (uint32_t)dmr_ras_mac_type0(payload);
        case 0x03: // CSBK
            return (fid == 0x00 || fid == 0x10) && received_check == (uint32_t)dmr_ras_mac_type0(payload);
        case 0x01: // voice LC header
            return (fid == 0x00 || fid == 0x10) && received_check == dmr_ras_mac_type1(payload);
        default: return 0;
    }
}
