// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file
 * @brief Private NXDN decode helpers shared by protocol sources and focused tests.
 */

#ifndef DSD_NEO_SRC_PROTOCOL_NXDN_NXDN_INTERNAL_H_
#define DSD_NEO_SRC_PROTOCOL_NXDN_NXDN_INTERNAL_H_

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/nxdn/nxdn_deperm.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void nxdn_depermute_rel(const uint8_t* input, const uint8_t* reliab, size_t len, const uint16_t* perm, uint8_t* deperm,
                        uint8_t* deperm_rel);
void nxdn_depermute_rel_u8(const uint8_t* input, const uint8_t* reliab, size_t len, const uint8_t* perm,
                           uint8_t* deperm, uint8_t* deperm_rel);
void nxdn_depuncture_12_5_rel(const uint8_t* deperm, const uint8_t* deperm_rel, uint8_t* depunc, uint8_t* depunc_rel);
void nxdn_depuncture_16_9_rel(const uint8_t* deperm, const uint8_t* deperm_rel, uint8_t* depunc, uint8_t* depunc_rel);
void nxdn_depuncture_12_group_rel(const uint8_t* deperm, const uint8_t* deperm_rel, size_t groups, uint8_t* depunc,
                                  uint8_t* depunc_rel);

int nxdn_dcr_is_sb0_message_type(uint8_t message_type);
int nxdn_sacch_part_of_frame(uint8_t sf);
int nxdn_ran_from_trellis(const uint8_t* trellis_buf);
void nxdn_reset_payload_seed_if_forced(dsd_state* state);
/* Forget a data call's header, packet assembly, crypto and LRRP identities (nxdn_data_call.c). */
void nxdn_reset_data_call_state(dsd_state* state);
/* Clear the packet data call assembly (dsd_state::dmr_pdu_sf[0]), which the DCR SACCH2 superframe shares: the DCR parts
   gathered so far go with it (nxdn_sacch_break_superframe()). */
void nxdn_data_call_clear_assembly(dsd_state* state);

/* How long a checked data call header stays bound to the assembly it opens, on the decode clock: a whole data call
   (a header and at most 16 blocks, one 80 ms frame each) fits with room to spare (issue #800 B6). */
enum { NXDN_DATA_HEADER_HOLD_MS = 2000 };

/* Bind the checked data call header just accepted to the assembly it opens: the reception, carrier and time. */
void nxdn_data_call_bind_header(const dsd_opts* opts, dsd_state* state);
/* 1 while a header is valid and still bound: same reception and carrier, within NXDN_DATA_HEADER_HOLD_MS. */
int nxdn_data_call_header_bound(const dsd_state* state);
/* Drop the header and its binding (a failed channel CRC, a rejected header): no payload assembles under it. */
void nxdn_data_call_drop_header(dsd_state* state);
/* Keep a data call header's Type-D Home Repeater / Prefixes (@p type_d 0: a Type-C or conventional header, none) for the
 * data call's row, in the NXDN module's own state extension; dropping the header forgets them. */
void nxdn_data_call_note_prefixes(dsd_state* state, uint8_t type_d, uint8_t source_prefix, uint8_t target_prefix);
/* 1 when the bound data call header is a Type-D one, its prefixes in @p source_prefix and @p target_prefix (either may
 * be NULL); 0 for a Type-C or conventional header, or none. */
int nxdn_data_call_prefixes(const dsd_state* state, uint8_t* source_prefix, uint8_t* target_prefix);
void nxdn_prepare_sacch_payload_seed(dsd_state* state, int part_of_frame);

/* Whether the canonical call on slot 0 is an NXDN call: the only one an NXDN message may end or give crypto. Another
   protocol's call there is not NXDN's to touch, whatever an NXDN sync read on its carrier says. */
static inline int
nxdn_live_call_is_nxdn(const dsd_state* state) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, 0U, &call) > 0 && DSD_SYNC_IS_NXDN(call.protocol);
}

/* Break the SACCH superframe being assembled: no segment held, and the part index back to the first. The segments
   before and after a frame of another channel's control traffic (dsd_state::nxdn_frame_foreign), or one its own
   FACCH1 reclassified, belong to no one superframe, so no message is ever spliced across it. The one rule the frame
   decoder's classification (nxdn_frame()) and the SACCH decoder's foreign segment, the public entry point's included,
   both apply. */
static inline void
nxdn_sacch_break_superframe(dsd_state* state) {
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc));
    state->nxdn_part_of_frame = 0;
}

/* A DCR SACCH2 superframe message assembles in the packet data buffer (dmr_pdu_sf[0]) from parts 3, 2, 1 and 0, each
   checked and each on the frame right after the one before (nxdn_handle_sacch2()); the count held, and where the last
   part was read, are kept in the NXDN data call extension (nxdn_data_call.c). Note part @p sf_num (0-3), @p checked
   when its CRC-6 passed, read now (dsd_state::symbolcnt at the frame's commit): part 3 begins a message, the next
   part in order continues it when it is read one frame after the last on the same stream timeline and carrier
   (symbol_clock_epoch, symbol_clock_input, carrier_seq), and anything else drops what was held. Any frame read between
   two parts, of whatever kind, so breaks the sequence by its spacing alone; other frames do no DCR work. */
void nxdn_dcr_note_part(dsd_state* state, uint8_t sf_num, int checked);
/* Whether part 0 just completed a message from parts 3, 2 and 1 held in order (nxdn_dcr_note_part()). */
int nxdn_dcr_message_complete(const dsd_state* state);
/* Drop the DCR SACCH2 superframe parts held so far: their message bits in the packet data buffer are gone, so none of
   them completes a message. The ordinary SACCH segments are not touched. */
void nxdn_dcr_drop_parts(dsd_state* state);

/* Whether the live call on slot 0 is an active NXDN DCR call ("JPN DCR", dsd_call_is_nxdn_dcr()). */
static inline int
nxdn_live_call_is_dcr(const dsd_state* state) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
           && DSD_SYNC_IS_NXDN(call.protocol)
           && dsd_call_is_nxdn_dcr(call.protocol, call.ota_target_id, call.target_text);
}

/* The MI an NXDN call publishes (call state, snapshots, events, history, the API feed): the IV a CRC-verified VCALL_IV
   carried over the air while the working register still holds it (dsd_state::nxdn_iv_on_air), else 0. The register a
   scrambled call loads from the key, and runs on from there, is never one. */
static inline unsigned long long
nxdn_published_mi(const dsd_state* state) {
    return state->nxdn_iv_on_air != 0U ? state->nxdn_payload_mi : 0ULL;
}

/* The value of SCCH bits [@p start, @p start + @p len), most significant first. */
static inline unsigned
nxdn_scch_field(const uint8_t* bits, size_t start, size_t len) {
    unsigned value = 0U;
    for (size_t i = start; i < start + len; i++) {
        value = (value << 1) | bits[i];
    }
    return value;
}

/* A Type-D site: Site Type 01-11 (00 is reserved, NXDN TS 1-E §6.6.4 Table 6.6-2) and Site Code 1-250 (0 and 251-255 are
   reserved, §6.6.5 Table 6.6-3). The site ID message's evidence and its writes read the same pair. */
static inline int
nxdn_scch_site_valid(unsigned site_type, unsigned site_code) {
    return site_type != 0U && site_code != 0U && site_code <= 250U;
}

/* The fixed codes of the outbound status messages (TS 1-E Figs 6.5-5..6.5-8, Tables 6.6-5/6.6-6): site ID (2041), free
   (2044), halt (2045) and idle (2046) repeater. */
static inline int
nxdn_scch_status_id(unsigned id) {
    return id == 2041U || (id >= 2044U && id <= 2046U);
}

/* An outbound status message's own fields: the site ID message's Site Type (bits 3-4) and Site Code (bits 5-12, Fig
   6.5-8); the free repeater message's Free Repeater 1 and 2 (bits 3-7, 8-12, Fig 6.5-6), 31 being reserved (§6.6.10
   Table 6.6-8). Returns the field at fault, or NULL. */
static inline const char*
nxdn_scch_status_fields_problem(const uint8_t* bits, unsigned id) {
    if (id == 2041U) {
        if (nxdn_scch_field(bits, 3U, 2U) == 0U) {
            return "Site Type reserved";
        }
        const unsigned site_code = nxdn_scch_field(bits, 5U, 8U);
        return site_code != 0U && site_code <= 250U ? NULL : "Site Code reserved";
    }
    if (id == 2044U) {
        if (nxdn_scch_field(bits, 3U, 5U) == 31U) {
            return "Free Repeater 1 reserved";
        }
        return nxdn_scch_field(bits, 8U, 5U) == 31U ? "Free Repeater 2 reserved" : NULL;
    }
    return NULL;
}

/* An INFO1 (Figs 6.5-3, 6.5-10): inbound, Repeater in Use 1-30 at bits 3-7 (Table 6.6-9: 0 is the outbound
   registration command, 31 an INFO4 or INFO2 end of transmission, never a repeater the sender is on) and Pass Character
   31 at bits 8-12 (TS 2-E Table 5.1-12); outbound, Free Repeater 1 and 2 at bits 3-7 and 8-12, neither the reserved 31
   (Table 6.6-8). Its Spare bit is ignored here as every Spare bit is (Table 9.1-1): the frame's structure and position
   stand, and only the Call Option, Cipher Type and Key ID of an INFO1 with it set are not taken (D2,
   nxdn_scch_handle_info1()). Returns the field at fault, or NULL. */
static inline const char*
nxdn_scch_info1_problem(const uint8_t* bits, uint8_t direction) {
    if (direction != 1U) {
        const unsigned repeater = nxdn_scch_field(bits, 3U, 5U);
        if (repeater == 0U || repeater == 31U) {
            return "Repeater in Use not a repeater";
        }
        return nxdn_scch_field(bits, 8U, 5U) == 31U ? NULL : "Pass Character not 31";
    }
    if (nxdn_scch_field(bits, 3U, 5U) == 31U) {
        return "Free Repeater 1 reserved";
    }
    return nxdn_scch_field(bits, 8U, 5U) == 31U ? "Free Repeater 2 reserved" : NULL;
}

/* The ID of an INFO2, INFO3 or busy INFO4, which carries a Home Repeater / Prefix (bits 8-12): not one the Unit and
   Group ID tables reserve, 2001-2040 (Tables 6.6-5, 6.6-6); the special IDs 2042 and 2043 (interconnect, a session with
   the TC) under prefix 0 only (§6.6.7, §6.6.8: "The Prefix of the Unit which has a Special ID is 0"); and for an INFO3,
   a sender, one unit (§6.6.7.2): never a status code (2041, 2044-2046) or All Units (2047). Returns the fault, or
   NULL. */
static inline const char*
nxdn_scch_id_problem(unsigned sf, unsigned id, unsigned prefix) {
    if (id >= 2001U && id <= 2040U) {
        return "ID reserved";
    }
    if ((id == 2042U || id == 2043U) && prefix != 0U) {
        return "special ID under a nonzero prefix";
    }
    if (sf == 1U && (nxdn_scch_status_id(id) || id == 2047U)) {
        return "ID not a sender";
    }
    return NULL;
}

/*
 * What content of an SCCH's 25 bits NXDN TS 1-E does not define (§6.5; Table 9.1-1: a reserved value is not valid), the
 * field at fault named, or NULL when it is all defined:
 * - an INFO1 that nxdn_scch_info1_problem() refuses;
 * - an inbound INFO4, INFO2 or INFO3 whose Repeater in Use (bits 3-7) is 0, or an inbound INFO3's 31: no repeater
 *   (Table 6.6-9; 31 in an INFO4 or INFO2 is the end of transmission);
 * - an INFO4 or INFO2 naming a status code inbound (only the outbound layouts carry those messages, Figs 6.5-5..6.5-8),
 *   or an outbound status message whose own fields are reserved (nxdn_scch_status_fields_problem());
 * - the ID of an INFO2, INFO3 or busy INFO4 that nxdn_scch_id_problem() refuses;
 * - an outbound INFO3's reserved Free Repeater 1 (31, bits 3-7, Fig 6.5-9);
 * - an INFO2, INFO3 or busy INFO4 with the reserved Home Repeater / Prefix 31 (Table 6.6-4; the status messages have no
 *   prefix at bits 8-12).
 * Such an SCCH is printed but is no evidence of a transmission and changes nothing past its frame.
 */
static inline const char*
nxdn_scch_content_problem(const uint8_t* bits, uint8_t direction) {
    const unsigned sf = nxdn_scch_field(bits, 0U, 2U);
    const unsigned id = nxdn_scch_field(bits, 13U, 11U);
    const unsigned prefix = nxdn_scch_field(bits, 8U, 5U);
    if (sf == 3U) {
        return nxdn_scch_info1_problem(bits, direction);
    }
    if (sf != 1U && nxdn_scch_status_id(id)) {
        return direction == 1U ? nxdn_scch_status_fields_problem(bits, id) : "status ID inbound";
    }
    const char* id_problem = nxdn_scch_id_problem(sf, id, prefix);
    if (id_problem != NULL) {
        return id_problem;
    }
    if (sf == 1U && direction == 1U && nxdn_scch_field(bits, 3U, 5U) == 31U) {
        return "Free Repeater 1 reserved";
    }
    if (direction != 1U) {
        /* Repeater in Use (bits 3-7, TS 1-E §6.6.11 Table 6.6-9): 0 is the outbound registration command, no repeater
           an inbound sender is on; 31 is the end of transmission, which only an INFO4 or INFO2 carries (TS 2-E Table
           5.1-5), so an inbound INFO3's 31 is no repeater either. */
        const unsigned repeater = nxdn_scch_field(bits, 3U, 5U);
        if (repeater == 0U || (sf == 1U && repeater == 31U)) {
            return "Repeater in Use not a repeater";
        }
    }
    return prefix == 31U ? "Prefix 31 reserved" : NULL;
}

/* Whether an SCCH's 25 bits carry content NXDN TS 1-E defines (nxdn_scch_content_problem()). */
static inline int
nxdn_scch_content_valid(const uint8_t* bits, uint8_t direction) {
    return nxdn_scch_content_problem(bits, direction) == NULL;
}

/* A checked message of the frame ended the voice transmission. The frame acts on it once it is read whole, when it carries
   no voice (nxdn_process_voice_and_mbe()): a release comes in such a frame, and a misread one beside voice ends nothing.
   Its end alone is told: only the LICH, with one parity bit, tells a transmission's first frame from a frame of a running
   one that repeats the VCALL. */
static inline void
nxdn_note_voice_end(dsd_state* state) {
    state->nxdn_frame_ends_voice = 1U;
}

/* End the canonical call on slot 0 for NXDN end signalling, an NXDN call only, and sync its event row; returns whether
   a call ended. */
static inline int
nxdn_end_live_call(const dsd_opts* opts, dsd_state* state, dsd_call_end_reason reason) {
    if (!nxdn_live_call_is_nxdn(state) || dsd_call_state_end_ex(state, 0U, 0.0, reason) <= 0) {
        return 0;
    }
    dsd_event_sync_slot((dsd_opts*)opts, state, 0U);
    return 1;
}

nxdn_channel_result nxdn_handle_sacch(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf,
                                      const uint8_t* m_data, uint8_t crc, uint8_t check);
void nxdn_handle_sacch2(const dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                        uint8_t crc, uint8_t check);
void nxdn_handle_cac(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data, uint16_t crc);
void nxdn_handle_pich_tch(const dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                          uint16_t crc, uint16_t check, uint8_t lich);
void nxdn_handle_facch1(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                        uint16_t crc, uint16_t check, uint8_t frame);
void nxdn_handle_facch2_udch(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                             uint16_t crc, uint16_t check, uint8_t type);

/* The frame decoder (nxdn_frame()) decodes each channel of a frame first and commits it once the frame is classified;
   the public one-shot entry points (<dsd-neo/protocol/nxdn/nxdn_deperm.h>) do both in turn. */

/* A frame's 60-bit SCCH or SACCH field (both take the same place and code), depermuted and Viterbi-decoded as one or
   the other: its 32 trellis bits, the decoded bytes the payload log prints, and its CRC (an SCCH's CRC-7, a SACCH's
   CRC-6) as computed and as received, and whether it checked on the soft decode (1) rather than only on the
   hard-decision retry or not at all (0). Nothing has acted on it. */
typedef struct nxdn_field_decode {
    uint8_t trellis[32];
    uint8_t m_data[5];
    uint8_t crc;
    uint8_t check;
    uint8_t soft_checked;
} nxdn_field_decode;

/* A FACCH1 half, depermuted and Viterbi-decoded: its 96 trellis bits (80 element bits, the CRC-12 and the tail), the
   decoded bytes the payload log prints, its CRC-12 as computed and as received, and whether it checked on the soft
   decode (1) rather than only on the hard-decision retry or not at all (0). Nothing has acted on it. */
typedef struct nxdn_facch1_decode {
    uint8_t trellis[96];
    uint8_t m_data[12];
    uint16_t crc;
    uint16_t check;
    uint16_t soft_checked; /* 16 bits wide, so the struct has no padding */
} nxdn_facch1_decode;

/* Decode a FACCH1 half (FEC and CRC-12) without acting on it: nxdn_frame() reads both halves of a frame before either
   is committed (nxdn_handle_facch1()). */
nxdn_facch1_decode nxdn_facch1_decode_soft(const uint8_t bits[144], const uint8_t reliab[144]);
/* Whether a decoded FACCH1 half says the system is Type-C: a CRC-verified CCH_INFO (0x1A), a Type-C message a Type-D
   system does not send. A FACCH1's 80 elements always hold a whole CCH_INFO, and never a whole SITE_INFO. */
int nxdn_facch1_says_type_c(const nxdn_facch1_decode* facch1);
/* Decode a frame's field as a SACCH (FEC and CRC-6) without acting on it (nxdn_handle_sacch() commits it). */
nxdn_field_decode nxdn_sacch_decode_soft(const uint8_t bits[60], const uint8_t reliab[60]);
/* Decode a frame's field as an SCCH (FEC and CRC-7) without acting on it (nxdn_scch_commit() commits it). */
nxdn_field_decode nxdn_scch_decode_soft(const uint8_t bits[60], const uint8_t reliab[60]);
/* Act on a decoded SCCH: a CRC-passing one with defined content gives the frame its position and its weak and
   SCCH-streak evidence, and its messages decode (NXDN_decode_scch()). */
nxdn_channel_result nxdn_scch_commit(dsd_opts* opts, dsd_state* state, const nxdn_field_decode* scch,
                                     uint8_t direction);

struct nxdn_facch3_udch2_message {
    uint8_t bits[160];
    uint8_t bytes[24];
    uint16_t crc[2];
    uint16_t check[2];
};

/* Decode a frame's FACCH3 or UDCH2 field (two blocks, FEC and each block's CRC-12) without acting on it: the frame
   classifies itself by it (nxdn_frame()) before nxdn_handle_facch3_udch2_soft() commits it. */
struct nxdn_facch3_udch2_message nxdn_facch3_udch2_decode_soft(const uint8_t bits[288], const uint8_t reliab[288]);
/* Whether both blocks of a decoded FACCH3 or UDCH2 passed their CRCs. */
int nxdn_facch3_udch2_crc_ok(const struct nxdn_facch3_udch2_message* message);
void nxdn_store_facch3_udch2_block(struct nxdn_facch3_udch2_message* message, size_t block, const uint8_t* trellis_buf,
                                   const uint8_t* m_data);
void nxdn_handle_facch3_udch2_soft(dsd_opts* opts, dsd_state* state, const struct nxdn_facch3_udch2_message* message,
                                   uint8_t type);

/* A FACCH2 or UDCH field (348 bits), depermuted and Viterbi-decoded, with a hard-decision retry when the CRC-15 fails:
   its trellis bits (184 element bits, the CRC-15 and the tail), the decoded bytes the payload log prints, and its
   CRC-15 as computed and as received. Nothing has acted on it (nxdn_handle_facch2_udch() commits it). */
typedef struct nxdn_facch2_decode {
    uint8_t trellis[208];
    uint8_t m_data[26];
    uint16_t crc;
    uint16_t check;
} nxdn_facch2_decode;

void nxdn_facch2_udch_decode_soft(const uint8_t bits[348], const uint8_t reliab[348], nxdn_facch2_decode* out);

/* What a frame whose LICH is 0x48 carries. NXDN TS 1-A Tables 5.2-1/5.2-2 define 0x48 as a conventional RDCH frame of
   UDCH structure carrying FACCH2, inbound (SU to CR/SU): TX_REL ending a data call, STAT_REQ, REM_CON_REQ and HEAD_DLY
   travel so (TS 1-B 4.2-4.4, 8.2). DCR sends 0x48 too, with a SACCH2 and two PICH/TCH halves in the same bits (seen
   only in reporter samples; ARIB STD-T98 is not at hand). */
typedef enum {
    NXDN_LICH48_FACCH2 = 0, /* the spec's reading, also when no check passes */
    NXDN_LICH48_DCR = 1,
} nxdn_lich48_reading;

/* The fields of a frame a 0x48 LICH leaves open: the 348-bit FACCH2 field and, over the same bits, the DCR SACCH2 (its
   first 60) and the two PICH/TCH halves (144 bits each). */
typedef struct {
    const uint8_t* facch2_bits;
    const uint8_t* facch2_reliab;
    const uint8_t* sacch2_bits;
    const uint8_t* sacch2_reliab;
    const uint8_t* tch_bits[2];
    const uint8_t* tch_reliab[2];
} nxdn_lich48_fields;

/* The decodes a 0x48 frame's reading ran (nxdn_lich48_resolve()), kept for the reading's commit so no field is decoded
   twice: the FACCH2 and the DCR channels (SACCH2, PICH/TCH halves), all four decoded; only the reading taken commits
   its own. */
typedef struct {
    nxdn_facch2_decode facch2;
    nxdn_field_decode sacch2;
    nxdn_facch1_decode tch[2];
} nxdn_lich48_probe;

/* Read a 0x48 frame by its checked content before any of it is committed, with no effect on the decoder state, keeping
   the decodes of both readings in @p probe (which this initialises). FACCH2 when its CRC-15 passes and neither
   PICH/TCH half passes its CRC-12; DCR when a half passes and the FACCH2 fails; FACCH2 when all fail, whose failure path
   the frame then takes. The DCR SACCH2's CRC-6 decides nothing alone: a 6-bit check passes noise one time in 64, so a
   DCR frame whose two halves both fail reads as a failed FACCH2. A checked FACCH2 (on either of its decodes) is
   contested only by a half that checked on its soft decode: with none, the frame reads FACCH2 (a half that checked
   only on its hard retry, which reads raw bits without their reliabilities, still reads DCR against a failed FACCH2).
   When the FACCH2 and a soft-checked half both pass, one passed by chance: the reading is the one whose decode departs
   from the smaller share of the received reliability of the sent bits it rests on (nxdn_lich48_pick(); the FACCH2 its
   348, DCR the 144 of each soft-checked half and the SACCH2's 60 when its CRC-6 checked on its soft decode), so an
   erased bit (reliability 0) decides nothing; a tie FACCH2. Every Viterbi decode starts from the encoder's start state, so each probe decodes as it would
   alone, in any order. */
nxdn_lich48_reading nxdn_lich48_resolve(const nxdn_lich48_fields* fields, nxdn_lich48_probe* probe);

/* Encode @p n input bits (0 or 1, the tail bits included) with the code every NXDN channel uses, from the all-zero
   register: 2 * @p n coded bits into @p coded, each input bit's two outputs in order. */
void nxdn_conv_encode(const uint8_t* in, size_t n, uint8_t* coded);

/* How a field's decode departs from the bits it was decoded from, as received: the sent bits that differ from the
   re-encoding of the decode, the sum of their received reliabilities, and the sum of the reliabilities of all the
   field's sent bits. A FACCH2 or UDCH has 348 sent bits, a FACCH1 or PICH/TCH half 144, a SACCH, SCCH or SACCH2 60. */
typedef struct {
    uint32_t bits;
    uint32_t weight;
    uint32_t total;
} nxdn_sent_bits_change;

nxdn_sent_bits_change nxdn_facch2_sent_bits_changed(const nxdn_facch2_decode* decode, const uint8_t bits[348],
                                                    const uint8_t reliab[348]);
nxdn_sent_bits_change nxdn_facch1_sent_bits_changed(const nxdn_facch1_decode* decode, const uint8_t bits[144],
                                                    const uint8_t reliab[144]);
nxdn_sent_bits_change nxdn_sacch_sent_bits_changed(const nxdn_field_decode* decode, const uint8_t bits[60],
                                                   const uint8_t reliab[60]);

/* Of a 0x48 frame whose FACCH2 and DCR readings both checked: DCR when its decodes depart from a smaller share of the
   reliability of the sent bits they rest on (@p dcr: each soft-checked PICH/TCH half's 144, the SACCH2's 60 when its
   CRC-6 checked on its soft decode) than the FACCH2's (@p facch2, its 348); else FACCH2. A reading with no reliability on its sent bits cannot
   win against one that has some. */
nxdn_lich48_reading nxdn_lich48_pick(nxdn_sent_bits_change facch2, nxdn_sent_bits_change dcr);

/* The call kind a Call Type (NXDN TS 1-A §6.5.12 Table 6.5-8; Type-D TS 1-E §6.6.21 Table 6.6-15) gives a call: 000
   Broadcast and 001 Conference are group calls; 100 Individual, 110 Interconnect and 111 Speed Dial are private (their
   destination is a radio or a PSTN ID, TS 1-A Table 6.4-6); 010 Unspecified, 011 (reserved on Type-C, a Session Call
   with the trunk controller on Type-D) and 101 (reserved) are generic voice, of neither class. The result does not
   depend on @p type_d (a Type-D call): the two tables classify alike, and only the label of 011 differs by variant.
   VCALL, VCALL_ASSGN, TX_REL, the encryption lockout, the held-call reconcile, the conventional scan hold and the
   data call headers all classify by it. */
dsd_call_kind nxdn_call_type_kind(uint8_t call_type, int type_d);
/* Whether a message of @p call_type may open a call: every type but 010, which only a TX_REL carries. */
int nxdn_call_type_opens_call(uint8_t call_type);

/* A Type-D unit or group ID is 11 bits, unique only under its 5-bit Home Repeater / Prefix (NXDN TS 1-E §6.6.6 Table
 * 6.6-4, §6.6.7, §6.6.8 Table 6.6-6): the full address is (prefix << 11) | id, the 16 bits a VCALL, a data call header
 * or an SCCH's bits 8-23 carry. The call state, talkgroup policy, lockouts, skips, holds and keys keep the 11-bit id
 * (the policy namespace, issue #903 D7); the prefix travels as text, "pp-iiii" (nxdn_typed_id_text()). */
static inline uint32_t
nxdn_typed_full_id(uint8_t prefix, uint16_t id11) {
    return ((uint32_t)(prefix & 0x1FU) << 11) | (uint32_t)(id11 & 0x7FFU);
}

static inline uint16_t
nxdn_typed_low_id(uint32_t full) {
    return (uint16_t)(full & 0x7FFU);
}

static inline uint8_t
nxdn_typed_prefix(uint32_t full) {
    return (uint8_t)((full >> 11) & 0x1FU);
}

/* The text identity of Type-D @p id11 under @p prefix, "pp-iiii" (prefix 3, ID 5: "03-0005"); empty for the Null ID 0,
 * which names nobody. */
void nxdn_typed_id_text(char* out, size_t out_size, uint8_t prefix, uint16_t id11);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_PROTOCOL_NXDN_NXDN_INTERNAL_H_ */
