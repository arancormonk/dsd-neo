// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Helpers shared between the RadioReference translation units. Module-private:
 * include as "rr_internal.h" from siblings in this directory.
 */

#ifndef DSD_NEO_SRC_RUNTIME_RADIOREFERENCE_RR_INTERNAL_H
#define DSD_NEO_SRC_RUNTIME_RADIOREFERENCE_RR_INTERNAL_H

#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** calloc() and realloc() of the generators, the import plan and the refresh rule, which a test can have fail. */
void* rr_calloc(size_t count, size_t size);
void* rr_realloc(void* old, size_t size);

#ifdef DSD_NEO_TEST_HOOKS
/** Let @p successful more of these allocations work and every later one fail; -1 lets all work again. */
void rr_test_alloc_fail_after(long successful);
#endif

/** What the two generators below answer. The public ones say -1 for either failure. */
enum {
    RR_GENERATE_OK = 0,         /**< Done; no text means that there is nothing to write. */
    RR_GENERATE_REFUSED = -1,   /**< Invalid arguments, or a row that does not fit its line. */
    RR_GENERATE_NO_MEMORY = -2, /**< An allocation failed. */
};

/** dsd_rr_generate_group_csv_with_policy(), telling too little memory from a refusal. */
int rr_generate_group_text(dsd_rr_protocol protocol, const dsd_rr_talkgroup* talkgroups, size_t count,
                           dsd_rr_encrypted_tg_policy policy, char** out, size_t* out_len,
                           dsd_rr_warning_list* warnings);

/** dsd_rr_generate_chan_csv(), telling too little memory from a refusal. */
int rr_generate_chan_text(dsd_rr_protocol protocol, const dsd_rr_site* sites, size_t site_count, char** out,
                          size_t* out_len, dsd_rr_warning_list* warnings);

/**
 * @brief The ids of a recorded site list, by the rule of dsd_rr_site_ids_complete().
 *
 * @param site_ids Recorded list, or NULL.
 * @param ids      Receives the ids in their order when the list is complete, else NULL; caller frees.
 * @param count    Receives their number, else 0.
 * @return 1 when the list is complete, 0 when it is not, -1 when there was too little memory to tell.
 */
int rr_site_ids_parse(const char* site_ids, int** ids, size_t* count);

/**
 * @brief Name what a selection of sites covers (dsd_rr_import_plan::site_label).
 *
 * Counted rather than named only where naming would mislead: a conventional
 * import of several repeaters is a set, not a place. One repeater IS a place,
 * so it is named like any single site.
 *
 * @param first        The selection's first site.
 * @param count        Number of sites in it; must be >= 1.
 * @param conventional Non-zero for a repeater selection.
 * @param out          Destination buffer; always NUL-terminated on return.
 * @param out_sz       Destination size in bytes, passed explicitly.
 */
void rr_site_label(const dsd_rr_site* first, size_t count, int conventional, char* out, size_t out_sz);

/**
 * @brief Grow a heap array to hold at least `needed` elements, doubling as it goes.
 *
 * New tail elements are zeroed, so a freshly committed entry starts from a known
 * state. On failure the existing allocation is left untouched.
 *
 * @param items     Address of the array pointer.
 * @param cap       Address of the current capacity in elements.
 * @param needed    Required capacity in elements.
 * @param elem_size Size of one element.
 * @return 0 on success, -1 on overflow or allocation failure.
 */
int rr_array_reserve(void** items, size_t* cap, size_t needed, size_t elem_size);

/**
 * @brief Skip leading ASCII whitespace (space, \t, \n, \r, \f, \v).
 *
 * The one whitespace set for RR text nodes, so every parser trims alike.
 *
 * @param p Input pointer; must not be NULL.
 * @return First non-space character.
 */
const char* rr_skip_ws(const char* p);

/**
 * @brief Strict base-10 parse of a whole token.
 *
 * Rejects trailing junk, an empty token and out-of-range values, which the bare
 * strtol pattern would silently accept. Leading and trailing ASCII whitespace is
 * allowed because SOAP text nodes may carry it.
 *
 * @param text Token to parse.
 * @param out  Receives the value.
 * @return 0 on success, -1 on invalid input.
 */
int rr_parse_long_strict(const char* text, long* out);

/**
 * @brief Strict base-10 parse of a whole token into [min_value, max_value].
 *
 * The same whitespace and trailing-junk rules as rr_parse_long_strict(), but
 * always 64-bit: `long` is 32 bits on Windows, so a long parse there fails from
 * 2^31 while on LP64 the caller's cast silently wraps a value past its type.
 * Bounding here is what lets a caller narrow without either failure.
 *
 * @param text      Token to parse.
 * @param min_value Smallest accepted value.
 * @param max_value Largest accepted value.
 * @param out       Receives the value; untouched on failure.
 * @return 0 on success, -1 on invalid or out-of-range input.
 */
int rr_parse_ll_range_strict(const char* text, long long min_value, long long max_value, long long* out);

/**
 * @brief Copy a NUL-terminated string into a fixed-size field, truncating safely.
 *
 * Takes the destination size explicitly: sizeof() on a pointer parameter is both
 * wrong and a semgrep violation.
 *
 * @param dst    Destination buffer.
 * @param dst_sz Destination size in bytes.
 * @param src    Source string, or NULL to write an empty string.
 */
void rr_copy_field(char* dst, size_t dst_sz, const char* src);

/**
 * @brief Whether a RadioReference subscription expiry date has passed.
 *
 * The date arrives as MM-DD-YYYY. An UNPARSEABLE value is treated as valid, not
 * expired: RR answers "Never - Feed Provider" and "Never - Admin" for those
 * accounts, and locking them out would be worse than trusting them. Two days of
 * slack absorbs time-zone skew between client and server.
 *
 * Exposed here rather than kept static so it can be tested against a fixed clock.
 *
 * @param sub_expire        The subExpireDate string, or NULL.
 * @param now_epoch_seconds Current time as seconds since the Unix epoch.
 * @return 1 when definitely expired, 0 when valid or undeterminable.
 */
int rr_subscription_expired(const char* sub_expire, long long now_epoch_seconds);

/**
 * @brief Strip control bytes, replace commas and collapse whitespace runs.
 *
 * Commas become slashes because the group parser has no quoting at all; both
 * ends end up trimmed because a leading space would survive into the UI - the
 * importer trims the mode column but hands the name column through verbatim.
 * A filename stem built on this must UNDO the comma rewrite: see
 * dsd_rr_sanitize_file_stem() in rr_import.c.
 *
 * @param in     Source label.
 * @param out    Destination buffer.
 * @param out_sz Destination size in bytes, passed explicitly.
 * @return Length written, excluding the terminator.
 */
size_t rr_collapse_label(const char* in, char* out, size_t out_sz);

/**
 * @brief rr_collapse_label() for text that is NOT going into a CSV column.
 *
 * Same control-byte strip and whitespace collapse, but a comma stays a comma:
 * the rewrite exists only because the importer's name column cannot quote one,
 * and a label bound for a filename or the screen would be disfigured by it.
 *
 * @param in     Source label.
 * @param out    Destination buffer.
 * @param out_sz Destination size in bytes, passed explicitly.
 * @return Length written, excluding the terminator.
 */
size_t rr_collapse_display_label(const char* in, char* out, size_t out_sz);

/**
 * @brief Longest prefix of `text` that fits in `limit` bytes and ends on a
 *        UTF-8 codepoint boundary.
 *
 * A byte-oriented cut would leave a lone lead byte in the file. An invalid lead
 * byte is treated as one byte, so malformed input still makes progress.
 *
 * @param text  Text to measure.
 * @param len   Text length.
 * @param limit Byte ceiling.
 * @return Prefix length in bytes.
 */
size_t rr_utf8_prefix(const char* text, size_t len, size_t limit);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_RUNTIME_RADIOREFERENCE_RR_INTERNAL_H */
