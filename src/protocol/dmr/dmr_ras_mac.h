// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The keyed check of a DMR RAS (Restricted Access to System) burst under the one default access key that Capacity Max
 * systems have been seen to use. Protocol-internal; stateless and safe on any thread.
 *
 * A RAS system replaces a burst's standard check with one keyed by the system's access key. The key's top octets are
 * appended to the burst's payload octets, giving 13 octets, whose 104 bits are reordered by a permutation the key
 * selects; the check is then computed over the reordered bits. Two layouts are confirmed on air under the default key:
 * - type 0, CRC-CCITT of the reordered 10 payload octets and 3 key octets: CSBK (mask A5A5), the Motorola PI header
 *   (mask 6969) and the data header (mask CCCC; seen on response and confirmed headers, issue #1139);
 * - type 1, RS(16,13) parity (the RS(12,9) generator, shortened to 13 data octets) of the reordered 9 LC octets and 4
 *   key octets: voice LC header (mask 969696) and terminator LC (mask 999999; seen on voice and data terminators of
 *   FID 0x00, issue #1139).
 * MBC headers, USBD and confirmed rate-1/2 blocks may use the same scheme, but none is confirmed on air, so none is
 * checked here; neither is the 5-bit embedded LC check, too short to verify anything.
 */

#ifndef DSD_NEO_SRC_PROTOCOL_DMR_DMR_RAS_MAC_H_
#define DSD_NEO_SRC_PROTOCOL_DMR_DMR_RAS_MAC_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The default access key (56 bits). The permutation is selected by its low 32 bits. */
#define DMR_RAS_MAC_DEFAULT_KEY UINT64_C(0x6DF241BC4AE2EC)

/* The bit permutation the default key selects: output bit i is input bit dmr_ras_mac_default_order[i] (bit 0 is the
   most significant bit of octet 0). */
extern const uint8_t dmr_ras_mac_default_order[104];

/* The type-0 keyed check of @p data (10 octets) under the default key, before the burst's data-type mask. */
uint16_t dmr_ras_mac_type0(const uint8_t* data);

/* The type-1 keyed check of @p lc (9 octets) under the default key, before the burst's data-type mask. */
uint32_t dmr_ras_mac_type1(const uint8_t* lc);

/*
 * 1 iff burst type @p databurst is one whose keyed layout is confirmed (PI 0x00 of MFID 0x10, voice LC header 0x01 and
 * CSBK 0x03 of FID 0x00 or 0x10, terminator LC 0x02 of FID 0x00, octet 1 of @p payload; data header 0x06 of a format
 * the standard defines, DPF 0..3, 13 or 14 in octet 0) and @p received_check, the burst's check field with its
 * data-type mask removed, equals the default key's check of the first 10 (type 0) or 9 (type 1) of @p payload's 12
 * octets. 0 for every other type and for a NULL @p payload. It is
 * the caller's job to try only a RAS signature burst (dmr_ras_signature()).
 */
int dmr_ras_mac_verifies(uint8_t databurst, const uint8_t* payload, uint32_t received_check);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_PROTOCOL_DMR_DMR_RAS_MAC_H_ */
