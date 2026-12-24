// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/nxdn_session.h>
#include <dsd-neo/core/opts_fwd.h>
#include <stdint.h>
#include <string.h>

#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/runtime/log.h>

#include <stdlib.h>

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state_fwd.h>
#include "key_set_internal.h"

#ifdef DSD_NEO_TEST_HOOKS
static long key_set_alloc_fail_after = -1;
void dsd_key_set_test_alloc_fail_after(long count);

void
dsd_key_set_test_alloc_fail_after(long count) {
    key_set_alloc_fail_after = count;
}
#endif

static dsd_key_set_entry*
key_set_alloc_entries(size_t count) {
#ifdef DSD_NEO_TEST_HOOKS
    if (key_set_alloc_fail_after == 0) {
        return NULL;
    }
    if (key_set_alloc_fail_after > 0) {
        key_set_alloc_fail_after--;
    }
#endif
    return (dsd_key_set_entry*)calloc(count, sizeof(dsd_key_set_entry));
}

static size_t
key_set_capacity(void) {
    return sizeof(((dsd_state*)0)->rkey_array) / sizeof(((dsd_state*)0)->rkey_array[0]);
}

void
dsd_key_set_dmr_ota(dsd_state* state, const uint8_t key[16]) {
    if (state == NULL) {
        return;
    }
    /* Staged first: @p key may be the installed key itself. */
    uint8_t staged[sizeof state->dmr_hytera_ota_key];
    if (key != NULL) {
        DSD_MEMCPY(staged, key, sizeof staged);
    }
    DSD_SECURE_ZERO(state->dmr_hytera_ota_key, sizeof state->dmr_hytera_ota_key);
    state->dmr_hytera_ota_key_present = 0U;
    if (key != NULL) {
        DSD_MEMCPY(state->dmr_hytera_ota_key, staged, sizeof state->dmr_hytera_ota_key);
        state->dmr_hytera_ota_key_present = 1U;
        DSD_SECURE_ZERO(staged, sizeof staged);
    }
}

void
dsd_key_state_secure_wipe(dsd_state* state) {
    if (state == NULL) {
        return;
    }
    DSD_SECURE_ZERO(state->scalar_key_present, sizeof state->scalar_key_present);
    state->basic_key_present = 0;
    DSD_SECURE_ZERO(state->rkey_array, sizeof(state->rkey_array));
    DSD_SECURE_ZERO(state->rkey_array_loaded, sizeof(state->rkey_array_loaded));
    DSD_SECURE_ZERO(state->aes_key, sizeof(state->aes_key));
    DSD_SECURE_ZERO(&state->K, sizeof(state->K));
    DSD_SECURE_ZERO(&state->K1, sizeof(state->K1));
    DSD_SECURE_ZERO(&state->K2, sizeof(state->K2));
    DSD_SECURE_ZERO(&state->K3, sizeof(state->K3));
    DSD_SECURE_ZERO(&state->K4, sizeof(state->K4));
    DSD_SECURE_ZERO(&state->R, sizeof(state->R));
    DSD_SECURE_ZERO(&state->RR, sizeof(state->RR));
    DSD_SECURE_ZERO(&state->H, sizeof(state->H));
    /* The NXDN/dPMR working register: the scrambler key (R) a scrambled call loads into it, or the scrambler state run
       on from it. An IV received over the air is no secret, but the state is going away with it. */
    DSD_SECURE_ZERO(&state->nxdn_payload_mi, sizeof(state->nxdn_payload_mi));
    state->nxdn_iv_on_air = 0U;
    DSD_SECURE_ZERO(&state->dmr_tg_autoload, sizeof(state->dmr_tg_autoload));
    DSD_SECURE_ZERO(state->A1, sizeof(state->A1));
    DSD_SECURE_ZERO(state->A2, sizeof(state->A2));
    DSD_SECURE_ZERO(state->A3, sizeof(state->A3));
    DSD_SECURE_ZERO(state->A4, sizeof(state->A4));
    DSD_SECURE_ZERO(state->tetra_air_keys, sizeof(state->tetra_air_keys));
    dsd_key_set_dmr_ota(state, NULL);
    /* The vendor and static keys and keystreams (CSI EE72, TYT Basic, -9/-A/-S, Vertex ALG 0x07 map) and the working
       keystreams. */
    DSD_SECURE_ZERO(&state->tyt_bp_key, sizeof(state->tyt_bp_key));
    DSD_SECURE_ZERO(state->csi_ee_key, sizeof(state->csi_ee_key));
    DSD_SECURE_ZERO(state->static_ks_bits, sizeof(state->static_ks_bits));
    DSD_SECURE_ZERO(state->vertex_ks_key, sizeof(state->vertex_ks_key));
    DSD_SECURE_ZERO(state->vertex_ks_bits, sizeof(state->vertex_ks_bits));
    DSD_SECURE_ZERO(state->ks_octetL, sizeof(state->ks_octetL));
    DSD_SECURE_ZERO(state->ks_octetR, sizeof(state->ks_octetR));
    DSD_SECURE_ZERO(state->ks_bitstreamL, sizeof(state->ks_bitstreamL));
    DSD_SECURE_ZERO(state->ks_bitstreamR, sizeof(state->ks_bitstreamR));
    dsd_nxdn_session_wipe(state);
}

static void
key_scalars_capture(dsd_key_scalars* out, const dsd_state* state) {
    out->K = state->K;
    out->K1 = state->K1;
    out->K2 = state->K2;
    out->K3 = state->K3;
    out->K4 = state->K4;
    out->H = state->H;
    out->basic_key_present = state->basic_key_present;
    out->hytera_key_segments = state->hytera_key_segments;
    // While the talkgroup key autoload's key is the working key, the operator's own is the one it replaced: a capture
    // reinstalled later must not turn a talkgroup's key into a key set directly.
    unsigned long long int words[6];
    uint8_t flags[2];
    if (dsd_dmr_tg_autoload_baseline(state, words, flags)) {
        out->K = words[0];
        out->K1 = words[1];
        out->K2 = words[2];
        out->K3 = words[3];
        out->K4 = words[4];
        out->H = words[5];
        out->basic_key_present = flags[0];
        out->hytera_key_segments = flags[1];
    }
    DSD_SECURE_ZERO(words, sizeof(words));
    DSD_SECURE_ZERO(flags, sizeof(flags));
    out->R = state->R;
    out->RR = state->RR;
    DSD_MEMCPY(out->scalar_key_present, state->scalar_key_present, sizeof out->scalar_key_present);
    DSD_MEMCPY(out->A1, state->A1, sizeof(out->A1));
    DSD_MEMCPY(out->A2, state->A2, sizeof(out->A2));
    DSD_MEMCPY(out->A3, state->A3, sizeof(out->A3));
    DSD_MEMCPY(out->A4, state->A4, sizeof(out->A4));
    DSD_MEMCPY(out->aes_key_loaded, state->aes_key_loaded, sizeof(out->aes_key_loaded));
    DSD_MEMCPY(out->aes_key_segments, state->aes_key_segments, sizeof(out->aes_key_segments));
    DSD_MEMCPY(out->aes_key, state->aes_key, sizeof(out->aes_key));
    DSD_MEMCPY(out->tetra_air_keys, state->tetra_air_keys, sizeof(out->tetra_air_keys));
}

static void
key_scalars_install(dsd_state* state, const dsd_key_scalars* in) {
    // A key set, profile, scan row or direct key installed is the operator's, whatever its value: the talkgroup key
    // autoload owns the working key no more.
    dsd_dmr_tg_autoload_hand_back(state);
    state->K = in->K;
    state->K1 = in->K1;
    state->K2 = in->K2;
    state->K3 = in->K3;
    state->K4 = in->K4;
    state->R = in->R;
    state->RR = in->RR;
    DSD_MEMCPY(state->scalar_key_present, in->scalar_key_present, sizeof state->scalar_key_present);
    state->basic_key_present = in->basic_key_present;
    state->H = in->H;
    state->hytera_key_segments = in->hytera_key_segments;
    DSD_MEMCPY(state->A1, in->A1, sizeof(state->A1));
    DSD_MEMCPY(state->A2, in->A2, sizeof(state->A2));
    DSD_MEMCPY(state->A3, in->A3, sizeof(state->A3));
    DSD_MEMCPY(state->A4, in->A4, sizeof(state->A4));
    DSD_MEMCPY(state->aes_key_loaded, in->aes_key_loaded, sizeof(state->aes_key_loaded));
    DSD_MEMCPY(state->aes_key_segments, in->aes_key_segments, sizeof(state->aes_key_segments));
    DSD_MEMCPY(state->aes_key, in->aes_key, sizeof(state->aes_key));
    DSD_MEMCPY(state->tetra_air_keys, in->tetra_air_keys, sizeof(state->tetra_air_keys));
}

int
dsd_key_set_capture(dsd_key_set* out, const dsd_state* state) {
    if (out == NULL || state == NULL) {
        return -1;
    }
    const size_t capacity = key_set_capacity();
    size_t count = 0;
    for (size_t i = 0; i < capacity; i++) {
        if (state->rkey_array_loaded[i] != 0U || state->rkey_array[i] != 0ULL) {
            count++;
        }
    }
    dsd_key_set_entry* entries = NULL;
    if (count > 0) {
        entries = key_set_alloc_entries(count);
        if (entries == NULL) {
            dsd_key_set_free(out);
            return -1;
        }
        size_t at = 0;
        for (size_t i = 0; i < capacity; i++) {
            if (state->rkey_array_loaded[i] != 0U || state->rkey_array[i] != 0ULL) {
                entries[at].index = (uint32_t)i;
                entries[at].value = state->rkey_array[i];
                entries[at].loaded = state->rkey_array_loaded[i] != 0U ? (uint8_t)1 : (uint8_t)0;
                at++;
            }
        }
    }
    dsd_key_set_free(out);
    out->entries = entries;
    out->count = count;
    out->present = 0;
    out->keyloader = state->keyloader;
    key_scalars_capture(&out->scalars, state);
    DSD_MEMCPY(out->profile_ref, state->key_profile_ref, sizeof(out->profile_ref));
    out->profile_ref[sizeof(out->profile_ref) - 1U] = '\0';
    return 0;
}

void
dsd_key_set_install(dsd_state* state, const dsd_key_set* ks) {
    if (state == NULL || ks == NULL) {
        return;
    }
    const size_t capacity = key_set_capacity();
    /* The keyring is replaced: no talkgroup key of the old one stays the working key or a slot's shown copy. */
    dsd_dmr_tg_autoload_keyring_replaced(state);
    DSD_MEMSET(state->rkey_array, 0, sizeof(state->rkey_array));
    DSD_MEMSET(state->rkey_array_loaded, 0, sizeof(state->rkey_array_loaded));
    /* A NULL entry table always means an empty set; count is authoritative only with a table. */
    const size_t count = (ks->entries != NULL) ? ks->count : 0U;
    for (size_t i = 0; i < count; i++) {
        const size_t idx = (size_t)ks->entries[i].index;
        if (idx >= capacity) {
            continue;
        }
        state->rkey_array[idx] = ks->entries[i].value;
        state->rkey_array_loaded[idx] = ks->entries[i].loaded != 0U ? (unsigned char)1 : (unsigned char)0;
    }
    state->keyloader = ks->keyloader;
    key_scalars_install(state, &ks->scalars);
    DSD_MEMCPY(state->key_profile_ref, ks->profile_ref, sizeof(state->key_profile_ref));
    state->key_profile_ref[sizeof(state->key_profile_ref) - 1U] = '\0';
}

int
dsd_key_set_copy(dsd_key_set* dst, const dsd_key_set* src) {
    if (dst == NULL || src == NULL) {
        return -1;
    }
    if (dst == src) {
        return 0;
    }
    dsd_key_set_entry* entries = NULL;
    if (src->count > 0) {
        if (src->entries == NULL) {
            return -1;
        }
        entries = key_set_alloc_entries(src->count);
        if (entries == NULL) {
            return -1;
        }
        DSD_MEMCPY(entries, src->entries, src->count * sizeof(*entries));
    }
    dsd_key_set_free(dst);
    dst->entries = entries;
    dst->count = src->count;
    dst->present = src->present;
    dst->keyloader = src->keyloader;
    dst->scalars = src->scalars;
    DSD_MEMCPY(dst->profile_ref, src->profile_ref, sizeof(dst->profile_ref));
    return 0;
}

static int
key_scalar_words_equal(const dsd_key_scalars* a, const dsd_key_scalars* b) {
    return a->K == b->K && a->K1 == b->K1 && a->K2 == b->K2 && a->K3 == b->K3 && a->K4 == b->K4 && a->R == b->R
           && a->RR == b->RR && a->H == b->H && a->hytera_key_segments == b->hytera_key_segments
           && a->basic_key_present == b->basic_key_present && a->scalar_key_present[0] == b->scalar_key_present[0]
           && a->scalar_key_present[1] == b->scalar_key_present[1];
}

static int
key_scalar_slot_equal(const dsd_key_scalars* a, const dsd_key_scalars* b, size_t slot) {
    return a->A1[slot] == b->A1[slot] && a->A2[slot] == b->A2[slot] && a->A3[slot] == b->A3[slot]
           && a->A4[slot] == b->A4[slot] && a->aes_key_loaded[slot] == b->aes_key_loaded[slot]
           && a->aes_key_segments[slot] == b->aes_key_segments[slot];
}

/* Field by field: dsd_tetra_air_key has padding bytes. */
static int
key_tetra_air_equal(const dsd_tetra_air_key* x, const dsd_tetra_air_key* y) {
    if (x->loaded != y->loaded || x->kind != y->kind || x->alg != y->alg || x->mcc != y->mcc || x->mnc != y->mnc
        || x->la != y->la || x->cc != y->cc || x->carrier != y->carrier) {
        return 0;
    }
    for (size_t k = 0; k < sizeof(x->key); k++) {
        if (x->key[k] != y->key[k]) {
            return 0;
        }
    }
    return 1;
}

static int
key_scalars_equal(const dsd_key_scalars* a, const dsd_key_scalars* b) {
    if (!key_scalar_words_equal(a, b)) {
        return 0;
    }
    for (size_t i = 0; i < 2U; i++) {
        if (!key_scalar_slot_equal(a, b, i)) {
            return 0;
        }
    }
    for (size_t i = 0; i < sizeof(a->aes_key); i++) {
        if (a->aes_key[i] != b->aes_key[i]) {
            return 0;
        }
    }
    for (size_t i = 0; i < DSD_TETRA_AIR_KEY_SLOTS; i++) {
        if (!key_tetra_air_equal(&a->tetra_air_keys[i], &b->tetra_air_keys[i])) {
            return 0;
        }
    }
    return 1;
}

static int
key_entries_equal(const dsd_key_set* a, const dsd_key_set* b) {
    for (size_t i = 0; i < a->count; i++) {
        if (a->entries[i].index != b->entries[i].index || a->entries[i].value != b->entries[i].value
            || a->entries[i].loaded != b->entries[i].loaded) {
            return 0;
        }
    }
    return 1;
}

int
dsd_key_set_equal(const dsd_key_set* a, const dsd_key_set* b) {
    if (a == NULL || b == NULL) {
        return 0;
    }
    if (a == b) {
        return 1;
    }
    if (a->present != b->present || a->keyloader != b->keyloader || a->count != b->count
        || strncmp(a->profile_ref, b->profile_ref, sizeof(a->profile_ref)) != 0
        || !key_scalars_equal(&a->scalars, &b->scalars)) {
        return 0;
    }
    if (a->count > 0U && (a->entries == NULL || b->entries == NULL)) {
        return 0;
    }
    return key_entries_equal(a, b);
}

static int
key_set_path_empty(const char* path) {
    return path == NULL || path[0] == '\0';
}

static int
key_set_is_ascii_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static int
key_set_text_present(const char* text) {
    if (text == NULL) {
        return 0;
    }
    while (*text != '\0') {
        if (!key_set_is_ascii_space((unsigned char)*text)) {
            return 1;
        }
        text++;
    }
    return 0;
}

static int
key_set_parse_direct_dec(const char* text, unsigned long long* out) {
    const unsigned char* p = (const unsigned char*)text;
    while (*p != '\0' && key_set_is_ascii_space(*p)) {
        p++;
    }
    if (*p < (unsigned char)'0' || *p > (unsigned char)'9') {
        return -1;
    }
    unsigned int value = 0U;
    while (*p >= (unsigned char)'0' && *p <= (unsigned char)'9') {
        const unsigned int digit = (unsigned int)(*p - (unsigned char)'0');
        if (value > (255U - digit) / 10U) {
            return -1;
        }
        value = (value * 10U) + digit;
        p++;
    }
    while (*p != '\0' && key_set_is_ascii_space(*p)) {
        p++;
    }
    if (*p != '\0') {
        return -1;
    }
    *out = (unsigned long long)value;
    return 0;
}

static int
key_set_collect_direct_hex(const char* text, char out[65], size_t* out_len) {
    const unsigned char* p = (const unsigned char*)text;
    while (*p != '\0' && key_set_is_ascii_space(*p)) {
        p++;
    }
    if (p[0] == (unsigned char)'0' && (p[1] == (unsigned char)'x' || p[1] == (unsigned char)'X')) {
        p += 2;
    }
    size_t count = 0U;
    while (*p != '\0') {
        if (key_set_is_ascii_space(*p)) {
            p++;
            continue;
        }
        if (dsd_hex_nibble_value(*p) < 0 || count >= 64U) {
            DSD_SECURE_ZERO(out, 65U);
            return -1;
        }
        out[count++] = (char)*p++;
    }
    out[count] = '\0';
    *out_len = count;
    return 0;
}

static void
key_set_direct_store_segment(dsd_key_scalars* scalars, size_t segment, uint64_t value) {
    unsigned long long* const slots[4] = {scalars->A1, scalars->A2, scalars->A3, scalars->A4};
    slots[segment][0] = value;
    slots[segment][1] = value;
    for (size_t i = 0U; i < 8U; i++) {
        scalars->aes_key[(segment * 8U) + i] = (uint8_t)((value >> (56U - (i * 8U))) & 0xFFU);
    }
}

static int
key_set_direct_hex_width_valid(size_t nhex) {
    return nhex == 10U || nhex == 32U || nhex == 64U;
}

static int
key_set_parse_direct_hex(const char* text, dsd_key_scalars* scalars, size_t* digits) {
    char hex[65];
    DSD_MEMSET(hex, 0, sizeof(hex));
    size_t nhex = 0U;
    if (key_set_collect_direct_hex(text, hex, &nhex) != 0 || !key_set_direct_hex_width_valid(nhex)) {
        DSD_SECURE_ZERO(hex, sizeof(hex));
        return -1;
    }

    uint64_t segments[4] = {0U, 0U, 0U, 0U};
    const size_t segment_count = nhex == 10U ? 1U : nhex / 16U;
    const size_t first_width = nhex == 10U ? 10U : 16U;
    for (size_t i = 0U; i < segment_count; i++) {
        const size_t offset = i * 16U;
        const size_t width = (i == 0U) ? first_width : 16U;
        if (dsd_parse_hex_u64_n(hex + offset, width, &segments[i]) != 0) {
            DSD_SECURE_ZERO(segments, sizeof(segments));
            DSD_SECURE_ZERO(hex, sizeof(hex));
            return -1;
        }
    }

    dsd_key_scalars_store_direct_hex(scalars, segments, nhex);
    *digits = nhex;

    DSD_SECURE_ZERO(segments, sizeof(segments));
    DSD_SECURE_ZERO(hex, sizeof(hex));
    return 0;
}

void
dsd_key_scalars_store_direct_hex(dsd_key_scalars* scalars, const uint64_t segments[4], size_t nhex) {
    if (scalars == NULL || segments == NULL || (!key_set_direct_hex_width_valid(nhex) && nhex != 48U)) {
        return;
    }
    const size_t segment_count = nhex == 10U ? 1U : nhex / 16U;
    scalars->H = segments[0];
    scalars->K1 = segments[0];
    scalars->K2 = segments[1];
    scalars->K3 = segments[2];
    scalars->K4 = segments[3];
    scalars->hytera_key_segments = (uint8_t)segment_count;
    if (segment_count > 1U) {
        for (size_t i = 0U; i < segment_count; i++) {
            key_set_direct_store_segment(scalars, i, segments[i]);
        }
        scalars->aes_key_loaded[0] = scalars->aes_key_loaded[1] = 1;
        scalars->aes_key_segments[0] = scalars->aes_key_segments[1] = (uint8_t)segment_count;
    }
}

dsd_key_direct_result
dsd_key_set_load_direct_width(dsd_key_set* out, const char* single_hex, const char* single_dec, size_t* hex_digits) {
    const int have_hex = key_set_text_present(single_hex);
    const int have_dec = key_set_text_present(single_dec);
    if (out == NULL || (!have_hex && !have_dec)) {
        return DSD_KEY_DIRECT_INVALID_ARGUMENT;
    }

    dsd_key_set loaded;
    DSD_MEMSET(&loaded, 0, sizeof(loaded));
    loaded.present = 1U;
    loaded.keyloader = 0;
    loaded.scalars.basic_key_present = have_dec;
    if (have_dec && key_set_parse_direct_dec(single_dec, &loaded.scalars.K) != 0) {
        dsd_key_set_free(&loaded);
        return DSD_KEY_DIRECT_INVALID_DEC;
    }
    size_t digits = 0;
    if (have_hex && key_set_parse_direct_hex(single_hex, &loaded.scalars, &digits) != 0) {
        dsd_key_set_free(&loaded);
        return DSD_KEY_DIRECT_INVALID_HEX;
    }

    dsd_key_set_free(out);
    *out = loaded;
    if (hex_digits) {
        *hex_digits = digits;
    }
    DSD_SECURE_ZERO(&loaded, sizeof(loaded));
    return DSD_KEY_DIRECT_OK;
}

dsd_key_direct_result
dsd_key_set_load_direct(dsd_key_set* out, const char* single_hex, const char* single_dec) {
    return dsd_key_set_load_direct_width(out, single_hex, single_dec, NULL);
}

static int
key_parse_bounded_decimal(const char* text, unsigned int limit, unsigned long long* out) {
    const unsigned char* p = (const unsigned char*)text;
    while (key_set_is_ascii_space(*p)) {
        ++p;
    }
    if (*p < '0' || *p > '9') {
        return -1;
    }
    unsigned long long value = 0;
    while (*p >= '0' && *p <= '9') {
        const unsigned int digit = *p++ - '0';
        if (value > (limit - digit) / 10U) {
            DSD_SECURE_ZERO(&value, sizeof value);
            return -1;
        }
        value = value * 10U + digit;
    }
    while (key_set_is_ascii_space(*p)) {
        ++p;
    }
    const int result = *p ? -1 : 0;
    if (result == 0) {
        *out = value;
    }
    DSD_SECURE_ZERO(&value, sizeof value);
    return result;
}

static dsd_key_direct_result
key_set_parse_m17(dsd_key_scalars* scalars, dsd_key_type type, const char* text) {
    char hex[65] = {0};
    size_t digits = 0;
    uint64_t words[4] = {0};
    dsd_key_direct_result rc = DSD_KEY_DIRECT_INVALID_HEX;
    if (key_set_collect_direct_hex(text, hex, &digits)) {
        goto done;
    }
    if (type == DSD_KEY_TYPE_M17_SCRAMBLER) {
        if ((digits != 2 && digits != 4 && digits != 6) || dsd_parse_hex_u64_n(hex, digits, &words[0]) || !words[0]) {
            goto done;
        }
        scalars->R = words[0];
        scalars->scalar_key_present[0] = 1;
    } else {
        if (digits != 32 && digits != 48 && digits != 64) {
            goto done;
        }
        for (size_t i = 0; i < digits / 16; ++i) {
            if (dsd_parse_hex_u64_n(hex + i * 16, 16, &words[i])) {
                goto done;
            }
        }
        /* Match M17's existing availability rule; other protocols still accept zero. */
        if (!(words[0] | words[1] | words[2] | words[3])) {
            goto done;
        }
        dsd_key_scalars_store_direct_hex(scalars, words, digits);
    }
    rc = DSD_KEY_DIRECT_OK;
done:
    DSD_SECURE_ZERO(hex, sizeof(hex));
    DSD_SECURE_ZERO(words, sizeof(words));
    return rc;
}

/* Parsed storage belongs to the caller and is securely erased on every return. */
static int
key_set_parse_rc4(dsd_key_set* parsed, const char* text) {
    size_t digits = 0;
    int result = DSD_KEY_DIRECT_OK;
    char hex[65] = {0};
    uint64_t value = 0;
    if (key_set_collect_direct_hex(text, hex, &digits) || digits < 1 || digits > 16
        || dsd_parse_hex_u64_n(hex, digits, &value)) {
        result = DSD_KEY_DIRECT_INVALID_HEX;
    } else {
        parsed->scalars.R = parsed->scalars.RR = value;
        parsed->scalars.scalar_key_present[0] = parsed->scalars.scalar_key_present[1] = 1;
    }
    DSD_SECURE_ZERO(&value, sizeof value);
    DSD_SECURE_ZERO(hex, sizeof hex);
    return result;
}

/* The algorithm field of "mcc,mnc,key,teaN": tea1, tea2 or tea3 in either case, as 1..3; 0 for anything else. */
static uint8_t
key_parse_tetra_alg(const char* text) {
    if (strlen(text) != 4U) {
        return 0U;
    }
    for (size_t i = 0; i < 3U; i++) {
        if ((text[i] | 0x20) != "tea"[i]) {
            return 0U;
        }
    }
    return (text[3] >= '1' && text[3] <= '3') ? (uint8_t)(text[3] - '0') : 0U;
}

/* "name=<decimal at most max>", exactly that name. Returns 0 on success. */
static int
key_parse_tetra_qualifier(const char* text, const char* name, uint16_t max, uint16_t* out) {
    const size_t name_len = strlen(name);
    if (strncmp(text, name, name_len) != 0 || text[name_len] != '=') {
        return -1;
    }
    return dsd_parse_uint16_strict(text + name_len + 1U, 10, max, out);
}

/* The channel of a TEA1 reduced key: "la=N", "cc=N" and "carrier=N", in that order (TB5's location area, colour code and
 * carrier number). Returns 0 on success. */
static int
key_parse_tetra_channel(char* const* field, dsd_tetra_air_key* key) {
    uint16_t cc = 0;
    if (key_parse_tetra_qualifier(field[0], "la", 0x3FFFU, &key->la) != 0
        || key_parse_tetra_qualifier(field[1], "cc", 0x3FU, &cc) != 0
        || key_parse_tetra_qualifier(field[2], "carrier", 0xFFFU, &key->carrier) != 0) {
        return -1;
    }
    key->cc = (uint8_t)cc;
    return 0;
}

enum { KEY_TETRA_FIELDS_MAX = 6 };

/* Split @p buf at its commas into at most KEY_TETRA_FIELDS_MAX fields. Returns the count, or -1 for more. */
static int
key_split_tetra_fields(char* buf, char** field) {
    int count = 0;
    char* at = buf;
    for (;;) {
        if (count == KEY_TETRA_FIELDS_MAX) {
            return -1;
        }
        field[count++] = at;
        char* const comma = strchr(at, ',');
        if (!comma) {
            return count;
        }
        *comma = '\0';
        at = comma + 1;
    }
}

/* The key fields after "mcc,mnc,": 20 hex digits, optionally naming TEA1-TEA3; or the 8 hex digits of a TEA1 reduced key
 * and its channel. */
static dsd_key_direct_result
key_parse_tetra_key(char* const* field, int extra, dsd_tetra_air_key* key) {
    const size_t digits = strlen(field[0]);
    if (digits == 8U && extra == 3) {
        key->kind = DSD_TETRA_AIR_KEY_TEA1_REDUCED;
        key->alg = 1U;
        if (key_parse_tetra_channel(field + 1, key) != 0) {
            return DSD_KEY_DIRECT_INVALID_ARGUMENT;
        }
        return dsd_parse_hex_bytes_exact(field[0], digits, key->key, 4U) == 0 ? DSD_KEY_DIRECT_OK
                                                                              : DSD_KEY_DIRECT_INVALID_HEX;
    }
    if (digits != 20U || extra > 1) {
        return digits == 20U || digits == 8U ? DSD_KEY_DIRECT_INVALID_ARGUMENT : DSD_KEY_DIRECT_INVALID_HEX;
    }
    key->kind = DSD_TETRA_AIR_KEY_CK;
    if (extra == 1) {
        key->alg = key_parse_tetra_alg(field[1]);
        if (key->alg == 0U) {
            return DSD_KEY_DIRECT_INVALID_ARGUMENT;
        }
    }
    return dsd_parse_hex_bytes_exact(field[0], digits, key->key, sizeof key->key) == 0 ? DSD_KEY_DIRECT_OK
                                                                                       : DSD_KEY_DIRECT_INVALID_HEX;
}

/* "mcc,mnc,key[,tea1|tea2|tea3]" or "mcc,mnc,key,la=N,cc=N,carrier=N" (dsd_tetra_air_key): a decimal 10-bit MCC and
 * 14-bit MNC, then 20 hex digits of an 80-bit key, or 8 of a TEA1 reduced key with its channel. The parsed key goes in
 * slot 0; key_scalars_merge_tetra_air() files it. */
static dsd_key_direct_result
key_set_parse_tetra_air(dsd_key_scalars* scalars, const char* text) {
    char buf[64];
    char* field[KEY_TETRA_FIELDS_MAX];
    dsd_key_direct_result rc = DSD_KEY_DIRECT_INVALID_ARGUMENT;
    dsd_tetra_air_key parsed = {0};
    const size_t len = strlen(text);
    if (len >= sizeof(buf)) {
        return rc;
    }
    DSD_MEMCPY(buf, text, len + 1U);
    const int count = key_split_tetra_fields(buf, field);
    if (count >= 3 && dsd_parse_uint16_strict(field[0], 10, 0x3FFU, &parsed.mcc) == 0
        && dsd_parse_uint16_strict(field[1], 10, 0x3FFFU, &parsed.mnc) == 0) {
        rc = key_parse_tetra_key(field + 2, count - 3, &parsed);
        if (rc == DSD_KEY_DIRECT_OK) {
            parsed.loaded = 1;
            scalars->tetra_air_keys[0] = parsed;
        }
    }
    DSD_SECURE_ZERO(buf, sizeof(buf));
    DSD_SECURE_ZERO(&parsed, sizeof(parsed));
    return rc;
}

static dsd_key_direct_result
key_set_parse_typed_direct(dsd_key_set* parsed, dsd_key_type type, const char* text) {
    if (!text) {
        return DSD_KEY_DIRECT_INVALID_ARGUMENT;
    }
    dsd_key_direct_result result = DSD_KEY_DIRECT_OK;
    size_t digits = 0;
    if (type == DSD_KEY_TYPE_BASIC || type == DSD_KEY_TYPE_SCRAMBLER) {
        unsigned long long* slot = type == DSD_KEY_TYPE_BASIC ? &parsed->scalars.K : &parsed->scalars.R;
        if (key_parse_bounded_decimal(text, type == DSD_KEY_TYPE_BASIC ? 255U : 32767U, slot)) {
            result = DSD_KEY_DIRECT_INVALID_DEC;
        }
        if (type == DSD_KEY_TYPE_BASIC) {
            parsed->scalars.basic_key_present = 1;
        } else {
            parsed->scalars.scalar_key_present[0] = 1;
        }
    } else if (type == DSD_KEY_TYPE_M17_SCRAMBLER || type == DSD_KEY_TYPE_M17_AES) {
        result = key_set_parse_m17(&parsed->scalars, type, text);
    } else if (type == DSD_KEY_TYPE_HEX) {
        if (key_set_parse_direct_hex(text, &parsed->scalars, &digits)) {
            result = DSD_KEY_DIRECT_INVALID_HEX;
        }
    } else if (type == DSD_KEY_TYPE_RC4) {
        result = key_set_parse_rc4(parsed, text);
    } else if (type == DSD_KEY_TYPE_TETRA_AIR) {
        result = key_set_parse_tetra_air(&parsed->scalars, text);
    } else {
        result = DSD_KEY_DIRECT_INVALID_ARGUMENT;
    }
    return result;
}

dsd_key_direct_result
dsd_key_set_load_typed(dsd_key_set* out, dsd_key_type type, const char* text) {
    if (!out) {
        return DSD_KEY_DIRECT_INVALID_ARGUMENT;
    }
    dsd_key_set parsed = {0};
    const dsd_key_direct_result rc = key_set_parse_typed_direct(&parsed, type, text);
    if (rc == DSD_KEY_DIRECT_OK) {
        parsed.present = 1;
        dsd_key_set_free(out);
        *out = parsed;
    }
    DSD_SECURE_ZERO(&parsed, sizeof(parsed));
    return rc;
}

/* Whether @p slot holds the key @p key replaces: an 80-bit key of the same network, or a reduced key of the same
 * channel. */
static int
key_tetra_air_same(const dsd_tetra_air_key* slot, const dsd_tetra_air_key* key) {
    if (!slot->loaded || slot->kind != key->kind || slot->mcc != key->mcc || slot->mnc != key->mnc) {
        return 0;
    }
    return key->kind != DSD_TETRA_AIR_KEY_TEA1_REDUCED
           || (slot->la == key->la && slot->cc == key->cc && slot->carrier == key->carrier);
}

/* File the parsed TETRA key: replace the key it stands for (key_tetra_air_same()), else take a free slot. Returns -1
 * when all slots hold other keys. */
static int
key_scalars_merge_tetra_air(dsd_key_scalars* target, const dsd_tetra_air_key* key) {
    dsd_tetra_air_key* free_slot = NULL;
    for (size_t i = 0; i < DSD_TETRA_AIR_KEY_SLOTS; i++) {
        dsd_tetra_air_key* slot = &target->tetra_air_keys[i];
        if (key_tetra_air_same(slot, key)) {
            *slot = *key;
            return 0;
        }
        if (!slot->loaded && free_slot == NULL) {
            free_slot = slot;
        }
    }
    if (free_slot == NULL) {
        return -1;
    }
    *free_slot = *key;
    return 0;
}

static void
key_scalars_overlay_direct(dsd_key_scalars* target, const dsd_key_scalars* parsed, dsd_key_type type) {
    if (type == DSD_KEY_TYPE_BASIC) {
        target->K = parsed->K;
        target->basic_key_present = parsed->basic_key_present;
    } else if (type == DSD_KEY_TYPE_RC4) {
        target->R = parsed->R;
        target->RR = parsed->RR;
        DSD_MEMCPY(target->scalar_key_present, parsed->scalar_key_present, sizeof target->scalar_key_present);
    } else if (type == DSD_KEY_TYPE_SCRAMBLER || type == DSD_KEY_TYPE_M17_SCRAMBLER) {
        target->R = parsed->R;
        target->scalar_key_present[0] = parsed->scalar_key_present[0];
    } else {
        dsd_key_scalars overlay = *parsed;
        overlay.K = target->K;
        overlay.R = target->R;
        overlay.RR = target->RR;
        overlay.basic_key_present = target->basic_key_present;
        DSD_MEMCPY(overlay.scalar_key_present, target->scalar_key_present, sizeof overlay.scalar_key_present);
        DSD_MEMCPY(overlay.tetra_air_keys, target->tetra_air_keys, sizeof overlay.tetra_air_keys);
        *target = overlay;
        DSD_SECURE_ZERO(&overlay, sizeof overlay);
    }
}

dsd_key_direct_result
dsd_key_apply_direct(dsd_state* state, dsd_key_type key_type, const char* text, dsd_key_apply_mode mode) {
    if (!state || (mode != DSD_KEY_APPLY_OVERLAY && mode != DSD_KEY_APPLY_REPLACE)) {
        return DSD_KEY_DIRECT_INVALID_ARGUMENT;
    }
    dsd_key_set parsed = {0};
    dsd_key_direct_result result = key_set_parse_typed_direct(&parsed, key_type, text);
    if (result == DSD_KEY_DIRECT_OK) {
        dsd_key_scalars overlay = {0};
        if (mode == DSD_KEY_APPLY_OVERLAY) {
            key_scalars_capture(&overlay, state);
            if (key_type == DSD_KEY_TYPE_TETRA_AIR) {
                if (key_scalars_merge_tetra_air(&overlay, &parsed.scalars.tetra_air_keys[0]) != 0) {
                    result = DSD_KEY_DIRECT_INVALID_ARGUMENT;
                }
            } else {
                key_scalars_overlay_direct(&overlay, &parsed.scalars, key_type);
            }
        }
        if (result == DSD_KEY_DIRECT_OK) {
            state->key_profile_ref[0] = '\0';
            if (mode == DSD_KEY_APPLY_REPLACE) {
                dsd_key_set_install(state, &parsed);
            } else {
                key_scalars_install(state, &overlay);
            }
            state->keyloader = 0;
            state->payload_keyid = state->payload_keyidR = 0;
        }
        DSD_SECURE_ZERO(&overlay, sizeof overlay);
    }
    dsd_key_set_free(&parsed);
    return result;
}

void
dsd_key_apply_mute_policy(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    state->keyloader = 0;
    state->payload_keyid = state->payload_keyidR = 0;
    /* The DMR encrypted-audio mute stays the user's (issue #655): the vocoder's verdict already plays every call the
       loaded key decrypts, and clearing the mute here only let calls it cannot decrypt play as garble. */
    opts->unmute_encrypted_p25 = 0;
}

dsd_key_direct_result
dsd_key_apply_force(dsd_state* state, int mode) {
    if (!state || mode < 0 || mode > 2) {
        return DSD_KEY_DIRECT_INVALID_ARGUMENT;
    }
    state->M = mode == 2 ? 0x21 : mode;
    return DSD_KEY_DIRECT_OK;
}

static void
key_set_log_summary(const char* kind, const char* path, const dsd_csv_validation* stats) {
    /* Counts are pre-formatted so no numeric conversion shares a log line with a key word. */
    char count_text[64] = "0 of 0";
    if (stats != NULL) {
        (void)DSD_SNPRINTF(count_text, sizeof(count_text), "%u of %u", stats->accepted, stats->total);
    }
    LOG_INFO("NOTICE: Loaded %s entries (%s file) from '%s'.\n", count_text, kind, path);
}

/* The throwaway state held key material: wipe the keyring before the memory goes back. */
static void
key_set_free_throwaway(dsd_state* tmp) {
    dsd_state_ext_free_all(tmp);
    dsd_key_state_secure_wipe(tmp);
    free(tmp);
}

/* One file of a key-set load into @p tmp: logged as a scan load is (key lines, refused rows, then the summary), or, for a
   preview, silent. */
static int
key_set_load_one_csv(dsd_state* tmp, const char* path, int hex, int show_keys, int preview) {
    dsd_csv_validation stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    if (preview) {
        return csvKeyImportPathQuiet(path, hex, 1, tmp, &stats);
    }
    const int rc =
        hex ? csvKeyImportHexPath(path, show_keys, tmp, &stats) : csvKeyImportDecPath(path, show_keys, tmp, &stats);
    if (rc == 0) {
        key_set_log_summary(hex ? "hex" : "dec", path, &stats);
    }
    return rc;
}

static int
key_set_load_csv_files(dsd_key_set* out, const char* hex_path, const char* dec_path, int show_keys, int preview,
                       const char** failed_path) {
    if (failed_path != NULL) {
        *failed_path = NULL;
    }
    if (out == NULL || (key_set_path_empty(hex_path) && key_set_path_empty(dec_path))) {
        return -1;
    }
    dsd_state* tmp = (dsd_state*)calloc(1, sizeof(*tmp));
    if (tmp == NULL) {
        return -1;
    }
    // Hex, then dec; the first that fails is the one named.
    const char* failed = NULL;
    if (!key_set_path_empty(hex_path) && key_set_load_one_csv(tmp, hex_path, 1, show_keys, preview) != 0) {
        failed = hex_path;
    } else if (!key_set_path_empty(dec_path) && key_set_load_one_csv(tmp, dec_path, 0, show_keys, preview) != 0) {
        failed = dec_path;
    }
    if (failed != NULL) {
        if (failed_path != NULL) {
            *failed_path = failed;
        }
        key_set_free_throwaway(tmp);
        return -1;
    }
    dsd_key_set loaded;
    DSD_MEMSET(&loaded, 0, sizeof(loaded));
    const int capture_rc = dsd_key_set_capture(&loaded, tmp);
    key_set_free_throwaway(tmp);
    if (capture_rc != 0) {
        return -1;
    }
    loaded.present = 1;
    loaded.keyloader = 1;
    DSD_MEMSET(&loaded.scalars, 0, sizeof(loaded.scalars));
    dsd_key_set_free(out);
    *out = loaded;
    DSD_SECURE_ZERO(&loaded, sizeof(loaded));
    return 0;
}

int
dsd_key_set_load_csv(dsd_key_set* out, const char* hex_path, const char* dec_path, int show_keys) {
    return key_set_load_csv_files(out, hex_path, dec_path, show_keys, 0, NULL);
}

int
dsd_key_set_load_csv_naming(dsd_key_set* out, const char* hex_path, const char* dec_path, int show_keys,
                            const char** failed_path) {
    return key_set_load_csv_files(out, hex_path, dec_path, show_keys, 0, failed_path);
}

int
dsd_key_set_load_csv_preview(dsd_key_set* out, const char* hex_path, const char* dec_path) {
    return key_set_load_csv_files(out, hex_path, dec_path, 0, 1, NULL);
}

void
dsd_scan_key_change_clear(dsd_scan_key_change* change) {
    if (!change) {
        return;
    }
    dsd_key_set_free(&change->baseline);
    dsd_key_set_free(&change->active);
    DSD_SECURE_ZERO(change, sizeof(*change));
}

int
dsd_scan_key_change_prepare(const dsd_state* state, const dsd_key_set* row, dsd_scan_key_change* change) {
    if (!state || !change) {
        return -1;
    }
    dsd_scan_key_change_clear(change);
    change->keyed = row && row->present;
    change->changed = change->keyed ? !state->scan_keys_active_set || !dsd_key_set_equal(&state->scan_keys_active, row)
                                    : state->scan_keys_active_set != 0;
    if (!change->keyed) {
        change->prepared = 1;
        return 0;
    }
    /* Own the globals as well as the row: rollback may cross an unkeyed target,
     * whose leave releases the current baseline before this change commits. */
    change->capture_baseline = 1;
    const int baseline_rc = state->scan_keys_active_set
                                ? dsd_key_set_copy(&change->baseline, &state->scan_keys_baseline)
                                : dsd_key_set_capture(&change->baseline, state);
    if (baseline_rc || dsd_key_set_copy(&change->active, row)) {
        dsd_scan_key_change_clear(change);
        return -1;
    }
    change->prepared = 1;
    return 0;
}

int
dsd_scan_key_change_commit(dsd_state* state, dsd_scan_key_change* change) {
    if (!state || !change) {
        return 0;
    }
    if (!change->prepared) {
        /* A failed or never-run prepare owns nothing and must not touch the live keyring. */
        dsd_scan_key_change_clear(change);
        return 0;
    }
    const int changed = change->changed;
    if (!change->keyed) {
        dsd_scan_keys_leave(state);
    } else {
        if (change->capture_baseline) {
            dsd_key_set_free(&state->scan_keys_baseline);
            state->scan_keys_baseline = change->baseline;
            DSD_MEMSET(&change->baseline, 0, sizeof(change->baseline));
        }
        dsd_key_set_free(&state->scan_keys_active);
        state->scan_keys_active = change->active;
        DSD_MEMSET(&change->active, 0, sizeof(change->active));
        state->scan_keys_active_set = 1;
        dsd_key_set_install(state, &state->scan_keys_active);
    }
    dsd_scan_key_change_clear(change);
    return changed;
}

int
dsd_scan_keys_enter(dsd_state* state, const dsd_key_set* row_set) {
    if (state == NULL || row_set == NULL) {
        return 0;
    }
    if (state->scan_keys_active_set == 0) {
        /* Both copies have to exist before anything touches the live keyring: a failed
         * baseline capture would otherwise let a later leave install an empty set over
         * the operator's globals. */
        if (dsd_key_set_capture(&state->scan_keys_baseline, state) != 0) {
            return 0;
        }
        if (dsd_key_set_copy(&state->scan_keys_active, row_set) != 0) {
            dsd_key_set_free(&state->scan_keys_baseline);
            return 0;
        }
        dsd_key_set_install(state, &state->scan_keys_active);
        state->scan_keys_active_set = 1;
        return 1;
    }
    if (dsd_key_set_equal(&state->scan_keys_active, row_set)) {
        return 0;
    }
    if (dsd_key_set_copy(&state->scan_keys_active, row_set) != 0) {
        return 0;
    }
    dsd_key_set_install(state, &state->scan_keys_active);
    return 1;
}

void
dsd_scan_keys_leave(dsd_state* state) {
    if (state == NULL || state->scan_keys_active_set == 0) {
        return;
    }
    dsd_key_set_install(state, &state->scan_keys_baseline);
    dsd_key_set_free(&state->scan_keys_baseline);
    dsd_key_set_free(&state->scan_keys_active);
    state->scan_keys_active_set = 0;
}

/* Writes @p ks's entries into @p state's keyring arrays, which hold nothing yet; nothing else of @p state changes. */
static void
key_set_entries_into(dsd_state* state, const dsd_key_set* ks) {
    const size_t capacity = key_set_capacity();
    const size_t count = (ks->entries != NULL) ? ks->count : 0U;
    for (size_t i = 0; i < count; i++) {
        const size_t idx = (size_t)ks->entries[i].index;
        if (idx < capacity) {
            state->rkey_array[idx] = ks->entries[i].value;
            state->rkey_array_loaded[idx] = ks->entries[i].loaded != 0U ? (unsigned char)1 : (unsigned char)0;
        }
    }
}

/* Replaces the parked baseline's entries with @p tmp's keyring and arms it. 0, or -1 with the baseline unchanged. */
static int
key_set_commit_baseline_entries(dsd_state* state, const dsd_state* tmp) {
    dsd_key_set fresh;
    DSD_MEMSET(&fresh, 0, sizeof(fresh));
    if (dsd_key_set_capture(&fresh, tmp) != 0) {
        return -1;
    }
    dsd_key_set* baseline = &state->scan_keys_baseline;
    dsd_key_set_entry* const old_entries = baseline->entries;
    const size_t old_count = baseline->count;
    baseline->entries = fresh.entries;
    baseline->count = fresh.count;
    baseline->keyloader = 1;
    /* fresh now owns the old entries: free and wipe them with the rest of the capture. */
    fresh.entries = old_entries;
    fresh.count = old_count;
    dsd_key_set_free(&fresh);
    return 0;
}

int
dsd_scan_keys_import_csv(dsd_state* state, const char* path, int hex) {
    if (state == NULL || key_set_path_empty(path)) {
        return -1;
    }
    dsd_state* tmp = (dsd_state*)calloc(1, sizeof(*tmp));
    if (tmp == NULL) {
        return -1;
    }
    const int parked = state->scan_keys_active_set != 0;
    if (parked) {
        key_set_entries_into(tmp, &state->scan_keys_baseline);
    } else {
        DSD_MEMCPY(tmp->rkey_array, state->rkey_array, sizeof(tmp->rkey_array));
        DSD_MEMCPY(tmp->rkey_array_loaded, state->rkey_array_loaded, sizeof(tmp->rkey_array_loaded));
    }
    // Prepared quietly: no line per key, refused rows still named. Only a committed import is reported, in one line.
    dsd_csv_validation stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    int rc = csvKeyImportPathQuiet(path, hex, 0, tmp, &stats);
    if (rc == 0 && parked) {
        rc = key_set_commit_baseline_entries(state, tmp);
    } else if (rc == 0) {
        DSD_MEMCPY(state->rkey_array, tmp->rkey_array, sizeof(state->rkey_array));
        DSD_MEMCPY(state->rkey_array_loaded, tmp->rkey_array_loaded, sizeof(state->rkey_array_loaded));
        // Arm the keyring, as -k does: every consumer gates on keyloader.
        state->keyloader = 1;
    }
    key_set_free_throwaway(tmp);
    if (rc == 0) {
        key_set_log_summary(hex ? "hex" : "dec", path, &stats);
    }
    return rc;
}

void
dsd_scan_keys_suspend(dsd_state* state) {
    if (state == NULL || state->scan_keys_active_set == 0) {
        return;
    }
    dsd_key_set_install(state, &state->scan_keys_baseline);
}

void
dsd_scan_keys_resume(dsd_state* state) {
    if (state == NULL || state->scan_keys_active_set == 0) {
        return;
    }
    /* A failed re-capture keeps the previous baseline rather than an empty one. */
    dsd_key_set fresh;
    DSD_MEMSET(&fresh, 0, sizeof(fresh));
    if (dsd_key_set_capture(&fresh, state) == 0) {
        dsd_key_set_free(&state->scan_keys_baseline);
        state->scan_keys_baseline = fresh;
        DSD_SECURE_ZERO(&fresh, sizeof(fresh));
    }
    dsd_key_set_install(state, &state->scan_keys_active);
}

dsd_key_direct_result
dsd_scan_keys_apply_direct(dsd_state* state, dsd_key_type type, const char* text) {
    if (state == NULL || state->scan_keys_active_set == 0) {
        return dsd_key_apply_direct(state, type, text, DSD_KEY_APPLY_OVERLAY);
    }
    dsd_key_set parsed = {0};
    const dsd_key_direct_result result = key_set_parse_typed_direct(&parsed, type, text);
    if (result == DSD_KEY_DIRECT_OK) {
        /* Edit only globals. Installing the row again would discard scalar/AES
         * activation performed since entry, even if the input was rejected. */
        key_scalars_overlay_direct(&state->scan_keys_baseline.scalars, &parsed.scalars, type);
        state->scan_keys_baseline.keyloader = 0;
        state->scan_keys_baseline.profile_ref[0] = '\0';
    }
    dsd_key_set_free(&parsed);
    return result;
}

int
dsd_scan_row_keys_apply(dsd_state* state, int row) {
    if (state == NULL || row < 0) {
        return 0;
    }
    const dsd_key_set* row_set = dsd_state_trunk_lcn_keys_get(state, (size_t)row);
    if (row_set != NULL && row_set->present != 0) {
        const int changed = dsd_scan_keys_enter(state, row_set);
        if (changed != 0) {
            dsd_enc_lockout_bump_key_epoch(state);
        }
        return changed;
    }
    if (state->scan_keys_active_set != 0) {
        dsd_scan_keys_leave(state);
        dsd_enc_lockout_bump_key_epoch(state);
        return 1;
    }
    return 0;
}

void
dsd_scan_row_keys_warn_if_unused(const dsd_state* state, int scanner_mode) {
    if (scanner_mode == 1 || !dsd_state_trunk_lcn_keys_present(state)) {
        return;
    }
    LOG_WARN("WARNING: Channel map row keys apply only with -Y scanner mode; ignoring per-row keys.\n");
}
