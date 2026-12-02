// SPDX-License-Identifier: ISC
/* Protocol-internal DMR PDU entry points. */

#ifndef DSD_NEO_SRC_PROTOCOL_DMR_DMR_PDU_INTERNAL_H_
#define DSD_NEO_SRC_PROTOCOL_DMR_DMR_PDU_INTERNAL_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/state_fwd.h>

#include <stdint.h>

// packet_crc_valid governs only the defined-short-data text decode. Callers must run
// inside an event_crc_invalid save/set/restore scope for the slot; that scope gates
// LOCN location rows (see dmr_block_type1_process_payload in dmr_block.c).
void dmr_sd_pdu_process(dsd_opts* opts, dsd_state* state, uint16_t len, const uint8_t* dmr_pdu,
                        uint8_t packet_crc_valid);

/* What the checks of the packet carrying an LRRP document covered. position_ok: a check covered every octet the
 * position is read from. source_ok: a check covered the source, the target and the target's group qualifier the caller
 * passes; without it an admitted report is anonymous (DSD_POS_FLAG_SOURCE_UNVERIFIED) and its summary names no radio.
 * strict_layout: the position is taken only from a report or response document that starts the payload, is whole and
 * parses token by token to its declared end (for a packet whose own checks did not cover its length: discussion
 * #980). dmr_lrrp() passes its pdu_crc_ok as both verdicts and no strict layout. */
typedef struct {
    uint8_t position_ok;
    uint8_t source_ok;
    uint8_t strict_layout;
} dmr_lrrp_checks;

/* dmr_lrrp() with the verdicts spelled out. Returns 1 when a position was admitted, and then copies the admitted
 * record (identity as admission left it) to @p admitted_fix when it is not NULL; 0 otherwise. */
int dmr_lrrp_checked(const dsd_opts* opts, dsd_state* state, uint16_t len, uint32_t source, uint32_t dest,
                     const uint8_t* DMR_PDU, const dmr_lrrp_checks* checks, dsd_position_fix* admitted_fix);

#endif /* DSD_NEO_SRC_PROTOCOL_DMR_DMR_PDU_INTERNAL_H_ */
