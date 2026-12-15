// SPDX-License-Identifier: ISC
#ifndef DSD_NEO_SRC_CRYPTO_PC4_INTERNAL_H_
#define DSD_NEO_SRC_CRYPTO_PC4_INTERNAL_H_

#include <stddef.h>
#include <stdint.h>

/* Build the TYT AP schedule for @p key aside and install it whole (the TYT EP keystream is not touched). */
void pc4_tyt_set_key(const unsigned char* key, size_t key_len);
void pc4_tyt_decrypt_frame49(short frame_bits[49]);
/* Store the TYT EP keystream's 49 bits, kept apart from the TYT AP schedule and its frame scratch. */
void pc4_tyt_set_static_keystream(const uint8_t bits[49]);
void pc4_tyt_apply_static_keystream(char frame_bits[49]);
/* Wipe the TYT AP key schedule and the TYT EP keystream (dmr_vendor_key_contexts_wipe()). */
void pc4_tyt_context_wipe(void);
void pc4_kirisun_generate_keystream(const uint8_t key[32], uint64_t initial_state, uint8_t output[126]);

#endif /* DSD_NEO_SRC_CRYPTO_PC4_INTERNAL_H_ */
