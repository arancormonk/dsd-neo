// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/bp.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/des.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/rc4.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dmr_block_crypto.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static int
expect_int(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u8(const char* label, uint8_t got, uint8_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got 0x%02X want 0x%02X\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_bytes(const char* label, const uint8_t* got, const uint8_t* want, size_t len) {
    if (memcmp(got, want, len) != 0) {
        DSD_FPRINTF(stderr, "%s: byte mismatch\n", label);
        return 1;
    }
    return 0;
}

static int
expect_contains(const char* label, const char* got, const char* needle) {
    if (strstr(got, needle) == NULL) {
        DSD_FPRINTF(stderr, "%s: expected output to contain \"%s\", got \"%s\"\n", label, needle, got);
        return 1;
    }
    return 0;
}

static int
capture_print_info(const dmr_block_crypto_ctx* ctx, int show_keys, char* out, size_t out_size) {
    dsd_test_capture_stderr cap;
    if (out == NULL || out_size == 0U) {
        return 1;
    }
    out[0] = '\0';
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_dmr_block_crypto") != 0) {
        DSD_FPRINTF(stderr, "capture stderr begin failed\n");
        return 1;
    }

    dmr_block_crypto_print_info(ctx, show_keys);

    if (dsd_test_capture_stderr_end(&cap) != 0) {
        DSD_FPRINTF(stderr, "capture stderr end failed\n");
        return 1;
    }

    FILE* fp = fopen(cap.path, "rb");
    if (fp == NULL) {
        DSD_FPRINTF(stderr, "capture read failed\n");
        (void)remove(cap.path);
        return 1;
    }
    size_t nread = fread(out, 1U, out_size - 1U, fp);
    out[nread] = '\0';
    (void)fclose(fp);
    (void)remove(cap.path);
    return 0;
}

static void
seed_window(dsd_state* state, uint8_t slot, uint8_t start, uint8_t poc) {
    DSD_MEMSET(state, 0, sizeof(*state));
    state->currentslot = slot;
    state->data_ks_start[slot] = start;
    state->data_block_poc[slot] = poc;
    state->data_byte_ctr[slot] = 48;
}

/* An imported four-segment key, as the hex importer stores it: every cell flagged, zero words included. */
static void
seed_key_array(dsd_state* state, int kid, unsigned long long k1, unsigned long long k2, unsigned long long k3,
               unsigned long long k4) {
    state->rkey_array[kid + 0x000] = k1;
    state->rkey_array[kid + 0x101] = k2;
    state->rkey_array[kid + 0x201] = k3;
    state->rkey_array[kid + 0x301] = k4;
    state->rkey_array_loaded[kid + 0x000] = 1U;
    state->rkey_array_loaded[kid + 0x101] = 1U;
    state->rkey_array_loaded[kid + 0x201] = 1U;
    state->rkey_array_loaded[kid + 0x301] = 1U;
}

static void
fill_pattern(uint8_t* out, size_t len, uint8_t seed) {
    for (size_t i = 0; i < len; i++) {
        out[i] = (uint8_t)(seed + (uint8_t)(i * 3U));
    }
}

static void
xor_stream_into_payload(dsd_state* state, uint8_t slot, int start, const uint8_t* plaintext, const uint8_t* stream,
                        size_t len) {
    for (size_t i = 0; i < len; i++) {
        state->dmr_pdu_sf[slot][start + (int)i] = (uint8_t)(plaintext[i] ^ stream[i]);
    }
}

/* The ECB cover a caller gives: decoders read [ctx->start, read_end); the CRC32 covers [crc32_start, crc32_end); no
   confirmed blocks. */
static void
set_ecb_cover(dmr_block_crypto_ctx* ctx, int read_end, int crc32_start, int crc32_end) {
    ctx->ecb.read_end = read_end;
    ctx->ecb.crc32_start = crc32_start;
    ctx->ecb.crc32_end = crc32_end;
    ctx->ecb.crc9_start = 0;
    ctx->ecb.crc9_end = 0;
}

static int
test_print_info_reveals_full_aes128_key(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    char output[256];
    const uint8_t slot = 0;
    const int kid = 0x23;
    int rc = 0;

    seed_window(&state, slot, 0, 28);
    state.payload_algid = 4;
    state.payload_keyid = kid;
    seed_key_array(&state, kid, 0x0123456789ABCDEFULL, 0ULL, 0xDEADBEEFDEADBEEFULL, 0ULL);

    dmr_block_crypto_load_ctx(&state, slot, 48U, &ctx);
    rc |= expect_int("aes128 print key loaded", ctx.aes_key_loaded, 1);
    if (capture_print_info(&ctx, 1, output, sizeof output) != 0) {
        return 1;
    }
    rc |= expect_contains("aes128 print full key", output, "AES128; Key: 0123456789ABCDEF0000000000000000;");
    return rc;
}

static int
test_print_info_reveals_full_aes256_key_when_first_segment_zero(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    char output[256];
    const uint8_t slot = 1;
    const int kid = 0x24;
    int rc = 0;

    seed_window(&state, slot, 0, 28);
    state.payload_algidR = 5;
    state.payload_keyidR = kid;
    seed_key_array(&state, kid, 0ULL, 0x1112131415161718ULL, 0x2122232425262728ULL, 0x3132333435363738ULL);

    dmr_block_crypto_load_ctx(&state, slot, 48U, &ctx);
    rc |= expect_int("aes256 print rkey zero", ctx.rkey == 0ULL, 1);
    rc |= expect_int("aes256 print key loaded", ctx.aes_key_loaded, 1);
    if (capture_print_info(&ctx, 1, output, sizeof output) != 0) {
        return 1;
    }
    rc |= expect_contains("aes256 print full key", output,
                          "AES256; Key: 0000000000000000111213141516171821222324252627283132333435363738;");
    return rc;
}

static int
test_print_info_starts_on_its_own_line(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    char output[256];
    const uint8_t slot = 0;
    const int kid = 0x23;
    int rc = 0;

    seed_window(&state, slot, 0, 28);
    state.payload_algid = 4;
    state.payload_keyid = kid;
    seed_key_array(&state, kid, 0x0123456789ABCDEFULL, 0ULL, 0xDEADBEEFDEADBEEFULL, 0ULL);

    dmr_block_crypto_load_ctx(&state, slot, 48U, &ctx);
    if (capture_print_info(&ctx, 1, output, sizeof output) != 0) {
        return 1;
    }
    rc |= expect_int("crypto banner breaks the line before PDU ALG", output[0] == '\n', 1);
    rc |= expect_int("crypto banner emits no literal backslash-n", strstr(output, "\\n") == NULL, 1);
    return rc;
}

static int
test_aes128_zero_mi_ecb_decrypts_the_blocks_read(void) {
    static const uint8_t ciphertext[16] = {0x69, 0xC4, 0xE0, 0xD8, 0x6A, 0x7B, 0x04, 0x30,
                                           0xD8, 0xCD, 0xB7, 0x80, 0x70, 0xB4, 0xC5, 0x5A};
    static const uint8_t plaintext[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                          0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    const uint8_t slot = 0;
    const uint8_t start = 3;
    const int kid = 0x22;
    int rc = 0;

    seed_window(&state, slot, start, 6);
    state.payload_algid = 4;
    state.payload_keyid = kid;
    state.payload_mi = 0;
    seed_key_array(&state, kid, 0x0001020304050607ULL, 0x08090A0B0C0D0E0FULL, 0, 0);

    state.dmr_pdu_sf[slot][0] = 0xE0;
    state.dmr_pdu_sf[slot][1] = 0xE1;
    state.dmr_pdu_sf[slot][2] = 0xE2;
    DSD_MEMCPY(state.dmr_pdu_sf[slot] + start, ciphertext, sizeof(ciphertext));
    DSD_MEMCPY(state.dmr_pdu_sf[slot] + start + 16, ciphertext, sizeof(ciphertext));
    DSD_MEMCPY(state.dmr_pdu_sf[slot] + start + 32, ciphertext, sizeof(ciphertext));
    state.dmr_pdu_sf[slot][start + 48] = 0xA0;
    // The three cipher blocks were received: they end at start + 48.
    state.data_byte_ctr[slot] = (uint16_t)(start + 48U);

    dmr_block_crypto_load_ctx(&state, slot, state.data_byte_ctr[slot], &ctx);
    rc |= expect_int("aes128 ctx start", ctx.start, start);
    rc |= expect_int("aes128 ctx end", ctx.end, 38);
    rc |= expect_int("aes128 key loaded", ctx.aes_key_loaded, 1);
    rc |= expect_int("aes128 is ecb", dmr_block_crypto_is_ecb(&ctx), 1);
    // The decoders read to octet 41, in the third block; the CRC32 covers all three.
    set_ecb_cover(&ctx, start + 38, start, start + 48);
    rc |= expect_int("aes128 decrypt result", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 1);
    rc |= expect_int("aes128 alg normalized", state.payload_algid, 0x24);
    rc |= expect_u8("aes128 prefix byte 0", state.dmr_pdu_sf[slot][0], 0xE0);
    rc |= expect_u8("aes128 prefix byte 1", state.dmr_pdu_sf[slot][1], 0xE1);
    rc |= expect_u8("aes128 prefix byte 2", state.dmr_pdu_sf[slot][2], 0xE2);
    rc |= expect_bytes("aes128 block 0", state.dmr_pdu_sf[slot] + start, plaintext, sizeof(plaintext));
    rc |= expect_bytes("aes128 block 1", state.dmr_pdu_sf[slot] + start + 16, plaintext, sizeof(plaintext));
    rc |= expect_bytes("aes128 block 2", state.dmr_pdu_sf[slot] + start + 32, plaintext, sizeof(plaintext));
    rc |= expect_u8("aes128 trailing byte", state.dmr_pdu_sf[slot][start + 48], 0xA0);
    return rc;
}

static int
test_aes256_zero_mi_ecb_decrypts_the_blocks_read_with_manual_key_fallback(void) {
    static const uint8_t ciphertext[16] = {0x8E, 0xA2, 0xB7, 0xCA, 0x51, 0x67, 0x45, 0xBF,
                                           0xEA, 0xFC, 0x49, 0x90, 0x4B, 0x49, 0x60, 0x89};
    static const uint8_t plaintext[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                          0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    const uint8_t slot = 1;
    const uint8_t start = 3;
    int rc = 0;

    seed_window(&state, slot, start, 6);
    state.payload_algidR = 5;
    state.payload_keyidR = 0x7A;
    state.payload_miR = 0;
    state.K1 = 0x0001020304050607ULL;
    state.K2 = 0x08090A0B0C0D0E0FULL;
    state.K3 = 0x1011121314151617ULL;
    state.K4 = 0x18191A1B1C1D1E1FULL;
    DSD_MEMCPY(state.dmr_pdu_sf[slot] + start, ciphertext, sizeof(ciphertext));
    DSD_MEMCPY(state.dmr_pdu_sf[slot] + start + 16, ciphertext, sizeof(ciphertext));
    DSD_MEMCPY(state.dmr_pdu_sf[slot] + start + 32, ciphertext, sizeof(ciphertext));
    state.dmr_pdu_sf[slot][start + 48] = 0xB0;
    state.data_byte_ctr[slot] = (uint16_t)(start + 48U);

    dmr_block_crypto_load_ctx(&state, slot, state.data_byte_ctr[slot], &ctx);
    rc |= expect_int("aes256 manual key loaded", ctx.aes_key_loaded, 1);
    // Covered by passing CRC-9s instead: the blocks' octets from the start.
    set_ecb_cover(&ctx, start + 38, 0, 0);
    ctx.ecb.crc9_start = 0;
    ctx.ecb.crc9_end = start + 48;
    rc |= expect_int("aes256 decrypt result", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 1);
    rc |= expect_int("aes256 alg normalized", state.payload_algidR, 0x25);
    rc |= expect_bytes("aes256 block 0", state.dmr_pdu_sf[slot] + start, plaintext, sizeof(plaintext));
    rc |= expect_bytes("aes256 block 1", state.dmr_pdu_sf[slot] + start + 16, plaintext, sizeof(plaintext));
    rc |= expect_bytes("aes256 block 2", state.dmr_pdu_sf[slot] + start + 32, plaintext, sizeof(plaintext));
    rc |= expect_u8("aes256 trailing byte", state.dmr_pdu_sf[slot][start + 48], 0xB0);
    return rc;
}

/* A zero-MI AES packet seeded from @p start: three ciphertext blocks of the AES-128 test vector under key KID 0x22, 48
   octets received (the third block lacks its last three), the rest of the buffer a pattern; @p before keeps a copy. */
static void
seed_ecb_packet(dsd_state* state, dmr_block_crypto_ctx* ctx, uint8_t start, const uint8_t ciphertext[16],
                uint8_t* before, size_t before_len) {
    const uint8_t slot = 0;
    const int kid = 0x22;
    seed_window(state, slot, start, 0);
    state->payload_algid = 4;
    state->payload_keyid = kid;
    state->payload_mi = 0;
    seed_key_array(state, kid, 0x0001020304050607ULL, 0x08090A0B0C0D0E0FULL, 0, 0);
    fill_pattern(state->dmr_pdu_sf[slot], sizeof(state->dmr_pdu_sf[slot]), 0x4DU);
    DSD_MEMCPY(state->dmr_pdu_sf[slot] + start, ciphertext, 16U);
    DSD_MEMCPY(state->dmr_pdu_sf[slot] + start + 16, ciphertext, 16U);
    DSD_MEMCPY(state->dmr_pdu_sf[slot] + start + 32, ciphertext, 16U);
    DSD_MEMCPY(before, state->dmr_pdu_sf[slot], before_len);
    dmr_block_crypto_load_ctx(state, slot, state->data_byte_ctr[slot], ctx);
}

// ECB decrypts the whole blocks holding the octets read, and only when each was received whole and its every octet is
// covered by a check; otherwise nothing is decrypted and the payload stays as received. With 48 octets received from
// offset 3, the third block lacks three octets that never arrived.
static int
test_aes128_zero_mi_ecb_needs_whole_covered_blocks(void) {
    static const uint8_t ciphertext[16] = {0x69, 0xC4, 0xE0, 0xD8, 0x6A, 0x7B, 0x04, 0x30,
                                           0xD8, 0xCD, 0xB7, 0x80, 0x70, 0xB4, 0xC5, 0x5A};
    static const uint8_t plaintext[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                          0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    static dsd_state state;
    static uint8_t before[sizeof(state.dmr_pdu_sf[0])];
    dmr_block_crypto_ctx ctx;
    const uint8_t slot = 0;
    const uint8_t start = 3;
    int rc = 0;

    // Read range ending with the second block, all of it covered: two blocks decrypt, the third stays as received.
    seed_ecb_packet(&state, &ctx, start, ciphertext, before, sizeof before);
    set_ecb_cover(&ctx, start + 32, start, 44);
    rc |= expect_int("ecb two blocks decrypt", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 1);
    rc |= expect_bytes("ecb two blocks: block 0", state.dmr_pdu_sf[slot] + start, plaintext, sizeof(plaintext));
    rc |= expect_bytes("ecb two blocks: block 1", state.dmr_pdu_sf[slot] + start + 16, plaintext, sizeof(plaintext));
    rc |= expect_bytes("ecb two blocks: the rest as received", state.dmr_pdu_sf[slot] + start + 32, before + start + 32,
                       sizeof(before) - start - 32U);

    // One octet more read: the third block was not received whole.
    seed_ecb_packet(&state, &ctx, start, ciphertext, before, sizeof before);
    set_ecb_cover(&ctx, start + 33, start, 48);
    rc |= expect_int("ecb incomplete block refused", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 0);
    rc |= expect_bytes("ecb incomplete block: nothing decrypted", state.dmr_pdu_sf[slot], before, sizeof(before));

    // Read range inside the CRC32 span, but its second block holds an octet past it.
    seed_ecb_packet(&state, &ctx, start, ciphertext, before, sizeof before);
    set_ecb_cover(&ctx, start + 30, start, start + 31);
    rc |= expect_int("ecb uncovered octet refused", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 0);
    rc |= expect_bytes("ecb uncovered octet: nothing decrypted", state.dmr_pdu_sf[slot], before, sizeof(before));

    // The same octet covered by passing CRC-9s: the two spans together cover the block.
    seed_ecb_packet(&state, &ctx, start, ciphertext, before, sizeof before);
    set_ecb_cover(&ctx, start + 30, start, start + 31);
    ctx.ecb.crc9_start = 10;
    ctx.ecb.crc9_end = 48;
    rc |= expect_int("ecb octet covered by crc9", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 1);
    rc |= expect_bytes("ecb crc9 cover: block 1", state.dmr_pdu_sf[slot] + start + 16, plaintext, sizeof(plaintext));

    // The CRC32 span starting after the keystream start leaves the first block's first octet uncovered.
    seed_ecb_packet(&state, &ctx, start, ciphertext, before, sizeof before);
    set_ecb_cover(&ctx, start + 16, start + 1, 48);
    rc |= expect_int("ecb span after the start refused", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 0);
    rc |= expect_bytes("ecb span after the start: nothing decrypted", state.dmr_pdu_sf[slot], before, sizeof(before));

    // The cover dmr_block_crypto_load_ctx() leaves is empty: nothing decrypts until the caller gives one.
    seed_ecb_packet(&state, &ctx, start, ciphertext, before, sizeof before);
    rc |= expect_int("ecb empty cover refused", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 0);
    rc |= expect_bytes("ecb empty cover: nothing decrypted", state.dmr_pdu_sf[slot], before, sizeof(before));

    // No octet read: nothing to decrypt, and the packet stays encrypted.
    seed_ecb_packet(&state, &ctx, start, ciphertext, before, sizeof before);
    set_ecb_cover(&ctx, start, start, 48);
    rc |= expect_int("ecb empty read range refused", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 0);
    rc |= expect_bytes("ecb empty read range: nothing decrypted", state.dmr_pdu_sf[slot], before, sizeof(before));
    return rc;
}

// A nonzero MI is OFB, not ECB: its cover is never read.
static int
test_ecb_only_for_zero_mi_aes(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    int rc = 0;
    static const int algs[5] = {0, 1, 2, 4, 5};
    for (int i = 0; i < 5; i++) {
        for (int mi = 0; mi <= 1; mi++) {
            seed_window(&state, 0, 0, 0);
            state.payload_algid = algs[i];
            state.payload_mi = (unsigned long long)mi;
            dmr_block_crypto_load_ctx(&state, 0, 48U, &ctx);
            char tag[48];
            DSD_SNPRINTF(tag, sizeof tag, "alg %d mi %d is ecb", algs[i], mi);
            rc |= expect_int(tag, dmr_block_crypto_is_ecb(&ctx), (algs[i] >= 4 && mi == 0) ? 1 : 0);
        }
    }
    rc |= expect_int("no ctx is no ecb", dmr_block_crypto_is_ecb(NULL), 0);
    return rc;
}

// More pad and offset octets than were received leave no ciphertext: the window is empty rather than
// the rest of the buffer.
static int
test_negative_window_is_empty(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    const uint8_t slot = 1;
    int rc = 0;

    seed_window(&state, slot, 3U, 31U);
    dmr_block_crypto_load_ctx(&state, slot, 20U, &ctx);
    rc |= expect_int("negative window start", ctx.start, 3);
    rc |= expect_int("negative window end", ctx.end, 0);
    return rc;
}

static int
test_aes_nonzero_mi_keeps_ofb_path(void) {
    uint8_t iv[16];
    uint8_t stream[48];
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    const uint8_t slot = 0;
    const int kid = 0x33;
    int rc = 0;

    seed_window(&state, slot, 0, 28);
    state.payload_algid = 4;
    state.payload_keyid = kid;
    state.payload_mi = 0x11223344ULL;
    seed_key_array(&state, kid, 0x0001020304050607ULL, 0x08090A0B0C0D0E0FULL, 0, 0);
    /* The slot's voice IV, MI and frame counter: the packet's IV is expanded apart from them. */
    DSD_MEMSET(state.aes_iv, 0xEE, sizeof(state.aes_iv));
    state.DMRvcL = 5;

    dmr_block_crypto_load_ctx(&state, slot, 48U, &ctx);
    (void)dmr_aes_expand_iv(0x11223344U, iv);
    DSD_MEMSET(stream, 0, sizeof(stream));
    aes_ofb_keystream_output(iv, ctx.aes_key, stream, DSD_AES_KEY_128, 3);

    rc |= expect_int("aes ofb ctx end", ctx.end, 16);
    rc |= expect_int("aes ofb decrypt result", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 1);
    uint8_t voice_iv[16];
    DSD_MEMSET(voice_iv, 0xEE, sizeof(voice_iv));
    rc |= expect_bytes("aes ofb leaves the voice iv", state.aes_iv, voice_iv, sizeof(voice_iv));
    rc |= expect_int("aes ofb leaves the voice frame counter", state.DMRvcL, 5);
    rc |= expect_int("aes ofb leaves the voice mi", state.payload_mi == 0x11223344ULL ? 1 : 0, 1);
    rc |= expect_int("aes ofb alg normalized", state.payload_algid, 0x24);
    rc |= expect_bytes("aes ofb skips discard block", state.dmr_pdu_sf[slot], stream + 16, 16);
    return rc;
}

static int
test_rc4_decrypts_window_with_key_id_lookup(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    uint8_t plaintext[32];
    uint8_t stream[32];
    const uint8_t slot = 0;
    const uint8_t start = 2;
    const int kid = 0x44;
    int rc = 0;

    seed_window(&state, slot, start, 14);
    state.payload_algid = 1;
    state.payload_keyid = kid;
    state.payload_mi = 0x01020304ULL;
    state.rkey_array[kid] = 0x0123456789ULL;

    dmr_block_crypto_load_ctx(&state, slot, 48U, &ctx);
    /* The window length sizes every write into plaintext below; a wrong one ends the case here. */
    if (expect_int("rc4 ctx end", ctx.end, 28) != 0) {
        return 1;
    }
    fill_pattern(plaintext, (size_t)ctx.end, 0x31);
    DSD_MEMSET(stream, 0, sizeof(stream));
    rc4_block_output(256, 9, ctx.end, ctx.rc4_iv, stream);
    xor_stream_into_payload(&state, slot, ctx.start, plaintext, stream, (size_t)ctx.end);

    rc |= expect_int("rc4 decrypt result", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 1);
    rc |= expect_bytes("rc4 plaintext", state.dmr_pdu_sf[slot] + ctx.start, plaintext, (size_t)ctx.end);
    return rc;
}

static int
test_des_decrypts_window_with_manual_key_fallback(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    uint8_t plaintext[32];
    uint8_t stream[32];
    const uint8_t slot = 1;
    const uint8_t start = 1;
    int rc = 0;

    seed_window(&state, slot, start, 19);
    state.payload_algidR = 2;
    state.payload_keyidR = 0x77;
    state.payload_miR = 0x11223344ULL;
    state.RR = 0x0123456789ABCDEFULL;

    dmr_block_crypto_load_ctx(&state, slot, 48U, &ctx);
    /* The window length sizes every write into plaintext below; a wrong one ends the case here. */
    if (expect_int("des ctx end", ctx.end, 24) != 0) {
        return 1;
    }
    rc |= expect_int("des manual key fallback", ctx.rkey != 0ULL, 1);
    fill_pattern(plaintext, (size_t)ctx.end, 0x52);
    DSD_MEMSET(stream, 0, sizeof(stream));
    des_ofb_keystream_output(ctx.mi, ctx.rkey, stream, (ctx.end / 8) + 1);
    xor_stream_into_payload(&state, slot, ctx.start, plaintext, stream, (size_t)ctx.end);

    rc |= expect_int("des decrypt result", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 1);
    rc |= expect_bytes("des plaintext", state.dmr_pdu_sf[slot] + ctx.start, plaintext, (size_t)ctx.end);
    return rc;
}

static int
test_basic_privacy_decrypts_window(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    uint8_t plaintext[32];
    uint8_t stream[2];
    const uint8_t slot = 0;
    const uint8_t start = 4;
    int rc = 0;

    seed_window(&state, slot, start, 24);
    state.K = 1;
    stream[0] = (uint8_t)((BPK[state.K] >> 8U) & 0xFFU);
    stream[1] = (uint8_t)(BPK[state.K] & 0xFFU);

    dmr_block_crypto_load_ctx(&state, slot, 48U, &ctx);
    /* The window length sizes every write into plaintext below; a wrong one ends the case here. */
    if (expect_int("bp ctx end", ctx.end, 16) != 0) {
        return 1;
    }
    fill_pattern(plaintext, (size_t)ctx.end, 0x73);
    for (int i = 0; i < ctx.end; i++) {
        state.dmr_pdu_sf[slot][ctx.start + i] = (uint8_t)(plaintext[i] ^ stream[i % 2]);
    }

    rc |= expect_int("bp decrypt result", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 1);
    rc |= expect_bytes("bp plaintext", state.dmr_pdu_sf[slot] + ctx.start, plaintext, (size_t)ctx.end);
    return rc;
}

/* A Basic Privacy packet of talkgroup @p tg on @p slot through the data path, its window encrypted with key index
   @p key_index (0: none): whether it decrypted to the plaintext. */
static int
bp_packet_decrypts(dsd_state* state, uint8_t slot, uint32_t tg, unsigned key_index) {
    dmr_block_crypto_ctx ctx;
    uint8_t plaintext[32];
    state->currentslot = slot;
    state->data_ks_start[slot] = 4;
    state->data_block_poc[slot] = 24;
    state->data_byte_ctr[slot] = 48;
    state->dmr_lrrp_target[slot] = tg;
    state->dmr_data_target_is_group[slot] = 1U;
    dmr_block_crypto_load_ctx(state, slot, 48U, &ctx);
    if (ctx.end != 16) {
        return 0;
    }
    const uint8_t stream[2] = {(uint8_t)((BPK[key_index] >> 8U) & 0xFFU), (uint8_t)(BPK[key_index] & 0xFFU)};
    fill_pattern(plaintext, (size_t)ctx.end, 0x5A);
    for (int i = 0; i < ctx.end; i++) {
        state->dmr_pdu_sf[slot][ctx.start + i] = (uint8_t)(plaintext[i] ^ stream[i % 2]);
    }
    return dmr_block_crypto_decrypt_payload(state, slot, &ctx, 0) == 1
           && memcmp(state->dmr_pdu_sf[slot] + ctx.start, plaintext, (size_t)ctx.end) == 0;
}

/* The talkgroup key autoload keys each slot's voice from its own talkgroup's key, through the one working key: slot 1's
   call on talkgroup 100 loads key 33 there, then slot 2's call on talkgroup 200, which has no key, gives the
   operator's key (key 5, or none) back. A Basic Privacy packet for talkgroup 100 decrypts with talkgroup 100's key
   all the same, one for talkgroup 200 with the operator's, and the packets leave the working key as the voice left
   it. */
static int
test_basic_privacy_packet_keys_from_its_destination(void) {
    static dsd_state state;
    int rc = 0;
    for (unsigned manual = 0; manual <= 5U; manual += 5U) {
        DSD_MEMSET(&state, 0, sizeof(state));
        state.keyloader = 1;
        state.K = manual;
        state.basic_key_present = (uint8_t)(manual != 0U);
        const uint32_t cell = keyring_dmr_tg_key_cell(100U);
        state.rkey_array[cell] = 33ULL;
        state.rkey_array_loaded[cell] = 1U;
        uint32_t keyed_from = 0U;
        rc |= expect_int("bp autoload: slot 1 keys talkgroup 100",
                         keyring_dmr_tg_autoload_apply(&state, 0U, 100U, &keyed_from) == 1 && state.K == 33ULL, 1);
        rc |= expect_int("bp autoload: slot 2's keyless talkgroup gives the key back",
                         keyring_dmr_tg_autoload_apply(&state, 1U, 200U, &keyed_from) == 0 && state.K == manual, 1);
        rc |= expect_int("bp packet: talkgroup 100's key", bp_packet_decrypts(&state, 0U, 100U, 33U), 1);
        if (manual != 0U) {
            rc |= expect_int("bp packet: the operator's key for talkgroup 200",
                             bp_packet_decrypts(&state, 1U, 200U, manual), 1);
        }
        rc |= expect_int("bp packet: the working key stays the voice's", (int)state.K, (int)manual);
        /* A packet of another ALG reads no Basic Privacy key. */
        dmr_block_crypto_ctx aes;
        state.currentslot = 0;
        state.payload_algid = 4;
        dmr_block_crypto_load_ctx(&state, 0U, 48U, &aes);
        rc |= expect_int("aes packet: no bp key", aes.bp_key == 0ULL, 1);
        state.payload_algid = 0;
    }
    return rc;
}

/* An imported zero key is a key: the data RC4, DES and AES-256 paths decrypt with it; nothing imported, nothing does. */
/* Data AES needs its ALG's full key width: three of AES-256's segments, or one of AES-128's, stay refused. */
static int
test_incomplete_aes_key_refused(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    const uint8_t slot = 0;
    const int kid = 0x47;
    static const int offsets[4] = {0x000, 0x101, 0x201, 0x301};
    const int algs[2] = {5, 4};
    const int loaded[2] = {3, 1};
    int rc = 0;
    for (int i = 0; i < 2; i++) {
        seed_window(&state, slot, 2, 14);
        state.payload_algid = algs[i];
        state.payload_keyid = kid;
        state.payload_mi = 0x01020304ULL;
        for (int seg = 0; seg < loaded[i]; seg++) {
            state.rkey_array[kid + offsets[seg]] = 0x2222222222222222ULL;
            state.rkey_array_loaded[kid + offsets[seg]] = 1U;
        }
        dmr_block_crypto_load_ctx(&state, slot, 48U, &ctx);
        rc |= expect_int(algs[i] == 5 ? "aes256 three segments not loaded" : "aes128 one segment not loaded",
                         ctx.aes_key_loaded, 0);
        rc |= expect_int("incomplete aes key refused", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 0);
    }
    return rc;
}

static int
test_imported_zero_keys_decrypt(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    const uint8_t slot = 0;
    const int kid = 0x46;
    const int algs[3] = {1, 2, 5};
    int rc = 0;
    for (int i = 0; i < 3; i++) {
        for (int imported = 1; imported >= 0; imported--) {
            seed_window(&state, slot, 2, 14);
            state.payload_algid = algs[i];
            state.payload_keyid = kid;
            state.payload_mi = 0x01020304ULL;
            state.rkey_array_loaded[kid + 0x000] = (unsigned char)imported;
            if (algs[i] == 5) {
                state.rkey_array_loaded[kid + 0x101] = (unsigned char)imported;
                state.rkey_array_loaded[kid + 0x201] = (unsigned char)imported;
                state.rkey_array_loaded[kid + 0x301] = (unsigned char)imported;
            }
            dmr_block_crypto_load_ctx(&state, slot, 48U, &ctx);
            char tag[64];
            DSD_SNPRINTF(tag, sizeof tag, "alg %d %s zero key decrypts", algs[i], imported ? "imported" : "absent");
            rc |= expect_int(tag, dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), imported);
        }
    }
    return rc;
}

static int
test_aes_missing_key_still_normalizes_alg(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    const uint8_t slot = 1;
    int rc = 0;

    seed_window(&state, slot, 0, 28);
    state.payload_algidR = 5;
    state.payload_keyidR = 0x55;
    state.payload_miR = 0x01020304ULL;

    dmr_block_crypto_load_ctx(&state, slot, 48U, &ctx);
    rc |= expect_int("aes missing key not loaded", ctx.aes_key_loaded, 0);
    rc |= expect_int("aes missing key result", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 0);
    rc |= expect_int("aes missing key alg normalized", state.payload_algidR, 0x25);
    return rc;
}

static int
test_malformed_window_decrypt_rejects_without_mutating_payload(void) {
    static dsd_state state;
    dmr_block_crypto_ctx ctx;
    const uint8_t slot = 0;
    const uint8_t start = 12U;
    uint8_t before[sizeof(state.dmr_pdu_sf[slot])];
    int rc = 0;

    seed_window(&state, slot, start, 32U);
    state.payload_algid = 1;
    state.payload_keyid = 0x33;
    state.payload_mi = 0x01020304ULL;
    state.rkey_array[0x33] = 0x0123456789ULL;
    fill_pattern(state.dmr_pdu_sf[slot], sizeof(state.dmr_pdu_sf[slot]), 0x91U);
    DSD_MEMCPY(before, state.dmr_pdu_sf[slot], sizeof(before));

    dmr_block_crypto_load_ctx(&state, slot, 48U, &ctx);
    rc |= expect_int("malformed ctx keeps start", ctx.start, start);
    rc |= expect_int("malformed ctx empty window", ctx.end, 0);
    rc |= expect_int("malformed decrypt result", dmr_block_crypto_decrypt_payload(&state, slot, &ctx, 0), 0);
    rc |= expect_bytes("malformed decrypt preserves payload", state.dmr_pdu_sf[slot], before, sizeof(before));
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_aes128_zero_mi_ecb_decrypts_the_blocks_read();
    rc |= test_aes128_zero_mi_ecb_needs_whole_covered_blocks();
    rc |= test_ecb_only_for_zero_mi_aes();
    rc |= test_negative_window_is_empty();
    rc |= test_aes256_zero_mi_ecb_decrypts_the_blocks_read_with_manual_key_fallback();
    rc |= test_aes_nonzero_mi_keeps_ofb_path();
    rc |= test_print_info_reveals_full_aes128_key();
    rc |= test_print_info_reveals_full_aes256_key_when_first_segment_zero();
    rc |= test_print_info_starts_on_its_own_line();
    rc |= test_rc4_decrypts_window_with_key_id_lookup();
    rc |= test_des_decrypts_window_with_manual_key_fallback();
    rc |= test_basic_privacy_decrypts_window();
    rc |= test_basic_privacy_packet_keys_from_its_destination();
    rc |= test_aes_missing_key_still_normalizes_alg();
    rc |= test_imported_zero_keys_decrypt();
    rc |= test_incomplete_aes_key_refused();
    rc |= test_malformed_window_decrypt_rejects_without_mutating_payload();
    return rc;
}
