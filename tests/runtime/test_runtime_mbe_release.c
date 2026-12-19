// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The start's check of the mbelib-neo release that was loaded against the one the build needs
   (src/runtime/bootstrap/mbe_release.h). */

#include <dsd-neo/core/safe_api.h>
#include <stddef.h>
#include <stdio.h>
#include "mbe_release.h"

int
main(void) {
    static const struct {
        const char* loaded;
        const char* minimum;
        int older;
    } cases[] = {
        {"2.6.15", "2.6.16", 1},
        {"2.6.16", "2.6.16", 0},
        {"2.6.17", "2.6.16", 0},
        {"2.7.0", "2.6.16", 0},
        {"3.0.0", "2.6.16", 0},
        {"2.5.99", "2.6.16", 1},
        {"1.9.20", "2.6.16", 1},
        /* Compared as numbers, not as text. */
        {"2.6.9", "2.6.16", 1},
        {"2.10.0", "2.6.16", 0},
        /* A missing patch is 0, and what follows the numbers is ignored. */
        {"2.6", "2.6.16", 1},
        {"2.7", "2.6.16", 0},
        {"2.6.", "2.6.16", 1},
        {"2.6.15-3-gabc1234", "2.6.16", 1},
        {"2.6.16-dirty", "2.6.16", 0},
        {"2.6.16.1", "2.6.16", 0},
        {"2.6.16", "2.6", 0},
        /* A version that cannot be read is not called old. */
        {NULL, "2.6.16", 0},
        {"2.6.15", NULL, 0},
        {"", "2.6.16", 0},
        {"unknown", "2.6.16", 0},
        {"0.0.0-dev", "2.6.16", 1},
        {"2", "2.6.16", 0},
        {"v2.6.15", "2.6.16", 0},
        {"2.6.15", "", 0},
        {"1234567.0.0", "2.6.16", 0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const int got = dsd_mbe_release_older(cases[i].loaded, cases[i].minimum);
        if (got != cases[i].older) {
            DSD_FPRINTF(stderr, "loaded %s minimum %s: got %d want %d\n", cases[i].loaded ? cases[i].loaded : "(null)",
                        cases[i].minimum ? cases[i].minimum : "(null)", got, cases[i].older);
            rc = 1;
        }
    }
    return rc;
}
