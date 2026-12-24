// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * NXDN DES and AES voice from the received frames to the vocoder's bits: the real frame decoder, channel decoders,
 * elements and vocoder, on frames built here around the published tone vectors of NXDN TS 1-D v1.3 clause 7.2.1. The
 * bits the vocoder synthesizes are read back from the frame log.
 *
 * An encryption session is two superframes keyed by one received IV (TS 1-D clause 5.4.4.2). Without one, or once its
 * transmission ended, encrypted voice with a loaded key is silent: never synthesized from another key stream.
 */

#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/des.h>
#include <dsd-neo/crypto/nxdn_keystream.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>
#include <dsd-neo/protocol/nxdn/nxdn_cc_hunt.h>
#include <dsd-neo/protocol/nxdn/nxdn_const.h>
#include <dsd-neo/protocol/nxdn/nxdn_deperm.h>
#include <mbelib-neo/mbelib.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/position.h"
#include "dsd-neo/core/state_fwd.h"
#include "nxdn_const_reinclude.h" // IWYU pragma: keep
#include "nxdn_internal.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

/* The frame the dibit reader hands nxdn_frame(), already scrambled as on the air. */
static uint8_t g_frame[182];
static size_t g_frame_pos;

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    (void)state;
    uint8_t dibit = 0U;
    if (g_frame_pos < sizeof(g_frame)) {
        dibit = g_frame[g_frame_pos++];
    }
    if (out_soft != NULL) {
        DSD_MEMSET(out_soft, 0, sizeof(*out_soft));
        out_soft->reliability = 255U;
    }
    return dibit;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
printFrameSync(const dsd_opts* opts, const dsd_state* state, const char* frametype, int offset,
               const char* modulation) {
    (void)opts;
    (void)state;
    (void)frametype;
    (void)offset;
    (void)modulation;
}

/* GPS reports are not under test; the stubs keep the link free of their library. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_gps_report(const dsd_opts* opts, dsd_state* state, const uint8_t* input, size_t input_bits, uint32_t src,
                const dsd_position_origin* origin) {
    (void)opts;
    (void)state;
    (void)input;
    (void)input_bits;
    (void)src;
    (void)origin;
}

uint8_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_sentence_checker(const dsd_opts* opts, dsd_state* state, const uint8_t* input, uint8_t slot, int len_bytes,
                      int packet_verified, const dsd_position_origin* origin) {
    (void)opts;
    (void)state;
    (void)input;
    (void)slot;
    (void)len_bytes;
    (void)packet_verified;
    (void)origin;
    return 0U;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_payload_framed(const uint8_t* input, int len_bytes) {
    (void)input;
    (void)len_bytes;
    return 0;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif

/* NXDN TS 1-D clauses 7.2.1.2 and 7.2.1.3: one session of the encrypted EHR 1031 Hz tone, each word with its FEC. */
static const char k_des_words[32][19] = {
    "5A15117BC1A2267FA5", "FDB29C8B16A43BFC9B", "12119A8C7ED5F4712D", "5CD92943840389B3E7", "667F483093AE6E8012",
    "2C7778404A1AC1299B", "EA0ABC8435BC2943A1", "403684D936BA5D8B82", "9046C209B217777E56", "45CCC260D1E3FE98CA",
    "46AF37612AF2F3C919", "85B75E23B79D259597", "AE7A6D5784C22E53D7", "D6563E77F8652DF7D4", "98942BDC8857F4F52E",
    "959829B3C31A9086D9", "7F9929683AC175A994", "8A5F512DD6F904E6D2", "BC1679CE445EE2B490", "4B7E315EEC9B1C534E",
    "F27899AB1451775575", "0D5D2214E38AFC1CC4", "EAF96DA3D359FA44FB", "BC659A00CE74428F3E", "86A31BAC528074E403",
    "0B621F54051A13994D", "31C5FB690EABA11D71", "3D2F3CFB6AD5A2C740", "57DE8320BE6E3F66E6", "ACFE50291649E11832",
    "3F88465CD4C8440FF4", "D827718948CC6A04B1",
};
static const char k_aes_words[32][19] = {
    "BD4503BDC7F187AF31", "72FFC7506DB58330D0", "5C0BC6F1471DDE572B", "17D7202AF5EA342472", "4AEF6528DA8145E9BD",
    "916D09EC70C2D7E5FC", "15A25D968FD1A7F14E", "DB6E471655BBA93502", "6579296763DCF3F8CD", "4E97E1AB77B9C8E5C8",
    "A1390C285695DB3667", "BBAE0D4F69A2FC8AFF", "2D60701DF171C735B7", "F40E8FB1BB3F9A558D", "7485751FE484A653BB",
    "644E705B916A310BCF", "50DD37B40C5EBD3638", "6CB7C18B179DB8F2CB", "49245FCEB8D050735F", "7E2D9F89A6ED1FA25F",
    "E894C53A4D7B5AFBBF", "2CB7A7B4B827B6BD42", "D1F438BC58B930432B", "664A0B0155CBE78BBC", "C683C9BAE6002F0D04",
    "E8D8D9ACDA07ADE722", "79B5E87D9E41418C13", "E220F3E27131907C6B", "2948D6C1C2EFA230C0", "73B3D3BCFA3E3BB0C7",
    "00D78E91160FD8FA75", "0FA9A6E8D5160D1F3C",
};
static const unsigned long long k_key[4] = {0xABCDEF0123456789ULL, 0xCDEF0123456789ABULL, 0xEF0123456789ABCDULL,
                                            0x0123456789ABCDEFULL};
static const uint64_t k_iv1 = 0xABCDEF1234567890ULL;
static const uint64_t k_iv2 = 0x0F1E2D3C4B5A6978ULL;
/* The tone's 49 bits as the frame log prints them. */
static const unsigned long long k_tone = 0xFEE21212121000ULL;

enum { CIPHER_CLEAR = 0, CIPHER_DES = 2, CIPHER_AES = 3 };

/* Conventional outbound channel (RDCH): two FACCH1s with a non-superframe SACCH (a transmission's first and last
   frame), and a superframe SACCH with voice. */
enum { LICH_HEADER = 0x41, LICH_VOICE = 0x57 };

#define MAX_WORDS 256

/* What the vocoder did with the voice words handed to it, in order: the 49 bits it synthesized, or a mute. */
typedef struct {
    int words;
    int muted[MAX_WORDS];
    unsigned long long data[MAX_WORDS];
} voice_trace;

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    int cipher;
    int lost_frame; /* 1-4: this frame of a superframe sent is never read */
    int skip_first; /* a superframe sent begins after this many frames, not sent and taking no time */
    int stop_after; /* and ends after this many, when not 0 */
    char log_path[DSD_TEST_PATH_MAX];
    voice_trace trace;
} fixture;

static mbe_parms g_parms[6];
static short g_audio[2][200000];

static int
expect_long(const char* tag, long long got, long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %lld want %lld\n", tag, got, want);
        return 1;
    }
    return 0;
}

static void
put_bits(uint8_t* bits, size_t at, uint64_t value, size_t width) {
    for (size_t i = 0; i < width; ++i) {
        bits[at + i] = (uint8_t)((value >> (width - 1U - i)) & 1U);
    }
}

/* The rate-1/2 K=5 code every NXDN channel uses, over @p n input bits. */
static void
conv_encode(const uint8_t* in, size_t n, uint8_t* coded) {
    static const uint8_t PARITY[32] = {
        0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 1, 1, 0, 1, 0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1, 0, 0, 1,
    };
    unsigned int reg = 0U;
    for (size_t i = 0; i < n; i++) {
        reg = ((reg << 1U) | in[i]) & 0x1FU;
        coded[2U * i] = PARITY[reg & 0x19U];
        coded[(2U * i) + 1U] = PARITY[reg & 0x17U];
    }
}

/* A FACCH1 (TS 1-A clause 4.5.4) of @p elements, its CRC-12 failing when @p damaged. */
static void
facch1_encode(uint8_t out[144], const uint8_t elements[80], int damaged) {
    uint8_t trellis[96];
    uint8_t coded[192];
    uint8_t punctured[144];
    DSD_MEMSET(trellis, 0, sizeof(trellis));
    DSD_MEMCPY(trellis, elements, 80U);
    put_bits(trellis, 80U, (uint64_t)(crc12f(trellis, 80) ^ (damaged ? 0x5A5 : 0)) & 0xFFFU, 12U);
    conv_encode(trellis, 96U, coded);
    size_t n = 0;
    for (size_t k = 0; k < 48U; k++) {
        punctured[n++] = coded[(k * 4U) + 0U];
        punctured[n++] = coded[(k * 4U) + 2U];
        punctured[n++] = coded[(k * 4U) + 3U];
    }
    for (size_t i = 0; i < 144U; i++) {
        out[i] = punctured[PERM_16_9[i]];
    }
}

/* A SACCH (TS 1-A clause 4.5.2): structure @p sf, RAN 1 and 18 element bits. */
static void
sacch_encode(uint8_t out[60], uint8_t sf, const uint8_t elements[18]) {
    uint8_t trellis[36];
    uint8_t coded[72];
    uint8_t punctured[60];
    DSD_MEMSET(trellis, 0, sizeof(trellis));
    put_bits(trellis, 0U, sf, 2U);
    put_bits(trellis, 2U, 1U, 6U);
    DSD_MEMCPY(&trellis[8], elements, 18U);
    put_bits(trellis, 26U, crc6(trellis, 26), 6U);
    conv_encode(trellis, 36U, coded);
    size_t n = 0;
    for (size_t i = 0; i < 72U; i++) {
        if ((i % 12U) != 5U && (i % 12U) != 11U) {
            punctured[n++] = coded[i];
        }
    }
    for (size_t i = 0; i < 60U; i++) {
        out[i] = punctured[PERM_12_5[i]];
    }
}

/* Send the frame @p lich with the coded SACCH @p sacch60 and the 288 bits @p body after it, one frame after the last. */
static void
send_coded(fixture* f, uint8_t lich, const uint8_t sacch60[60], const uint8_t body[288]) {
    uint8_t bits[364];
    DSD_MEMSET(bits, 0, sizeof(bits));
    const uint8_t full = (uint8_t)(lich << 1U);
    const uint8_t parity = (uint8_t)(((full >> 7U) + (full >> 6U) + (full >> 5U) + (full >> 4U)) & 1U);
    for (size_t i = 0; i < 8U; i++) {
        bits[2U * i] = (uint8_t)(((full | parity) >> (7U - i)) & 1U);
        bits[(2U * i) + 1U] = 1U;
    }
    DSD_MEMCPY(&bits[16], sacch60, 60U);
    DSD_MEMCPY(&bits[76], body, 288U);
    for (size_t i = 0; i < 182U; i++) {
        g_frame[i] = (uint8_t)((bits[2U * i] << 1U) | bits[(2U * i) + 1U]);
    }
    nxdn_descramble_with_seed(g_frame, 182, 0U);
    g_frame_pos = 0U;
    f->state->symbolcnt += 192;
    (void)nxdn_frame(f->opts, f->state);
}

/* A VCALL, TX_REL or DISC (@p type, with any flag bits above bit 5) of group 0x123 from 0x456 with @p cipher, key ID 1. */
static void
call_elements(uint8_t out[80], uint8_t type, int cipher) {
    DSD_MEMSET(out, 0, 80U);
    put_bits(out, 0U, type, 8U);
    put_bits(out, 16U, 1U, 3U); // group call
    put_bits(out, 24U, 0x456U, 16U);
    put_bits(out, 40U, 0x123U, 16U);
    put_bits(out, 56U, (uint64_t)cipher, 2U);
    put_bits(out, 58U, cipher != CIPHER_CLEAR ? 1U : 0U, 6U);
}

static void
iv_elements(uint8_t out[80], uint64_t iv) {
    DSD_MEMSET(out, 0, 80U);
    put_bits(out, 2U, 0x03U, 6U);
    put_bits(out, 8U, iv, 64U);
}

/* A frame of two FACCH1s outside the superframe: a transmission's first frame or its release. */
static void
send_pair(fixture* f, const uint8_t a[80], const uint8_t b[80], int b_damaged) {
    uint8_t sacch[60];
    uint8_t body[288];
    uint8_t idle[18];
    DSD_MEMSET(idle, 0, sizeof(idle));
    put_bits(idle, 2U, 0x10U, 6U); // IDLE
    sacch_encode(sacch, 0U, idle);
    facch1_encode(&body[0], a, 0);
    facch1_encode(&body[144], b, b_damaged);
    send_coded(f, LICH_HEADER, sacch, body);
}

/* A transmission's first frame: its VCALL, and the first IV, which @p iv_lost damages. */
static void
send_header(fixture* f, uint64_t iv, int iv_lost) {
    uint8_t vcall[80];
    uint8_t vcall_iv[80];
    call_elements(vcall, 0x01U, f->cipher);
    iv_elements(vcall_iv, iv);
    send_pair(f, vcall, vcall_iv, iv_lost);
}

static void
send_release(fixture* f, uint8_t type) {
    uint8_t release[80];
    call_elements(release, type, CIPHER_CLEAR);
    put_bits(release, 16U, 2U, 3U); // a release names no call type
    send_pair(f, release, release, 0);
}

/* Words @p first onwards of the published session in the four frames of a superframe whose SACCH carries @p message. */
static void
send_superframe(fixture* f, const uint8_t message[80], int first) {
    static const uint8_t k_sf[4] = {3U, 2U, 1U, 0U};
    const char (*const words)[19] = f->cipher == CIPHER_AES ? k_aes_words : k_des_words;
    for (int part = 0; part < 4; part++) {
        if (part < f->skip_first || (f->stop_after != 0 && part >= f->stop_after)) {
            continue;
        }
        if (part + 1 == f->lost_frame) {
            f->state->symbolcnt += 192;
            continue;
        }
        uint8_t sacch[60];
        uint8_t body[288];
        sacch_encode(sacch, k_sf[part], &message[(size_t)part * 18U]);
        for (size_t w = 0; w < 4U; w++) {
            const char* const hex = words[(size_t)first + ((size_t)part * 4U) + w];
            for (size_t i = 0; i < 18U; i++) {
                const unsigned nibble = hex[i] <= '9' ? (unsigned)(hex[i] - '0') : (unsigned)(hex[i] - 'A') + 10U;
                put_bits(body, (w * 72U) + (i * 4U), nibble, 4U);
            }
        }
        send_coded(f, LICH_VOICE, sacch, body);
    }
}

/* A session's first superframe (its SACCH repeats the VCALL) and its second (it carries the next session's IV). */
static void
send_vcall_superframe(fixture* f) {
    uint8_t vcall[80];
    call_elements(vcall, 0x01U, f->cipher);
    send_superframe(f, vcall, 0);
}

static void
send_iv_superframe(fixture* f, uint64_t next_iv) {
    uint8_t vcall_iv[80];
    iv_elements(vcall_iv, next_iv);
    send_superframe(f, vcall_iv, 16);
}

static int
open_log(fixture* f) {
    const int fd = dsd_test_mkstemp(f->log_path, sizeof(f->log_path), "dsdneo_nxdn_session");
    if (fd < 0) {
        return 1;
    }
    (void)dsd_close(fd);
    DSD_SNPRINTF(f->opts->frame_log_file, sizeof(f->opts->frame_log_file), "%s", f->log_path);
    return 0;
}

/* Read what the vocoder did since the last call, and start over. */
static int
take_trace(fixture* f) {
    dsd_frame_log_close(f->opts);
    DSD_MEMSET(&f->trace, 0, sizeof(f->trace));
    FILE* fp = dsd_fopen_existing_regular_file(f->log_path, "r");
    if (fp == NULL) {
        return 1;
    }
    char line[512];
    while (fgets(line, sizeof(line), fp) != NULL && f->trace.words < MAX_WORDS) {
        const char* const data = strstr(line, "data=");
        if (strstr(line, "action=mute") != NULL) {
            f->trace.muted[f->trace.words++] = strstr(line, "type=NXDN_NO_IV") != NULL ? 1 : 2;
        } else if (strstr(line, "FRAME AMBE ") != NULL && data != NULL) {
            f->trace.data[f->trace.words++] = strtoull(data + 5, NULL, 16);
        }
    }
    (void)fclose(fp);
    (void)remove(f->log_path);
    return open_log(f);
}

static void
load_key(dsd_state* state, int cipher) {
    if (cipher == CIPHER_DES) {
        state->R = k_key[0];
        state->scalar_key_present[0] = 1;
    } else if (cipher == CIPHER_AES) {
        for (size_t i = 0; i < 32U; i++) {
            state->aes_key[i] = (uint8_t)(k_key[i / 8U] >> (56U - (8U * (i % 8U))));
        }
        state->aes_key_loaded[0] = 1;
    }
}

static int
setup(fixture* f, int cipher) {
    DSD_MEMSET(f, 0, sizeof(*f));
    f->opts = (dsd_opts*)calloc(1U, sizeof(*f->opts));
    f->state = (dsd_state*)calloc(1U, sizeof(*f->state));
    if (f->opts == NULL || f->state == NULL) {
        abort();
    }
    f->cipher = cipher;
    dsd_state* const state = f->state;
    state->synctype = DSD_SYNC_NXDN_POS;
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    state->nxdn_last_ran = (unsigned int)-1;
    state->cur_mp = &g_parms[0];
    state->prev_mp = &g_parms[1];
    state->prev_mp_enhanced = &g_parms[2];
    state->cur_mp2 = &g_parms[3];
    state->prev_mp2 = &g_parms[4];
    state->prev_mp_enhanced2 = &g_parms[5];
    mbe_initMbeParms(state->cur_mp, state->prev_mp, state->prev_mp_enhanced);
    mbe_initMbeParms(state->cur_mp2, state->prev_mp2, state->prev_mp_enhanced2);
    state->audio_out_buf = g_audio[0];
    state->audio_out_buf_p = g_audio[0] + 100;
    state->audio_out_bufR = g_audio[1];
    state->audio_out_buf_pR = g_audio[1] + 100;
    f->opts->frame_nxdn48 = 1;
    f->opts->floating_point = 1;
    f->opts->audio_gain = 1.0F;
    f->opts->audio_gainR = 1.0F;
    load_key(state, cipher);
    return open_log(f);
}

static void
teardown(fixture* f) {
    if (f->opts != NULL) {
        dsd_frame_log_close(f->opts);
        (void)remove(f->log_path);
    }
    if (f->state != NULL) {
        dsd_state_ext_free_all(f->state);
    }
    free(f->state);
    free(f->opts);
}

/* The 32 words' key stream of @p iv, made here from the ciphers alone: DES drops its first output block, AES too. */
static void
reference_stream(int cipher, uint64_t iv, uint8_t bits[32 * 49]) {
    uint8_t octets[16 * 16];
    DSD_MEMSET(octets, 0, sizeof(octets));
    size_t skip = 8U;
    if (cipher == CIPHER_DES) {
        des_ofb_keystream_output(iv, k_key[0], octets, 26);
    } else {
        uint8_t key[32];
        uint8_t iv128[16];
        for (size_t i = 0; i < 32U; i++) {
            key[i] = (uint8_t)(k_key[i / 8U] >> (56U - (8U * (i % 8U))));
        }
        nxdn_lfsr128_expand_iv_from_mi64(iv, iv128);
        aes_ofb_keystream_output(iv128, key, octets, DSD_AES_KEY_256, 15);
        skip = 16U;
    }
    for (size_t i = 0; i < (size_t)32 * 49; i++) {
        bits[i] = (uint8_t)((octets[skip + (i / 8U)] >> (7U - (i % 8U))) & 1U);
    }
}

/* What word @p word of the published session decrypts to under @p iv, as the frame log prints it: the tone under the
   published IV. */
static unsigned long long
expected_word(int cipher, uint64_t iv, int word) {
    static uint8_t published[32 * 49];
    static uint8_t used[32 * 49];
    reference_stream(cipher, k_iv1, published);
    reference_stream(cipher, iv, used);
    unsigned long long flip = 0ULL;
    for (size_t i = 0; i < 49U; i++) {
        const size_t at = ((size_t)word * 49U) + i;
        flip = (flip << 1U) | (unsigned long long)(published[at] ^ used[at]);
    }
    return k_tone ^ (flip << 7U);
}

/* The @p count words from @p at in the trace: the session of @p iv from its word @p first. */
static int
expect_session(const char* tag, const fixture* f, int at, int count, uint64_t iv, int first) {
    for (int i = 0; i < count; i++) {
        const int n = at + i;
        if (n >= f->trace.words || f->trace.muted[n] != 0
            || f->trace.data[n] != expected_word(f->cipher, iv, first + i)) {
            DSD_FPRINTF(stderr, "%s (cipher %d): word %d of %d: muted %d data %014llX want %014llX\n", tag, f->cipher,
                        n, f->trace.words, n < f->trace.words ? f->trace.muted[n] : -1,
                        n < f->trace.words ? f->trace.data[n] : 0ULL, expected_word(f->cipher, iv, first + i));
            return 1;
        }
    }
    return 0;
}

/* The @p count words from @p at in the trace are silent for want of an IV. */
static int
expect_no_iv(const char* tag, const fixture* f, int at, int count) {
    for (int i = 0; i < count; i++) {
        const int n = at + i;
        if (n >= f->trace.words || f->trace.muted[n] != 1) {
            DSD_FPRINTF(stderr, "%s (cipher %d): word %d of %d: muted %d data %014llX want silence\n", tag, f->cipher,
                        n, f->trace.words, n < f->trace.words ? f->trace.muted[n] : -1,
                        n < f->trace.words ? f->trace.data[n] : 0ULL);
            return 1;
        }
    }
    return 0;
}

/* A transmission heard from its start decrypts whole, and its second session under the second IV. */
static int
test_heard_from_the_start(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    send_vcall_superframe(&f);
    send_iv_superframe(&f, k_iv2);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_long("whole: words", f.trace.words, 48);
    rc |= expect_session("whole: first session", &f, 0, 32, k_iv1, 0);
    rc |= expect_session("whole: second session", &f, 32, 16, k_iv2, 0);
    teardown(&f);
    return rc;
}

/* A late entry: silent from the VCALL that names the cipher until the next IV's session begins. */
static int
test_late_entry_waits_for_an_iv(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_vcall_superframe(&f);
    rc |= take_trace(&f); // the cipher is named only at its end
    send_iv_superframe(&f, k_iv1);
    rc |= take_trace(&f);
    rc |= expect_long("late entry: words", f.trace.words, 16);
    rc |= expect_no_iv("late entry: before the IV", &f, 0, 16);
    rc |= expect_long("late entry: verdict", f.state->mbe_slot_muted[0], 1);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_session("late entry: after the IV", &f, 0, 16, k_iv1, 0);
    teardown(&f);
    return rc;
}

/* What a release of @p type leaves: @p waiting has the ended transmission's next IV received and unused, otherwise its
   session is half used. The next transmission is entered late. */
static int
run_release(int cipher, uint8_t type, int waiting) {
    char tag[80];
    DSD_SNPRINTF(tag, sizeof(tag), "release %02X, %s", type, waiting ? "IV waiting" : "half a session");
    fixture f;
    int rc = setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    send_vcall_superframe(&f);
    if (waiting) {
        send_iv_superframe(&f, k_iv2);
    }
    send_release(&f, type);
    rc |= take_trace(&f);
    rc |= expect_session(tag, &f, 0, waiting ? 32 : 16, k_iv1, 0);
    rc |= expect_long("release: no MI kept", f.state->nxdn_iv_on_air, 0);
    load_key(f.state, cipher);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    send_iv_superframe(&f, k_iv1);
    rc |= take_trace(&f);
    rc |= expect_no_iv(tag, &f, 0, 16);
    teardown(&f);
    return rc;
}

static int
test_release_ends_the_session(int cipher) {
    int rc = 0;
    for (int waiting = 0; waiting < 2; waiting++) {
        rc |= run_release(cipher, 0x08U, waiting); // TX_REL
        rc |= run_release(cipher, 0x11U, waiting); // DISC
        rc |= run_release(cipher, 0x48U, waiting); // TX_REL with a spare flag set
    }
    return rc;
}

/* TX_REL_EX names the end of a unit's transmission on a channel that may go on sending voice (TS 1-C Figure 15.12-1,
   note 1): the session goes on. */
static int
test_release_extension_keeps_the_session(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    send_vcall_superframe(&f);
    send_iv_superframe(&f, k_iv2);
    send_release(&f, 0x07U);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_session("release extension", &f, 32, 16, k_iv2, 0);
    teardown(&f);
    return rc;
}

/* A new transmission whose release was missed: its first frame's VCALL is read, its IV is lost. What the last
   transmission left keys none of it. */
static int
test_new_header_ends_the_session(int cipher) {
    int rc = 0;
    for (int waiting = 0; waiting < 2; waiting++) {
        fixture f;
        rc |= setup(&f, cipher);
        send_header(&f, k_iv1, 0);
        send_vcall_superframe(&f);
        if (waiting) {
            send_iv_superframe(&f, k_iv2);
        }
        rc |= take_trace(&f);
        send_header(&f, k_iv2, 1);
        send_vcall_superframe(&f);
        send_iv_superframe(&f, k_iv1);
        rc |= take_trace(&f);
        rc |= expect_no_iv("new header without its IV", &f, 0, 32);
        send_vcall_superframe(&f);
        rc |= take_trace(&f);
        rc |= expect_session("new header: the next IV", &f, 0, 16, k_iv1, 0);
        teardown(&f);
    }
    return rc;
}

/* What another protocol's decoder does to the key stream buffer, position and AES IV it shares with none. */
static void
disturb_shared_crypto(dsd_state* state) {
    DSD_MEMSET(state->ks_octetL, 0x5A, sizeof(state->ks_octetL));
    DSD_MEMSET(state->ks_bitstreamL, 1, sizeof(state->ks_bitstreamL));
    DSD_MEMSET(state->aes_iv, 0xA5, sizeof(state->aes_iv));
    state->bit_counterL = 700;
}

static int
test_session_is_nxdns_own(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    disturb_shared_crypto(f.state); // while the IV waits
    send_vcall_superframe(&f);
    disturb_shared_crypto(f.state); // inside the session
    send_iv_superframe(&f, k_iv2);
    rc |= take_trace(&f);
    rc |= expect_session("own session", &f, 0, 32, k_iv1, 0);
    rc |= expect_long("the shared position is left alone", f.state->bit_counterL, 700);
    teardown(&f);
    return rc;
}

/* A session is 32 words: with no new IV the voice after them is silent as used up, not for want of an IV. */
static int
test_session_runs_out(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    send_vcall_superframe(&f);
    uint8_t vcall[80];
    call_elements(vcall, 0x01U, cipher);
    send_superframe(&f, vcall, 16);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_session("used up", &f, 0, 32, k_iv1, 0);
    for (int i = 32; i < 48; i++) {
        rc |= expect_long("used up: mute reason", f.trace.muted[i], 2);
    }
    teardown(&f);
    return rc;
}

/* A control channel's VCALL_CONN_RESP shares the VCALL_IV's message type (TS 1-A clause 6.4.5) and is no IV. */
static int
test_control_channel_message_is_no_iv(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    for (int flagged = 0; flagged < 2; flagged++) {
        uint8_t trellis[179];
        uint8_t m_data[26];
        DSD_MEMSET(trellis, 0, sizeof(trellis));
        DSD_MEMSET(m_data, 0, sizeof(m_data));
        put_bits(trellis, 2U, 1U, 6U);
        iv_elements(&trellis[8], k_iv2);
        put_bits(&trellis[8], 0U, flagged ? 0x43U : 0x03U, 8U);
        nxdn_handle_cac(f.opts, f.state, trellis, m_data, 0U);
    }
    rc |= expect_long("CAC: the MI stays the IV's", (long long)f.state->nxdn_payload_mi, (long long)k_iv1);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_session("CAC: the waiting IV stands", &f, 0, 16, k_iv1, 0);
    teardown(&f);
    return rc;
}

/* The @p count words from @p at in the trace are the published words' own bits: played as received. */
static int
expect_as_received(const char* tag, const fixture* f, int cipher, int at, int count, int first) {
    static uint8_t stream[32 * 49];
    reference_stream(cipher, k_iv1, stream);
    for (int i = 0; i < count; i++) {
        unsigned long long word = 0ULL;
        for (size_t b = 0; b < 49U; b++) {
            word = (word << 1U) | stream[((size_t)(first + i) * 49U) + b];
        }
        word = k_tone ^ (word << 7U);
        const int n = at + i;
        if (n >= f->trace.words || f->trace.muted[n] != 0 || f->trace.data[n] != word) {
            DSD_FPRINTF(stderr, "%s (cipher %d): word %d of %d: muted %d data %014llX want %014llX as received\n", tag,
                        cipher, n, f->trace.words, n < f->trace.words ? f->trace.muted[n] : -1,
                        n < f->trace.words ? f->trace.data[n] : 0ULL, word);
            return 1;
        }
    }
    return 0;
}

/* A clear call here carries the DES vector's words, which are then speech like any other. */
static int
expect_clear(const char* tag, const fixture* f, int at, int count, int first) {
    return expect_as_received(tag, f, CIPHER_DES, at, count, first);
}

/* The receiver moved to another carrier: the session, the IV and its MI, and the cipher heard before are gone, and a clear
   call joined there after its first frame plays from its first word. */
static int
test_clear_call_after_a_retune(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    send_vcall_superframe(&f);
    send_iv_superframe(&f, k_iv2);
    rc |= take_trace(&f);
    nxdn_cipher_leave_carrier(f.state);
    rc |= expect_long("retune: session", f.state->nxdn_session.active, 0);
    rc |= expect_long("retune: waiting IV", f.state->nxdn_session.iv_waits, 0);
    rc |= expect_long("retune: MI", f.state->nxdn_iv_on_air, 0);
    rc |= expect_long("retune: cipher", f.state->nxdn_cipher_type, 0);
    rc |= expect_long("retune: classification", f.state->nxdn_cipher_class, 0);
    rc |= expect_long("retune: the key stays the user's",
                      f.state->scalar_key_present[0] != 0 || f.state->aes_key_loaded[0] == 1, 1);
    f.cipher = CIPHER_CLEAR;
    send_vcall_superframe(&f);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_long("retune: words", f.trace.words, 32);
    rc |= expect_clear("retune: late entry", &f, 0, 16, 0);
    rc |= expect_clear("retune: late entry", &f, 16, 16, 0);
    teardown(&f);
    return rc;
}

/* Voice frames of a session follow one another a frame apart. After one that was not read, whatever took its place, the
   words' places are not known: silent until the next IV's session. Lost here: the third frame of a session in progress, or
   the first of the session whose IV waits. */
static int
test_missed_frame_ends_the_session(int cipher) {
    int rc = 0;
    for (int waiting = 0; waiting < 2; waiting++) {
        fixture f;
        rc |= setup(&f, cipher);
        send_header(&f, k_iv1, 0);
        if (waiting) {
            send_vcall_superframe(&f);
            send_iv_superframe(&f, k_iv2);
            rc |= take_trace(&f);
        }
        f.lost_frame = waiting ? 1 : 3;
        send_vcall_superframe(&f);
        f.lost_frame = 0;
        send_iv_superframe(&f, k_iv1);
        rc |= take_trace(&f);
        rc |= expect_long("missed frame: words", f.trace.words, 28);
        const int before = waiting ? 0 : 8;
        rc |= expect_session("missed frame: before it", &f, 0, before, k_iv1, 0);
        rc |= expect_no_iv("missed frame: after it", &f, before, 28 - before);
        send_vcall_superframe(&f);
        rc |= take_trace(&f);
        rc |= expect_session("missed frame: the next IV", &f, 0, 16, k_iv1, 0);
        teardown(&f);
    }
    return rc;
}

/* The user moved a trunked receiver to another channel, which crosses no carrier boundary. While no session decrypts (the
   encrypted call left was joined late), its cipher does not silence a clear call there; a session in progress goes on, as
   the move may have been to the same frequency. */
static int
test_manual_move_without_a_session(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_vcall_superframe(&f);
    nxdn_cc_hunt_note_retune(f.opts, f.state);
    f.cipher = CIPHER_CLEAR;
    rc |= take_trace(&f);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_long("manual move: words", f.trace.words, 12); // the first frame confirms nothing alone
    rc |= expect_clear("manual move", &f, 0, 12, 4);
    teardown(&f);

    rc |= setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    send_vcall_superframe(&f);
    nxdn_cc_hunt_note_retune(f.opts, f.state);
    rc |= expect_long("manual move: session", f.state->nxdn_session.active, 1);
    rc |= expect_long("manual move: cipher", f.state->nxdn_cipher_type, cipher);
    teardown(&f);
    return rc;
}

/* A flagged release cut short by the 18 bits of a SACCH outside the superframe releases nothing. */
static int
test_short_flagged_release_is_none(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    send_vcall_superframe(&f);
    uint8_t release[80];
    call_elements(release, 0x48U, CIPHER_CLEAR);
    uint8_t sacch[60];
    uint8_t body[288];
    uint8_t idle[80];
    DSD_MEMSET(idle, 0, sizeof(idle));
    put_bits(idle, 2U, 0x10U, 6U); // IDLE
    sacch_encode(sacch, 0U, release);
    facch1_encode(&body[0], idle, 0);
    facch1_encode(&body[144], idle, 0);
    send_coded(&f, LICH_HEADER, sacch, body);
    rc |= expect_long("short release: session", f.state->nxdn_session.active, 1);
    rc |= expect_long("short release: cipher", f.state->nxdn_cipher_type, cipher);
    teardown(&f);
    return rc;
}

/* The halves of two VCALL_IVs, with frames lost between them, make no IV. */
static int
test_iv_of_two_messages_is_none(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    uint8_t vcall_iv[80];
    iv_elements(vcall_iv, k_iv2);
    f.stop_after = 2;
    send_superframe(&f, vcall_iv, 0);
    f.stop_after = 0;
    f.state->symbolcnt += (4 * 192) + (2 * 192);
    f.skip_first = 2;
    iv_elements(vcall_iv, k_iv1);
    send_superframe(&f, vcall_iv, 0);
    f.skip_first = 0;
    rc |= take_trace(&f);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_no_iv("an IV of two messages", &f, 0, 16);
    teardown(&f);
    return rc;
}

/* -4 with no scrambler key forces nothing in NXDN: a new clear call after an encrypted one still plays. */
static int
test_unkeyed_force_holds_nothing_back(void) {
    fixture f;
    int rc = setup(&f, CIPHER_AES);
    f.state->M = 1;
    send_header(&f, k_iv1, 0);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    f.cipher = CIPHER_CLEAR;
    uint8_t vcall[80];
    call_elements(vcall, 0x01U, CIPHER_CLEAR);
    send_pair(&f, vcall, vcall, 0);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_clear("unkeyed force", &f, 0, 16, 0);
    teardown(&f);
    return rc;
}

/* A release with a spare flag set forgets the cipher as one without it does: a clear call joined late after it plays. */
static int
test_flagged_release_forgets_the_cipher(int cipher) {
    static const uint8_t k_types[] = {0x08U, 0x48U, 0x51U};
    int rc = 0;
    for (size_t i = 0; i < sizeof(k_types) / sizeof(k_types[0]); i++) {
        fixture f;
        rc |= setup(&f, cipher);
        send_header(&f, k_iv1, 0);
        send_vcall_superframe(&f);
        send_release(&f, k_types[i]);
        rc |= take_trace(&f);
        rc |= expect_long("release: cipher", f.state->nxdn_cipher_type, 0);
        rc |= expect_long("release: classification", f.state->nxdn_cipher_class, 0);
        f.cipher = CIPHER_CLEAR;
        send_vcall_superframe(&f);
        rc |= take_trace(&f);
        rc |= expect_clear("clear after a release", &f, 0, 16, 0);
        teardown(&f);
    }
    return rc;
}

/* A VCALL of call type 010, which only a TX_REL carries, names no call: outside the superframe it starts none either. */
static int
test_vcall_of_no_call_changes_nothing(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    send_vcall_superframe(&f);
    send_iv_superframe(&f, k_iv2);
    uint8_t vcall[80];
    call_elements(vcall, 0x01U, CIPHER_CLEAR);
    put_bits(vcall, 16U, 2U, 3U);
    send_pair(&f, vcall, vcall, 0);
    rc |= expect_long("no call: cipher", f.state->nxdn_cipher_type, cipher);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_session("no call: the session goes on", &f, 32, 16, k_iv2, 0);
    teardown(&f);
    return rc;
}

/* The user's forced scrambler stays selected through a transmission's first frame. */
static int
test_header_keeps_a_forced_scrambler(void) {
    fixture f;
    int rc = setup(&f, CIPHER_DES);
    f.state->M = 1;
    nxdn_cipher_force(f.state, 1U);
    f.cipher = CIPHER_CLEAR;
    uint8_t vcall[80];
    call_elements(vcall, 0x01U, CIPHER_CLEAR);
    send_pair(&f, vcall, vcall, 0);
    rc |= expect_long("forced scrambler: cipher", f.state->nxdn_cipher_type, 1);
    teardown(&f);
    return rc;
}

/* A new transmission's first frame names its cipher anew, though the last one's release was missed and its cipher was
   well established: a clear call after an encrypted one plays from its first word, and an encrypted call after a clear
   one decrypts from its first word. */
static int
test_new_header_names_its_own_cipher(int cipher) {
    fixture f;
    int rc = setup(&f, cipher);
    send_header(&f, k_iv1, 0);
    send_vcall_superframe(&f);
    send_iv_superframe(&f, k_iv2);
    rc |= take_trace(&f);
    f.cipher = CIPHER_CLEAR;
    uint8_t vcall[80];
    call_elements(vcall, 0x01U, CIPHER_CLEAR);
    send_pair(&f, vcall, vcall, 0);
    send_vcall_superframe(&f);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_clear("clear after encrypted", &f, 0, 16, 0);
    rc |= expect_clear("clear after encrypted", &f, 16, 16, 0);
    f.cipher = cipher;
    send_header(&f, k_iv1, 0);
    send_vcall_superframe(&f);
    rc |= take_trace(&f);
    rc |= expect_session("encrypted after clear", &f, 0, 16, k_iv1, 0);
    teardown(&f);
    return rc;
}

int
main(void) {
    int rc = 0;
    static const int k_ciphers[] = {CIPHER_DES, CIPHER_AES};
    for (size_t i = 0; i < sizeof(k_ciphers) / sizeof(k_ciphers[0]); i++) {
        rc |= test_heard_from_the_start(k_ciphers[i]);
        rc |= test_late_entry_waits_for_an_iv(k_ciphers[i]);
        rc |= test_release_ends_the_session(k_ciphers[i]);
        rc |= test_release_extension_keeps_the_session(k_ciphers[i]);
        rc |= test_new_header_ends_the_session(k_ciphers[i]);
        rc |= test_new_header_names_its_own_cipher(k_ciphers[i]);
        rc |= test_session_is_nxdns_own(k_ciphers[i]);
        rc |= test_session_runs_out(k_ciphers[i]);
        rc |= test_control_channel_message_is_no_iv(k_ciphers[i]);
        rc |= test_clear_call_after_a_retune(k_ciphers[i]);
        rc |= test_missed_frame_ends_the_session(k_ciphers[i]);
        rc |= test_iv_of_two_messages_is_none(k_ciphers[i]);
        rc |= test_manual_move_without_a_session(k_ciphers[i]);
        rc |= test_short_flagged_release_is_none(k_ciphers[i]);
        rc |= test_flagged_release_forgets_the_cipher(k_ciphers[i]);
        rc |= test_vcall_of_no_call_changes_nothing(k_ciphers[i]);
    }
    rc |= test_header_keeps_a_forced_scrambler();
    rc |= test_unkeyed_force_holds_nothing_back();
    return rc;
}
