// SPDX-License-Identifier: ISC
/**
 * @file
 * @brief Private YSF decode helpers shared by the protocol implementation and focused tests.
 */

#ifndef DSD_NEO_SRC_PROTOCOL_YSF_YSF_INTERNAL_H_
#define DSD_NEO_SRC_PROTOCOL_YSF_YSF_INTERNAL_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A 20-byte DCH: @p field names what it carries (0 CSD1, 1 CSD2, 2 text sorted by @p fn of @p ft, anything else
   nothing), as the frame's type and number say; the FICH block number plays no part. */
void ysf_dch_decode(dsd_state* state, uint8_t field, uint8_t bt, uint8_t fn, uint8_t ft, uint8_t cm,
                    const uint8_t input[160]);
void ysf_dch_decode2(dsd_state* state, uint8_t bn, uint8_t bt, uint8_t fn, uint8_t ft, uint8_t cm,
                     const uint8_t input[80]);
uint16_t ysf_crc16(const uint8_t* bits, int len);
int ysf_conv_fich(const uint8_t input[100], uint8_t dest[32], uint32_t* v_error_out);
/* De-interleaves, Viterbi-decodes and CRC-checks a 180-dibit DCH, then decodes it as @p field (ysf_dch_decode()). */
int ysf_conv_dch(const dsd_opts* opts, dsd_state* state, uint8_t field, uint8_t bt, uint8_t fn, uint8_t ft, uint8_t cm,
                 uint8_t input[180]);
int ysf_conv_dch2(const dsd_opts* opts, dsd_state* state, uint8_t bn, uint8_t bt, uint8_t fn, uint8_t ft, uint8_t cm,
                  uint8_t input[100]);
/* A V/D type 2 voice block's 49 vocoder bits, from its 104 bits as sent before whitening (Yaesu "Amateur Radio Digital
   Standards" rev 1.02, 4.5 (3)): 27 bits sent three times each, settled by a vote, then 22 sent once. Returns the
   errors the votes corrected, the triplets whose copies disagree, 0 to 27. The 22 single bits cannot be checked, and the
   104th bit, an added 0, carries nothing: neither is counted (issue #1122). */
int ysf_build_type2_ambe(const uint8_t vech_bits[104], uint8_t temp[512], char ambe_d[49]);
/* One payload dibit read soft, @p conf[0] its high bit's confidence and @p conf[1] its low bit's. When the stream the
   frame was read on has gone (@p stream_left, issue #1056) nothing is read: the dibit stands in as 0 with both
   confidences 0, an erasure. */
int ysf_read_payload_dibit_soft(dsd_opts* opts, dsd_state* state, bool stream_left, uint8_t conf[2]);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_PROTOCOL_YSF_YSF_INTERNAL_H_ */
