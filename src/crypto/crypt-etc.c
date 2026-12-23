// SPDX-License-Identifier: ISC
#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/bp.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/vendor_key_grammar.h>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/secret_redaction.h"
#include "dsd-neo/core/state_fwd.h"

static int
dmr_static_spec_fail(char* err, size_t err_cap, const char* message) {
    if (err != NULL && err_cap > 0) {
        (void)DSD_SNPRINTF(err, err_cap, "%s", message);
    }
    return 0;
}

int
dmr_basic_privacy_apply_frame49(unsigned long long key_id, char ambe_d[49]) {
    if (ambe_d == NULL || key_id == 0ULL || key_id >= (unsigned long long)(sizeof(BPK) / sizeof(BPK[0]))) {
        return 0;
    }

    uint64_t k = BPK[(size_t)key_id];
    k = (((k & 0xFF0FULL) << 32U) + (k << 16U) + k);
    for (int j = 0; j < 48; j++) {
        const int x = (int)(((k << (unsigned)j) & 0x800000000000ULL) >> 47U);
        ambe_d[j] ^= (char)x;
    }
    return 1;
}

static void
dmr_static_spec_clear_error(char* err, size_t err_cap) {
    if (err != NULL && err_cap > 0) {
        err[0] = '\0';
    }
}

static void
dmr_static_spec_reset_outputs(uint8_t out_bits[882], int* out_mod, int* out_frame_mode, int* out_frame_off,
                              int* out_frame_step) {
    *out_mod = 0;
    *out_frame_mode = 0;
    *out_frame_off = 0;
    *out_frame_step = 0;
    DSD_MEMSET(out_bits, 0, 882 * sizeof(uint8_t));
}

/* A static keystream spec (the grammar of vendor_key_grammar.h), its bits unpacked into @p out_bits. Returns
   DSD_STATIC_KS_OK with every output set, or the refusal's reason with every output reset. */
static int
dmr_static_spec_parse_bits(const char* input, uint8_t out_bits[882], int* out_mod, int* out_frame_mode,
                           int* out_frame_off, int* out_frame_step) {
    dmr_static_spec_reset_outputs(out_bits, out_mod, out_frame_mode, out_frame_off, out_frame_step);

    dsd_static_ks_spec spec;
    const int reason = dsd_static_ks_spec_parse(input, &spec);
    if (reason == DSD_STATIC_KS_OK) {
        uint8_t ks_unpacked[DSD_STATIC_KS_MAX_BYTES * 8U];
        DSD_MEMSET(ks_unpacked, 0, sizeof(ks_unpacked));
        DSD_UNPACK_ARRAY_TO_BITS(spec.bytes, ks_unpacked, ((size_t)spec.bit_count + 7U) / 8U);
        for (uint32_t i = 0; i < spec.bit_count; i++) {
            out_bits[i] = (uint8_t)(ks_unpacked[i] & 1U);
        }
        *out_mod = (int)spec.bit_count;
        *out_frame_mode = spec.frame_mode;
        *out_frame_off = (int)spec.frame_off;
        *out_frame_step = (int)spec.frame_step;
        DSD_SECURE_ZERO(ks_unpacked, sizeof ks_unpacked);
    }
    DSD_SECURE_ZERO(&spec, sizeof spec);
    return reason;
}

int
dmr_parse_static_keystream_spec(const char* input, uint8_t out_bits[882], int* out_mod, int* out_frame_mode,
                                int* out_frame_off, int* out_frame_step, char* err, size_t err_cap) {
    if (out_bits == NULL || out_mod == NULL || out_frame_mode == NULL || out_frame_off == NULL
        || out_frame_step == NULL) {
        return dmr_static_spec_fail(err, err_cap, dsd_static_ks_reason_text(DSD_STATIC_KS_INTERNAL));
    }

    dmr_static_spec_clear_error(err, err_cap);
    const int reason =
        dmr_static_spec_parse_bits(input, out_bits, out_mod, out_frame_mode, out_frame_off, out_frame_step);
    if (reason != DSD_STATIC_KS_OK) {
        return dmr_static_spec_fail(err, err_cap, dsd_static_ks_reason_text(reason));
    }
    return 1;
}

dmr_static_ks_kind
dmr_static_ks_mode(const dsd_state* state) {
    if (state == NULL) {
        return DMR_STATIC_KS_NONE;
    }
    if (state->ken_sc == 1) {
        return DMR_STATIC_KS_KENWOOD;
    }
    if (state->any_bp == 1) {
        return DMR_STATIC_KS_ANYTONE;
    }
    return state->straight_ks == 1 ? DMR_STATIC_KS_STRAIGHT : DMR_STATIC_KS_NONE;
}

const char*
dmr_static_ks_mode_name(dmr_static_ks_kind kind) {
    switch (kind) {
        case DMR_STATIC_KS_KENWOOD: return "Kenwood scrambler keystream";
        case DMR_STATIC_KS_ANYTONE: return "Anytone BP keystream";
        case DMR_STATIC_KS_STRAIGHT: return "XOR keystream";
        default: return "";
    }
}

/* Clear the static keystream for @p kind, whose value has parsed: the three keys share its bits and counters and are
   each forced onto every DMR frame, so a second one left on would decode with bits of both (issue #991). */
static void
static_ks_take_over(dsd_state* state, dmr_static_ks_kind kind) {
    const dmr_static_ks_kind was = dmr_static_ks_mode(state);
    if (was != DMR_STATIC_KS_NONE && was != kind) {
        DSD_DIAG_FPRINTF(stderr, "DMR %s replaces the %s: only one of -9, -A and -S applies at a time\n",
                         dmr_static_ks_mode_name(kind), dmr_static_ks_mode_name(was));
    }
    state->ken_sc = 0;
    state->any_bp = 0;
    state->straight_ks = 0;
    state->straight_mod = 0;
    state->straight_frame_mode = 0;
    state->straight_frame_off = 0;
    state->straight_frame_step = 0;
    DSD_SECURE_ZERO(state->static_ks_bits, sizeof state->static_ks_bits);
    DSD_MEMSET(state->static_ks_counter, 0, sizeof state->static_ks_counter);
}

int
ken_dmr_scrambler_key_load_checked(dsd_state* state, const char* input, int show_keys) {
    /*
  SLOT 1 Protected LC  FLCO=0x00 FID=0x20 <--this link appears to indicate scrambler usage from Kenwood on DMR
  DMR PDU Payload [80][20][40][00][00][01][00][00][01] SB: 00000000000 - 000;

  SLOT 1 TGT=1 SRC=1 FLCO=0x00 FID=0x00 SVC=0x00 Group Call <--different call, no scrambler from same Kenwood Radio
  DMR PDU Payload [00][00][00][00][00][01][00][00][01]

  For This, we could possible transition this to not be enforced
  since we may have a positive indicator in link control,
  but needs further samples and validation
  */
    /* The key and everything derived from it are wiped on every exit, a refused value's partial parse included. */
    uint16_t key = 0U;
    int lfsr = 0;
    int bit = 0;
    char key_text[16] = {0};
    int rc = DSD_KEY_LOAD_INVALID;
    if (state != NULL && dsd_vendor_key_parse_kenwood(input, &key) == 0) {
        static_ks_take_over(state, DMR_STATIC_KS_KENWOOD);
        lfsr = (int)key;
        for (int i = 0; i < 882; i++) {
            state->static_ks_bits[0][i] = lfsr & 0x1;
            state->static_ks_bits[1][i] = lfsr & 0x1;
            bit = ((lfsr >> 1) ^ (lfsr >> 0)) & 1;
            lfsr = ((lfsr >> 1) | (bit << 14));
        }
        state->ken_sc = 1;

        DSD_DIAG_FPRINTF(stderr, "DMR Kenwood 15-bit scrambler key loaded with forced application: %s\n",
                         dsd_secret_format_decimal(key_text, sizeof key_text, show_keys, (unsigned long long)key, 5U));
        rc = DSD_KEY_LOAD_OK;
    }
    DSD_SECURE_ZERO(&key, sizeof key);
    DSD_SECURE_ZERO(&lfsr, sizeof lfsr);
    DSD_SECURE_ZERO(&bit, sizeof bit);
    DSD_SECURE_ZERO(key_text, sizeof key_text);
    return rc;
}

void
ken_dmr_scrambler_keystream_creation(dsd_state* state, const char* input, int show_keys) {
    if (state == NULL) {
        return;
    }
    if (ken_dmr_scrambler_key_load_checked(state, input, show_keys) != DSD_KEY_LOAD_OK) {
        /* As the other stream-key loaders do: a key that does not parse is refused, never taken as 0. */
        DSD_DIAG_FPRINTF(stderr, "DMR Kenwood scrambler key parse failed: must be %s\n",
                         dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_KENWOOD));
        state->ken_sc = 0;
    }
}

int
anytone_bp_key_load_checked(dsd_state* state, const char* input, int show_keys) {
    /* The key and everything derived from it are wiped on every exit, a refused value's partial parse included. */
    uint16_t key = 0U;
    uint8_t nib1 = 0U;
    uint8_t nib2 = 0U;
    uint8_t nib3 = 0U;
    uint8_t nib4 = 0U;
    uint16_t kperm = 0U;
    char key_text[16] = {0};
    int rc = DSD_KEY_LOAD_INVALID;
    if (state != NULL && dsd_vendor_key_parse_hex16(input, &key) == 0) {
        //calculate key permutation using simple operations
        //nib 1 and 3 are simple inversions
        nib1 = (uint8_t)(~(key >> 12) & 0xF);
        nib3 = (uint8_t)(~(key >> 4) & 0xF);

        //nib 2 and 4 are +8 and mod 16 (& 0xF)
        nib2 = (uint8_t)((((key >> 8) & 0xF) + 8) % 16);
        nib4 = (uint8_t)((((key >> 0) & 0xF) + 8) % 16);

        kperm = nib1;
        kperm = (uint16_t)((kperm << 4) | nib2);
        kperm = (uint16_t)((kperm << 4) | nib3);
        kperm = (uint16_t)((kperm << 4) | nib4);

        static_ks_take_over(state, DMR_STATIC_KS_ANYTONE);
        //load bits into static keystream
        for (int i = 0; i < 16; i++) {
            state->static_ks_bits[0][i] = (kperm >> (15 - i)) & 1;
            state->static_ks_bits[1][i] = (kperm >> (15 - i)) & 1;
        }
        state->any_bp = 1;

        DSD_DIAG_FPRINTF(stderr, "DMR Anytone Basic 16-bit key loaded with forced application: %s\n",
                         dsd_secret_format_hex(key_text, sizeof key_text, show_keys, key, 4U, 1));
        rc = DSD_KEY_LOAD_OK;
    }
    DSD_SECURE_ZERO(&key, sizeof key);
    DSD_SECURE_ZERO(&kperm, sizeof kperm);
    DSD_SECURE_ZERO(&nib1, sizeof nib1);
    DSD_SECURE_ZERO(&nib2, sizeof nib2);
    DSD_SECURE_ZERO(&nib3, sizeof nib3);
    DSD_SECURE_ZERO(&nib4, sizeof nib4);
    DSD_SECURE_ZERO(key_text, sizeof key_text);
    return rc;
}

void
anytone_bp_keystream_creation(dsd_state* state, const char* input, int show_keys) {
    if (state == NULL) {
        return;
    }
    if (anytone_bp_key_load_checked(state, input, show_keys) != DSD_KEY_LOAD_OK) {
        /* As the other stream-key loaders do: a key that does not parse is refused, never taken as 0. */
        DSD_DIAG_FPRINTF(stderr, "DMR Anytone BP key parse failed: must be %s\n",
                         dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_ANYTONE_BP));
        state->any_bp = 0;
    }
}

/* The load notice of a static keystream: a diagnostic, its frame-align and forced-application parts continuing it. */
static void
straight_ks_announce(const uint8_t parsed_bits[882], int parsed_mod, int frame_mode, int frame_off, int frame_step,
                     int show_keys) {
    uint8_t packed_ks[111];
    DSD_MEMSET(packed_ks, 0, sizeof(packed_ks));
    int unpack_len = parsed_mod / 8;
    if ((parsed_mod % 8) != 0) {
        unpack_len++;
    }
    uint8_t out = 0U;
    for (int byte_idx = 0; byte_idx < unpack_len; byte_idx++) {
        out = 0U;
        for (int bit = 0; bit < 8; bit++) {
            out <<= 1U;
            int bi = (byte_idx * 8) + bit;
            if (bi < parsed_mod) {
                out |= (uint8_t)(parsed_bits[bi] & 1U);
            }
        }
        packed_ks[byte_idx] = out;
    }

    char ks_text[223];
    char mod_text[16];
    (void)DSD_SNPRINTF(mod_text, sizeof mod_text, "%d", parsed_mod);
    DSD_DIAG_FPRINTF(stderr, "AMBE Straight XOR %s-bit keystream loaded: %s", mod_text,
                     dsd_secret_format_byte_hex(ks_text, sizeof ks_text, show_keys, packed_ks, (size_t)unpack_len));
    if (frame_mode == 1) {
        DSD_FPRINTF(stderr, " with Frame Align (offset=%d, step=%d)", frame_off, frame_step);
    }
    DSD_FPRINTF(stderr, " with Forced Application \n");
    DSD_SECURE_ZERO(&out, sizeof out);
    DSD_SECURE_ZERO(packed_ks, sizeof packed_ks);
    DSD_SECURE_ZERO(ks_text, sizeof ks_text);
}

int
straight_mod_xor_key_load_checked(dsd_state* state, const char* input, int show_keys, int* reason) {
    if (reason != NULL) {
        *reason = DSD_STATIC_KS_OK;
    }
    if (state == NULL) {
        if (reason != NULL) {
            *reason = DSD_STATIC_KS_INTERNAL;
        }
        return DSD_KEY_LOAD_INVALID;
    }

    uint8_t parsed_bits[882];
    int parsed_mod = 0;
    int frame_mode = 0;
    int frame_off = 0;
    int frame_step = 0;
    const int why = dmr_static_spec_parse_bits(input, parsed_bits, &parsed_mod, &frame_mode, &frame_off, &frame_step);
    if (why != DSD_STATIC_KS_OK) {
        DSD_SECURE_ZERO(parsed_bits, sizeof parsed_bits);
        if (reason != NULL) {
            *reason = why;
        }
        return DSD_KEY_LOAD_INVALID;
    }

    static_ks_take_over(state, DMR_STATIC_KS_STRAIGHT);
    for (int i = 0; i < parsed_mod; i++) {
        state->static_ks_bits[0][i] = parsed_bits[i];
        state->static_ks_bits[1][i] = parsed_bits[i];
    }
    state->straight_ks = 1;
    state->straight_mod = parsed_mod;
    state->straight_frame_mode = frame_mode;
    state->straight_frame_off = frame_off;
    state->straight_frame_step = frame_step;

    straight_ks_announce(parsed_bits, parsed_mod, frame_mode, frame_off, frame_step, show_keys);
    DSD_SECURE_ZERO(parsed_bits, sizeof parsed_bits);
    return DSD_KEY_LOAD_OK;
}

void
straight_mod_xor_keystream_creation(dsd_state* state, const char* input, int show_keys) {
    if (state == NULL || input == NULL) {
        return;
    }

    /* Reset first so malformed input always disables forced static KS. */
    state->straight_ks = 0;
    state->straight_mod = 0;
    state->straight_frame_mode = 0;
    state->straight_frame_off = 0;
    state->straight_frame_step = 0;
    DSD_MEMSET(state->static_ks_counter, 0, sizeof(state->static_ks_counter));

    int reason = DSD_STATIC_KS_OK;
    if (straight_mod_xor_key_load_checked(state, input, show_keys, &reason) != DSD_KEY_LOAD_OK) {
        DSD_DIAG_FPRINTF(stderr, "Straight KS parse failure (%s)\n", dsd_static_ks_reason_text(reason));
        DSD_DIAG_FPRINTF(stderr, "Straight KS String Malformed! No KS Created!\n");
    }
}

static void
xor_keystream_bits_frame49(const uint8_t* ks_bits, int mod, int frame_mode, int frame_off, int frame_step, int* counter,
                           char ambe_d[49]) {
    if (ks_bits == NULL || counter == NULL || ambe_d == NULL || mod <= 0) {
        return;
    }

    int base = 0;
    if (frame_mode == 1) {
        uint32_t frame_ctr = (uint32_t)(*counter);
        (*counter)++;
        uint32_t off = (uint32_t)((frame_off >= 0) ? frame_off : 0);
        uint32_t step = (uint32_t)((frame_step >= 0) ? frame_step : 0);
        off %= (uint32_t)mod;
        step %= (uint32_t)mod;
        const uint64_t mod_u64 = (uint64_t)(uint32_t)mod;
        const uint64_t advance = (((uint64_t)frame_ctr) * ((uint64_t)step)) % mod_u64;
        base = (int)((((uint64_t)off) + advance) % mod_u64);
    } else {
        base = (*counter) % mod;
        if (base < 0) {
            base += mod;
        }
        *counter += 49;
    }

    for (int i = 0; i < 49; i++) {
        int idx = (base + i) % mod;
        ambe_d[i] ^= (char)(ks_bits[idx] & 1U);
    }
}

static void
dmr_static_advance_skipped_frame(int frame_mode, int* counter) {
    if (counter == NULL) {
        return;
    }
    *counter += (frame_mode == 1) ? 1 : 49;
}

int
ken_dmr_scrambler_apply_frame49(dsd_state* state, int slot, char ambe_d[49]) {
    if (state == NULL || ambe_d == NULL || state->ken_sc != 1) {
        return 0;
    }

    slot = (slot == 1) ? 1 : 0;
    if (dmr_ambe49_should_skip_crypto(ambe_d) == 1) {
        dmr_static_advance_skipped_frame(0, &state->static_ks_counter[slot]);
        return 0;
    }

    xor_keystream_bits_frame49(state->static_ks_bits[slot], 882, 0, 0, 0, &state->static_ks_counter[slot], ambe_d);
    return 1;
}

int
anytone_bp_apply_frame49(dsd_state* state, int slot, char ambe_d[49]) {
    if (state == NULL || ambe_d == NULL || state->any_bp != 1) {
        return 0;
    }

    slot = (slot == 1) ? 1 : 0;
    if (dmr_ambe49_should_skip_crypto(ambe_d) == 1) {
        dmr_static_advance_skipped_frame(0, &state->static_ks_counter[slot]);
        return 0;
    }

    xor_keystream_bits_frame49(state->static_ks_bits[slot], 16, 0, 0, 0, &state->static_ks_counter[slot], ambe_d);
    return 1;
}

void
straight_mod_xor_apply_frame49(dsd_state* state, int slot, char ambe_d[49]) {
    if (state == NULL || ambe_d == NULL) {
        return;
    }
    if (state->straight_ks != 1 || state->straight_mod <= 0) {
        return;
    }

    slot = (slot == 1) ? 1 : 0;
    if (dmr_ambe49_should_skip_crypto(ambe_d) == 1) {
        dmr_static_advance_skipped_frame(state->straight_frame_mode, &state->static_ks_counter[slot]);
        return;
    }

    xor_keystream_bits_frame49(state->static_ks_bits[slot], state->straight_mod, state->straight_frame_mode,
                               state->straight_frame_off, state->straight_frame_step, &state->static_ks_counter[slot],
                               ambe_d);
}

int
dmr_ambe49_is_default_silence(const char ambe_d[49]) {
    static const uint64_t k_ambe_default_silence = 0xF801A99F8CE080ULL;

    if (ambe_d == NULL) {
        return 0;
    }

    for (int i = 0; i < 49; i++) {
        const uint8_t want = (uint8_t)((k_ambe_default_silence >> (55 - i)) & 1U);
        const uint8_t got = (uint8_t)(((unsigned char)ambe_d[i]) & 1U);
        if (got != want) {
            return 0;
        }
    }

    return 1;
}

int
dmr_ambe49_has_zero_tail(const char ambe_d[49]) {
    if (ambe_d == NULL) {
        return 0;
    }

    for (int i = 24; i < 44; i++) {
        if ((((unsigned char)ambe_d[i]) & 1U) != 0U) {
            return 0;
        }
    }
    return 1;
}

int
dmr_ambe49_should_skip_crypto(const char ambe_d[49]) {
    return dmr_ambe49_is_default_silence(ambe_d) == 1 || dmr_ambe49_has_zero_tail(ambe_d) == 1;
}

int
dmr_voice_stream_apply_frame49(const uint8_t* ks_bits, size_t ks_bit_count, long int* bit_counter, int algid,
                               char ambe_d[49]) {
    if (ks_bits == NULL || bit_counter == NULL || ambe_d == NULL) {
        return 0;
    }

    if (*bit_counter < 0) {
        *bit_counter = 0;
    }

    // Each frame owns 49 keystream bits, plus 7 unused ones for every ALG ID but Hytera Enhanced. Past the generated
    // keystream there is nothing to decrypt with: wrapping or reading on would only hide a wrong keystream.
    const size_t step = (algid != 0x02) ? 56U : 49U;
    const size_t pos = (size_t)*bit_counter;
    if (pos > ks_bit_count) {
        return -1;
    }

    if (dmr_ambe49_should_skip_crypto(ambe_d) == 1) {
        // Silence reads no keystream; past the end the counter stays at the end.
        *bit_counter = (long int)((ks_bit_count - pos < step) ? ks_bit_count : pos + step);
        return 0;
    }

    if (ks_bit_count - pos < 49U) {
        return -1;
    }
    for (size_t i = 0; i < 49U; i++) {
        ambe_d[i] ^= (char)(ks_bits[pos + i] & 1U);
    }
    *bit_counter = (long int)((ks_bit_count - pos < step) ? ks_bit_count : pos + step);
    return 1;
}

int
hytera_bp_apply_frame49(unsigned long long k1, unsigned long long k2, unsigned long long k3, unsigned long long k4,
                        int* frame_counter, char ambe_d[49]) {
    if (frame_counter == NULL || ambe_d == NULL) {
        return 0;
    }

    int frame = *frame_counter;
    if (frame < 0) {
        frame = 0;
    } else if (frame > 17) {
        frame = 17;
    }

    if (dmr_ambe49_is_default_silence(ambe_d) == 1) {
        *frame_counter = frame + 1;
        return 0;
    }

    int len = 0;
    if (k2 == 0ULL) {
        len = 39;
        k1 <<= 24;
    } else {
        len = 127;
    }
    if (k4 != 0ULL) {
        len = 255;
    }

    uint8_t t_key[256] = {0};
    uint8_t p_n[882] = {0};

    for (int i = 0; i < 64; i++) {
        t_key[i] = (uint8_t)((k1 >> (63 - i)) & 1ULL);
        t_key[i + 64] = (uint8_t)((k2 >> (63 - i)) & 1ULL);
        t_key[i + 128] = (uint8_t)((k3 >> (63 - i)) & 1ULL);
        t_key[i + 192] = (uint8_t)((k4 >> (63 - i)) & 1ULL);
    }

    int pos = 0;
    for (int i = 0; i < 882; i++) {
        p_n[i] = t_key[pos];
        pos++;
        if (pos > len) {
            pos = 0;
        }
    }

    pos = frame * 49;
    for (int i = 0; i < 49; i++) {
        ambe_d[i] ^= (char)(p_n[pos++] & 1U);
    }

    *frame_counter = frame + 1;
    return 1;
}

static int
vertex_key_map_find_index(const dsd_state* state, unsigned long long key) {
    if (state == NULL || state->vertex_ks_count <= 0) {
        return -1;
    }
    const int count = (state->vertex_ks_count > DSD_VERTEX_KS_MAP_MAX) ? DSD_VERTEX_KS_MAP_MAX : state->vertex_ks_count;
    for (int i = 0; i < count; i++) {
        if (state->vertex_ks_key[i] == key && state->vertex_ks_mod[i] > 0) {
            return i;
        }
    }
    return -1;
}

int
vertex_key_map_apply_frame49(dsd_state* state, int slot, unsigned long long key, char ambe_d[49]) {
    return vertex_key_map_apply_frame49_at(state, slot, key, -1, ambe_d);
}

int
vertex_key_map_apply_frame49_at(dsd_state* state, int slot, unsigned long long key, int pos, char ambe_d[49]) {
    if (state == NULL || ambe_d == NULL) {
        return 0;
    }

    slot = (slot == 1) ? 1 : 0;
    int idx = -1;
    const int active = state->vertex_ks_active_idx[slot];
    if (active >= 0 && active < state->vertex_ks_count && active < DSD_VERTEX_KS_MAP_MAX
        && state->vertex_ks_key[active] == key && state->vertex_ks_mod[active] > 0) {
        idx = active;
    } else {
        idx = vertex_key_map_find_index(state, key);
        if (idx < 0) {
            return 0;
        }
        state->vertex_ks_active_idx[slot] = idx;
        state->vertex_ks_counter[slot] = 0;
    }
    /* A positioned frame reads the keystream where its place in the superframe puts it, after the lookup above has
       had its say (issue #729). */
    if (pos >= 0) {
        state->vertex_ks_counter[slot] = (state->vertex_ks_frame_mode[idx] == 1) ? pos : 49 * pos;
    }

    if (dmr_ambe49_should_skip_crypto(ambe_d) == 1) {
        dmr_static_advance_skipped_frame(state->vertex_ks_frame_mode[idx], &state->vertex_ks_counter[slot]);
        return 1;
    }

    xor_keystream_bits_frame49(state->vertex_ks_bits[idx], state->vertex_ks_mod[idx], state->vertex_ks_frame_mode[idx],
                               state->vertex_ks_frame_off[idx], state->vertex_ks_frame_step[idx],
                               &state->vertex_ks_counter[slot], ambe_d);
    return 1;
}
