// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The DMR vendor key grammar (issue #1037). Depends only on libc and header-only helpers: no other dsd-neo object, so
 * the CLI value pass links it without the rest of the crypto layer.
 */

#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/crypto/vendor_ap_key_parse.h>
#include <dsd-neo/crypto/vendor_key_grammar.h>
#include <dsd-neo/platform/posix_compat.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

const char*
dsd_vendor_key_grammar_phrase(dsd_vendor_key_kind kind) {
    switch (kind) {
        case DSD_VENDOR_KEY_TYT_EP: return "32 hex digits (spaces and 0x allowed)";
        case DSD_VENDOR_KEY_TYT_AP:
        case DSD_VENDOR_KEY_RETEVIS_AP: return "32 or 64 hex digits";
        case DSD_VENDOR_KEY_KENWOOD: return "a whole number from 0 to 32767";
        case DSD_VENDOR_KEY_ANYTONE_BP:
        case DSD_VENDOR_KEY_TYT_BP: return "a hex value from 0 to FFFF";
        case DSD_VENDOR_KEY_STATIC: return "bits:hex[:offset[:step]]";
        case DSD_VENDOR_KEY_KIND_COUNT:
        default: return "a valid key";
    }
}

static const char*
grammar_skip_ws(const char* p) {
    while (*p != '\0' && dsd_ascii_isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

static int
grammar_tail_is_ws(const char* p) {
    return *grammar_skip_ws(p) == '\0';
}

int
dsd_vendor_key_parse_tyt_ep(const char* text, uint64_t out_words[2]) {
    if (text == NULL || out_words == NULL) {
        return -1;
    }
    dsd_vendor_ap_key parsed;
    int rc = -1;
    if (dsd_vendor_ap_key_parse(text, &parsed) == DSD_VENDOR_AP_KEY_OK && parsed.nhex == 32U) {
        out_words[0] = parsed.words[0];
        out_words[1] = parsed.words[1];
        rc = 0;
    }
    DSD_SECURE_ZERO(&parsed, sizeof parsed);
    return rc;
}

int
dsd_vendor_key_parse_kenwood(const char* text, uint16_t* out) {
    if (text == NULL || out == NULL) {
        return -1;
    }
    const char* p = grammar_skip_ws(text);
    uint32_t value = 0U;
    int digits = 0;
    int rc = 0;
    while (*p >= '0' && *p <= '9') {
        value = (value * 10U) + (uint32_t)(*p - '0');
        if (value > DSD_VENDOR_KEY_KENWOOD_MAX) {
            rc = -1;
            break;
        }
        digits++;
        p++;
    }
    if (rc == 0 && (digits == 0 || !grammar_tail_is_ws(p))) {
        rc = -1;
    }
    if (rc == 0) {
        *out = (uint16_t)value;
    }
    DSD_SECURE_ZERO(&value, sizeof value);
    return rc;
}

int
dsd_vendor_key_parse_hex16(const char* text, uint16_t* out) {
    if (text == NULL || out == NULL) {
        return -1;
    }
    const char* p = grammar_skip_ws(text);
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }
    uint32_t value = 0U;
    int nibble = 0;
    int digits = 0;
    int rc = 0;
    while (*p != '\0' && !dsd_ascii_isspace((unsigned char)*p)) {
        nibble = dsd_hex_nibble_value((int)(unsigned char)*p);
        if (nibble < 0) {
            rc = -1;
            break;
        }
        value = (value << 4U) | (uint32_t)nibble;
        if (value > 0xFFFFU) {
            rc = -1;
            break;
        }
        digits++;
        p++;
    }
    if (rc == 0 && (digits == 0 || !grammar_tail_is_ws(p))) {
        rc = -1;
    }
    if (rc == 0) {
        *out = (uint16_t)value;
    }
    DSD_SECURE_ZERO(&value, sizeof value);
    DSD_SECURE_ZERO(&nibble, sizeof nibble);
    return rc;
}

/* ---- Static keystream spec (-S) ---- */

const char*
dsd_static_ks_reason_text(int reason) {
    switch (reason) {
        case DSD_STATIC_KS_OK: return "";
        case DSD_STATIC_KS_EMPTY: return "keystream spec is empty";
        case DSD_STATIC_KS_SHAPE: return "expected bits:hex[:offset[:step]]";
        case DSD_STATIC_KS_TOO_MANY_FIELDS: return "too many ':' fields (max 4)";
        case DSD_STATIC_KS_LENGTH: return "length must be decimal 1..882 bits";
        case DSD_STATIC_KS_OFFSET: return "offset must be decimal bits";
        case DSD_STATIC_KS_STEP: return "step must be decimal bits";
        case DSD_STATIC_KS_STEP_NO_OFFSET: return "step requires offset";
        case DSD_STATIC_KS_MISSING_HEX: return "missing keystream hex bytes";
        case DSD_STATIC_KS_BAD_HEX: return "invalid hex bytes for keystream";
        case DSD_STATIC_KS_HEX_SHORT: return "hex bytes shorter than requested bit length";
        case DSD_STATIC_KS_INTERNAL: return "internal parser argument error";
        case DSD_STATIC_KS_EMPTY_FIELD: return "a ':' field is empty";
        case DSD_STATIC_KS_TOO_LONG: return "longer than 511 characters";
        default: return "invalid keystream spec";
    }
}

typedef struct {
    char* len;
    char* hex;
    char* off;
    char* step;
} static_ks_tokens;

static int
static_ks_decimal_u32(const char* token, uint32_t* out) {
    if (token == NULL || token[0] == '\0') {
        return 0;
    }
    uint64_t value = 0;
    int ok = 1;
    for (const unsigned char* p = (const unsigned char*)token; *p != '\0' && ok; p++) {
        if (*p < '0' || *p > '9') {
            ok = 0;
        } else {
            value = (value * 10ULL) + (uint64_t)(*p - '0');
            ok = value <= UINT32_MAX;
        }
    }
    if (ok) {
        *out = (uint32_t)value;
    }
    DSD_SECURE_ZERO(&value, sizeof value);
    return ok;
}

/* Trims in place; only ever called on the parser's private copy. */
static char*
static_ks_trim(char* s) {
    while (*s != '\0' && dsd_ascii_isspace((unsigned char)*s)) {
        s++;
    }
    size_t n = strlen(s);
    while (n > 0 && dsd_ascii_isspace((unsigned char)s[n - 1])) {
        s[--n] = '\0';
    }
    return s;
}

/* Hex digits with white space anywhere between them; an odd final digit is a high nibble. */
static int
static_ks_hex_bytes(const char* input, uint8_t* out, size_t out_cap, size_t* out_len) {
    *out_len = 0;
    int have_hi = 0;
    int hi = 0;
    int nib = 0;
    int ok = 1;
    for (const unsigned char* p = (const unsigned char*)input; *p != '\0' && ok; p++) {
        if (dsd_ascii_isspace(*p)) {
            continue;
        }
        nib = dsd_hex_nibble_value((int)*p);
        if (nib < 0 || (have_hi && *out_len >= out_cap)) {
            ok = 0;
        } else if (!have_hi) {
            hi = nib;
            have_hi = 1;
        } else {
            out[(*out_len)++] = (uint8_t)((hi << 4) | nib);
            have_hi = 0;
            hi = 0;
        }
    }
    if (ok && have_hi) {
        if (*out_len >= out_cap) {
            ok = 0;
        } else {
            out[(*out_len)++] = (uint8_t)(hi << 4);
        }
    }
    DSD_SECURE_ZERO(&hi, sizeof hi);
    DSD_SECURE_ZERO(&nib, sizeof nib);
    return ok && *out_len > 0U;
}

/* Splits at every ':' where it stands (an empty field stays a field, none is skipped), then trims each field. Two to
   four fields, each holding something. */
static int
static_ks_tokenize(char* spec, static_ks_tokens* tokens) {
    char* fields[4] = {spec, NULL, NULL, NULL};
    size_t count = 1;
    for (char* p = spec; *p != '\0'; p++) {
        if (*p != ':') {
            continue;
        }
        if (count == sizeof fields / sizeof fields[0]) {
            return DSD_STATIC_KS_TOO_MANY_FIELDS;
        }
        *p = '\0';
        fields[count++] = p + 1;
    }
    if (count < 2U) {
        return DSD_STATIC_KS_SHAPE;
    }
    for (size_t i = 0; i < count; i++) {
        fields[i] = static_ks_trim(fields[i]);
        if (fields[i][0] == '\0') {
            return DSD_STATIC_KS_EMPTY_FIELD;
        }
    }
    tokens->len = fields[0];
    tokens->hex = fields[1];
    tokens->off = fields[2];
    tokens->step = fields[3];
    return DSD_STATIC_KS_OK;
}

/* The optional window: an offset, then a step (49 when absent), each taken modulo the length. A step always comes
   with an offset, since it is the fourth field. */
static int
static_ks_window(const static_ks_tokens* tokens, dsd_static_ks_spec* out) {
    if (tokens->off == NULL) {
        return DSD_STATIC_KS_OK;
    }
    out->frame_mode = 1;
    if (static_ks_decimal_u32(tokens->off, &out->frame_off) != 1) {
        return DSD_STATIC_KS_OFFSET;
    }
    out->frame_step = 49U;
    if (tokens->step != NULL && static_ks_decimal_u32(tokens->step, &out->frame_step) != 1) {
        return DSD_STATIC_KS_STEP;
    }
    out->frame_off %= out->bit_count;
    out->frame_step %= out->bit_count;
    return DSD_STATIC_KS_OK;
}

static int
static_ks_bytes(const char* hex_tok, dsd_static_ks_spec* out) {
    if (static_ks_hex_bytes(hex_tok, out->bytes, sizeof out->bytes, &out->byte_count) != 1) {
        return DSD_STATIC_KS_BAD_HEX;
    }
    const size_t need = ((size_t)out->bit_count + 7U) / 8U;
    if (need > out->byte_count) {
        return DSD_STATIC_KS_HEX_SHORT;
    }
    return DSD_STATIC_KS_OK;
}

static int
static_ks_parse_copy(char* spec, dsd_static_ks_spec* out) {
    static_ks_tokens tokens;
    int reason = static_ks_tokenize(spec, &tokens);
    if (reason != DSD_STATIC_KS_OK) {
        return reason;
    }
    if (static_ks_decimal_u32(tokens.len, &out->bit_count) != 1 || out->bit_count == 0U
        || out->bit_count > DSD_STATIC_KS_MAX_BITS) {
        return DSD_STATIC_KS_LENGTH;
    }
    reason = static_ks_window(&tokens, out);
    if (reason != DSD_STATIC_KS_OK) {
        return reason;
    }
    return static_ks_bytes(tokens.hex, out);
}

int
dsd_static_ks_spec_parse(const char* text, dsd_static_ks_spec* out) {
    if (out == NULL) {
        return DSD_STATIC_KS_INTERNAL;
    }
    DSD_MEMSET(out, 0, sizeof *out);
    if (text == NULL || text[0] == '\0') {
        return DSD_STATIC_KS_EMPTY;
    }
    /* Measured on the caller's text, never on a copy: a longer spec is refused, not read as its first 511 bytes. */
    size_t length = 0;
    while (length <= DSD_STATIC_KS_MAX_TEXT && text[length] != '\0') {
        length++;
    }
    if (length > DSD_STATIC_KS_MAX_TEXT) {
        return DSD_STATIC_KS_TOO_LONG;
    }
    char spec[DSD_STATIC_KS_MAX_TEXT + 1U];
    DSD_MEMCPY(spec, text, length);
    spec[length] = '\0';
    const int reason = static_ks_parse_copy(spec, out);
    DSD_SECURE_ZERO(spec, sizeof spec);
    return reason;
}

int
dsd_vendor_key_check(dsd_vendor_key_kind kind, const char* text, int* static_reason) {
    if (static_reason != NULL) {
        *static_reason = DSD_STATIC_KS_OK;
    }
    int rc = -1;
    switch (kind) {
        case DSD_VENDOR_KEY_TYT_EP: {
            uint64_t words[2] = {0U, 0U};
            rc = dsd_vendor_key_parse_tyt_ep(text, words);
            DSD_SECURE_ZERO(words, sizeof words);
            break;
        }
        case DSD_VENDOR_KEY_TYT_AP:
        case DSD_VENDOR_KEY_RETEVIS_AP: {
            dsd_vendor_ap_key parsed;
            rc = dsd_vendor_ap_key_parse(text, &parsed) == DSD_VENDOR_AP_KEY_OK ? 0 : -1;
            DSD_SECURE_ZERO(&parsed, sizeof parsed);
            break;
        }
        case DSD_VENDOR_KEY_KENWOOD:
        case DSD_VENDOR_KEY_ANYTONE_BP:
        case DSD_VENDOR_KEY_TYT_BP: {
            uint16_t value = 0U;
            rc = kind == DSD_VENDOR_KEY_KENWOOD ? dsd_vendor_key_parse_kenwood(text, &value)
                                                : dsd_vendor_key_parse_hex16(text, &value);
            DSD_SECURE_ZERO(&value, sizeof value);
            break;
        }
        case DSD_VENDOR_KEY_STATIC: {
            dsd_static_ks_spec spec;
            const int reason = dsd_static_ks_spec_parse(text, &spec);
            DSD_SECURE_ZERO(&spec, sizeof spec);
            if (static_reason != NULL) {
                *static_reason = reason;
            }
            rc = reason == DSD_STATIC_KS_OK ? 0 : -1;
            break;
        }
        case DSD_VENDOR_KEY_KIND_COUNT:
        default: break;
    }
    return rc;
}
