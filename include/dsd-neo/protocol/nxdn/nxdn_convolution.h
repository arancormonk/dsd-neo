// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief NXDN convolutional codec helpers.
 *
 * Declares the convolutional encoder/decoder routines implemented in
 * `src/protocol/nxdn/nxdn_convolution.c`. Several protocols reuse these
 * helpers.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_NXDN_NXDN_CONVOLUTION_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_NXDN_NXDN_CONVOLUTION_H_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start an NXDN decode: from the path costs the previous NXDN decode left (its final ones, whatever its step
 * count). Each protocol keeps its own costs, so no M17 decode carries into it.
 */
void CNXDNConvolution_start(void);
/** @brief Start an M17 decode: from the path costs the previous M17 decode left; no NXDN decode carries into it. */
void CNXDNConvolution_start_m17(void);
void CNXDNConvolution_decode(uint8_t s0, uint8_t s1);
void CNXDNConvolution_decode_soft(uint8_t s0, uint8_t s1, uint8_t r0, uint8_t r1);
void CNXDNConvolution_chainback(unsigned char* out, unsigned int nBits);
/** @brief Clear both protocols' path costs. */
void CNXDNConvolution_init(void);

/**
 * @brief The path costs the next NXDN decode starts from (CNXDNConvolution_start()). An NXDN decode leaves its final
 * costs there, so the NXDN decode after it starts from them; nothing else carries from one decode to the next.
 */
typedef struct {
    uint16_t metrics[16];
} CNXDNConvolution_costs;

/** @brief Copy the path costs the next NXDN decode would start from into @p out. */
void CNXDNConvolution_save(CNXDNConvolution_costs* out);
/** @brief Make @p saved the path costs the next NXDN decode starts from. */
void CNXDNConvolution_restore(const CNXDNConvolution_costs* saved);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_NXDN_NXDN_CONVOLUTION_H_H */
