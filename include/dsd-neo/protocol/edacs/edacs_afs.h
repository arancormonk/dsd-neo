// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief EDACS helper interfaces.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_EDACS_EDACS_AFS_H_
#define DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_EDACS_EDACS_AFS_H_

#include <dsd-neo/core/state_fwd.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Room for any layout's AFS text, its terminator included: three fields of up to three digits and two separators. */
#define DSD_EDACS_AFS_TEXT_SIZE 12

/** Write the AFS text of agency @p a, fleet @p f and subfleet @p s. @p buffer holds DSD_EDACS_AFS_TEXT_SIZE bytes. */
int getAfsString(const dsd_state* state, char* buffer, int a, int f, int s);
int getAfsStringLength(const dsd_state* state);

/**
 * As above, but driven by explicit AFS bit widths instead of the live decoder state.
 *
 * Lets a caller that captured the widths earlier reproduce the exact string it rendered then,
 * even if the decoder has since been reconfigured. @p buffer holds DSD_EDACS_AFS_TEXT_SIZE bytes.
 */
int getAfsStringFromBits(int a_bits, int f_bits, int s_bits, char* buffer, int a, int f, int s);
int getAfsStringLengthFromBits(int a_bits, int f_bits, int s_bits);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_EDACS_EDACS_AFS_H_ */
