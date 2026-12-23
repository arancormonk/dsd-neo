// SPDX-License-Identifier: ISC
#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/vendor_ap_key_parse.h>
#include <dsd-neo/crypto/vendor_key_grammar.h>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/secret_redaction.h"
#include "dsd-neo/core/state_fwd.h"
#include "pc4_internal.h"

//NOTE: This mode DOES NOT work over a repeater, simplex only
//repeaters may or will attempt to correct the frame errors
void
tyt16_ambe2_codeword_keystream(const dsd_state* state, char ambe_fr[4][24], int fnum) {

    char interleaved[72];
    DSD_MEMSET(interleaved, 0, sizeof(interleaved));

    //interleave the frame
    for (int8_t i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
        interleaved[(i * 2) + 0] = ambe_fr[map->high_row][map->high_col];
        interleaved[(i * 2) + 1] = ambe_fr[map->low_row][map->low_col];
    }

    uint8_t ks_bytes[10];
    DSD_MEMSET(ks_bytes, 0, sizeof(ks_bytes));
    uint8_t ks[80];
    DSD_MEMSET(ks, 0, sizeof(ks));

    ks_bytes[0] = (state->tyt_bp_key >> 8) & 0xFF;
    ks_bytes[1] = (state->tyt_bp_key >> 0) & 0xFF;

    //copy same bytes into rest of byte array
    for (int16_t i = 2; i < 10; i++) {
        ks_bytes[i] = ks_bytes[i % 2];
    }

    //convert byte array into a bit array
    DSD_UNPACK_ARRAY_TO_BITS(ks_bytes, ks, 10);

    //set ks idx position (-1)
    int idx = 0;
    if (fnum == 0) {
        idx = 79;
    } else {
        idx = 71;
    }

    //apply keystream to interleave
    for (int8_t i = 0; i < 72; i++) {
        interleaved[i] ^= ks[idx--];
    }

    //deinterleave back into ambe_fr frame
    int k = 0;
    for (int8_t i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
        ambe_fr[map->high_row][map->high_col] = interleaved[k++];
        ambe_fr[map->low_row][map->low_col] = interleaved[k++];
    }
    DSD_SECURE_ZERO(ks_bytes, sizeof ks_bytes);
    DSD_SECURE_ZERO(ks, sizeof ks);
}

/* A 64-digit TYT AP key: its ASCII hex text keys the schedule. */
static int
tyt_ap_pc4_commit_256(dsd_state* state, const dsd_vendor_ap_key* parsed, int show_keys) {
    uint8_t key_bytes[32];
    DSD_MEMSET(key_bytes, 0, sizeof(key_bytes));
    if (dsd_parse_hex_bytes_exact((const char*)parsed->hex, parsed->nhex, key_bytes, sizeof(key_bytes)) != 0) {
        DSD_SECURE_ZERO(key_bytes, sizeof key_bytes);
        return DSD_KEY_LOAD_INVALID;
    }
    pc4_tyt_set_key(parsed->hex, parsed->nhex);
    state->tyt_ap = 1;

    char key_text[65];
    DSD_DIAG_FPRINTF(stderr, "DMR TYT AP (PC4) 256-bit key loaded with forced application: %s\n",
                     dsd_secret_format_byte_hex(key_text, sizeof key_text, show_keys, key_bytes, sizeof(key_bytes)));
    DSD_SECURE_ZERO(key_bytes, sizeof key_bytes);
    DSD_SECURE_ZERO(key_text, sizeof key_text);
    return DSD_KEY_LOAD_OK;
}

/* A 32-digit TYT AP key: its bytes, reversed, key the schedule. */
static int
tyt_ap_pc4_commit_128(dsd_state* state, const dsd_vendor_ap_key* parsed, int show_keys) {
    unsigned char key1[16];
    DSD_MEMSET(key1, 0, sizeof(key1));
    unsigned char key2[16];
    DSD_MEMSET(key2, 0, sizeof(key2));
    if (dsd_parse_hex_bytes_exact((const char*)parsed->hex, parsed->nhex, key1, sizeof(key1)) != 0) {
        DSD_SECURE_ZERO(key1, sizeof key1);
        DSD_SECURE_ZERO(key2, sizeof key2);
        return DSD_KEY_LOAD_INVALID;
    }
    for (int i = 0; i < 16; i++) {
        key2[i] = key1[15 - i];
    }
    pc4_tyt_set_key(key2, sizeof(key2));
    state->tyt_ap = 1;

    char key_text[33];
    DSD_DIAG_FPRINTF(stderr, "DMR TYT AP (PC4) 128-bit key loaded with forced application: %s\n",
                     dsd_secret_format_byte_hex(key_text, sizeof key_text, show_keys, key1, sizeof(key1)));
    DSD_SECURE_ZERO(key1, sizeof key1);
    DSD_SECURE_ZERO(key2, sizeof key2);
    DSD_SECURE_ZERO(key_text, sizeof key_text);
    return DSD_KEY_LOAD_OK;
}

int
tyt_ap_pc4_key_load_checked(dsd_state* state, const char* input, int show_keys) {
    if (state == NULL || input == NULL) {
        return DSD_KEY_LOAD_INVALID;
    }

    dsd_vendor_ap_key parsed;
    int rc = DSD_KEY_LOAD_INVALID;
    /* Every parser refusal, a bad length included, is an invalid value. */
    if (dsd_vendor_ap_key_parse(input, &parsed) == DSD_VENDOR_AP_KEY_OK) {
        rc = parsed.nhex == 64U ? tyt_ap_pc4_commit_256(state, &parsed, show_keys)
                                : tyt_ap_pc4_commit_128(state, &parsed, show_keys);
    }
    DSD_SECURE_ZERO(&parsed, sizeof parsed);
    return rc;
}

void
tyt_ap_pc4_keystream_creation(dsd_state* state, const char* input, int show_keys) {
    if (state == NULL || input == NULL) {
        return;
    }
    if (tyt_ap_pc4_key_load_checked(state, input, show_keys) != DSD_KEY_LOAD_OK) {
        DSD_DIAG_FPRINTF(stderr, "DMR TYT AP (PC4) key parse failed: must be %s\n",
                         dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_TYT_AP));
        state->tyt_ap = 0;
    }
}

int
tyt_ep_aes_key_load_checked(dsd_state* state, const char* input, int show_keys) {
    if (state == NULL) {
        return DSD_KEY_LOAD_INVALID;
    }
    uint64_t words[2] = {0U, 0U};
    if (dsd_vendor_key_parse_tyt_ep(input, words) != 0) {
        DSD_SECURE_ZERO(words, sizeof words);
        return DSD_KEY_LOAD_INVALID;
    }

    //
    uint8_t static_key[32];
    DSD_MEMSET(static_key, 0, sizeof(static_key));

    //static key value
    static_key[0] = 0x6e;
    static_key[1] = 0x02;
    static_key[2] = 0x8d;
    static_key[3] = 0x8a;
    static_key[4] = 0xca;
    static_key[5] = 0xeb;
    static_key[6] = 0x9b;
    static_key[7] = 0xbe;
    static_key[8] = 0x42;
    static_key[9] = 0x72;
    static_key[10] = 0xfb;
    static_key[11] = 0x82;
    static_key[12] = 0x64;
    static_key[13] = 0x56;
    static_key[14] = 0x31;
    static_key[15] = 0xfa;

    //the key value provided by user: digits 1-16, then 17-32
    uint8_t user_key[16];
    DSD_MEMSET(user_key, 0, sizeof(user_key));
    for (int i = 0; i < 8; i++) {
        user_key[i + 0] = (uint8_t)((words[0] >> (56 - (i * 8))) & 0xFF);
        user_key[i + 8] = (uint8_t)((words[1] >> (56 - (i * 8))) & 0xFF);
    }

    uint8_t input_register[16];
    DSD_MEMSET(input_register, 0, sizeof(input_register));

    //manipulate user provided key by loading bytes in reverse order into the input_register
    for (int i = 0; i < 16; i++) {
        input_register[15 - i] = user_key[i];
    }

    uint8_t ks_bytes[16];
    DSD_MEMSET(ks_bytes, 0, sizeof(ks_bytes));

    //create keystream
    aes_ofb_keystream_output(input_register, static_key, ks_bytes, DSD_AES_KEY_128, 1);
    uint8_t ks_bits[128];
    DSD_MEMSET(ks_bits, 0, sizeof(ks_bits));
    DSD_UNPACK_ARRAY_TO_BITS(ks_bytes, ks_bits, 16);

    pc4_tyt_set_static_keystream(ks_bits);
    state->tyt_ep = 1;

    unsigned long long segments[2] = {words[0], words[1]};
    char key_text[34];
    DSD_DIAG_FPRINTF(stderr, "DMR TYT EP (AES-128) key loaded with forced application: %s\n",
                     dsd_secret_format_u64_segments(key_text, sizeof key_text, show_keys, segments, 2U));
    DSD_SECURE_ZERO(words, sizeof words);
    DSD_SECURE_ZERO(user_key, sizeof user_key);
    DSD_SECURE_ZERO(input_register, sizeof input_register);
    DSD_SECURE_ZERO(ks_bytes, sizeof ks_bytes);
    DSD_SECURE_ZERO(ks_bits, sizeof ks_bits);
    DSD_SECURE_ZERO(segments, sizeof segments);
    DSD_SECURE_ZERO(key_text, sizeof key_text);
    return DSD_KEY_LOAD_OK;
}

void
tyt_ep_aes_keystream_creation(dsd_state* state, const char* input, int show_keys) {
    if (state == NULL) {
        return;
    }
    if (tyt_ep_aes_key_load_checked(state, input, show_keys) != DSD_KEY_LOAD_OK) {
        DSD_DIAG_FPRINTF(stderr, "DMR TYT EP (AES-128) key parse failed: must be %s\n",
                         dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_TYT_EP));
        state->tyt_ep = 0;
    }
}

int
tyt_ap_pc4_apply_frame49(const dsd_state* state, char ambe_d[49]) {
    if (state == NULL || ambe_d == NULL || state->tyt_ap != 1) {
        return 0;
    }
    if (dmr_ambe49_should_skip_crypto(ambe_d) == 1) {
        return 0;
    }

    short frame1_cipher[49];
    for (int i = 0; i < 49; i++) {
        frame1_cipher[i] = (short)(unsigned char)ambe_d[i];
    }
    pc4_tyt_decrypt_frame49(frame1_cipher);

    DSD_MEMSET(ambe_d, 0, 49 * sizeof(char));
    for (int i = 0; i < 49; i++) {
        ambe_d[i] = (char)(frame1_cipher[i] & 1);
    }
    return 1;
}

int
tyt_ep_aes_apply_frame49(const dsd_state* state, char ambe_d[49]) {
    if (state == NULL || ambe_d == NULL || state->tyt_ep != 1) {
        return 0;
    }
    if (dmr_ambe49_should_skip_crypto(ambe_d) == 1) {
        return 0;
    }

    pc4_tyt_apply_static_keystream(ambe_d);
    return 1;
}
