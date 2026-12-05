// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief P25 Data Service Options (TIA-102.AABC-D §2.3.12): E (bit 7), P (bit 6), D (bit 5), M (bit 4), NSAPI
 * (bits 3-0). Emergency, Protected, Duplex and Mode mean what they mean in the Service Options field (§2.3.24).
 *
 * Shared by the Phase 1 TSBK and Phase 2 MAC SNDCP handlers, which print the raw octet and this decode after it.
 */

#ifndef DSD_NEO_SRC_PROTOCOL_P25_P25_DSO_H_
#define DSD_NEO_SRC_PROTOCOL_P25_P25_DSO_H_

#include <dsd-neo/core/safe_api.h>

#include <stddef.h>

enum {
    P25_DSO_EMERGENCY = 0x80,
    P25_DSO_PROTECTED = 0x40,
    P25_DSO_DUPLEX = 0x20,
    P25_DSO_PACKET = 0x10,
    P25_DSO_NSAPI_MASK = 0x0F,
    /* Room for "Emergency Protected Duplex Packet NSAPI 15" and its terminator. */
    P25_DSO_TEXT_SIZE = 48,
};

/* @p dso as words: the E, P and D flags that are set, Packet or Circuit, then the NSAPI. */
static inline void
p25_dso_describe(int dso, char* out, size_t out_size) {
    if (out == NULL || out_size == 0U) {
        return;
    }
    DSD_SNPRINTF(out, out_size, "%s%s%s%s NSAPI %d", (dso & P25_DSO_EMERGENCY) ? "Emergency " : "",
                 (dso & P25_DSO_PROTECTED) ? "Protected " : "", (dso & P25_DSO_DUPLEX) ? "Duplex " : "",
                 (dso & P25_DSO_PACKET) ? "Packet" : "Circuit", dso & P25_DSO_NSAPI_MASK);
}

#endif // DSD_NEO_SRC_PROTOCOL_P25_P25_DSO_H_
