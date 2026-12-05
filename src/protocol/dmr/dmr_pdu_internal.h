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
 * position is read from (for a Basic Privacy packet, the ciphertext octet each one was decrypted from alone). source_ok: a check covered the source, the target and the target's group qualifier the caller
 * passes; without it an admitted report is anonymous (DSD_POS_FLAG_SOURCE_UNVERIFIED) and its summary names no radio.
 * strict_layout: the position is taken only from a report or response document that starts the payload, is whole and
 * parses token by token to its declared end (for a packet whose own checks did not cover its length: discussion
 * #980). dmr_lrrp() passes its pdu_crc_ok as both verdicts and no strict layout. */
/* Whether an LRRP document of type @p lrrp_type is a report or response, the only types a position is read from under
 * the strict layout (dmr_pdu.c). */
int dmr_lrrp_type_is_response(uint8_t lrrp_type);

typedef struct {
    uint8_t position_ok;
    uint8_t source_ok;
    uint8_t strict_layout;
} dmr_lrrp_checks;

/* dmr_lrrp() with the verdicts spelled out. Returns 1 when a position was admitted, and then copies the admitted
 * record (identity as admission left it) to @p admitted_fix when it is not NULL; 0 otherwise. */
int dmr_lrrp_checked(const dsd_opts* opts, dsd_state* state, uint16_t len, uint32_t source, uint32_t dest,
                     const uint8_t* DMR_PDU, const dmr_lrrp_checks* checks, dsd_position_fix* admitted_fix);

/* The data header a DMR IPv4 packet (SAP 4) was assembled under, as the assembler (dmr_block.c) hands it down: the
 * header's source as decoded under the active address layout (16-bit for Capacity Plus and XPT, dmr_address_layout.h),
 * and whether that header's own check passed. The packet's integrity travels apart from it, in the slot's
 * event_crc_invalid scope the assembler sets around every dispatch. */
typedef struct {
    uint32_t source;
    uint8_t checked;
} dmr_ip_bound_header;

/* decode_ip_pdu() for an IPv4 datagram a DMR packet carried under @p header (NULL: none known). A position report it
 * holds (LRRP on UDP 4001, a configured LRRP port or 49198; LIP on UDP 5017) is credited to the radio its IPv4 source
 * names only when the header corroborates that source (TS 102 361-3 5.1.1 DLL-derived addressing): the header's check
 * passed, its source is an ordinary unit ID (TS 102 361-1 table A.1), the source address is Class A, and the address's
 * low 24 bits equal the header's source. Otherwise, and always inside an ICMP quotation, a position that qualifies for
 * admission is admitted anonymous; a packet whose checks failed still gives none. */
int dmr_decode_ip_pdu(dsd_opts* opts, dsd_state* state, uint16_t len, uint8_t* input,
                      const dmr_ip_bound_header* header);

#endif /* DSD_NEO_SRC_PROTOCOL_DMR_DMR_PDU_INTERNAL_H_ */
