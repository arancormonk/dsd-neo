// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_PROTOCOL_DMR_DMR_BLOCK_CRYPTO_H_
#define DSD_NEO_SRC_PROTOCOL_DMR_DMR_BLOCK_CRYPTO_H_

#include <stdint.h>
#include "dsd-neo/core/state_fwd.h"

/* What a zero-MI AES (ECB) packet may decrypt, in octets of dmr_pdu_sf. ECB turns each 16-octet block into plaintext
   as a whole, so one octet no check covered, or one never received, leaves all sixteen unverified. The payload decoders
   read from the keystream start (dmr_block_crypto_ctx::start) up to @p read_end; every block holding one of those
   octets must have been received whole and lie inside the octets the packet's checks cover: the CRC32's span
   [crc32_start, crc32_end) and, for a confirmed packet whose every block CRC-9 passed, the blocks' data octets
   [crc9_start, crc9_end). The caller fills it in after dmr_block_crypto_load_ctx(), which leaves it empty: nothing is
   covered and an ECB packet does not decrypt. The stream modes (RC4, DES-OFB, AES-OFB, Basic Privacy) work per octet
   and do not read it. */
typedef struct {
    int read_end;
    int crc32_start;
    int crc32_end;
    int crc9_start;
    int crc9_end;
} dmr_block_crypto_ecb_cover;

typedef struct {
    int alg;
    int kid;          /* effective: what actually decrypts */
    int signaled_kid; /* OTA: what gets printed */
    int mapped;       /* 1 when --dmr-tg-key-csv replaced the signaled id */
    int aes_key_loaded;
    int rkey_present; /* rkey is a key: imported (an imported zero included) or entered directly */
    int start;
    int end;
    unsigned long long mi;
    unsigned long long rkey;
    /* The Basic Privacy key index (ALG 0) the packet decrypts with: its destination's (dmr_block_crypto_load_ctx()) */
    unsigned long long bp_key;
    uint8_t aes_key[32];
    uint8_t rc4_iv[9];
    dmr_block_crypto_ecb_cover ecb;
} dmr_block_crypto_ctx;

/* `received_octets` is what the data blocks carried, CRC32 and pad octets included (data_byte_ctr). */
void dmr_block_crypto_load_ctx(const dsd_state* state, uint8_t slot, uint16_t received_octets,
                               dmr_block_crypto_ctx* ctx);
/* Whether @p ctx decrypts by AES-ECB (an AES ALG with MI 0): only then is its ecb cover read. */
int dmr_block_crypto_is_ecb(const dmr_block_crypto_ctx* ctx);
void dmr_block_crypto_print_info(const dmr_block_crypto_ctx* ctx, int show_keys);
uint8_t dmr_block_crypto_decrypt_payload(dsd_state* state, uint8_t slot, const dmr_block_crypto_ctx* ctx,
                                         int show_keys);

#endif /* DSD_NEO_SRC_PROTOCOL_DMR_DMR_BLOCK_CRYPTO_H_ */
