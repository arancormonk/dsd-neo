// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "mbe_release.h"

#include <stddef.h>

/* One decimal number of at most six digits at *text, which it steps past: -1 when no digit starts it or it runs
   longer. */
static long
release_number(const char** text) {
    const char* p = *text;
    long value = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        if (++digits > 6) {
            return -1;
        }
        value = (value * 10) + (long)(*p - '0');
        p++;
    }
    *text = p;
    return digits > 0 ? value : -1;
}

/* The leading major.minor[.patch] of @p text into @p out: 1, or 0 when it does not start with major.minor. */
static int
release_parse(const char* text, long out[3]) {
    if (text == NULL) {
        return 0;
    }
    out[2] = 0;
    for (int i = 0; i < 3; i++) {
        const long value = release_number(&text);
        if (value < 0) {
            /* "2.6." names no patch: read as 2.6. */
            return i == 2;
        }
        out[i] = value;
        if (*text != '.') {
            return i >= 1;
        }
        text++;
    }
    return 1;
}

int
dsd_mbe_release_older(const char* loaded, const char* minimum) {
    long have[3];
    long want[3];
    if (!release_parse(loaded, have) || !release_parse(minimum, want)) {
        return 0;
    }
    for (int i = 0; i < 3; i++) {
        if (have[i] != want[i]) {
            return have[i] < want[i];
        }
    }
    return 0;
}
