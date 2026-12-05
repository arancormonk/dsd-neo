// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file
 * @brief The 8-bit text coding schemes of TETRA SDS text (ETSI TS 100 392-2 table 29.29), byte to Unicode.
 *
 * Module-private. The tables are printed by tools/gen_sds_charsets.py into tetra_sds_charsets.c.
 */
#ifndef DSD_NEO_SRC_PROTOCOL_TETRA_TETRA_SDS_CHARSETS_H_
#define DSD_NEO_SRC_PROTOCOL_TETRA_TETRA_SDS_CHARSETS_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 1 for the 8-bit text coding schemes this module maps: 1 (ISO/IEC 8859-1), 2 to 25 and 27 (VISCII). */
int tetra_sds_charset_known(unsigned scheme);

/** The Unicode scalar value of @p byte in 8-bit text coding scheme @p scheme; U+FFFD for a byte the alphabet leaves
 * undefined or a scheme tetra_sds_charset_known() rejects. Control characters are returned as they are. */
uint32_t tetra_sds_charset_scalar(unsigned scheme, uint8_t byte);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_PROTOCOL_TETRA_TETRA_SDS_CHARSETS_H_ */
