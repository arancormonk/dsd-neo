// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "dmr_block_crypto.h"
#include <dsd-neo/core/bp.h>
#include <dsd-neo/core/key_material.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/des.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/rc4.h>
#include <dsd-neo/runtime/colors.h>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/key_presence.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/secret_redaction.h"

enum {
    DMR_BLOCK_CRYPTO_STREAM_BYTES = 129 * 24,
    DMR_AES_BLOCK_BYTES = 16,
    DMR_AES_OFB_DISCARD_BYTES = 16,
};

static unsigned long long
dmr_block_rkey_at(const dsd_state* state, int index) {
    const int capacity = (int)(sizeof(state->rkey_array) / sizeof(state->rkey_array[0]));
    if (state == NULL || index < 0 || index >= capacity) {
        return 0ULL;
    }
    return state->rkey_array[index];
}

static void
dmr_block_store_u64_be(unsigned long long value, uint8_t* out) {
    for (int i = 0; i < 8; i++) {
        out[i] = (uint8_t)((value >> (56 - (i * 8))) & 0xFFU);
    }
}

// Returns whether a key @p words segments wide was loaded: the key ID's imported one (present by its import flags, an
// all-zero key included), else the direct K1..K4 key. 0 words (no AES ALG) loads nothing usable.
static int
dmr_block_load_aes_key(const dsd_state* state, int key_id, unsigned int words, uint8_t aes_key[32]) {
    unsigned long long parts[4] = {
        dmr_block_rkey_at(state, key_id + 0x000),
        dmr_block_rkey_at(state, key_id + 0x101),
        dmr_block_rkey_at(state, key_id + 0x201),
        dmr_block_rkey_at(state, key_id + 0x301),
    };

    // Manual-key fallback for a key id with nothing imported. Unreachable on the mapped path by
    // construction: dmr_block_alg_key_need() only lets a row apply for alg 4 when cells
    // kid+0x000 and kid+0x101 are present, and for alg 5 when all four are -- exactly the cells
    // read above. So an explicit --dmr-tg-key-csv row beats -2/-H without the row ever being able
    // to silently substitute an unusable key for a working manual one.
    int present = words != 0U && keyring_kid_aes_segments(state, key_id) >= (int)words;
    if (!present) {
        parts[0] = state->K1;
        parts[1] = state->K2;
        parts[2] = state->K3;
        parts[3] = state->K4;
        present = dsd_key_direct_words_complete(state, words);
    }

    for (int i = 0; i < 4; i++) {
        dmr_block_store_u64_be(parts[i], aes_key + ((size_t)i * 8U));
    }
    return present;
}

static void
dmr_block_crypto_clamp_window(const dsd_state* state, uint8_t slot, dmr_block_crypto_ctx* ctx) {
    const int cap = (int)(sizeof(state->dmr_pdu_sf[slot]) / sizeof(state->dmr_pdu_sf[slot][0]));
    if (ctx->start < 0) {
        ctx->start = 0;
    }
    if (ctx->start > cap) {
        ctx->start = cap;
    }
    const int max_end = cap - ctx->start;
    if (ctx->end < 0) {
        /* More pad and offset octets than were received: nothing is ciphertext. */
        ctx->end = 0;
    } else if (ctx->end > max_end) {
        ctx->end = max_end;
    }
}

// The data path's own ALG numbering, translated locally rather than normalized into the voice
// space: data-2 (DES) and voice-0x02 (Hytera Enhanced) already collide there. Derived from what
// dmr_block_crypto_decrypt_payload() actually consumes -- algs 1 and 2 require ctx->rkey, alg 4
// reads parts[0..1], alg 5 reads parts[0..3], alg 0 (Moto BP) reads ctx->bp_key (dmr_block_bp_key()) and
// the BPK table, and alg 7 (VTX STD) has no decrypt branch at all.
static dsd_key_material_need
dmr_block_alg_key_need(int alg) {
    switch (alg) {
        case 1: /* RC4 */
        case 2: /* DES */ return DSD_KEY_NEED_SCALAR;
        case 4: /* AES-128 */ return DSD_KEY_NEED_AES_2;
        case 5: /* AES-256 */ return DSD_KEY_NEED_AES_4;
        default: return DSD_KEY_NEED_NONE;
    }
}

/* The Basic Privacy key a packet of lane @p slot decrypts with. Where the talkgroup key autoload keys the voice (no
   forced key), it is the key the packet's own destination leaves (keyring_dmr_tg_autoload_basic_key(): that
   destination's key, else the key the autoload replaced, the operator's), as for a call's LC (dmr_flco.c), never the
   shared working key, which the last voice frame of either slot keyed: the other slot's call on a talkgroup with no
   key gives the operator's key back there. A forced key keys every packet, as it keys every frame. Only the index is
   read: no other key word is copied. */
static unsigned long long
dmr_block_bp_key(const dsd_state* state, uint8_t slot) {
    if (state->M != 0) {
        return state->K;
    }
    return keyring_dmr_tg_autoload_basic_key(state, slot, (uint32_t)state->dmr_lrrp_target[slot & 1U]);
}

void
dmr_block_crypto_load_ctx(const dsd_state* state, uint8_t slot, uint16_t received_octets, dmr_block_crypto_ctx* ctx) {
    if (ctx == NULL) {
        return;
    }
    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    if (state == NULL || slot >= 2U) {
        return;
    }

    ctx->start = (int)state->data_ks_start[slot];
    // TS 102 361-1 9.3.22: the ciphertext ends before the pad octets and the CRC32.
    ctx->end = (int)received_octets - 4 - (int)state->data_block_poc[slot] - ctx->start;
    dmr_block_crypto_clamp_window(state, slot, ctx);

    // The caller passes `slot`; the identity fields are selected by state->currentslot. They
    // agree at every call site today -- normalizing here keeps the new map lookup from
    // silently resolving for a different slot than the alg/kid it is resolving for.
    const uint8_t id_slot = (uint8_t)((state->currentslot == 1) ? 1 : 0);

    if (id_slot == 0U) {
        ctx->alg = state->payload_algid;
        ctx->signaled_kid = state->payload_keyid;
        ctx->mi = (unsigned long long)state->payload_mi;
    } else {
        ctx->alg = state->payload_algidR;
        ctx->signaled_kid = state->payload_keyidR;
        ctx->mi = (unsigned long long)state->payload_miR;
    }

    // Same key for the call's data as for its voice: --dmr-tg-key-csv is keyed on the data
    // header's target, whose group flag was recorded when the header was parsed. The resolver
    // hands a 16-bit (P25) signaled id back untouched, so ctx->kid never indexes a narrowed one.
    ctx->kid = keyring_dmr_effective_kid(state, (uint32_t)state->dmr_lrrp_target[id_slot],
                                         state->dmr_data_target_is_group[id_slot] != 0U,
                                         dmr_block_alg_key_need(ctx->alg), ctx->signaled_kid, &ctx->mapped);
    ctx->rkey = dmr_block_rkey_at(state, ctx->kid);
    ctx->rkey_present = keyring_kid_scalar_present(state, ctx->kid);
    ctx->bp_key = ctx->alg == 0 ? dmr_block_bp_key(state, id_slot) : 0ULL; // ALG 0: Moto BP alone reads it

    ctx->aes_key_loaded =
        dmr_block_load_aes_key(state, ctx->kid, dsd_key_need_aes_width(dmr_block_alg_key_need(ctx->alg)), ctx->aes_key);

    // Slot-correct fallback: RR keys slot 2. Reading R for both slots decrypted slot 2 with
    // slot 1's key whenever the resolved id had nothing imported. No DMR key source is lost by
    // this: -1 (args.c) and DSD_APP_CMD_KEY_RC4DES_SET both write R and RR. The only writers of R
    // without RR are -R and DSD_APP_CMD_KEY_SCRAMBLER_SET, both NXDN/dPMR scrambler keys.
    const unsigned long long slot_rkey = (id_slot == 0U) ? state->R : state->RR;
    if (!ctx->rkey_present && dsd_key_scalar_present(state, id_slot)) {
        ctx->rkey = slot_rkey;
        ctx->rkey_present = 1;
    }

    ctx->rc4_iv[0] = (uint8_t)((ctx->rkey & 0xFF00000000ULL) >> 32U);
    ctx->rc4_iv[1] = (uint8_t)((ctx->rkey & 0xFF000000ULL) >> 24U);
    ctx->rc4_iv[2] = (uint8_t)((ctx->rkey & 0xFF0000ULL) >> 16U);
    ctx->rc4_iv[3] = (uint8_t)((ctx->rkey & 0xFF00ULL) >> 8U);
    ctx->rc4_iv[4] = (uint8_t)((ctx->rkey & 0xFFULL) >> 0U);
    ctx->rc4_iv[5] = (uint8_t)((ctx->mi & 0xFF000000ULL) >> 24U);
    ctx->rc4_iv[6] = (uint8_t)((ctx->mi & 0xFF0000ULL) >> 16U);
    ctx->rc4_iv[7] = (uint8_t)((ctx->mi & 0xFF00ULL) >> 8U);
    ctx->rc4_iv[8] = (uint8_t)((ctx->mi & 0xFFULL) >> 0U);
}

static const char*
dmr_block_crypto_alg_label(int alg) {
    switch (alg) {
        case 0: return "Moto BP";
        case 1: return "RC4";
        case 2: return "DES";
        case 4: return "AES128";
        case 5: return "AES256";
        case 7: return "VTX STD";
        default: return NULL;
    }
}

static void
dmr_block_crypto_print_key(const dmr_block_crypto_ctx* ctx, int show_keys) {
    if ((ctx->alg == 4 || ctx->alg == 5) && ctx->aes_key_loaded == 1) {
        char key_text[65];
        const size_t key_bytes = (ctx->alg == 5) ? 32U : 16U;
        DSD_FPRINTF(stderr, " Key: %s;",
                    dsd_secret_format_byte_hex(key_text, sizeof key_text, show_keys, ctx->aes_key, key_bytes));
    } else if (ctx->rkey_present && ctx->alg != 0) {
        char key_text[19];
        const unsigned width = (ctx->alg == 2) ? 16U : 10U;
        DSD_FPRINTF(stderr, " Key: %s;",
                    dsd_secret_format_hex(key_text, sizeof key_text, show_keys, ctx->rkey, width, 0));
    }
}

void
dmr_block_crypto_print_info(const dmr_block_crypto_ctx* ctx, int show_keys) {
    if (ctx == NULL) {
        return;
    }

    DSD_FPRINTF(stderr, "\n PDU ALG: %02X; Key ID: %02X;", ctx->alg, ctx->signaled_kid);
    if (ctx->mapped) {
        DSD_FPRINTF(stderr, " TG Key Map -> Key ID: %02X;", ctx->kid);
    }
    if (ctx->alg != 0 && ctx->mi != 0ULL) {
        DSD_FPRINTF(stderr, " MI(32): %08llX;", ctx->mi);
    }
    const char* alg_label = dmr_block_crypto_alg_label(ctx->alg);
    if (alg_label != NULL) {
        DSD_FPRINTF(stderr, " %s;", alg_label);
    }
    dmr_block_crypto_print_key(ctx, show_keys);
}

static void
dmr_block_crypto_apply_stream(dsd_state* state, uint8_t slot, const dmr_block_crypto_ctx* ctx,
                              const uint8_t stream[DMR_BLOCK_CRYPTO_STREAM_BYTES], int stream_offset) {
    for (int i = 0; i < ctx->end; i++) {
        state->dmr_pdu_sf[slot][i + ctx->start] ^= stream[(i + stream_offset) % DMR_BLOCK_CRYPTO_STREAM_BYTES];
    }
}

/* The packet's AES IV, expanded from its header's MI (@p ctx) into @p maes alone, and printed as a PI header's is: the
   slot's voice IV, MI and frame counter (aes_iv, payload_mi, DMRvcL) are its voice's, which a packet heard between
   superframes of the slot's AES call must not change. */
static void
dmr_block_crypto_prepare_aes_iv(const dsd_state* state, const dmr_block_crypto_ctx* ctx, uint8_t maes[16]) {
    (void)dmr_aes_expand_iv((uint32_t)ctx->mi, maes);
    const int slot = state->currentslot == 1 ? 1 : 0;
    const int algid = slot == 0 ? state->payload_algid : state->payload_algidR;
    const int keyid = slot == 0 ? state->payload_keyid : state->payload_keyidR;
    DSD_FPRINTF(stderr, "%s Slot %d DMR PI C- ALG ID: %02X; KEY ID: %02X; MI(128): ", KYEL, slot + 1, algid, keyid);
    for (int x = 0; x < 16; x++) {
        DSD_FPRINTF(stderr, "%02X", maes[x]);
    }
    DSD_FPRINTF(stderr, "%s;%s", KNRM, algid == 0x24 ? " AES-128;" : " AES-256;");
}

static void
dmr_block_crypto_normalize_aes_algid(dsd_state* state, const dmr_block_crypto_ctx* ctx) {
    const int normalized = (ctx->alg == 5) ? 0x25 : 0x24;
    if (state->currentslot == 0) {
        state->payload_algid = normalized;
    } else {
        state->payload_algidR = normalized;
    }
}

static uint8_t
dmr_block_crypto_apply_aes_ofb(dsd_state* state, uint8_t slot, const dmr_block_crypto_ctx* ctx) {
    uint8_t stream[DMR_BLOCK_CRYPTO_STREAM_BYTES];
    uint8_t maes[16];
    const int nblocks = (ctx->end + DMR_AES_OFB_DISCARD_BYTES + (DMR_AES_BLOCK_BYTES - 1)) / DMR_AES_BLOCK_BYTES;

    DSD_MEMSET(stream, 0, sizeof(stream));
    DSD_MEMSET(maes, 0, sizeof(maes));
    DSD_FPRINTF(stderr, "\n");
    dmr_block_crypto_prepare_aes_iv(state, ctx, maes);
    const dsd_aes_key_size key_size = (ctx->alg == 5) ? DSD_AES_KEY_256 : DSD_AES_KEY_128;
    aes_ofb_keystream_output(maes, ctx->aes_key, stream, key_size, nblocks);
    dmr_block_crypto_apply_stream(state, slot, ctx, stream, DMR_AES_OFB_DISCARD_BYTES);
    return 1;
}

int
dmr_block_crypto_is_ecb(const dmr_block_crypto_ctx* ctx) {
    return ctx != NULL && (ctx->alg == 4 || ctx->alg == 5) && ctx->mi == 0ULL;
}

/* Whether every octet of [@p from, @p to) lies inside a span the packet's checks cover (@p cover). */
static int
dmr_block_crypto_ecb_covered(const dmr_block_crypto_ecb_cover* cover, int from, int to) {
    for (int o = from; o < to; o++) {
        const int crc32 = o >= cover->crc32_start && o < cover->crc32_end;
        const int crc9 = o >= cover->crc9_start && o < cover->crc9_end;
        if (!crc32 && !crc9) {
            return 0;
        }
    }
    return 1;
}

/* ECB decrypts the 16-octet blocks from ctx->start that hold the octets the payload decoders read, up to
   ctx->ecb.read_end, and only when each was received whole and lies inside what the packet's checks cover
   (dmr_block_crypto_ecb_cover). Otherwise nothing is decrypted: a block reaching past the received octets would be
   decrypted from octets that never arrived, and one holding an unchecked octet gives sixteen unverified ones. Blocks
   after the read range stay as received. */
static uint8_t
dmr_block_crypto_apply_aes_ecb(const dsd_state* state, uint8_t* slot_payload, uint8_t slot,
                               const dmr_block_crypto_ctx* ctx) {
    const int cap = (int)(sizeof(state->dmr_pdu_sf[slot]) / sizeof(state->dmr_pdu_sf[slot][0]));
    const int received = ((int)state->data_byte_ctr[slot] < cap) ? (int)state->data_byte_ctr[slot] : cap;
    const int read_end = ctx->ecb.read_end;
    if (read_end <= ctx->start || read_end > received) {
        return 0;
    }
    const int nblocks = (read_end - ctx->start + (DMR_AES_BLOCK_BYTES - 1)) / DMR_AES_BLOCK_BYTES;
    const int end = ctx->start + (nblocks * DMR_AES_BLOCK_BYTES);
    if (end > received || !dmr_block_crypto_ecb_covered(&ctx->ecb, ctx->start, end)) {
        return 0;
    }

    uint8_t* payload = slot_payload + ctx->start;
    const dsd_aes_key_size key_size = (ctx->alg == 5) ? DSD_AES_KEY_256 : DSD_AES_KEY_128;
    aes_ecb_decrypt_blocks(payload, ctx->aes_key, payload, key_size, nblocks);
    return 1;
}

static uint8_t
dmr_block_crypto_apply_bp(dsd_state* state, uint8_t slot, const dmr_block_crypto_ctx* ctx, int show_keys) {
    if (ctx->alg != 0 || ctx->bp_key == 0 || ctx->bp_key > 0xFFULL) {
        return 0;
    }

    const uint16_t bp_key = BPK[ctx->bp_key];
    char key_text[16];
    DSD_FPRINTF(stderr, " Key: %s;", dsd_secret_format_decimal(key_text, sizeof key_text, show_keys, ctx->bp_key, 0U));
    if (bp_key == 0U) {
        return 0;
    }

    const uint8_t stream[2] = {
        (uint8_t)((bp_key >> 8U) & 0xFFU),
        (uint8_t)((bp_key >> 0U) & 0xFFU),
    };
    for (int i = 0; i < ctx->end; i++) {
        state->dmr_pdu_sf[slot][i + ctx->start] ^= stream[i % 2];
    }
    return 1;
}

uint8_t
dmr_block_crypto_decrypt_payload(dsd_state* state, uint8_t slot, const dmr_block_crypto_ctx* ctx, int show_keys) {
    if (state == NULL || ctx == NULL || slot >= 2U) {
        return 0;
    }
    if (ctx->end <= 0) {
        return 0;
    }

    if (ctx->alg == 1 && ctx->rkey_present) {
        uint8_t stream[DMR_BLOCK_CRYPTO_STREAM_BYTES];
        DSD_MEMSET(stream, 0, sizeof(stream));
        rc4_block_output(256, 9, ctx->end, ctx->rc4_iv, stream);
        dmr_block_crypto_apply_stream(state, slot, ctx, stream, 0);
        return 1;
    }

    if (ctx->alg == 2 && ctx->rkey_present) {
        uint8_t stream[DMR_BLOCK_CRYPTO_STREAM_BYTES];
        const int nblocks = (ctx->end / 8) + 1;
        DSD_MEMSET(stream, 0, sizeof(stream));
        des_ofb_keystream_output(ctx->mi, ctx->rkey, stream, nblocks);
        dmr_block_crypto_apply_stream(state, slot, ctx, stream, 0);
        return 1;
    }

    if (ctx->alg == 4 || ctx->alg == 5) {
        dmr_block_crypto_normalize_aes_algid(state, ctx);
        if (ctx->aes_key_loaded != 1) {
            return 0;
        }
        if (dmr_block_crypto_is_ecb(ctx)) {
            /*
             * Zero-MI DMR payloads use ECB, so skip unused IV/LFSR work and
             * normalize the AlgID directly.
             */
            return dmr_block_crypto_apply_aes_ecb(state, state->dmr_pdu_sf[slot], slot, ctx);
        }
        return dmr_block_crypto_apply_aes_ofb(state, slot, ctx);
    }

    return dmr_block_crypto_apply_bp(state, slot, ctx, show_keys);
}
