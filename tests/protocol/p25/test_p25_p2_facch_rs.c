// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * P25p2 FACCH RS(63,35) decode vectors: shortened by 9 (known-zero symbols 0..8) and punctured by 9 (54..62, the
 * only fixed erasures), an RS(45,26,20) code that corrects t=9 symbol errors.
 */

#include <stdio.h>
#include "dsd-neo/core/safe_api.h"

int p25p2_rs_facch(int payload[156], int parity[114], const int* erasures, int n_erasures);

static const int FACCH_FIXED_ERASURES[9] = {54, 55, 56, 57, 58, 59, 60, 61, 62};

static int
expect_eq_bit(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

int
main(void) {
    int payload[156];
    int parity[114];
    DSD_MEMSET(payload, 0, sizeof(payload));
    DSD_MEMSET(parity, 0, sizeof(parity));

    // Vector 1: all-zero codeword (systematic all-zeros is valid)
    int rc = p25p2_rs_facch(payload, parity, FACCH_FIXED_ERASURES, 9);
    if (rc < 0) {
        DSD_FPRINTF(stderr, "FACCH RS decode failed on all-zero codeword (rc=%d)\n", rc);
        return 1;
    }
    // Ensure payload remains all zeros
    for (int i = 0; i < 156; i++) {
        if (expect_eq_bit("zero payload", payload[i], 0)) {
            return 2;
        }
    }

    // Vector 2: single-bit error in one 6-bit symbol (should be correctable)
    DSD_MEMSET(payload, 0, sizeof(payload));
    DSD_MEMSET(parity, 0, sizeof(parity));
    payload[5] ^= 1; // flip one bit in first symbol
    rc = p25p2_rs_facch(payload, parity, FACCH_FIXED_ERASURES, 9);
    if (rc != 1) {
        DSD_FPRINTF(stderr, "FACCH RS failed to correct single-bit error as one symbol (rc=%d)\n", rc);
        return 3;
    }
    for (int i = 0; i < 156; i++) {
        if (expect_eq_bit("single-bit corrected", payload[i], 0)) {
            return 4;
        }
    }

    // Vector 3: exceed t=9 symbol errors (flip 10 distinct symbols) → expect failure
    DSD_MEMSET(payload, 0, sizeof(payload));
    DSD_MEMSET(parity, 0, sizeof(parity));
    for (int s = 0; s < 10; s++) {
        int bit = s * 6; // first bit of each symbol
        payload[bit] ^= 1;
    }
    rc = p25p2_rs_facch(payload, parity, FACCH_FIXED_ERASURES, 9);
    if (rc >= 0) {
        DSD_FPRINTF(stderr, "FACCH RS unexpectedly succeeded with >t symbol errors (rc=%d)\n", rc);
        return 5;
    }

    DSD_FPRINTF(stderr, "P25p2 FACCH RS decode vectors passed\n");
    return 0;
}
