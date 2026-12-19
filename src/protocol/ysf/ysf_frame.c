// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "ysf_frame.h"
#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/fec/viterbi.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

enum {
    DSD_YSF_MAX_DECODE_DIBITS = 244,
    DSD_YSF_MAX_DECODE_BYTES = 64,
    DSD_YSF_BITS_PER_DIBIT = 2,
    DSD_YSF_BITS_PER_BYTE = 8,
    DSD_YSF_PN95_TABLE_BITS = 512,
    DSD_YSF_PN95_SEED = 0x1C9,
    DSD_YSF_VD2_INTERLEAVE_COLUMNS = 26,
    DSD_YSF_VD2_INTERLEAVE_DEPTH = 4,
};

static const uint8_t DSD_YSF_PUNCTURE_NONE[4] = {1U, 1U, 1U, 1U};
static const uint8_t DSD_YSF_FR_INTERLEAVE[144] = {
    0, 7,  12, 19, 24, 31, 36, 43, 48, 55, 60, 67, 72, 79, 84, 91, 96,  103, 108, 115, 120, 127, 132, 139,
    1, 6,  13, 18, 25, 30, 37, 42, 49, 54, 61, 66, 73, 78, 85, 90, 97,  102, 109, 114, 121, 126, 133, 138,
    2, 9,  14, 21, 26, 33, 38, 45, 50, 57, 62, 69, 74, 81, 86, 93, 98,  105, 110, 117, 122, 129, 134, 141,
    3, 8,  15, 20, 27, 32, 39, 44, 51, 56, 63, 68, 75, 80, 87, 92, 99,  104, 111, 116, 123, 128, 135, 140,
    4, 11, 16, 23, 28, 35, 40, 47, 52, 59, 64, 71, 76, 83, 88, 95, 100, 107, 112, 119, 124, 131, 136, 143,
    5, 10, 17, 22, 29, 34, 41, 46, 53, 58, 65, 70, 77, 82, 89, 94, 101, 106, 113, 118, 125, 130, 137, 142,
};

static uint8_t
ysf_pn95_next(uint16_t* lfsr) {
    uint8_t bit = (uint8_t)(*lfsr & 1U);
    uint16_t feedback = (uint16_t)(((*lfsr >> 4U) ^ *lfsr) & 1U);
    *lfsr = (uint16_t)((*lfsr >> 1U) | (feedback << 8U));
    return bit;
}

uint8_t
dsd_ysf_vd2_interleave_index(size_t serial_bit_index) {
    return (uint8_t)(((serial_bit_index % DSD_YSF_VD2_INTERLEAVE_DEPTH) * DSD_YSF_VD2_INTERLEAVE_COLUMNS)
                     + (serial_bit_index / DSD_YSF_VD2_INTERLEAVE_DEPTH));
}

uint8_t
dsd_ysf_pn95_bit(size_t bit_index) {
    uint16_t lfsr = DSD_YSF_PN95_SEED;
    bit_index %= DSD_YSF_PN95_TABLE_BITS;

    for (size_t i = 0; i < bit_index; i++) {
        (void)ysf_pn95_next(&lfsr);
    }

    return ysf_pn95_next(&lfsr);
}

void
dsd_ysf_dewhiten_bits(uint8_t* bits, size_t bit_count) {
    if (bits == NULL) {
        return;
    }

    size_t offset = 0U;
    while (offset < bit_count) {
        uint16_t lfsr = DSD_YSF_PN95_SEED;
        for (size_t i = 0U; i < DSD_YSF_PN95_TABLE_BITS && offset < bit_count; i++, offset++) {
            bits[offset] = (uint8_t)(bits[offset] ^ ysf_pn95_next(&lfsr));
        }
    }
}

static void
ysf_dibit_to_soft_costs(uint8_t dibit, uint16_t* s0, uint16_t* s1) {
    *s0 = (dibit & 0x2U) ? UINT16_MAX : 0U;
    *s1 = (dibit & 0x1U) ? UINT16_MAX : 0U;
}

uint32_t
dsd_ysf_soft_viterbi_decode(const uint8_t* dibits, size_t dibit_count, size_t decoded_bytes, size_t offset_bits,
                            size_t output_bits, uint8_t* out_bits, uint8_t* out_bytes) {
    uint16_t soft_bits[DSD_YSF_MAX_DECODE_DIBITS * DSD_YSF_BITS_PER_DIBIT];
    uint8_t decoded[DSD_YSF_MAX_DECODE_BYTES];
    uint8_t temp_bits[DSD_YSF_MAX_DECODE_BYTES * DSD_YSF_BITS_PER_BYTE];
    size_t output_bytes;
    size_t input_bits;

    if (dibits == NULL || out_bits == NULL || out_bytes == NULL || dibit_count > DSD_YSF_MAX_DECODE_DIBITS
        || decoded_bytes == 0U || decoded_bytes >= DSD_YSF_MAX_DECODE_BYTES || output_bits == 0U
        || (output_bits % DSD_YSF_BITS_PER_BYTE) != 0U) {
        return UINT32_MAX;
    }

    if (offset_bits > ((decoded_bytes + 1U) * DSD_YSF_BITS_PER_BYTE)
        || output_bits > ((decoded_bytes + 1U) * DSD_YSF_BITS_PER_BYTE) - offset_bits) {
        return UINT32_MAX;
    }
    output_bytes = output_bits / DSD_YSF_BITS_PER_BYTE;

    DSD_MEMSET(soft_bits, 0, sizeof(soft_bits));
    DSD_MEMSET(decoded, 0, sizeof(decoded));
    DSD_MEMSET(temp_bits, 0, sizeof(temp_bits));
    DSD_MEMSET(out_bits, 0, output_bits);
    DSD_MEMSET(out_bytes, 0, output_bytes);

    for (size_t i = 0; i < dibit_count; i++) {
        ysf_dibit_to_soft_costs(dibits[i], &soft_bits[i * 2U], &soft_bits[(i * 2U) + 1U]);
    }

    input_bits = dibit_count * DSD_YSF_BITS_PER_DIBIT;
    uint32_t error =
        viterbi_decode_punctured(decoded, soft_bits, DSD_YSF_PUNCTURE_NONE, (uint16_t)input_bits,
                                 (uint16_t)(sizeof(DSD_YSF_PUNCTURE_NONE) / sizeof(DSD_YSF_PUNCTURE_NONE[0])));

    DSD_UNPACK_ARRAY_TO_BITS(decoded, temp_bits, (int)(decoded_bytes + 1U));
    DSD_MEMCPY(out_bits, temp_bits + offset_bits, output_bits);
    // out_bits spans output_bits elements and out_bytes output_bytes octets by contract.
    dsd_pack_bits_to_bytes(out_bits, output_bits, out_bytes, output_bytes, output_bytes);
    return error;
}

bool
dsd_ysf_event_text_should_print(const dsd_state* state) {
    if (state == NULL || state->event_history_s == NULL) {
        return false;
    }

    const Event_History* item = &state->event_history_s[0].Event_History_Items[0];
    if (item->text_message[0] == '\0') {
        return false;
    }

    return true;
}

size_t
dsd_ysf_format_fich_sql(int fich_err, uint8_t sql_type, uint8_t sql_code, char* out, size_t out_size) {
    if (out == NULL || out_size == 0U) {
        return 0U;
    }
    out[0] = '\0';
    if (fich_err != 0 || sql_type == 0U) {
        return 0U;
    }
    const int len = DSD_SNPRINTF(out, out_size, "SQL CODE: %03u ", (unsigned)sql_code);
    if (len <= 0 || (size_t)len >= out_size) {
        out[0] = '\0';
        return 0U;
    }
    return (size_t)len;
}

/* The IMBE cell that bit @p k (0..143) of the de-interleaved order fills: four 23-bit rows, three 15-bit rows and one
   7-bit row, each filled from its top column down. */
static void
ysf_full_rate_imbe_cell(int k, int* row, int* col) {
    if (k < 92) {
        *row = k / 23;
        *col = 22 - (k % 23);
        return;
    }
    k -= 92;
    if (k < 45) {
        *row = 4 + (k / 15);
        *col = 14 - (k % 15);
        return;
    }
    *row = 7;
    *col = 6 - (k - 45);
}

void
dsd_ysf_unpack_full_rate_imbe(const uint8_t imbe_raw[144], uint8_t imbe_vch[144], char imbe_fr[8][23]) {
    if (imbe_raw == NULL || imbe_vch == NULL || imbe_fr == NULL) {
        return;
    }

    for (int j = 0; j < 144; j++) {
        int row = 0;
        int col = 0;
        imbe_vch[j] = imbe_raw[DSD_YSF_FR_INTERLEAVE[j]];
        ysf_full_rate_imbe_cell(j, &row, &col);
        imbe_fr[row][col] = (char)imbe_vch[j];
    }
}

void
dsd_ysf_unpack_full_rate_imbe_soft(const uint8_t imbe_raw[144], const uint8_t raw_conf[144],
                                   dsd_vocoder_soft_bit imbe_fr[8][23]) {
    if (imbe_raw == NULL || raw_conf == NULL || imbe_fr == NULL) {
        return;
    }

    DSD_MEMSET(imbe_fr, 0, sizeof(dsd_vocoder_soft_bit) * 8U * 23U);
    for (int j = 0; j < 144; j++) {
        int row = 0;
        int col = 0;
        const uint8_t from = DSD_YSF_FR_INTERLEAVE[j];
        ysf_full_rate_imbe_cell(j, &row, &col);
        imbe_fr[row][col].bit = (uint8_t)(imbe_raw[from] & 1U);
        imbe_fr[row][col].reliability = raw_conf[from];
    }
}
