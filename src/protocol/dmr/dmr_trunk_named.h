// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_PROTOCOL_DMR_DMR_TRUNK_NAMED_H_
#define DSD_NEO_SRC_PROTOCOL_DMR_DMR_TRUNK_NAMED_H_

#include <dsd-neo/core/received_identity.h>
#include <stdint.h>

/*
 * The DMR trunking system a message proves its carrier belongs to (dsd_rxid_dmr_trunk), for the trunk state machine's
 * rule of the site it parks on (dmr_sm_note_site_system(), issue #960). Each message is classified here once, before a
 * handler runs. The callers vouch for the check the message passed, that it is not protected and that a base station
 * sent it; anything a conventional repeater or an XPT one can send names nothing (DSD_RXID_DMR_TRUNK_NONE).
 */

/* A standard (FID 0) CSBK or MBC only a Tier III site sends: TS 102 361-4 Table B.1, C_BCAST, P_CLEAR, P_PROTECT, the
   channel grants and C_MOVE. Opcode 56 is left out: the table gives it to TD_GRANT_MI and to BS_Dwn_Act (TS 102 361-2),
   with which a radio wakes any repeater. */
static inline int
dmr_trunk_csbk_is_tier3(int csbk_o) {
    return csbk_o == 40 || (csbk_o >= 46 && csbk_o <= 55) || csbk_o == 57;
}

/* A Connect Plus CSBK (FID 0x06): neighbours, voice grant, data grant, slot termination. */
static inline int
dmr_trunk_csbk_is_con_plus(int csbk_o) {
    return csbk_o == 0x01 || csbk_o == 0x03 || csbk_o == 0x06 || csbk_o == 0x0C;
}

/* A CSBK or MBC by its opcode @p csbk_o and feature set @p fid; @p last_block is its LB bit. A C_ALOHA (opcode 25) is a
   single CSBK (LB set), the standard one and Motorola's (Capacity Max); Capacity Plus sends its neighbours (0x3B) and
   channel status (0x3E), XPT its site status (0x0A) and adjacent sites (0x0B). */
static inline uint8_t
dmr_trunk_named_by_csbk(int csbk_o, int fid, int last_block) {
    if (csbk_o == 25) {
        return (last_block && (fid == 0x00 || fid == 0x10)) ? (uint8_t)DSD_RXID_DMR_TRUNK_TIER3
                                                            : (uint8_t)DSD_RXID_DMR_TRUNK_NONE;
    }
    if (fid == 0x00 && dmr_trunk_csbk_is_tier3(csbk_o)) {
        return (uint8_t)DSD_RXID_DMR_TRUNK_TIER3;
    }
    if (fid == 0x06 && dmr_trunk_csbk_is_con_plus(csbk_o)) {
        return (uint8_t)DSD_RXID_DMR_TRUNK_CONNECT_PLUS;
    }
    if (fid == 0x10 && (csbk_o == 0x3B || csbk_o == 0x3E)) {
        return (uint8_t)DSD_RXID_DMR_TRUNK_CAPACITY_PLUS;
    }
    return (fid == 0x68 && (csbk_o == 0x0A || csbk_o == 0x0B)) ? (uint8_t)DSD_RXID_DMR_TRUNK_XPT
                                                               : (uint8_t)DSD_RXID_DMR_TRUNK_NONE;
}

/* A short LC by its opcode @p slco and the byte after it, @p vendor (bits 4..11): Hytera's 0x68 on XPT (opcode 8),
   Motorola's 0x10 on Capacity Plus (opcode 15). The Tier III (2, 3) and Connect Plus (9, 10) ones carry no such byte:
   an XPT repeater may scramble its short LC during an encrypted call, and what then passes the CRC-8 by chance reads as
   one of them, so they name nothing here. Their carriers send CSBKs that do. */
static inline uint8_t
dmr_trunk_named_by_short_lc(uint8_t slco, uint8_t vendor) {
    if (slco == 0x8U && vendor == 0x68U) {
        return (uint8_t)DSD_RXID_DMR_TRUNK_XPT;
    }
    return (slco == 0xFU && vendor == 0x10U) ? (uint8_t)DSD_RXID_DMR_TRUNK_CAPACITY_PLUS
                                             : (uint8_t)DSD_RXID_DMR_TRUNK_NONE;
}

#endif /* DSD_NEO_SRC_PROTOCOL_DMR_DMR_TRUNK_NAMED_H_ */
