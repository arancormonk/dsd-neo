// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * The NXDN data call context: a data call's header, its packet assembly, crypto and LRRP identities. A DISC and a
 * finished data call drop it (nxdn_element.c), and so does a control-channel hunt tune (nxdn_cc_hunt.c).
 *
 * The header's binding (issue #800 B6): a payload is attributed to the checked header that opened its assembly, never
 * to an earlier one. The binding holds the reception and carrier the header was heard on and when; another reception
 * (a retune, a RAN or system change), another carrier, or NXDN_DATA_HEADER_HOLD_MS on the decode clock ends it, and
 * so do a rejected header (nxdn_element.c) and a message lost on any channel that can carry a header (nxdn_deperm.c):
 * a failed FACCH2/UDCH, FACCH3/UDCH2 or CAC CRC, or a FACCH1 none of whose copies passed. A SACCH cannot hold a
 * header (26 or 72 bits against 79 and 88), so its failure ends nothing.
 */

#include <dsd-neo/core/position.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "nxdn_confirm.h"
#include "nxdn_internal.h"

void
nxdn_data_call_clear_assembly(dsd_state* state) {
    if (state == NULL) {
        return;
    }
    DSD_MEMSET(state->dmr_pdu_sf[0], 0, sizeof(state->dmr_pdu_sf[0]));
    /* The DCR SACCH2 superframe assembles its message in the same buffer (nxdn_handle_sacch2()): its parts gathered so
       far are gone with it, so none of them may complete a message with the next part. The ordinary SACCH segments
       live elsewhere and stay. */
    nxdn_dcr_drop_parts(state);
}

void
nxdn_reset_data_call_state(dsd_state* state) {
    if (state == NULL) {
        return;
    }

    nxdn_data_call_clear_assembly(state);
    state->data_header_blocks[0] = 0; /* NXDN's Block Count field: one block */
    state->data_header_padding[0] = 0;
    state->data_header_format[0] = 0;
    state->data_header_valid[0] = 0;

    state->payload_algid = 0;
    state->payload_keyid = 0;
    state->payload_mi = 0;
    DSD_MEMSET(state->aes_ivR, 0, sizeof(state->aes_ivR));

    state->dmr_lrrp_source[0] = 0;
    state->dmr_lrrp_target[0] = 0;
    nxdn_data_call_drop_header(state);
}

void
nxdn_data_call_bind_header(const dsd_opts* opts, dsd_state* state) {
    if (state == NULL) {
        return;
    }
    dsd_position_origin_capture(opts, state, &state->nxdn_data_origin);
    state->nxdn_data_header_ms = dsd_decode_now_mono_ms();
    state->nxdn_data_carrier_seq = state->carrier_seq;
}

int
nxdn_data_call_header_bound(const dsd_state* state) {
    if (state == NULL || state->data_header_valid[0] == 0U || state->nxdn_data_origin.valid == 0U) {
        return 0;
    }
    if (state->carrier_seq != state->nxdn_data_carrier_seq
        || !dsd_position_origin_matches(state, &state->nxdn_data_origin)) {
        return 0;
    }
    /* A clock that went back since the header ends the binding as its expiry does. */
    const uint64_t now_ms = dsd_decode_now_mono_ms();
    return now_ms >= state->nxdn_data_header_ms && now_ms - state->nxdn_data_header_ms <= NXDN_DATA_HEADER_HOLD_MS;
}

void
nxdn_data_call_drop_header(dsd_state* state) {
    if (state == NULL) {
        return;
    }
    state->data_header_valid[0] = 0U;
    DSD_MEMSET(&state->nxdn_data_origin, 0, sizeof(state->nxdn_data_origin));
    state->nxdn_data_header_ms = 0U;
    state->nxdn_data_carrier_seq = 0U;
    nxdn_data_call_note_prefixes(state, 0U, 0U, 0U);
}

/* The bound data call header's Type-D Home Repeater / Prefixes, in the NXDN module's own state extension
   (DSD_STATE_EXT_PROTO_NXDN_DATA_CALL): its IDs in dmr_lrrp_source[0] and dmr_lrrp_target[0] stay 11-bit, the policy
   namespace, and the data call's row names them "pp-iiii" (issue #903). type_d is 0 for a Type-C or conventional
   header, whose IDs are 16-bit. */
typedef struct {
    uint8_t type_d;
    uint8_t source_prefix;
    uint8_t target_prefix;
    /* How many parts of a DCR SACCH2 superframe message the packet data buffer this assembly shares holds, checked and
       in order from part 3 (nxdn_dcr_note_part()): 4 once part 0 completed the message. */
    uint8_t dcr_held;
    /* Where the last part held was read: dsd_state::symbolcnt at its commit, on the stream timeline and carrier of the
       moment (symbol_clock_epoch, symbol_clock_input, carrier_seq). The next part continues only one frame later on the
       same ones. */
    uint32_t dcr_symbol;
    uint32_t dcr_epoch;
    uint32_t dcr_input;
    uint32_t dcr_carrier_seq;
} nxdn_data_call_ext;

_Static_assert((int)DSD_STATE_EXT_PROTO_NXDN_DATA_CALL < (int)DSD_STATE_EXT_MAX,
               "the NXDN data call extension is inside the table");

static nxdn_data_call_ext*
nxdn_data_call_ext_get(const dsd_state* state) {
    return DSD_STATE_EXT_GET_AS(nxdn_data_call_ext, (dsd_state*)state, DSD_STATE_EXT_PROTO_NXDN_DATA_CALL);
}

/* The extension, created when absent; NULL when it cannot be. */
static nxdn_data_call_ext*
nxdn_data_call_ext_ensure(dsd_state* state) {
    nxdn_data_call_ext* ext = nxdn_data_call_ext_get(state);
    if (ext != NULL) {
        return ext;
    }
    ext = (nxdn_data_call_ext*)calloc(1U, sizeof(*ext));
    if (ext == NULL) {
        return NULL;
    }
    if (dsd_state_ext_set(state, DSD_STATE_EXT_PROTO_NXDN_DATA_CALL, ext, free) != 0) {
        free(ext);
        return NULL;
    }
    return ext;
}

void
nxdn_data_call_note_prefixes(dsd_state* state, uint8_t type_d, uint8_t source_prefix, uint8_t target_prefix) {
    if (state == NULL) {
        return;
    }
    nxdn_data_call_ext* ext = nxdn_data_call_ext_get(state);
    if (ext == NULL) {
        if (type_d == 0U) {
            return; // nothing to forget
        }
        ext = nxdn_data_call_ext_ensure(state);
        if (ext == NULL) {
            return; // the row then names the 11-bit IDs without their prefixes
        }
    }
    ext->type_d = type_d != 0U ? 1U : 0U;
    ext->source_prefix = type_d != 0U ? (uint8_t)(source_prefix & 0x1FU) : 0U;
    ext->target_prefix = type_d != 0U ? (uint8_t)(target_prefix & 0x1FU) : 0U;
}

int
nxdn_data_call_prefixes(const dsd_state* state, uint8_t* source_prefix, uint8_t* target_prefix) {
    const nxdn_data_call_ext* ext = state != NULL ? nxdn_data_call_ext_get(state) : NULL;
    if (ext == NULL || ext->type_d == 0U) {
        return 0;
    }
    if (source_prefix != NULL) {
        *source_prefix = ext->source_prefix;
    }
    if (target_prefix != NULL) {
        *target_prefix = ext->target_prefix;
    }
    return 1;
}

int
nxdn_dcr_message_complete(const dsd_state* state) {
    const nxdn_data_call_ext* ext = state != NULL ? nxdn_data_call_ext_get(state) : NULL;
    return ext != NULL && ext->dcr_held == 4U;
}

/* Hold @p held parts, the last one read where the decoder is now; the extension is created only to hold one. */
static void
nxdn_dcr_store_held(dsd_state* state, uint8_t held) {
    nxdn_data_call_ext* ext = held != 0U ? nxdn_data_call_ext_ensure(state) : nxdn_data_call_ext_get(state);
    if (ext == NULL) {
        return;
    }
    ext->dcr_held = held;
    ext->dcr_symbol = state->symbolcnt;
    ext->dcr_epoch = state->symbol_clock_epoch;
    ext->dcr_input = state->symbol_clock_input;
    ext->dcr_carrier_seq = state->carrier_seq;
}

/* Whether a part read now is on the frame right after the last part held: one frame later (within the slip the frame
   confirmation allows, nxdn_confirm.h) on the same stream timeline and carrier. A rewound replay, a stream flush, an
   input switch or a carrier boundary between them, or any frame read between them, breaks the sequence. */
static int
nxdn_dcr_follows_held_part(const dsd_state* state, const nxdn_data_call_ext* ext) {
    const uint32_t since = state->symbolcnt - ext->dcr_symbol;
    return ext->dcr_epoch == state->symbol_clock_epoch && ext->dcr_input == state->symbol_clock_input
           && ext->dcr_carrier_seq == state->carrier_seq
           && since + NXDN_CONFIRM_FRAME_SYMBOLS_SLIP >= NXDN_CONFIRM_FRAME_SYMBOLS
           && since <= NXDN_CONFIRM_FRAME_SYMBOLS + NXDN_CONFIRM_FRAME_SYMBOLS_SLIP;
}

void
nxdn_dcr_note_part(dsd_state* state, uint8_t sf_num, int checked) {
    if (state == NULL) {
        return;
    }
    /* Part 3 begins a message; part n continues one only on the frame right after part n + 1. Anything else, a failed
       part included, holds nothing. Without the extension no part is held, so no message completes. */
    const nxdn_data_call_ext* ext = nxdn_data_call_ext_get(state);
    const uint8_t held = ext != NULL ? ext->dcr_held : 0U;
    uint8_t next = 0U;
    if (checked && sf_num == 3U) {
        next = 1U;
    } else if (checked && held >= 1U && held <= 3U && sf_num == (uint8_t)(3U - held)
               && nxdn_dcr_follows_held_part(state, ext)) {
        next = (uint8_t)(held + 1U);
    }
    nxdn_dcr_store_held(state, next);
}

void
nxdn_dcr_drop_parts(dsd_state* state) {
    if (state != NULL) {
        nxdn_dcr_store_held(state, 0U);
    }
}
