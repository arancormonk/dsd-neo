// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What a DMR vendor key option accepts (`-5 -! -@ -9 -A -2 -S`), as pure validators.
 *
 * The validators read a `const char*`, write only their outputs and never the input. Surrounding ASCII white space is
 * accepted and signs are refused. Every width is what this implementation holds. The object depends only on libc and
 * header-only helpers, so the CLI value pass can check a value before anything loads. The checked loaders
 * (`<dsd-neo/crypto/dmr_keystream.h>`) parse through the same functions; a caller wipes the outputs it receives.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CRYPTO_VENDOR_KEY_GRAMMAR_H
#define DSD_NEO_INCLUDE_DSD_NEO_CRYPTO_VENDOR_KEY_GRAMMAR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The vendor key options. */
typedef enum {
    DSD_VENDOR_KEY_TYT_EP = 0, /**< `-5`: exactly 32 hex digits */
    DSD_VENDOR_KEY_TYT_AP,     /**< `-!`: 32 or 64 hex digits */
    DSD_VENDOR_KEY_RETEVIS_AP, /**< `-@`: 32 or 64 hex digits */
    DSD_VENDOR_KEY_KENWOOD,    /**< `-9`: decimal 0..32767 */
    DSD_VENDOR_KEY_ANYTONE_BP, /**< `-A`: hex 0..FFFF */
    DSD_VENDOR_KEY_TYT_BP,     /**< `-2`: hex 0..FFFF */
    DSD_VENDOR_KEY_STATIC,     /**< `-S`: bits:hex[:offset[:step]] */
    DSD_VENDOR_KEY_KIND_COUNT
} dsd_vendor_key_kind;

/** Largest Kenwood scrambler key: the scrambler register holds 15 bits. */
#define DSD_VENDOR_KEY_KENWOOD_MAX 32767U

/**
 * What @p kind accepts, the phrase that follows "must be " in a refusal (e.g. "a hex value from 0 to FFFF"). For
 * `DSD_VENDOR_KEY_STATIC` it is the format, "bits:hex[:offset[:step]]". Never NULL; "a valid key" for an unknown kind.
 */
const char* dsd_vendor_key_grammar_phrase(dsd_vendor_key_kind kind);

/**
 * TYT EP (`-5`): exactly 32 hex digits across white-space-separated runs, an optional `0x` before each run. Digits
 * 1-16 are @p out_words[0], 17-32 @p out_words[1], whatever the run layout.
 * @return 0 and both words, or -1 with @p out_words unchanged or partly written (the caller wipes it either way).
 */
int dsd_vendor_key_parse_tyt_ep(const char* text, uint64_t out_words[2]);

/**
 * Kenwood scrambler (`-9`): decimal digits whose value is 0..32767 (`0` is a valid key, an all-zero keystream).
 * @return 0 and the value in @p out, or -1 with @p out unchanged.
 */
int dsd_vendor_key_parse_kenwood(const char* text, uint16_t* out);

/**
 * Anytone BP (`-A`) and TYT BP (`-2`): an optional `0x`/`0X`, then hex digits (any number of leading zeros) whose
 * value is at most FFFF; parsing stops as soon as the value passes FFFF.
 * @return 0 and the value in @p out, or -1 with @p out unchanged.
 */
int dsd_vendor_key_parse_hex16(const char* text, uint16_t* out);

/** Why a static keystream spec (`-S`) was refused; 0 is accepted. Indices are stable. */
typedef enum {
    DSD_STATIC_KS_OK = 0,
    DSD_STATIC_KS_EMPTY,           /**< "keystream spec is empty" */
    DSD_STATIC_KS_SHAPE,           /**< "expected bits:hex[:offset[:step]]" */
    DSD_STATIC_KS_TOO_MANY_FIELDS, /**< "too many ':' fields (max 4)" */
    DSD_STATIC_KS_LENGTH,          /**< "length must be decimal 1..882 bits" */
    DSD_STATIC_KS_OFFSET,          /**< "offset must be decimal bits" */
    DSD_STATIC_KS_STEP,            /**< "step must be decimal bits" */
    DSD_STATIC_KS_STEP_NO_OFFSET,  /**< "step requires offset" (no longer returned: an empty offset is EMPTY_FIELD) */
    DSD_STATIC_KS_MISSING_HEX,     /**< "missing keystream hex bytes" (no longer returned: see EMPTY_FIELD) */
    DSD_STATIC_KS_BAD_HEX,         /**< "invalid hex bytes for keystream" */
    DSD_STATIC_KS_HEX_SHORT,       /**< "hex bytes shorter than requested bit length" */
    DSD_STATIC_KS_INTERNAL,        /**< "internal parser argument error" */
    DSD_STATIC_KS_EMPTY_FIELD,     /**< "a ':' field is empty" */
    DSD_STATIC_KS_TOO_LONG,        /**< "longer than 511 characters" */
    DSD_STATIC_KS_REASON_COUNT
} dsd_static_ks_reason;

/** The fixed, value-free text of @p reason (see dsd_static_ks_reason); "" for OK, "invalid keystream spec" if unknown. */
const char* dsd_static_ks_reason_text(int reason);

/** Most keystream bits a static spec holds. */
#define DSD_STATIC_KS_MAX_BITS  882U
/** Most hex bytes a static spec's keystream field may give. */
#define DSD_STATIC_KS_MAX_BYTES 112U
/** Longest static spec, in bytes; a longer one is refused (DSD_STATIC_KS_TOO_LONG), never cut. */
#define DSD_STATIC_KS_MAX_TEXT  511U

/** A static keystream spec, parsed; the bits are still packed (the crypto layer unpacks them). */
typedef struct {
    uint8_t bytes[DSD_STATIC_KS_MAX_BYTES]; /**< keystream bytes in order, an odd final digit as a high nibble */
    size_t byte_count;                      /**< bytes given, at least ceil(bit_count / 8) */
    uint32_t bit_count;                     /**< 1..882 */
    int frame_mode;                         /**< 1 when an offset was given */
    uint32_t frame_off;                     /**< offset modulo bit_count (frame mode only) */
    uint32_t frame_step;                    /**< step modulo bit_count, 49 when absent (frame mode only) */
} dsd_static_ks_spec;

/**
 * Static keystream (`-S`): `bits:hex[:offset[:step]]`. The `:` fields keep their places and each is trimmed of
 * surrounding white space; one that is there but empty is refused (`8::AA:3`, `8:AA:`), and a spec longer than
 * DSD_STATIC_KS_MAX_TEXT bytes is refused by its own length before it is copied.
 * @return DSD_STATIC_KS_OK with @p out filled, or a dsd_static_ks_reason (@p out zeroed or partly written).
 */
int dsd_static_ks_spec_parse(const char* text, dsd_static_ks_spec* out);

/**
 * Whether @p text is a valid value for @p kind, writing nothing but @p static_reason (may be NULL), which receives a
 * dsd_static_ks_reason for `DSD_VENDOR_KEY_STATIC` and 0 otherwise. Wipes everything it parsed.
 * @return 0 when valid, -1 when refused.
 */
int dsd_vendor_key_check(dsd_vendor_key_kind kind, const char* text, int* static_reason);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_CRYPTO_VENDOR_KEY_GRAMMAR_H */
