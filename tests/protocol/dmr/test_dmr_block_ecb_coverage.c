// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

/* A zero-MI AES (ECB) DMR data packet decrypts only where its checks cover every octet the payload decoders read. ECB
   turns each 16-octet block into plaintext as a whole, so a block holding an octet no check covered, or one not
   received whole, makes every plaintext octet of it unverified. MNIS LRRP packets behind a Motorola encryption header
   go through the real header, burst handler, assembler, decryption, LRRP decoder, event history, position feed and
   location file, in strict mode and with -F. Radio IDs, keys and coordinates are made up. */
#include <assert.h>
#include <dsd-neo/core/bp.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/rc4.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/fec/trellis34.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_bptc_test_encoder.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

enum { MODE_STRICT = 0, MODE_RELAXED = 1, MODE_COUNT = 2 };

/* What a case leaves: a published position, the encrypted-packet notice and nothing else, or no notice at all. */
enum { OUT_PUBLISHED = 0, OUT_ENCRYPTED = 1, OUT_NONE = 2 };

enum { CIPHER_AES128 = 0, CIPHER_AES256 = 1, CIPHER_BP = 2, CIPHER_RC4 = 3 };

/* How the first block's CRC-9 arrives in a confirmed packet. */
enum { BLK_OK = 0, BLK_FAILED = 1, BLK_RAS = 2 };

/* The stored layouts, the MNIS header's ten octets first.
   STRADDLE: 70 stored octets, CRC32 66-69, POC 1, the document 7-64. The CRC32 span is 3-64: octet 65 is the one
   Motorola's compressed data leaves out. ECB blocks from octet 3 run 3-18, 19-34, 35-50 and 51-66, so the last one
   holds fourteen document octets, octet 65 and a CRC32 octet. Unconfirmed it is five rate-1/2 blocks, confirmed six.
   PARTIAL: one unconfirmed rate-3/4 block, 28 stored octets, CRC32 24-27, POC 1, the document 7-22. Only 3-18 is a
   whole ECB block; 19-22 lie in a block that was never received whole.
   COVERED: four unconfirmed rate-1/2 blocks, 58 stored octets, CRC32 54-57, POC 3, the document 7-50, which ends with
   the third ECB block, wholly inside the CRC32 span 3-52. */
enum { SHAPE_STRADDLE = 0, SHAPE_PARTIAL = 1, SHAPE_COVERED = 2 };

typedef struct {
    const char* what;
    int shape;
    int confirmed;
    int cipher;
    int blk;
    int outcome[MODE_COUNT];
} ecb_case;

typedef struct {
    uint8_t plain[80];
    uint8_t sent[80];
    size_t total;
    size_t poc;
    size_t blocks;
    size_t block_octets;
    int rate34;
} ecb_pdu;

enum { KEY_ID = 0x3C, POINT_LAT_E7 = 112500000, POINT_LON_E7 = 450000000 };

/* Made-up key words, as the key file importer stores them, and the RC4 key row and MI. */
static const unsigned long long k_aes_words[4] = {0x0F1E2D3C4B5A6978ULL, 0x8796A5B4C3D2E1F0ULL, 0x1122334455667788ULL,
                                                  0x99AABBCCDDEEFF00ULL};
static const unsigned long long k_rc4_row = 0x5A4B3C2D1EULL;
static const uint32_t k_rc4_mi = 0x0A0B0C0DU;

enum { BP_KEY_INDEX = 91 };

static void
unpack(const uint8_t* bytes, uint8_t* bits, size_t count) {
    for (size_t i = 0; i < count * 8U; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8U] >> (7U - i % 8U)) & 1U);
    }
}

static const uint8_t k_ras_reserved[3] = {0, 0, 1}; // BPTC reserved bits = 4, the RAS marker
static const uint8_t k_no_reserved[3] = {0, 0, 0};

/* Each burst is its slot's next one, a TDMA frame (288 symbols) after the last. */
static void
send_burst_bits(dsd_opts* opts, dsd_state* state, const uint8_t bits[96], const uint8_t reserved[3],
                uint8_t databurst) {
    uint8_t info[196];
    state->symbol_clock += 288U;
    dmr_test_encode_bptc_196x96(bits, reserved, info);
    dmr_data_burst_handler(opts, state, info, databurst, NULL);
}

/* A data header with its CRC (data header mask 0xCCCC), through the burst handler. */
static void
send_checked_header(dsd_opts* opts, dsd_state* state, const uint8_t bytes[12]) {
    uint8_t copy[12];
    uint8_t bits[96];
    DSD_MEMCPY(copy, bytes, sizeof copy);
    unpack(copy, bits, sizeof copy);
    const uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ 0xCCCCU);
    copy[10] = (uint8_t)(crc >> 8);
    copy[11] = (uint8_t)crc;
    unpack(copy, bits, sizeof copy);
    send_burst_bits(opts, state, bits, k_no_reserved, 0x06);
}

/* One confirmed rate-1/2 block: DBSN and CRC-9 (mask 0x0F0) ahead of ten data octets. A failed CRC-9 sent with the RAS
   reserved bits is what the heuristic accepts under -F; without them it is a plain failure. */
static void
send_confirmed_block(dsd_opts* opts, dsd_state* state, uint8_t dbsn, const uint8_t data[10], int how) {
    uint8_t bytes[12] = {0};
    uint8_t bits[96];
    uint8_t conf[87];
    DSD_MEMCPY(bytes + 2, data, 10);
    unpack(bytes, bits, sizeof bytes);
    for (unsigned i = 0; i < 7U; ++i) {
        bits[i] = (uint8_t)((dbsn >> (6U - i)) & 1U);
    }
    for (unsigned i = 0; i < 80U; ++i) {
        conf[i] = bits[i + 16U];
    }
    for (unsigned i = 0; i < 7U; ++i) {
        conf[80U + i] = bits[i];
    }
    uint16_t crc = (uint16_t)((ComputeCrc9Bit(conf, 87) ^ 0x0F0U) & 0x1FFU);
    if (how != BLK_OK) {
        crc ^= 0x001U;
    }
    for (unsigned i = 0; i < 9U; ++i) {
        bits[7U + i] = (uint8_t)((crc >> (8U - i)) & 1U);
    }
    send_burst_bits(opts, state, bits, how == BLK_RAS ? k_ras_reserved : k_no_reserved, 0x07);
}

/* Encodes 18 octets as a rate-3/4 burst's 196 info bits: the inverse of dmr_34_viterbi.c (tribit states through the
   trellis FSM, constellation points as nibbles, then the dibit interleave). */
static void
r34_encode(const uint8_t bytes18[18], uint8_t info[196]) {
    uint8_t states[49];
    for (size_t group = 0; group < 6U; ++group) {
        const uint32_t packed = ((uint32_t)bytes18[group * 3U] << 16) | ((uint32_t)bytes18[group * 3U + 1U] << 8)
                                | (uint32_t)bytes18[group * 3U + 2U];
        for (size_t item = 0; item < 8U; ++item) {
            states[group * 8U + item] = (uint8_t)((packed >> (21U - item * 3U)) & 0x7U);
        }
    }
    states[48] = 0;
    uint8_t dei[98];
    for (size_t t = 0; t < 49U; ++t) {
        const uint8_t previous = t == 0U ? 0U : states[t - 1U];
        const uint8_t nib = dsd_trellis34_inverse_constellation[dsd_trellis34_fsm[previous * 8U + states[t]]];
        dei[t * 2U] = (uint8_t)(nib >> 2U);
        dei[t * 2U + 1U] = (uint8_t)(nib & 3U);
    }
    for (size_t i = 0; i < 98U; ++i) {
        const uint8_t dibit = dei[dsd_trellis_interleave_98[i]];
        info[i * 2U] = (uint8_t)(dibit >> 1U);
        info[i * 2U + 1U] = (uint8_t)(dibit & 1U);
    }
}

static void
send_r34_unconfirmed_block(dsd_opts* opts, dsd_state* state, const uint8_t data[18]) {
    uint8_t info[196];
    r34_encode(data, info);
    state->symbol_clock += 288U;
    dmr_data_burst_handler(opts, state, info, 0x08, NULL);
}

/* The packet CRC32 (TS 102 361-1 B.3.9, the second octet of each word first) over @p count octets, into @p out. */
static void
crc32_after(const uint8_t* bytes, size_t count, uint8_t out[4]) {
    uint8_t bits[8 * 80];
    assert(count % 2U == 0U && count * 8U <= sizeof bits);
    for (size_t i = 0; i < count * 8U; ++i) {
        bits[i] = (uint8_t)((bytes[(i / 8U) ^ 1U] >> (7U - i % 8U)) & 1U);
    }
    const uint32_t crc = ComputeCrc32Bit(bits, (uint32_t)(count * 8U));
    for (size_t i = 0; i < 4; ++i) {
        out[i] = (uint8_t)(crc >> (24U - i * 8U));
    }
}

/* Motorola's CRC32 of an MNIS packet: over stored octets 3 to total - 6, on what is sent. */
static void
mnis_crc32(ecb_pdu* p) {
    crc32_after(p->sent + 3, p->total - 8U, p->sent + p->total - 4U);
}

static size_t
aes_key_bytes(int cipher) {
    return cipher == CIPHER_AES256 ? 32U : 16U;
}

static void
aes_key(uint8_t key[32]) {
    for (size_t w = 0; w < 4U; ++w) {
        for (size_t i = 0; i < 8U; ++i) {
            key[w * 8U + i] = (uint8_t)(k_aes_words[w] >> (56U - i * 8U));
        }
    }
}

/* One AES block encrypted: the first output block of OFB from @p in as the IV is the cipher of @p in. */
static void
aes_encrypt_block(int cipher, const uint8_t in[16], uint8_t out[16]) {
    uint8_t key[32];
    aes_key(key);
    aes_ofb_keystream_output(in, key, out, cipher == CIPHER_AES256 ? DSD_AES_KEY_256 : DSD_AES_KEY_128, 1);
}

/* The plaintext: the MNIS header (opcode 0x02, service 0x11 LRRP, IP ID F732), then an LRRP response with a POINT_2D
   (11.25 N, 45 E) padded to the document's length with one-octet tokens, then pad octets. */
static void
build_plain(ecb_pdu* p) {
    static const uint8_t head[7] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0xF7, 0x32};
    static const uint8_t point[13] = {0x07, 0, 0x22, 0x00, 0x66, 0x10, 0, 0, 0, 0x20, 0, 0, 0};
    const size_t doc_len = p->total - 4U - p->poc - 7U;
    assert(doc_len >= sizeof point && p->total <= sizeof p->plain);
    DSD_MEMSET(p->plain, 0, sizeof p->plain);
    DSD_MEMCPY(p->plain, head, sizeof head);
    DSD_MEMCPY(p->plain + 7, point, sizeof point);
    p->plain[8] = (uint8_t)(doc_len - 2U);
    for (size_t i = 7U + sizeof point; i < 7U + doc_len; ++i) {
        p->plain[i] = 0x38;
    }
}

/* The ECB block at @p b that holds CRC32 octets: the octets of it after the document are free, and are searched until
   the CRC32 over the span, which takes in the block's own ciphertext, agrees with the ciphertext's CRC32 octets. */
static void
aes_encrypt_crc_block(ecb_pdu* p, int cipher, size_t b) {
    const size_t doc_end = p->total - 4U - p->poc;
    const size_t crc_at = p->total - 4U;
    assert(b < doc_end && b + 16U > crc_at && b + 16U <= p->total && doc_end + 2U <= b + 16U);
    for (unsigned v = 0; v < 65536U; ++v) {
        p->plain[doc_end] = (uint8_t)(v >> 8U);
        p->plain[doc_end + 1U] = (uint8_t)v;
        aes_encrypt_block(cipher, p->plain + b, p->sent + b);
        uint8_t crc[4];
        crc32_after(p->sent + 3, p->total - 8U, crc);
        if (memcmp(crc, p->sent + crc_at, b + 16U - crc_at) == 0) {
            DSD_MEMCPY(p->sent + crc_at, crc, 4U);
            return;
        }
    }
    assert(!"no free octets give a consistent CRC32");
}

/* ECB from octet 3, as the decoder decrypts: a block that ends before the CRC32 is encrypted; one holding CRC32
   octets is solved for (aes_encrypt_crc_block()); one that reaches past the received octets cannot be sent whole, so
   its received octets go as they are. */
static void
aes_encrypt(ecb_pdu* p, int cipher) {
    DSD_MEMCPY(p->sent, p->plain, sizeof p->sent);
    for (size_t b = 3U; b < p->total - 4U; b += 16U) {
        if (b + 16U <= p->total - 4U) {
            aes_encrypt_block(cipher, p->plain + b, p->sent + b);
        } else if (b + 16U <= p->total) {
            aes_encrypt_crc_block(p, cipher, b);
            return;
        } else {
            break;
        }
    }
    mnis_crc32(p);
}

/* BP or RC4 over the window the decoder decrypts: octet 3 up to the pad octets. */
static void
stream_encrypt(ecb_pdu* p, int cipher) {
    const size_t len = p->total - 4U - p->poc - 3U;
    uint8_t stream[80];
    assert(len <= sizeof stream);
    if (cipher == CIPHER_BP) {
        for (size_t i = 0; i < len; ++i) {
            stream[i] = (uint8_t)(i % 2U == 0U ? BPK[BP_KEY_INDEX] >> 8U : BPK[BP_KEY_INDEX] & 0xFFU);
        }
    } else {
        const uint8_t iv[9] = {(uint8_t)(k_rc4_row >> 32U), (uint8_t)(k_rc4_row >> 24U), (uint8_t)(k_rc4_row >> 16U),
                               (uint8_t)(k_rc4_row >> 8U),  (uint8_t)k_rc4_row,          (uint8_t)(k_rc4_mi >> 24U),
                               (uint8_t)(k_rc4_mi >> 16U),  (uint8_t)(k_rc4_mi >> 8U),   (uint8_t)k_rc4_mi};
        rc4_block_output(256, 9, (int)len, iv, stream);
    }
    DSD_MEMCPY(p->sent, p->plain, sizeof p->sent);
    for (size_t i = 0; i < len; ++i) {
        p->sent[3U + i] ^= stream[i];
    }
    mnis_crc32(p);
}

static void
build_pdu(const ecb_case* c, ecb_pdu* p) {
    DSD_MEMSET(p, 0, sizeof *p);
    if (c->shape == SHAPE_PARTIAL) {
        p->blocks = 1U;
        p->block_octets = 18U;
        p->rate34 = 1;
        p->poc = 1U;
    } else if (c->shape == SHAPE_COVERED) {
        p->blocks = 4U;
        p->block_octets = 12U;
        p->poc = 3U;
    } else {
        p->blocks = c->confirmed ? 6U : 5U;
        p->block_octets = c->confirmed ? 10U : 12U;
        p->poc = 1U;
    }
    p->total = 10U + p->blocks * p->block_octets;
    build_plain(p);
    if (c->cipher == CIPHER_AES128 || c->cipher == CIPHER_AES256) {
        aes_encrypt(p, c->cipher);
    } else {
        stream_encrypt(p, c->cipher);
    }
}

/* The decoder's keys: the AES key words imported under KEY_ID (both segments for AES-128, all four for AES-256), the
   RC4 key under KEY_ID, or the BP key index forced. */
static void
load_keys(dsd_state* state, const ecb_case* c) {
    static const int offsets[4] = {0x000, 0x101, 0x201, 0x301};
    if (c->cipher == CIPHER_AES128 || c->cipher == CIPHER_AES256) {
        const size_t words = aes_key_bytes(c->cipher) / 8U;
        for (size_t w = 0; w < words; ++w) {
            state->rkey_array[KEY_ID + offsets[w]] = k_aes_words[w];
            state->rkey_array_loaded[KEY_ID + offsets[w]] = 1U;
        }
    } else if (c->cipher == CIPHER_RC4) {
        state->rkey_array[KEY_ID] = k_rc4_row;
        state->rkey_array_loaded[KEY_ID] = 1U;
    } else {
        state->M = 1;
        state->K = BP_KEY_INDEX;
    }
}

static void
clear_keys(dsd_state* state) {
    static const int offsets[4] = {0x000, 0x101, 0x201, 0x301};
    for (size_t w = 0; w < 4U; ++w) {
        state->rkey_array[KEY_ID + offsets[w]] = 0ULL;
        state->rkey_array_loaded[KEY_ID + offsets[w]] = 0U;
    }
    state->M = 0;
    state->K = 0;
    state->dmr_so = 0;
    state->payload_algid = 0;
    state->payload_keyid = 0;
    state->payload_mi = 0;
}

/* The Motorola encryption header (DPF 15, SAP 9, MFID 0x10, ENC 1): AES-128 (ALG 4) or AES-256 (ALG 5) with MI 0, RC4
   (ALG 1) with its MI, or BP (ALG 0). */
static void
enc_header(const ecb_case* c, uint8_t enc[12]) {
    static const uint8_t alg[4] = {4, 5, 0, 1};
    DSD_MEMSET(enc, 0, 12U);
    enc[0] = 0x9F;
    enc[1] = 0x10;
    enc[2] = (uint8_t)((alg[c->cipher] << 4U) | 0x01U);
    enc[3] = KEY_ID;
    if (c->cipher == CIPHER_RC4) {
        enc[6] = (uint8_t)(k_rc4_mi >> 24U);
        enc[7] = (uint8_t)(k_rc4_mi >> 16U);
        enc[8] = (uint8_t)(k_rc4_mi >> 8U);
        enc[9] = (uint8_t)k_rc4_mi;
    }
}

/* The standard header: DPF 2 or 3 (FSN 1000, a whole message), SAP 9, target 200, source @p source, the pad octet
   count, and Blocks to Follow counting the two proprietary headers. */
static void
std_header(const ecb_case* c, const ecb_pdu* p, uint32_t source, uint8_t hdr[12]) {
    DSD_MEMSET(hdr, 0, 12U);
    hdr[0] = (uint8_t)((c->confirmed ? 0x03U : 0x02U) | ((p->poc & 0x10U) ? 0x10U : 0U));
    hdr[1] = (uint8_t)(0x90U | (p->poc & 0x0FU));
    hdr[4] = 200;
    hdr[5] = (uint8_t)(source >> 16U);
    hdr[6] = (uint8_t)(source >> 8U);
    hdr[7] = (uint8_t)source;
    hdr[8] = (uint8_t)(0x80U | (p->blocks + 2U));
    hdr[9] = c->confirmed ? 0x08U : 0U;
}

static void
send_blocks(dsd_opts* opts, dsd_state* state, const ecb_case* c, const ecb_pdu* p) {
    for (size_t b = 0; b < p->blocks; ++b) {
        const uint8_t* data = p->sent + 10U + b * p->block_octets;
        if (p->rate34) {
            send_r34_unconfirmed_block(opts, state, data);
        } else if (c->confirmed) {
            send_confirmed_block(opts, state, (uint8_t)b, data, b == 0U ? c->blk : BLK_OK);
        } else {
            uint8_t bits[96];
            unpack(data, bits, 12U);
            send_burst_bits(opts, state, bits, k_no_reserved, 0x07);
        }
    }
}

static int
count_location_rows(const char* path) {
    FILE* file = dsd_fopen_private(path, "rb");
    if (file == NULL) {
        return -1;
    }
    int rows = 0;
    int ch;
    while ((ch = fgetc(file)) != EOF) {
        if (ch == '\n') {
            ++rows;
        }
    }
    const int read_error = ferror(file);
    const int close_error = fclose(file);
    return read_error || close_error ? -1 : rows;
}

/* The feed's newest revision. */
static uint64_t
latest_feed_rev(const dsd_state* state) {
    static dsd_position_fix kept[64];
    uint64_t latest = 0U;
    dsd_position_feed_meta meta;
    uint64_t after = 0U;
    do {
        const int n = dsd_position_feed_copy_since(state, after, kept, 64U, &meta);
        for (int i = 0; i < n; ++i) {
            if (kept[i].rev > latest) {
                latest = kept[i].rev;
            }
        }
        if (n <= 0) {
            break;
        }
        after = meta.last_seq;
    } while (meta.more);
    return latest;
}

static const Event_History*
newest_row(const dsd_state* state) {
    return &state->event_history_s[0].Event_History_Items[1];
}

/* Whether the newest history row holds the published point, from a clean packet. */
static int
row_has_point(const Event_History* row) {
    return row->pos.valid == 1U && row->pos.lat_e7 == POINT_LAT_E7 && row->pos.lon_e7 == POINT_LON_E7
           && row->crc_invalid == 0U;
}

/* Whether the case's one notice is the encrypted-packet notice, in its row and the slot string, with no position. */
static int
encrypted_notice(const dsd_state* state, uint64_t added) {
    const Event_History* row = newest_row(state);
    return added == 1U && row->pos.valid == 0U && strstr(row->event_string, "ENC PDU") != NULL
           && strstr(state->dmr_lrrp_gps[0], "ENC PDU") != NULL;
}

/* What one case left on every surface a position reaches: the history row, the feed, the slot string and -L. */
static int
outcome_ok(const dsd_state* state, int outcome, uint64_t added, int rows, int fed) {
    const int slot_point = strstr(state->dmr_lrrp_gps[0], "(11.250000, 45.000000)") != NULL;
    if (outcome == OUT_PUBLISHED) {
        return added == 1U && row_has_point(newest_row(state)) && rows == 1 && fed && slot_point;
    }
    if (rows != 0 || fed || slot_point) {
        return 0;
    }
    return outcome == OUT_ENCRYPTED ? encrypted_notice(state, added) : added == 0U;
}

/* Each case reports from a radio of its own: the feed keeps no repeat of a radio's last kept fix. */
static int
run_case(dsd_opts* opts, dsd_state* state, const ecb_case* c, int mode, uint32_t source, const char* loc) {
    ecb_pdu p;
    build_pdu(c, &p);
    uint8_t hdr[12];
    uint8_t enc[12];
    uint8_t ext[12] = {0};
    std_header(c, &p, source, hdr);
    enc_header(c, enc);
    DSD_MEMCPY(ext, p.sent, 10U);

    opts->aggressive_framesync = mode == MODE_RELAXED ? 0 : 1;
    state->currentslot = 0;
    state->dmr_lrrp_gps[0][0] = '\0';
    load_keys(state, c);
    const int rows_before = count_location_rows(loc);
    const uint64_t rev_before = latest_feed_rev(state);
    const uint64_t before = state->event_history_s[0].push_seq;

    send_checked_header(opts, state, hdr);
    send_checked_header(opts, state, enc);
    send_checked_header(opts, state, ext);
    send_blocks(opts, state, c, &p);

    const uint64_t added = state->event_history_s[0].push_seq - before;
    const int rows = count_location_rows(loc) - rows_before;
    const int fed = latest_feed_rev(state) > rev_before;
    const int ok = outcome_ok(state, c->outcome[mode], added, rows, fed);
    if (!ok) {
        const Event_History* row = newest_row(state);
        DSD_FPRINTF(
            stderr,
            "\nFAIL: %s (%s): want outcome %d; added %llu rows %d fed %d pos %u crc %02X\n row: %s\n slot: %s\n",
            c->what, mode == MODE_RELAXED ? "-F" : "strict", c->outcome[mode], (unsigned long long)added, rows, fed,
            row->pos.valid, row->crc_invalid, row->event_string, state->dmr_lrrp_gps[0]);
    }
    clear_keys(state);
    return ok ? 0 : 1;
}

static const ecb_case k_cases[] = {
    {.what = "AES-128 ECB, a block holding the unchecked octet and a CRC32 octet",
     .shape = SHAPE_STRADDLE,
     .cipher = CIPHER_AES128,
     .outcome = {OUT_ENCRYPTED, OUT_ENCRYPTED}},
    {.what = "AES-256 ECB, a block holding the unchecked octet and a CRC32 octet",
     .shape = SHAPE_STRADDLE,
     .cipher = CIPHER_AES256,
     .outcome = {OUT_ENCRYPTED, OUT_ENCRYPTED}},
    {.what = "AES-128 ECB, document octets in a block never received whole",
     .shape = SHAPE_PARTIAL,
     .cipher = CIPHER_AES128,
     .outcome = {OUT_ENCRYPTED, OUT_ENCRYPTED}},
    {.what = "AES-256 ECB, document octets in a block never received whole",
     .shape = SHAPE_PARTIAL,
     .cipher = CIPHER_AES256,
     .outcome = {OUT_ENCRYPTED, OUT_ENCRYPTED}},
    {.what = "AES-128 ECB, the document ends with a block inside the CRC32 span",
     .shape = SHAPE_COVERED,
     .cipher = CIPHER_AES128,
     .outcome = {OUT_PUBLISHED, OUT_PUBLISHED}},
    {.what = "AES-256 ECB, the document ends with a block inside the CRC32 span",
     .shape = SHAPE_COVERED,
     .cipher = CIPHER_AES256,
     .outcome = {OUT_PUBLISHED, OUT_PUBLISHED}},
    {.what = "AES-128 ECB, confirmed, the straddling block covered by passing CRC-9s",
     .shape = SHAPE_STRADDLE,
     .confirmed = 1,
     .cipher = CIPHER_AES128,
     .outcome = {OUT_PUBLISHED, OUT_PUBLISHED}},
    {.what = "AES-256 ECB, confirmed, the straddling block covered by passing CRC-9s",
     .shape = SHAPE_STRADDLE,
     .confirmed = 1,
     .cipher = CIPHER_AES256,
     .outcome = {OUT_PUBLISHED, OUT_PUBLISHED}},
    {.what = "AES-128 ECB, confirmed, a failed CRC-9",
     .shape = SHAPE_STRADDLE,
     .confirmed = 1,
     .cipher = CIPHER_AES128,
     .blk = BLK_FAILED,
     .outcome = {OUT_NONE, OUT_ENCRYPTED}},
    {.what = "AES-128 ECB, confirmed, a RAS-accepted CRC-9",
     .shape = SHAPE_STRADDLE,
     .confirmed = 1,
     .cipher = CIPHER_AES128,
     .blk = BLK_RAS,
     .outcome = {OUT_NONE, OUT_ENCRYPTED}},
    {.what = "BP, the straddling shape",
     .shape = SHAPE_STRADDLE,
     .cipher = CIPHER_BP,
     .outcome = {OUT_PUBLISHED, OUT_PUBLISHED}},
    {.what = "RC4, the straddling shape",
     .shape = SHAPE_STRADDLE,
     .cipher = CIPHER_RC4,
     .outcome = {OUT_PUBLISHED, OUT_PUBLISHED}},
    {.what = "BP, the partial shape",
     .shape = SHAPE_PARTIAL,
     .cipher = CIPHER_BP,
     .outcome = {OUT_PUBLISHED, OUT_PUBLISHED}},
    {.what = "RC4, the partial shape",
     .shape = SHAPE_PARTIAL,
     .cipher = CIPHER_RC4,
     .outcome = {OUT_PUBLISHED, OUT_PUBLISHED}},
};

/* Defined short data (DPF 13, SAP 10, UTF-8) whose header declares 32 bits of padding: 16 octets of text, encrypted as
   one AES-128 ECB block, then the 4 padding octets in clear and the CRC32, in two rate-1/2 blocks. The read range is the
   packet's checked length (20 octets) whatever its decoder, so it reaches into a second block never received whole: a
   decided limit, the packet gives the encrypted-packet notice and no text, in strict mode and with -F. */
static int
test_short_data_bit_padding(dsd_opts* opts, dsd_state* state) {
    static const char text[17] = "SHORT DATA 1139!";
    static const ecb_case aes = {.cipher = CIPHER_AES128};
    uint8_t sent[24] = {0};
    aes_encrypt_block(CIPHER_AES128, (const uint8_t*)text, sent);
    crc32_after(sent, 20U, sent + 20);
    // DPF 13, SAP 10, three appended blocks (the encryption header and the two data blocks), target 200 from 4100,
    // DD format 0x12 (UTF-8), 32 bits of padding.
    static const uint8_t hdr[12] = {0x0D, 0xA3, 0x00, 0x00, 200, 0x00, 0x10, 0x04, 0x12U << 2U, 32, 0, 0};
    uint8_t enc[12];
    enc_header(&aes, enc);
    int rc = 0;
    for (int mode = 0; mode < MODE_COUNT; ++mode) {
        opts->aggressive_framesync = mode == MODE_RELAXED ? 0 : 1;
        state->currentslot = 0;
        load_keys(state, &aes);
        const uint64_t before = state->event_history_s[0].push_seq;
        send_checked_header(opts, state, hdr);
        send_checked_header(opts, state, enc);
        for (size_t b = 0; b < 2U; ++b) {
            uint8_t bits[96];
            unpack(sent + 12U * b, bits, 12U);
            send_burst_bits(opts, state, bits, k_no_reserved, 0x07);
        }
        const Event_History* row = newest_row(state);
        if (state->event_history_s[0].push_seq != before + 1U || strstr(row->event_string, text) != NULL
            || strstr(row->event_string, "ENC PDU") == NULL) {
            DSD_FPRINTF(stderr, "\nFAIL: short data with bit padding (%s): crc %02X\n row: %s\n",
                        mode == MODE_RELAXED ? "-F" : "strict", row->crc_invalid, row->event_string);
            rc = 1;
        }
        clear_keys(state);
    }
    return rc;
}

/* The ordinary (non-MNIS) packet as a positive control: defined short data (DPF 13, SAP 10, UTF-8) with no bit padding,
   32 octets of text encrypted as two AES-128 ECB blocks, then the CRC32, in three rate-1/2 blocks. Its read range ends
   with the second block, inside the CRC32 span that starts at octet 0, so it decrypts and its text is published, in
   strict mode and with -F. */
static int
test_short_data_covered(dsd_opts* opts, dsd_state* state) {
    static const char text[33] = "SHORT DATA 1139, TWO ECB BLOCKS.";
    static const ecb_case aes = {.cipher = CIPHER_AES128};
    uint8_t sent[36] = {0};
    aes_encrypt_block(CIPHER_AES128, (const uint8_t*)text, sent);
    aes_encrypt_block(CIPHER_AES128, (const uint8_t*)text + 16, sent + 16);
    crc32_after(sent, 32U, sent + 32);
    // DPF 13, SAP 10, four appended blocks (the encryption header and three data blocks), target 200 from 4101,
    // DD format 0x12 (UTF-8), no padding.
    static const uint8_t hdr[12] = {0x0D, 0xA4, 0x00, 0x00, 200, 0x00, 0x10, 0x05, 0x12U << 2U, 0, 0, 0};
    uint8_t enc[12];
    enc_header(&aes, enc);
    int rc = 0;
    for (int mode = 0; mode < MODE_COUNT; ++mode) {
        opts->aggressive_framesync = mode == MODE_RELAXED ? 0 : 1;
        state->currentslot = 0;
        load_keys(state, &aes);
        const uint64_t before = state->event_history_s[0].push_seq;
        send_checked_header(opts, state, hdr);
        send_checked_header(opts, state, enc);
        for (size_t b = 0; b < 3U; ++b) {
            uint8_t bits[96];
            unpack(sent + 12U * b, bits, 12U);
            send_burst_bits(opts, state, bits, k_no_reserved, 0x07);
        }
        const Event_History* row = newest_row(state);
        if (state->event_history_s[0].push_seq != before + 1U || strstr(row->event_string, text) == NULL
            || strstr(row->event_string, "ENC PDU") != NULL || row->crc_invalid != 0U) {
            DSD_FPRINTF(stderr, "\nFAIL: covered short data (%s): crc %02X\n row: %s\n",
                        mode == MODE_RELAXED ? "-F" : "strict", row->crc_invalid, row->event_string);
            rc = 1;
        }
        clear_keys(state);
    }
    return rc;
}

int
main(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    state->event_history_s = calloc(2, sizeof(Event_History_I));
    assert(state->event_history_s);
    for (int slot = 0; slot < 2; ++slot) {
        init_event_history(&state->event_history_s[slot], 0, 255);
    }
    state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    InitAllFecFunction();
    assert(dmr_test_check_reference_burst());

    char loc[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(loc, sizeof loc, "dmr-ecb-coverage");
    assert(fd >= 0 && dsd_close(fd) == 0);
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", loc);
    opts->lrrp_file_output = 1;

    int rc = dsd_position_feed_start(state) != 0 ? 1 : 0;
    for (int mode = 0; mode < MODE_COUNT; ++mode) {
        for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; ++i) {
            rc |= run_case(opts, state, &k_cases[i], mode, 3000U + (uint32_t)(mode * 64) + (uint32_t)i, loc);
        }
    }

    rc |= test_short_data_bit_padding(opts, state);
    rc |= test_short_data_covered(opts, state);

    opts->lrrp_file_output = 0;
    if (dsd_remove_file(loc) != 0) {
        rc = 1;
    }
    dsd_state_ext_free_all(state);
    free(state->event_history_s);
    free(state);
    free(opts);
    if (rc == 0) {
        puts("DMR_BLOCK_ECB_COVERAGE: PASS");
    }
    return rc;
}
