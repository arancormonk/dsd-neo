// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */
/* A BPTC(196,96) burst left off the code with its payload intact, for tests of what a decoder does with a burst whose
   FEC failed although the payload's own check would pass. */
#ifndef DSD_NEO_TEST_DMR_BPTC_OFF_CODE_H
#define DSD_NEO_TEST_DMR_BPTC_OFF_CODE_H

#include <dsd-neo/fec/bptc.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Flips deinterleaved bits 147, 150, 192 and 195 (matrix bit = 1 + 15 * row + column: two in column-parity row 9, two
   in row 12) of the interleaved burst @p info, which encodes @p payload and @p reserved. The decoder's result depends on
   the error pattern alone: it ends off the code with the payload and R it was sent. Returns 1 when the extractor says
   exactly that for this burst, 0 otherwise. */
static inline int
dmr_test_bptc_make_off_code(uint8_t info[196], const uint8_t payload[96], const uint8_t reserved[3]) {
    static const size_t flips[4] = {147, 150, 192, 195};
    for (size_t f = 0; f < 4U; f++) {
        for (size_t i = 0; i < 196U; i++) {
            if (BPTCDeInterleavingIndex[i] == flips[f]) {
                info[i] ^= 1U;
                break;
            }
        }
    }
    uint8_t deinterleaved[196];
    uint8_t extracted[96];
    uint8_t r[3];
    BPTCDeInterleaveDMRData(info, deinterleaved);
    return BPTC_196x96_Extract_Data(deinterleaved, extracted, r) != 0 && memcmp(extracted, payload, 96) == 0
           && memcmp(r, reserved, 3) == 0;
}

#endif
