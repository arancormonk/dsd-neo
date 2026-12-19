// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_CORE_MBE_RESULT_CONTEXT_H_
#define DSD_NEO_SRC_CORE_MBE_RESULT_CONTEXT_H_

#include <mbelib-neo/mbelib.h>
#include <stddef.h>

static inline int
dsd_mbe_bits_changed(const char* before, const char* after, size_t len) {
    if (!before || !after) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        if (before[i] != after[i]) {
            return 1;
        }
    }
    return 0;
}

/* AMBE 2450 keeps its decode context through a keystream or scrambler: mbelib-neo reads the C0 count for the repeat
   rule (C0 errors of 4, uncorrectable) and, from 2.6.16, the soft decoder's verdict on the frame
   (MBE_PROCESS_FLAG_SOFT_REJECTED). Both judge the received code words, and a transform of the corrected parameter
   bits changes none of them. Without the C0 count mbelib falls back to repeating frames with more than 3 errors in
   all, parity bits included, which repeats and mutes encrypted voice that clear voice plays; without the verdict a
   frame it did not trust would play as decoded. */

static inline int
dsd_mbe_strip_imbe_context_if_changed(const char before[88], const char after[88], mbe_process_result* result) {
    if (!result || !dsd_mbe_bits_changed(before, after, 88U)) {
        return 0;
    }

    result->flags &= ~(MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_C4_VALID);
    result->c0_errors = 0;
    result->c4_errors = 0;
    result->protected_errors = result->total_errors;
    return 1;
}

/* The result a frame's record is written from (dsd_mbe_out_write_result()): @p result as the synthesis that returned
   @p ret left it, or, of a synthesis that failed and so judged nothing, one with no errors and no context, as the
   counts in state are cleared then. */
static inline mbe_process_result
dsd_mbe_record_result(int ret, const mbe_process_result* result) {
    mbe_process_result kept;
    mbe_initProcessResult(&kept);
    if (ret >= 0 && result != NULL) {
        kept = *result;
    }
    return kept;
}

#endif /* DSD_NEO_SRC_CORE_MBE_RESULT_CONTEXT_H_ */
