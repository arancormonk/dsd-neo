// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Reed-Solomon (12,9) helper types and APIs (DMR AI).
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_FEC_RS_12_9_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_FEC_RS_12_9_H_H

#include <stddef.h>
#include <stdint.h>

// Reed Solomon (12,9) constants
#define RS_12_9_DATASIZE     9
#define RS_12_9_CHECKSUMSIZE 3

// Reed Solomon (12,9) codeword: 9 data + 3 checksum bytes
typedef struct {
    uint8_t data[RS_12_9_DATASIZE + RS_12_9_CHECKSUMSIZE];
} rs_12_9_codeword_t;

// Maximum degree of various polynomials.
#define RS_12_9_POLY_MAXDEG (RS_12_9_CHECKSUMSIZE * 2)

typedef struct {
    uint8_t data[RS_12_9_POLY_MAXDEG];
} rs_12_9_poly_t;

// Zero input syndrome; the codeword is unchanged.
#define RS_12_9_CORRECT_ERRORS_RESULT_NO_ERRORS_FOUND          0
// Exactly one legal symbol corrected, with a zero residual syndrome.
#define RS_12_9_CORRECT_ERRORS_RESULT_ERRORS_CORRECTED         1
// Nonzero syndrome with no single legal root, or a nonzero residual after correction.
#define RS_12_9_CORRECT_ERRORS_RESULT_ERRORS_CANT_BE_CORRECTED 2
typedef uint8_t rs_12_9_correct_errors_result_t;

#ifdef __cplusplus
extern "C" {
#endif

void rs_12_9_calc_syndrome(const rs_12_9_codeword_t* codeword, rs_12_9_poly_t* syndrome);
uint8_t rs_12_9_check_syndrome(const rs_12_9_poly_t* syndrome);
// Normally called with a nonzero syndrome; a zero input syndrome defensively returns NO_ERRORS_FOUND.
// Corrects at most one symbol; anything else is reported uncorrectable. errors_found reports the root count.
// On failure, codeword may have been modified and must be ignored by the caller.
rs_12_9_correct_errors_result_t rs_12_9_correct_errors(rs_12_9_codeword_t* codeword, const rs_12_9_poly_t* syndrome,
                                                       uint8_t* errors_found);

/*
 * The 3 parity octets of a systematic codeword of the same code shortened to @p len data octets: the remainder of the
 * data polynomial times x^3 divided by the RS(12,9) generator (x + a)(x + a^2)(x + a^3), highest degree first, as the
 * last 3 octets of an RS(12,9) codeword. @p len 9 is RS(12,9) itself; 13 is the RS(16,13) of the DMR RAS keyed check.
 * Returns 1 with @p parity written, or 0 (nothing written) for a NULL pointer or @p len over 252.
 */
int rs_12_9_shortened_parity(const uint8_t* data, size_t len, uint8_t* parity);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_FEC_RS_12_9_H_H */
