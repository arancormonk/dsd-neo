// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The key profile reference grammar (issue #1037). See key_profile_ref.h for the contract. */

#include <dsd-neo/runtime/key_profile_ref.h>

#include <stddef.h>

static int
key_profile_ref_char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

int
dsd_key_profile_ref_valid(const char* text) {
    if (text == NULL || text[0] == '\0' || text[0] == '-') {
        return 0;
    }
    for (size_t i = 0; i <= (size_t)DSD_KEY_PROFILE_REF_MAX; i++) {
        const unsigned char c = (unsigned char)text[i];
        if (c == '\0') {
            return 1;
        }
        if (i == (size_t)DSD_KEY_PROFILE_REF_MAX || !key_profile_ref_char(c)) {
            return 0;
        }
    }
    return 0;
}
