// SPDX-License-Identifier: GPL-3.0-or-later AND ISC
/*
 * Hytera OTA Encrypt on a 96-bit DMR signalling burst (see <dsd-neo/crypto/hytera_ota.h>).
 *
 * Derived from dsd-fme (https://github.com/lwvmobile/dsd-fme, revision 8c212464c5ca), src/crypt-rc4.c:
 * hytera_ota_keystream_setup(), hytera_ota_decrypt_bptc_96() and rsr_rot(), which follow Hytera patent CN106789903B.
 * Its notice, which covers that file:
 *
 *   Copyright (C) 2010 DSD Author
 *   GPG Key ID: 0x3F1D7FD0 (74EF 430D F7F2 0A48 FCE6  F630 FAA2 635D 3F1D 7FD0)
 *
 *   Permission to use, copy, modify, and/or distribute this software for any
 *   purpose with or without fee is hereby granted, provided that the above
 *   copyright notice and this permission notice appear in all copies.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS" AND ISC DISCLAIMS ALL WARRANTIES WITH
 *   REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 *   AND FITNESS.  IN NO EVENT SHALL ISC BE LIABLE FOR ANY SPECIAL, DIRECT,
 *   INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 *   LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 *   OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 *   PERFORMANCE OF THIS SOFTWARE.
 *
 * Changes (Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>, GPL-3.0-or-later):
 * rewritten as a stateless function of the key and the burst; the rotations work on octets and the 96-bit block
 * instead of a bit-by-bit shift register; an RC4 of its own wipes its permutation and indices, and the schedule and
 * every key-bearing buffer are wiped before return; the encrypt direction is added; the decoder state, the key option
 * parsing and the console output are not carried over.
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/crypto/hytera_ota.h>

#include <stddef.h>
#include <stdint.h>

/* The first @p n octets of RC4 keyed with @p key (no octets dropped). The permutation and indices are wiped. */
static void
hota_rc4(const uint8_t* key, size_t key_len, uint8_t* out, size_t n) {
    uint8_t s[256];
    unsigned int i = 0U;
    unsigned int j = 0U;
    for (i = 0U; i < 256U; i++) {
        s[i] = (uint8_t)i;
    }
    for (i = 0U; i < 256U; i++) {
        j = (j + s[i] + key[i % key_len]) & 0xFFU;
        const uint8_t t = s[i];
        s[i] = s[j];
        s[j] = t;
    }
    i = 0U;
    j = 0U;
    for (size_t k = 0U; k < n; k++) {
        i = (i + 1U) & 0xFFU;
        j = (j + s[i]) & 0xFFU;
        const uint8_t t = s[i];
        s[i] = s[j];
        s[j] = t;
        out[k] = s[(s[i] + s[j]) & 0xFFU];
    }
    DSD_SECURE_ZERO(s, sizeof s);
    DSD_SECURE_ZERO(&i, sizeof i);
    DSD_SECURE_ZERO(&j, sizeof j);
}

int
dsd_hytera_ota_schedule_init(const uint8_t key[DSD_HYTERA_OTA_KEY_BYTES], dsd_hytera_ota_schedule* out) {
    if (key == NULL || out == NULL) {
        return -1;
    }
    uint8_t s[30];
    hota_rc4(key, DSD_HYTERA_OTA_KEY_BYTES, s, sizeof s);
    for (size_t i = 0U; i < 16U; i++) {
        out->check_mask[i] = s[i];
    }
    for (size_t i = 0U; i < 12U; i++) {
        out->byte_rot[i] = (uint8_t)(s[16U + i] % 8U);
    }
    out->block_rot = (uint8_t)((((unsigned int)s[29] << 8) | (unsigned int)s[28]) % 96U);
    DSD_SECURE_ZERO(s, sizeof s);
    return 0;
}

/* Bit @p k (MSB first) of the 12 octets @p b. */
static unsigned int
hota_bit(const uint8_t b[12], unsigned int k) {
    return ((unsigned int)b[k / 8U] >> (7U - (k % 8U))) & 1U;
}

/* @p out is @p in rotated by @p n bits as one 96-bit string: left (towards the first bit) when @p left, else right. */
static void
hota_rotate96(const uint8_t in[12], uint8_t out[12], unsigned int n, int left) {
    DSD_MEMSET(out, 0, 12);
    for (unsigned int k = 0U; k < 96U; k++) {
        const unsigned int from = left ? (k + n) % 96U : (k + 96U - n) % 96U;
        out[k / 8U] = (uint8_t)(out[k / 8U] | (hota_bit(in, from) << (7U - (k % 8U))));
    }
}

static uint8_t
hota_rotate8(uint8_t v, unsigned int n, int left) {
    n %= 8U;
    if (n == 0U) {
        return v;
    }
    const unsigned int x = v;
    return (uint8_t)(left ? ((x << n) | (x >> (8U - n))) : ((x >> n) | (x << (8U - n))));
}

/* The payload octets of data type @p t: 9 for a voice LC header or terminator (RS(12,9)), 10 otherwise (CRC-CCITT). */
static size_t
hota_payload_len(uint8_t t) {
    return (t == 1U || t == 2U) ? 9U : 10U;
}

/* XOR the first @p len octets of @p io with RC4(key || @p check, len), @p check the burst's clear check octets. */
static void
hota_payload_xor(const uint8_t key[DSD_HYTERA_OTA_KEY_BYTES], const uint8_t* check, size_t check_len, uint8_t* io,
                 size_t len) {
    uint8_t rkey[DSD_HYTERA_OTA_KEY_BYTES + 3U];
    uint8_t stream[10];
    DSD_MEMCPY(rkey, key, DSD_HYTERA_OTA_KEY_BYTES);
    DSD_MEMCPY(rkey + DSD_HYTERA_OTA_KEY_BYTES, check, check_len);
    hota_rc4(rkey, DSD_HYTERA_OTA_KEY_BYTES + check_len, stream, len);
    for (size_t i = 0U; i < len; i++) {
        io[i] = (uint8_t)(io[i] ^ stream[i]);
    }
    DSD_SECURE_ZERO(rkey, sizeof rkey);
    DSD_SECURE_ZERO(stream, sizeof stream);
}

int
dsd_hytera_ota_decrypt96(const uint8_t key[DSD_HYTERA_OTA_KEY_BYTES], uint8_t data_type, const uint8_t in[12],
                         uint8_t out[12]) {
    if (out != NULL) {
        DSD_MEMSET(out, 0, 12);
    }
    if (key == NULL || in == NULL || out == NULL || data_type > 15U) {
        return -1;
    }
    dsd_hytera_ota_schedule sched;
    (void)dsd_hytera_ota_schedule_init(key, &sched);
    hota_rotate96(in, out, sched.block_rot, 0);
    for (size_t i = 0U; i < 12U; i++) {
        out[i] = hota_rotate8(out[i], sched.byte_rot[i], 0);
    }
    const size_t len = hota_payload_len(data_type);
    for (size_t j = 0U; len + j < 12U; j++) {
        out[len + j] = (uint8_t)(out[len + j] ^ sched.check_mask[(data_type + j) % 16U]);
    }
    hota_payload_xor(key, out + len, 12U - len, out, len);
    DSD_SECURE_ZERO(&sched, sizeof sched);
    return 0;
}

int
dsd_hytera_ota_encrypt96(const uint8_t key[DSD_HYTERA_OTA_KEY_BYTES], uint8_t data_type, const uint8_t in[12],
                         uint8_t out[12]) {
    if (out != NULL) {
        DSD_MEMSET(out, 0, 12);
    }
    if (key == NULL || in == NULL || out == NULL || data_type > 15U) {
        return -1;
    }
    dsd_hytera_ota_schedule sched;
    (void)dsd_hytera_ota_schedule_init(key, &sched);
    uint8_t work[12];
    DSD_MEMCPY(work, in, sizeof work);
    const size_t len = hota_payload_len(data_type);
    hota_payload_xor(key, in + len, 12U - len, work, len);
    for (size_t j = 0U; len + j < 12U; j++) {
        work[len + j] = (uint8_t)(work[len + j] ^ sched.check_mask[(data_type + j) % 16U]);
    }
    for (size_t i = 0U; i < 12U; i++) {
        work[i] = hota_rotate8(work[i], sched.byte_rot[i], 1);
    }
    hota_rotate96(work, out, sched.block_rot, 1);
    DSD_SECURE_ZERO(work, sizeof work);
    DSD_SECURE_ZERO(&sched, sizeof sched);
    return 0;
}
