// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The one grammar of a key profile reference (`--key-profile-ref`, a scan row's option, the API's `profile`, a
 * live decryption request and the Qt app's stored profiles), issue #1037.
 *
 * A reference is the opaque name the decoder shows beside a call's key source. It is 1 to 63 ASCII letters, digits,
 * '_' or '-', and does not start with '-', so it can never read as an option. Every boundary that takes one checks it
 * with dsd_key_profile_ref_valid(); a live request and the API also take an empty one, which means none.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_KEY_PROFILE_REF_H_
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_KEY_PROFILE_REF_H_

#ifdef __cplusplus
extern "C" {
#endif

/** The longest reference, in bytes; the fields that hold one are this plus its NUL. */
#define DSD_KEY_PROFILE_REF_MAX    63

/** What a reference takes, as every refusal says it ("<where> must be " DSD_KEY_PROFILE_REF_PHRASE). Never the value. */
#define DSD_KEY_PROFILE_REF_PHRASE "1 to 63 letters, digits, '_' or '-', not starting with '-'"

/**
 * @brief Nonzero when @p text is a reference: 1 to DSD_KEY_PROFILE_REF_MAX bytes of [A-Za-z0-9_-], the first not '-'.
 * Reads at most DSD_KEY_PROFILE_REF_MAX + 1 bytes of @p text. 0 for NULL and for "".
 */
int dsd_key_profile_ref_valid(const char* text);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_KEY_PROFILE_REF_H_ */
