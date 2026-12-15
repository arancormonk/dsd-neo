// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Hytera OTA Encrypt: the cipher on a 96-bit DMR signalling burst (BPTC(196,96) payload).
 *
 * A burst of data type @c t carries L payload octets (9 for a voice LC header or terminator, whose RS(12,9) parity
 * follows; 10 for the CRC-CCITT types) and its 12 - L check octets Q. With S = RC4(K, 80) for the 16-octet key K:
 * the payload is XORed with RC4(K || Q, L), Q with S[(t + j) mod 16], each octet i is rotated left by S[16 + i] mod 8
 * bits and the 96 bits left by (S[29] * 256 + S[28]) mod 96. The decrypted burst carries its own standard check, which
 * is the only evidence the key was right. Implemented in `src/crypto/hytera_ota.c`.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CRYPTO_HYTERA_OTA_H_
#define DSD_NEO_INCLUDE_DSD_NEO_CRYPTO_HYTERA_OTA_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Octets in a Hytera OTA key. */
#define DSD_HYTERA_OTA_KEY_BYTES 16U

/** @brief The key's schedule: the check masks and the rotations (key material: wipe it after use). */
typedef struct {
    uint8_t check_mask[16]; /**< S[0..15]: the check octets' masks, indexed by (data type + octet) mod 16 */
    uint8_t byte_rot[12];   /**< S[16 + i] mod 8: octet i's rotation */
    uint8_t block_rot;      /**< (S[29] * 256 + S[28]) mod 96: the whole burst's rotation */
} dsd_hytera_ota_schedule;

/**
 * @brief Derive @p out from @p key. Returns 0, or -1 for a NULL argument.
 */
int dsd_hytera_ota_schedule_init(const uint8_t key[DSD_HYTERA_OTA_KEY_BYTES], dsd_hytera_ota_schedule* out);

/**
 * @brief Decrypt the 12 octets @p in of a burst of data type @p data_type (0..15) into @p out (which may not alias
 * @p in). Returns 0, or -1 for a NULL argument or a data type above 15, with @p out zeroed when it is not NULL.
 */
int dsd_hytera_ota_decrypt96(const uint8_t key[DSD_HYTERA_OTA_KEY_BYTES], uint8_t data_type, const uint8_t in[12],
                             uint8_t out[12]);

/**
 * @brief Encrypt: the inverse of dsd_hytera_ota_decrypt96(), with the same arguments and results.
 */
int dsd_hytera_ota_encrypt96(const uint8_t key[DSD_HYTERA_OTA_KEY_BYTES], uint8_t data_type, const uint8_t in[12],
                             uint8_t out[12]);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_CRYPTO_HYTERA_OTA_H_ */
