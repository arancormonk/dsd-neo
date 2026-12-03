// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file
 * @brief TETRA MLE routing and the downlink CMCE, SDS and SNDCP decoders (EN 300 392-2 clauses 14, 18, 28 and 29).
 *
 * Every parser reads its PDU through a tetra_bit_reader into a local snapshot and publishes the snapshot to the TETRA
 * state only when every declared element fitted, so a truncated or malformed PDU leaves the last good state in place.
 * CMCE PDUs follow the Annex E.1.1 encoding (type-1 elements, an O-bit, one P-bit per type-2 element, then an M-bit
 * chain of length-delimited type-3/4 elements); MLE PDUs follow Annex E.2.1 (no type-3/4 elements).
 */

#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/protocol/tetra/tetra_bits.h>
#include <dsd-neo/protocol/tetra/tetra_mac.h>
#include <dsd-neo/protocol/tetra/tetra_mle.h>
#include <dsd-neo/runtime/decode_clock.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tetra_calls.h"
#include "tetra_confirm.h"
#include "tetra_log.h"
#include "tetra_mle_pdu.h"
#include "tetra_mm_pdu.h"
#include "tetra_sds_charsets.h"
#include "tetra_state.h"

/* What every parser needs besides its bit reader. */
typedef struct {
    dsd_opts* opts; /* may be NULL */
    dsd_state* state;
    tetra_state_t* ts;
    tetra_mac_sdu* sdu;  /* the MAC PDU the TM-SDU came in; NULL without one */
    const uint8_t* bits; /* the whole TM-SDU, from its protocol discriminator */
    int cc;
    int nbits; /* bits in the whole TM-SDU, for the truncation notes */
} mle_ctx;

/* Mark the reader failed: a malformed element is handled like a truncated one, so nothing is published. */
static void
bits_reject(tetra_bit_reader* r) {
    r->failed = 1;
}

/* Annex E.1.1 / E.2.1: type-2 elements in table order, each preceded by its P-bit. values[i] receives element i (0
 * when absent); bit i of the result is set when it was present. */
static unsigned
read_type2_elements(tetra_bit_reader* r, const uint8_t* widths, unsigned count, uint32_t* values) {
    unsigned present = 0;
    for (unsigned i = 0; i < count; i++) {
        values[i] = 0;
        if (tetra_bits_present(r)) {
            values[i] = tetra_bits_read(r, widths[i]);
            present |= 1u << i;
        }
    }
    return present;
}

/* 1 when bit @p index of a read_type2_elements() result is set. */
static uint8_t
type2_present(unsigned present, unsigned index) {
    return (uint8_t)((present >> index) & 1u);
}

/* Reserved type-2 elements the present edition says shall not be used: their P-bits must be clear. */
static void
require_absent_type2(tetra_bit_reader* r, int count) {
    for (int i = 0; i < count; i++) {
        if (tetra_bits_present(r)) {
            bits_reject(r);
        }
    }
}

/* CMCE (clause 14). */

/* The address a party type identifier announces (table 14.43): an SSI for 01, an SSI and its extension for 10. A
 * reserved type (00, 11) announces none the decoder knows, so nothing is read and reserved_type is set. */
static void
cmce_read_party_address(tetra_bit_reader* r, tetra_cmce_party* party) {
    if (party->type != 1 && party->type != 2) {
        party->reserved_type = 1;
        return;
    }
    party->ssi = tetra_bits_read(r, 24);
    party->ssi_valid = 1;
    if (party->type == 2) {
        party->extension = tetra_bits_read(r, 24);
        party->extension_valid = 1;
    }
}

/* The type-2 calling/transmitting party type identifier with its conditional address. 0 after a reserved type: the
 * length of the address it stands for is not known, so the rest of the optional part cannot be placed and is not read
 * (a decoder policy, as for a nonzero reserved bit of D-TX GRANTED: the PDU is still published, its party unknown). */
static int
cmce_read_party_type2(tetra_bit_reader* r, tetra_cmce_party* party) {
    if (tetra_bits_present(r)) {
        party->type = (uint8_t)tetra_bits_read(r, 2);
        party->type_valid = 1;
        cmce_read_party_address(r, party);
    }
    return !party->reserved_type;
}

/* Log note of a party with a reserved type identifier, @p what naming the element. */
static void
cmce_log_reserved_party(const tetra_cmce_party* party, const char* what) {
    if (party->reserved_type) {
        DSD_FPRINTF(stderr, " %s_type=%u(reserved; rest not read)", what, (unsigned)party->type);
    }
}

/* Notes a PDU that did not fit or broke its encoding rules; nothing of it is published. */
static int
cmce_reject(const mle_ctx* ctx, const char* name) {
    TETRA_LOG_PAYLOAD(ctx->ts, "[TETRA CMCE %s] CC=%d (truncated or malformed: %d bits)\n", name, ctx->cc, ctx->nbits);
    return 0;
}

/* Hand one call PDU to the call records (tetra_calls.h), with the MAC PDU it came in. */
static void
cmce_call_event(const mle_ctx* ctx, tetra_call_event* ev, uint8_t kind, uint16_t call_id) {
    ev->kind = kind;
    ev->call_id = call_id;
    tetra_calls_on_event(ctx->opts, ctx->state, ev, ctx->sdu);
}

/* D-SETUP, table 14.15. */

/* The type-3 element identifier of Facility (EN 300 392-2 table 14.86: 0011), which carries supplementary service
 * PDUs such as the SS-TPI INFORM naming the talking party. */
#define CMCE_TYPE3_FACILITY 3u

typedef struct {
    tetra_cmce_party calling;
    uint16_t call_id;
    uint8_t timeout;
    uint8_t basic;
    uint8_t grant;
    uint8_t permission;
    uint8_t priority;
    uint8_t notification;       /* notification indicator (EN 300 392-9 table 3) */
    uint8_t notification_valid; /* ...present */
    uint8_t facility;           /* a Facility type-3 element came with it */
} cmce_setup;

static void
cmce_read_setup(tetra_bit_reader* r, cmce_setup* s) {
    /* Type-2: notification indicator, temporary address; the calling party follows. */
    static const uint8_t k_type2[] = {6, 24};
    uint32_t values[2];
    uint16_t type3 = 0;
    s->call_id = (uint16_t)tetra_bits_read(r, 14);
    s->timeout = (uint8_t)tetra_bits_read(r, 4);
    (void)tetra_bits_skip(r, 2); /* hook method selection, simplex/duplex selection */
    s->basic = (uint8_t)tetra_bits_read(r, 8);
    s->grant = (uint8_t)tetra_bits_read(r, 2);
    s->permission = (uint8_t)tetra_bits_read(r, 1);
    s->priority = (uint8_t)tetra_bits_read(r, 4);
    if (!tetra_bits_present(r)) {
        return;
    }
    const unsigned present = read_type2_elements(r, k_type2, 2, values);
    s->notification = (uint8_t)values[0];
    s->notification_valid = type2_present(present, 0);
    if (!cmce_read_party_type2(r, &s->calling)) {
        return;
    }
    (void)tetra_bits_skip_type34_ids(r, &type3);
    s->facility = (uint8_t)((type3 >> CMCE_TYPE3_FACILITY) & 1u);
}

static int
parse_cmce_d_setup(tetra_bit_reader* r, const mle_ctx* ctx) {
    cmce_setup s;
    DSD_MEMSET(&s, 0, sizeof s);
    cmce_read_setup(r, &s);
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, "D-SETUP");
    }
    DSD_FPRINTF(stderr,
                "[TETRA CMCE D-SETUP] CC=%d call=%u timeout=%u circuit=%u enc=%u com=%u service=%u grant=%u "
                "request=%u priority=%u",
                ctx->cc, s.call_id, s.timeout, (unsigned)(s.basic >> 5), (unsigned)((s.basic >> 4) & 1u),
                (unsigned)((s.basic >> 2) & 3u), (unsigned)(s.basic & 3u), s.grant, s.permission, s.priority);
    if (s.calling.ssi_valid) {
        DSD_FPRINTF(stderr, " calling_SSI=%u", s.calling.ssi);
    }
    cmce_log_reserved_party(&s.calling, "calling");
    DSD_FPRINTF(stderr, "\n");

    tetra_call_event ev;
    DSD_MEMSET(&ev, 0, sizeof ev);
    ev.has = (uint16_t)(TETRA_CALL_HAS_BASIC | TETRA_CALL_HAS_TIMEOUT | TETRA_CALL_HAS_GRANT);
    ev.basic_service = s.basic;
    ev.priority = s.priority;
    ev.timeout = s.timeout;
    ev.grant = s.grant;
    if (s.calling.ssi_valid) {
        ev.has = (uint16_t)(ev.has | TETRA_CALL_HAS_CALLING);
        ev.calling_ssi = s.calling.ssi;
    }
    if (s.calling.extension_valid) {
        ev.has = (uint16_t)(ev.has | TETRA_CALL_HAS_CALLING_EXT);
        ev.calling_ext = s.calling.extension;
    }
    if (s.notification_valid) {
        ev.has = (uint16_t)(ev.has | TETRA_CALL_HAS_NOTIFICATION);
        ev.notification = s.notification;
    }
    ev.facility = s.facility;
    cmce_call_event(ctx, &ev, TETRA_CALL_EV_SETUP, s.call_id);
    return 1;
}

/* D-RELEASE and D-DISCONNECT, tables 14.12 and 14.9. */

static int
parse_cmce_release(tetra_bit_reader* r, const mle_ctx* ctx, int is_disconnect) {
    static const uint8_t k_type2[] = {6}; /* notification indicator */
    const char* const name = is_disconnect ? "D-DISCONNECT" : "D-RELEASE";
    uint32_t notification = 0;
    const uint16_t call_id = (uint16_t)tetra_bits_read(r, 14);
    const uint8_t cause = (uint8_t)tetra_bits_read(r, 5);
    if (tetra_bits_present(r)) {
        (void)read_type2_elements(r, k_type2, 1, &notification);
        (void)tetra_bits_skip_type34(r);
    }
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, name);
    }
    DSD_FPRINTF(stderr, "[TETRA CMCE %s] CC=%d call=%u cause=%u\n", name, ctx->cc, call_id, cause);
    tetra_call_event ev;
    DSD_MEMSET(&ev, 0, sizeof ev);
    cmce_call_event(ctx, &ev, TETRA_CALL_EV_RELEASE, call_id);
    return 1;
}

static int
parse_cmce_d_release(tetra_bit_reader* r, const mle_ctx* ctx) {
    return parse_cmce_release(r, ctx, 0);
}

static int
parse_cmce_d_disconnect(tetra_bit_reader* r, const mle_ctx* ctx) {
    return parse_cmce_release(r, ctx, 1);
}

/* D-CONNECT, table 14.7. */

typedef struct {
    uint32_t optional[4]; /* call priority, basic service information, temporary address, notification indicator */
    unsigned present;
    uint16_t call_id;
    uint8_t timeout;
    uint8_t grant;
    uint8_t permission;
} cmce_connect;

static int
parse_cmce_d_connect(tetra_bit_reader* r, const mle_ctx* ctx) {
    static const uint8_t k_type2[] = {4, 8, 24, 6};
    cmce_connect c;
    DSD_MEMSET(&c, 0, sizeof c);
    c.call_id = (uint16_t)tetra_bits_read(r, 14);
    c.timeout = (uint8_t)tetra_bits_read(r, 4);
    (void)tetra_bits_skip(r, 2); /* hook method selection, simplex/duplex selection */
    c.grant = (uint8_t)tetra_bits_read(r, 2);
    c.permission = (uint8_t)tetra_bits_read(r, 1);
    (void)tetra_bits_skip(r, 1); /* call ownership */
    if (tetra_bits_present(r)) {
        c.present = read_type2_elements(r, k_type2, 4, c.optional);
        (void)tetra_bits_skip_type34(r);
    }
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, "D-CONNECT");
    }
    DSD_FPRINTF(stderr, "[TETRA CMCE D-CONNECT] CC=%d call=%u timeout=%u grant=%u request=%u\n", ctx->cc, c.call_id,
                c.timeout, c.grant, c.permission);

    const uint8_t basic = (uint8_t)c.optional[1];
    const uint8_t basic_valid = type2_present(c.present, 1);
    tetra_call_event ev;
    DSD_MEMSET(&ev, 0, sizeof ev);
    ev.has = (uint16_t)(TETRA_CALL_HAS_TIMEOUT | TETRA_CALL_HAS_GRANT | (basic_valid ? TETRA_CALL_HAS_BASIC : 0u));
    ev.timeout = c.timeout;
    ev.grant = c.grant;
    ev.basic_service = basic;
    cmce_call_event(ctx, &ev, TETRA_CALL_EV_CONNECT, c.call_id);
    return 1;
}

/* D-CONNECT ACKNOWLEDGE, table 14.8. */

static int
parse_cmce_d_connect_ack(tetra_bit_reader* r, const mle_ctx* ctx) {
    static const uint8_t k_type2[] = {6}; /* notification indicator */
    uint32_t notification = 0;
    const uint16_t call_id = (uint16_t)tetra_bits_read(r, 14);
    const uint8_t timeout = (uint8_t)tetra_bits_read(r, 4);
    const uint8_t grant = (uint8_t)tetra_bits_read(r, 2);
    (void)tetra_bits_skip(r, 1); /* transmission request permission */
    if (tetra_bits_present(r)) {
        (void)read_type2_elements(r, k_type2, 1, &notification);
        (void)tetra_bits_skip_type34(r);
    }
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, "D-CONNECT-ACK");
    }
    DSD_FPRINTF(stderr, "[TETRA CMCE D-CONNECT-ACK] CC=%d call=%u timeout=%u grant=%u\n", ctx->cc, call_id, timeout,
                grant);
    tetra_call_event ev;
    DSD_MEMSET(&ev, 0, sizeof ev);
    ev.has = (uint16_t)(TETRA_CALL_HAS_TIMEOUT | TETRA_CALL_HAS_GRANT);
    ev.timeout = timeout;
    ev.grant = grant;
    cmce_call_event(ctx, &ev, TETRA_CALL_EV_CONNECT_ACK, call_id);
    return 1;
}

/* D-ALERT and D-CALL PROCEEDING, tables 14.4 and 14.5. */

static int
parse_cmce_d_alert(tetra_bit_reader* r, const mle_ctx* ctx) {
    static const uint8_t k_type2[] = {8, 6}; /* basic service information, notification indicator */
    uint32_t values[2] = {0, 0};
    unsigned present = 0;
    const uint16_t call_id = (uint16_t)tetra_bits_read(r, 14);
    const uint8_t timeout = (uint8_t)tetra_bits_read(r, 3);
    (void)tetra_bits_skip(r, 2); /* reserved (set to 1), simplex/duplex selection */
    const uint8_t queued = (uint8_t)tetra_bits_read(r, 1);
    if (tetra_bits_present(r)) {
        present = read_type2_elements(r, k_type2, 2, values);
        (void)tetra_bits_skip_type34(r);
    }
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, "D-ALERT");
    }
    DSD_FPRINTF(stderr, "[TETRA CMCE D-ALERT] CC=%d call=%u setup_timeout=%u queued=%u\n", ctx->cc, call_id, timeout,
                queued);
    tetra_call_event ev;
    DSD_MEMSET(&ev, 0, sizeof ev);
    ev.has = (uint16_t)(type2_present(present, 0) ? TETRA_CALL_HAS_BASIC : 0u);
    ev.basic_service = (uint8_t)values[0];
    cmce_call_event(ctx, &ev, TETRA_CALL_EV_ALERT, call_id);
    return 1;
}

static int
parse_cmce_d_call_proceeding(tetra_bit_reader* r, const mle_ctx* ctx) {
    static const uint8_t k_type2[] = {8, 3, 6}; /* basic service information, call status, notification indicator */
    uint32_t values[3] = {0, 0, 0};
    unsigned present = 0;
    const uint16_t call_id = (uint16_t)tetra_bits_read(r, 14);
    const uint8_t timeout = (uint8_t)tetra_bits_read(r, 3);
    (void)tetra_bits_skip(r, 2); /* hook method selection, simplex/duplex selection */
    if (tetra_bits_present(r)) {
        present = read_type2_elements(r, k_type2, 3, values);
        (void)tetra_bits_skip_type34(r);
    }
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, "D-CALL-PROCEEDING");
    }
    DSD_FPRINTF(stderr, "[TETRA CMCE D-CALL-PROCEEDING] CC=%d call=%u setup_timeout=%u\n", ctx->cc, call_id, timeout);
    tetra_call_event ev;
    DSD_MEMSET(&ev, 0, sizeof ev);
    ev.has = (uint16_t)(type2_present(present, 0) ? TETRA_CALL_HAS_BASIC : 0u);
    ev.basic_service = (uint8_t)values[0];
    cmce_call_event(ctx, &ev, TETRA_CALL_EV_PROCEEDING, call_id);
    return 1;
}

/* Floor control: D-TX GRANTED, D-TX INTERRUPT, D-TX CONTINUE, D-TX WAIT and D-TX CEASED, tables 14.16-14.20. */

typedef struct {
    tetra_cmce_party party; /* transmitting party (D-TX GRANTED and D-TX INTERRUPT) */
    uint16_t call_id;
    uint8_t grant;          /* transmission grant (D-TX GRANTED and D-TX INTERRUPT) */
    uint8_t permission;     /* transmission request permission */
    uint8_t encryption;     /* encryption control (D-TX GRANTED and D-TX INTERRUPT) */
    uint8_t reserved;       /* reserved, set to 0 (D-TX GRANTED and D-TX INTERRUPT) */
    uint8_t continue_value; /* continue (D-TX CONTINUE) */
    uint8_t notification;
    uint8_t notification_valid;
} cmce_floor;

/* The type-1 elements D-TX GRANTED and D-TX INTERRUPT share after the call identifier. */
static void
cmce_read_grant_fields(tetra_bit_reader* r, cmce_floor* f) {
    f->grant = (uint8_t)tetra_bits_read(r, 2);
    f->permission = (uint8_t)tetra_bits_read(r, 1);
    f->encryption = (uint8_t)tetra_bits_read(r, 1);
    f->reserved = (uint8_t)tetra_bits_read(r, 1);
}

/* The optional part: the notification indicator, the transmitting party when @p with_party, then type-3/4. */
static void
cmce_read_floor_optional(tetra_bit_reader* r, cmce_floor* f, int with_party) {
    static const uint8_t k_type2[] = {6}; /* notification indicator */
    uint32_t notification = 0;
    if (!tetra_bits_present(r)) {
        return;
    }
    f->notification_valid = (uint8_t)read_type2_elements(r, k_type2, 1, &notification);
    f->notification = (uint8_t)notification;
    if (with_party && !cmce_read_party_type2(r, &f->party)) {
        return;
    }
    (void)tetra_bits_skip_type34(r);
}

/* The call event of a D-TX GRANTED or D-TX INTERRUPT: its grant, encryption control and transmitting party. */
static void
cmce_floor_event(const mle_ctx* ctx, const cmce_floor* f, uint8_t kind) {
    tetra_call_event ev;
    DSD_MEMSET(&ev, 0, sizeof ev);
    ev.has = (uint16_t)(TETRA_CALL_HAS_GRANT | TETRA_CALL_HAS_ENCRYPTION);
    ev.grant = f->grant;
    ev.encryption = f->encryption;
    if (f->party.ssi_valid) {
        ev.has = (uint16_t)(ev.has | TETRA_CALL_HAS_TALKER);
        ev.talker_ssi = f->party.ssi;
    }
    cmce_call_event(ctx, &ev, kind, f->call_id);
}

static int
parse_cmce_d_tx_granted(tetra_bit_reader* r, const mle_ctx* ctx) {
    cmce_floor f;
    DSD_MEMSET(&f, 0, sizeof f);
    f.call_id = (uint16_t)tetra_bits_read(r, 14);
    cmce_read_grant_fields(r, &f);
    cmce_read_floor_optional(r, &f, 1);
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, "D-TX-GRANTED");
    }
    DSD_FPRINTF(stderr, "[TETRA CMCE D-TX-GRANTED] CC=%d call=%u grant=%u request=%u enc=%u", ctx->cc, f.call_id,
                f.grant, f.permission, f.encryption);
    if (f.party.ssi_valid) {
        DSD_FPRINTF(stderr, " granted_SSI=%u", f.party.ssi);
    }
    if (f.reserved) {
        DSD_FPRINTF(stderr, " reserved=%u", f.reserved);
    }
    cmce_log_reserved_party(&f.party, "party");
    DSD_FPRINTF(stderr, "\n");
    cmce_floor_event(ctx, &f, TETRA_CALL_EV_TX_GRANTED);
    return 1;
}

static int
parse_cmce_d_tx_ceased(tetra_bit_reader* r, const mle_ctx* ctx) {
    cmce_floor f;
    DSD_MEMSET(&f, 0, sizeof f);
    f.call_id = (uint16_t)tetra_bits_read(r, 14);
    f.permission = (uint8_t)tetra_bits_read(r, 1);
    cmce_read_floor_optional(r, &f, 0);
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, "D-TX-CEASED");
    }
    DSD_FPRINTF(stderr, "[TETRA CMCE D-TX-CEASED] CC=%d call=%u request=%u", ctx->cc, f.call_id, f.permission);
    if (f.notification_valid) {
        DSD_FPRINTF(stderr, " notification=%u", f.notification);
    }
    DSD_FPRINTF(stderr, " (floor released)\n");
    /* The floor is released; the assigned traffic channel stays. */
    tetra_call_event ev;
    DSD_MEMSET(&ev, 0, sizeof ev);
    cmce_call_event(ctx, &ev, TETRA_CALL_EV_TX_CEASED, f.call_id);
    return 1;
}

/* D-TX CONTINUE (table 14.17), D-TX INTERRUPT (table 14.19) and D-TX WAIT (table 14.20). */
static int
parse_cmce_tx_event(tetra_bit_reader* r, const mle_ctx* ctx, uint32_t pdu_type, const char* name) {
    cmce_floor f;
    DSD_MEMSET(&f, 0, sizeof f);
    f.call_id = (uint16_t)tetra_bits_read(r, 14);
    if (pdu_type == TETRA_CMCE_D_TX_INTERRUPT) {
        cmce_read_grant_fields(r, &f);
    } else {
        if (pdu_type == TETRA_CMCE_D_TX_CONTINUE) {
            f.continue_value = (uint8_t)tetra_bits_read(r, 1);
        }
        f.permission = (uint8_t)tetra_bits_read(r, 1);
    }
    cmce_read_floor_optional(r, &f, pdu_type == TETRA_CMCE_D_TX_INTERRUPT);
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, name);
    }
    DSD_FPRINTF(stderr, "[TETRA CMCE %s] CC=%d call=%u request=%u notif=%u continue=%u grant=%u enc=%u", name, ctx->cc,
                f.call_id, f.permission, f.notification, f.continue_value, f.grant, f.encryption);
    cmce_log_reserved_party(&f.party, "party");
    DSD_FPRINTF(stderr, "\n");
    if (pdu_type == TETRA_CMCE_D_TX_INTERRUPT) {
        cmce_floor_event(ctx, &f, TETRA_CALL_EV_TX_INTERRUPT);
    } else {
        tetra_call_event ev;
        DSD_MEMSET(&ev, 0, sizeof ev);
        if (pdu_type == TETRA_CMCE_D_TX_CONTINUE) {
            ev.has = (uint16_t)TETRA_CALL_HAS_CONTINUE;
            ev.continue_value = f.continue_value;
        }
        cmce_call_event(ctx, &ev,
                        pdu_type == TETRA_CMCE_D_TX_CONTINUE ? TETRA_CALL_EV_TX_CONTINUE : TETRA_CALL_EV_TX_WAIT,
                        f.call_id);
    }
    return 1;
}

static int
parse_cmce_d_tx_continue(tetra_bit_reader* r, const mle_ctx* ctx) {
    return parse_cmce_tx_event(r, ctx, TETRA_CMCE_D_TX_CONTINUE, "D-TX-CONTINUE");
}

static int
parse_cmce_d_tx_interrupt(tetra_bit_reader* r, const mle_ctx* ctx) {
    return parse_cmce_tx_event(r, ctx, TETRA_CMCE_D_TX_INTERRUPT, "D-TX-INTERRUPT");
}

static int
parse_cmce_d_tx_wait(tetra_bit_reader* r, const mle_ctx* ctx) {
    return parse_cmce_tx_event(r, ctx, TETRA_CMCE_D_TX_WAIT, "D-TX-WAIT");
}

/* D-INFO, table 14.11. */

enum {
    DINFO_NEW_CALL_ID,
    DINFO_TIMEOUT,
    DINFO_SETUP_TIMEOUT,
    DINFO_OWNERSHIP,
    DINFO_MODIFY,
    DINFO_STATUS,
    DINFO_TEMPORARY_ADDRESS,
    DINFO_NOTIFICATION,
    DINFO_POLL_PERCENTAGE,
    DINFO_POLL_NUMBER,
    DINFO_TYPE2_COUNT,
};

static int
parse_cmce_d_info(tetra_bit_reader* r, const mle_ctx* ctx) {
    static const uint8_t k_type2[DINFO_TYPE2_COUNT] = {14, 4, 3, 1, 9, 3, 24, 6, 6, 6};
    uint32_t values[DINFO_TYPE2_COUNT] = {0};
    unsigned present = 0;
    const uint16_t call_id = (uint16_t)tetra_bits_read(r, 14);
    const uint8_t reset = (uint8_t)tetra_bits_read(r, 1);
    const uint8_t poll = (uint8_t)tetra_bits_read(r, 1);
    if (tetra_bits_present(r)) {
        present = read_type2_elements(r, k_type2, DINFO_TYPE2_COUNT, values);
        (void)tetra_bits_skip_type34(r);
    }
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, "D-INFO");
    }
    DSD_FPRINTF(stderr, "[TETRA CMCE D-INFO] CC=%d call=%u reset=%u poll=%u\n", ctx->cc, call_id, reset, poll);
    tetra_call_event ev;
    DSD_MEMSET(&ev, 0, sizeof ev);
    ev.has = (uint16_t)((type2_present(present, DINFO_NEW_CALL_ID) ? TETRA_CALL_HAS_NEW_ID : 0u)
                        | (type2_present(present, DINFO_TIMEOUT) ? TETRA_CALL_HAS_TIMEOUT : 0u));
    ev.new_call_id = (uint16_t)values[DINFO_NEW_CALL_ID];
    ev.timeout = (uint8_t)values[DINFO_TIMEOUT];
    cmce_call_event(ctx, &ev, TETRA_CALL_EV_INFO, call_id);
    return 1;
}

/* D-CALL RESTORE, table 14.6. */

enum {
    RESTORE_NEW_CALL_ID,
    RESTORE_TIMEOUT,
    RESTORE_STATUS,
    RESTORE_MODIFY,
    RESTORE_NOTIFICATION,
    RESTORE_TYPE2_COUNT,
};

static int
cmce_read_call_restore(tetra_bit_reader* r, tetra_cmce_call_restore* c) {
    static const uint8_t k_type2[RESTORE_TYPE2_COUNT] = {14, 4, 3, 9, 6};
    uint32_t v[RESTORE_TYPE2_COUNT] = {0};
    unsigned present = 0;
    c->call_id = (uint16_t)tetra_bits_read(r, 14);
    c->grant = (uint8_t)tetra_bits_read(r, 2);
    c->permission = (uint8_t)tetra_bits_read(r, 1);
    c->reset = (uint8_t)tetra_bits_read(r, 1);
    if (tetra_bits_present(r)) {
        present = read_type2_elements(r, k_type2, RESTORE_TYPE2_COUNT, v);
        (void)tetra_bits_skip_type34(r);
    }
    c->new_call_id = (uint16_t)v[RESTORE_NEW_CALL_ID];
    c->new_call_id_present = type2_present(present, RESTORE_NEW_CALL_ID);
    c->timeout = (uint8_t)v[RESTORE_TIMEOUT];
    c->timeout_present = type2_present(present, RESTORE_TIMEOUT);
    return tetra_bits_ok(r);
}

static void
cmce_report_call_restore(const mle_ctx* ctx, const tetra_cmce_call_restore* c) {
    DSD_FPRINTF(stderr, "[TETRA CMCE D-CALL-RESTORE] CC=%d call=%u grant=%u request=%u reset=%u\n", ctx->cc, c->call_id,
                c->grant, c->permission, c->reset);
    tetra_call_event ev;
    DSD_MEMSET(&ev, 0, sizeof ev);
    ev.has = (uint16_t)(TETRA_CALL_HAS_GRANT | (c->new_call_id_present ? TETRA_CALL_HAS_NEW_ID : 0u)
                        | (c->timeout_present ? TETRA_CALL_HAS_TIMEOUT : 0u));
    ev.grant = c->grant;
    ev.new_call_id = c->new_call_id;
    ev.timeout = c->timeout;
    cmce_call_event(ctx, &ev, TETRA_CALL_EV_RESTORE, c->call_id);
}

static int
parse_cmce_d_call_restore(tetra_bit_reader* r, const mle_ctx* ctx) {
    tetra_cmce_call_restore c;
    DSD_MEMSET(&c, 0, sizeof c);
    if (!cmce_read_call_restore(r, &c)) {
        return cmce_reject(ctx, "D-CALL-RESTORE");
    }
    cmce_report_call_restore(ctx, &c);
    return 1;
}

/* CMCE FUNCTION NOT SUPPORTED, table 14.33. */

static int
parse_cmce_function_not_supported(tetra_bit_reader* r, const mle_ctx* ctx) {
    uint16_t call_id = 0;
    uint8_t extract_bits = 0;
    const uint8_t rejected = (uint8_t)tetra_bits_read(r, 5);
    const uint8_t call_id_present = (uint8_t)tetra_bits_read(r, 1);
    if (call_id_present) {
        call_id = (uint16_t)tetra_bits_read(r, 14);
    }
    const uint8_t pointer = (uint8_t)tetra_bits_read(r, 8);
    if (pointer != 0) { /* a non-zero pointer brings the length and bits of the received PDU extract */
        extract_bits = (uint8_t)tetra_bits_read(r, 8);
        (void)tetra_bits_skip(r, extract_bits);
    }
    if (tetra_bits_present(r)) {
        (void)tetra_bits_skip_type34(r);
    }
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, "FUNCTION-NOT-SUPPORTED");
    }
    DSD_FPRINTF(stderr, "[TETRA CMCE FUNCTION-NOT-SUPPORTED] CC=%d rejected=%u call=%u pointer=%u extract=%u\n",
                ctx->cc, rejected, call_id, pointer, extract_bits);
    return 1;
}

/* D-FACILITY, table 14.10 and Annex E.1.2 tables E.2 to E.4. */

/* A four-bit count of independently encoded SS-PDUs, each an 11-bit length and that many bits, then the O-bit and its
 * type-3/4 chain. The SS type is the first six bits of an SS-PDU. */
static int
parse_cmce_d_facility(tetra_bit_reader* r, const mle_ctx* ctx) {
    uint32_t first_ss_type = 0;
    const uint32_t count = tetra_bits_read(r, 4);
    for (uint32_t i = 0; i < count && tetra_bits_ok(r); i++) {
        const uint32_t length = tetra_bits_read(r, 11);
        if (i == 0 && length >= 6) {
            tetra_bit_reader ss = *r;
            first_ss_type = tetra_bits_read(&ss, 6);
        }
        (void)tetra_bits_skip(r, (int)length);
    }
    if (tetra_bits_present(r)) {
        (void)tetra_bits_skip_type34(r);
    }
    if (!tetra_bits_ok(r)) {
        return cmce_reject(ctx, "D-FACILITY");
    }
    DSD_FPRINTF(stderr, "[TETRA CMCE D-FACILITY] CC=%d ss_pdus=%u first_ss_type=%u\n", ctx->cc, count, first_ss_type);
    return 1;
}

/* SDS (clauses 14.7.1.10 and 29). */

#define SDS_PID_SIMPLE_TEXT           2u
#define SDS_PID_SIMPLE_LOCATION       3u
#define SDS_PID_SIMPLE_IMMEDIATE_TEXT 9u
#define SDS_PID_LIP                   10u
#define SDS_PID_CONCAT                12u
#define SDS_PID_EXTENSION             127u
#define SDS_PID_TEXT                  130u
#define SDS_PID_LOCATION              131u
#define SDS_PID_IMMEDIATE_TEXT        137u
#define SDS_PID_UDH                   138u
#define SDS_PID_CONCAT_TL             140u
#define SDS_PID_EXTENSION_TL          255u

/* Room for one SDS notice: two SSIs, a 24-digit external number, a DM-MS TSI, the longest PID description (a
 * registered assignee), the SDS-TL fields with a 24-digit forward number and the longest delivery status name, and what
 * the user data is (sds_notice()). */
#define SDS_NOTICE_MAX                512

/* Table 29.21 notes 2 and 5: protocol identifiers 128 to 255 use the SDS-TL data transfer service, 0 to 127 do not; an
 * extension value (127, 255) stays in its half (note 7). */
static int
sds_pid_uses_tl(uint32_t pid) {
    return pid >= 128u;
}

/* Table 29.21 note 7: 127 and 255 announce that the next octet completes a 16-bit protocol identifier. */
static int
sds_pid_is_extension(uint32_t pid) {
    return pid == SDS_PID_EXTENSION || pid == SDS_PID_EXTENSION_TL;
}

static int
sds_pid_is_simple_text(uint32_t pid) {
    return pid == SDS_PID_SIMPLE_TEXT || pid == SDS_PID_SIMPLE_IMMEDIATE_TEXT;
}

static int
sds_pid_is_tl_text(uint32_t pid) {
    return pid == SDS_PID_TEXT || pid == SDS_PID_IMMEDIATE_TEXT;
}

static int
sds_pid_is_concat(uint32_t pid) {
    return pid == SDS_PID_CONCAT || pid == SDS_PID_CONCAT_TL;
}

typedef struct {
    uint8_t value;
    const char* name;
} sds_name;

/* The name a table gives @p value; NULL when it names none. */
static const char*
sds_name_of(const sds_name* names, size_t count, uint32_t value) {
    for (size_t i = 0; i < count; i++) {
        if (names[i].value == value) {
            return names[i].name;
        }
    }
    return NULL;
}

/* Table 29.21: the protocol identifiers with a defined application. */
static const sds_name k_sds_pid_names[] = {
    {1, "OTAK"},
    {2, "simple text messaging"},
    {3, "simple location system"},
    {4, "WAP"},
    {5, "WCMP"},
    {6, "M-DMO"},
    {7, "PIN authentication"},
    {8, "end-to-end encrypted"},
    {9, "simple immediate text messaging"},
    {10, "location information protocol"},
    {11, "net assist protocol 2"},
    {12, "concatenated SDS"},
    {13, "DOTAM"},
    {14, "simple AGNSS"},
    {130, "text messaging"},
    {131, "location system"},
    {132, "WAP"},
    {133, "WCMP"},
    {134, "M-DMO"},
    {136, "end-to-end encrypted"},
    {137, "immediate text messaging"},
    {138, "message with user data header"},
    {140, "concatenated SDS"},
    {141, "AGNSS"},
};

/* The registered assignees of the user-defined protocol identifiers (table 29.21 note 4, annex J), from ETSI's public
 * codes registry, sheet "TETRA SDS-TL protocol identifier", as of 2026-12-02. The registry names who holds a value, not
 * which application sent a message. */
static const sds_name k_sds_pid_assignees[] = {
    {0x40, "Teltronic"},
    {0x41, "Nokia"},
    {0x42, "Thales"},
    {0x43, "Tetra MoU"},
    {0x44, "R&S Bick Mobilfunk GmbH"},
    {0x45, "R&S Bick Mobilfunk GmbH"},
    {0x46, "EADS Secure Networks Oy"},
    {0x47, "Funkwerk Security Communications GmbH"},
    {0x48, "Indagon"},
    {0x49, "Thorcom Systems Ltd"},
    {0x4A, "PMR-R&D GmbH"},
    {0x4B, "CECCLI"},
    {0x4C, "Hytera Communications Corporation Limited"},
    {0x4D, "Hytera Communications Corporation Limited"},
    {0x4E, "Hytera Communications Corporation Limited"},
    {0x4F, "Hytera Communications Corporation Limited"},
    {0x50, "Rheinmetall defence GmbH"},
    {0x51, "Federal Agency for Public Safety Radio (BDBOS)"},
    {0x52, "Gina"},
    {0x53, "NAVOCAP"},
    {0xC0, "Teltronic"},
    {0xC1, "Tetra MoU"},
    {0xC2, "EADS Secure Networks Oy"},
    {0xC3, "Tetra Association"},
    {0xC4, "Funkwerk Security Communications GmbH"},
    {0xC5, "Airwave Solutions Ltd"},
    {0xC6, "APD Communications Ltd"},
    {0xC7, "Airwave Solutions Ltd"},
    {0xC8, "Sepura ltd"},
    {0xC9, "Sepura ltd"},
    {0xCA, "Indagon Oy"},
    {0xCB, "Directorate for Emergency Communication"},
    {0xCC, "Federal Agency for Public Safety Radio (BDBOS)"},
    {0xD0, "Rheinmetall defence GmbH"},
    {0xD2, "Sepura ltd"},
    {0xD3, "Sepura ltd"},
    {0xDC, "Motorola AS"},
    {0xDD, "Motorola AS"},
    {0xDE, "Motorola AS"},
    {0xDF, "Motorola AS"},
    {0xE0, "Motorola AS"},
    {0xE1, "TERRAFIX Ltd"},
    {0xE2, "TERRAFIX Ltd"},
    {0xE3, "TERRAFIX Ltd"},
    {0xE6, "Motorola AS"},
    {0xE7, "Hytera Communications Corporation Limited"},
    {0xE8, "Hytera Communications Corporation Limited"},
    {0xE9, "Hytera Communications Corporation Limited"},
    {0xEA, "Hytera Communications Corporation Limited"},
    {0xEC, "Sepura plc"},
    {0xED, "3tc Software Ltd"},
    {0xEE, "3tc Software Ltd"},
    {0xF0, "Motorola AS"},
    {0xF4, "Thorcom Systems Ltd."},
    {0xFA, "Thales UK LTD"},
    {0xFB, "Bavarian State Criminal Police Office"},
};

static int
sds_pid_is_user_defined(uint32_t pid) {
    return (pid >= 64u && pid <= 126u) || (pid >= 192u && pid <= 254u);
}

/* "138 (message with user data header)", "200 (user defined, registered to Sepura ltd)", "0x7F02 (extended)". */
static void
sds_pid_describe(uint32_t pid, int extended, char* out, size_t out_size) {
    if (extended) {
        DSD_SNPRINTF(out, out_size, "0x%04X (extended)", (unsigned)pid);
        return;
    }
    if (sds_pid_is_user_defined(pid)) {
        const char* const owner = sds_name_of(k_sds_pid_assignees, sizeof k_sds_pid_assignees / sizeof(sds_name), pid);
        if (owner) {
            DSD_SNPRINTF(out, out_size, "%u (user defined, registered to %s)", (unsigned)pid, owner);
        } else {
            DSD_SNPRINTF(out, out_size, "%u (user defined)", (unsigned)pid);
        }
        return;
    }
    const char* const name = sds_name_of(k_sds_pid_names, sizeof k_sds_pid_names / sizeof(sds_name), pid);
    DSD_SNPRINTF(out, out_size, "%u (%s)", (unsigned)pid,
                 name ? name : (sds_pid_is_extension(pid) ? "extension" : "reserved"));
}

/* Table 29.16: the delivery status values with a meaning of their own. */
static const sds_name k_sds_delivery_status[] = {
    {0x00, "receipt acknowledged by destination"},
    {0x01, "receipt report acknowledgement"},
    {0x02, "consumed by destination"},
    {0x03, "consumed report acknowledgement"},
    {0x04, "forwarded to external network"},
    {0x05, "sent to group, acknowledgements prevented"},
    {0x06, "concatenation-part receipt acknowledged by destination"},
    {0x20, "congestion, message stored by SwMI"},
    {0x21, "message stored by SwMI"},
    {0x22, "destination not reachable, message stored by SwMI"},
    {0x40, "network overload"},
    {0x41, "service permanently not available on BS"},
    {0x42, "service temporarily not available on BS"},
    {0x43, "source is not authorized for SDS"},
    {0x44, "destination is not authorized for SDS"},
    {0x45, "unknown destination, gateway, or service centre address"},
    {0x46, "unknown forward address"},
    {0x47, "group address with individual service"},
    {0x48, "validity period expired, message not received by far end"},
    {0x49, "validity period expired, message not consumed by far end"},
    {0x4A, "delivery failed"},
    {0x4B, "destination not registered on system"},
    {0x4C, "destination queue full"},
    {0x4D, "message too long for destination or gateway"},
    {0x4E, "destination does not support SDS-TL data transfer service PDUs"},
    {0x4F, "destination host not connected, message discarded"},
    {0x50, "protocol not supported"},
    {0x51, "data coding scheme not supported"},
    {0x52, "destination memory full, message discarded"},
    {0x53, "destination not accepting SDS messages"},
    {0x54, "concatenated message too long"},
    {0x56, "destination address administratively prohibited"},
    {0x57, "can not route to external network"},
    {0x58, "unknown external subscriber number"},
    {0x59, "negative report acknowledgement"},
    {0x5A, "destination not reachable, message delivery failed"},
    {0x5B, "text distribution error, message discarded"},
    {0x5C, "corrupt information element, message discarded"},
    {0x5D, "concatenation entity has not received some of the concatenation parts, message discarded"},
    {0x5E, "destination engaged in another service, message discarded"},
    {0x5F, "destination engaged in another service, message discarded"},
    {0x60, "destination memory full"},
    {0x61, "destination memory available"},
    {0x62, "start pending messages"},
    {0x63, "no pending messages"},
    {0x80, "stop sending"},
    {0x81, "start sending"},
};

/* A delivery status value (table 29.16) by name, or by the class its top three bits give when it has none. */
static const char*
sds_delivery_status_name(uint32_t status) {
    static const char* const k_class[8] = {
        "success, reserved value",
        "temporary error, reserved value",
        "transfer failed, reserved value",
        "flow control, reserved value",
        "user application defined",
        "reserved",
        "reserved",
        "reserved",
    };
    const char* const name =
        sds_name_of(k_sds_delivery_status, sizeof k_sds_delivery_status / sizeof(sds_name), status);
    return name ? name : k_class[(status >> 5) & 7u];
}

/* Append one Unicode scalar value. C0 and C1 controls become a space: radio text must not reach a terminal as an
 * escape sequence (a UTF-8 U+009B is CSI), and table 29.39's LF and CR read as word breaks. The first character that
 * does not fit ends the text. */
static void
sds_text_append(tetra_sds_text* t, uint32_t scalar) {
    char utf8[DSD_UTF8_MAX_BYTES + 1];
    if (t->full) {
        return;
    }
    if (dsd_unicode_scalar_is_control(scalar)) {
        scalar = ' ';
    }
    const size_t n = dsd_utf8_encode_scalar(scalar, utf8, sizeof utf8);
    if ((size_t)t->len + n >= sizeof t->text) {
        t->full = 1;
        return;
    }
    DSD_MEMCPY(t->text + t->len, utf8, n);
    t->len = (uint16_t)(t->len + n);
    t->text[t->len] = '\0';
}

/* Table 29.39, the GSM 7-bit default alphabet, as Unicode. Index 27 is the escape to the extension table. */
static const uint16_t k_gsm7_alphabet[128] = {
    0x0040, 0x00A3, 0x0024, 0x00A5, 0x00E8, 0x00E9, 0x00F9, 0x00EC, 0x00F2, 0x00C7, 0x000A, 0x00D8, 0x00F8,
    0x000D, 0x00C5, 0x00E5, 0x0394, 0x005F, 0x03A6, 0x0393, 0x039B, 0x03A9, 0x03A0, 0x03A8, 0x03A3, 0x0398,
    0x039E, 0x0020, 0x00C6, 0x00E6, 0x00DF, 0x00C9, 0x0020, 0x0021, 0x0022, 0x0023, 0x00A4, 0x0025, 0x0026,
    0x0027, 0x0028, 0x0029, 0x002A, 0x002B, 0x002C, 0x002D, 0x002E, 0x002F, 0x0030, 0x0031, 0x0032, 0x0033,
    0x0034, 0x0035, 0x0036, 0x0037, 0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F, 0x00A1,
    0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047, 0x0048, 0x0049, 0x004A, 0x004B, 0x004C, 0x004D,
    0x004E, 0x004F, 0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057, 0x0058, 0x0059, 0x005A,
    0x00C4, 0x00D6, 0x00D1, 0x00DC, 0x00A7, 0x00BF, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
    0x0068, 0x0069, 0x006A, 0x006B, 0x006C, 0x006D, 0x006E, 0x006F, 0x0070, 0x0071, 0x0072, 0x0073, 0x0074,
    0x0075, 0x0076, 0x0077, 0x0078, 0x0079, 0x007A, 0x00E4, 0x00F6, 0x00F1, 0x00FC, 0x00E0,
};

#define GSM7_ESCAPE 27u

/* The GSM 7-bit extension table (ETSI TS 100 900, which table 29.39 adopts); a code without an extension character
 * shows its default-alphabet character. */
static uint32_t
gsm7_extension(unsigned code) {
    static const uint8_t k_codes[] = {10, 20, 40, 41, 47, 60, 61, 62, 64, 101};
    static const uint16_t k_chars[] = {0x000C, '^', '{', '}', '\\', '[', '~', ']', '|', 0x20AC};
    for (size_t i = 0; i < sizeof k_codes; i++) {
        if (k_codes[i] == code) {
            return k_chars[i];
        }
    }
    return k_gsm7_alphabet[code & 0x7fu];
}

/* Clause 29.5.4.2: septets are packed into octets least significant bit first (tables 29.31 to 29.34) and the octets
 * sent most significant bit first; the spare bits of the last octet are padding. A trailing escape without its
 * extension character shows as U+FFFD. */
static int
sds_decode_gsm7(tetra_bit_reader* r, tetra_sds_text* t) {
    uint32_t acc = 0;
    unsigned acc_bits = 0;
    int escaped = 0;
    if (tetra_bits_left(r) % 8 != 0) {
        return 0;
    }
    while (tetra_bits_left(r) > 0 && !t->full) {
        acc |= tetra_bits_read(r, 8) << acc_bits;
        acc_bits += 8;
        while (acc_bits >= 7) {
            const unsigned septet = acc & 0x7fu;
            acc >>= 7;
            acc_bits -= 7;
            if (!escaped && septet == GSM7_ESCAPE) {
                escaped = 1;
                continue;
            }
            sds_text_append(t, escaped ? gsm7_extension(septet) : k_gsm7_alphabet[septet]);
            escaped = 0;
        }
    }
    if (escaped) {
        sds_text_append(t, DSD_UNICODE_REPLACEMENT);
    }
    return 1;
}

/* UCS-2 with the UTF-16BE extension (clause 29.5.4.1). Surrogate pairs combine; an unpaired half shows as U+FFFD. */
static int
sds_decode_utf16(tetra_bit_reader* r, tetra_sds_text* t) {
    dsd_utf16_decoder decoder;
    uint32_t scalars[DSD_UTF16_MAX_SCALARS_PER_UNIT];
    if (tetra_bits_left(r) % 16 != 0) {
        return 0;
    }
    t->unicode = 1;
    dsd_utf16_decoder_reset(&decoder);
    while (tetra_bits_left(r) > 0 && !t->full) {
        const uint16_t unit = (uint16_t)tetra_bits_read(r, 16);
        const size_t n = dsd_utf16_decoder_push(&decoder, unit, scalars, DSD_UTF16_MAX_SCALARS_PER_UNIT);
        for (size_t i = 0; i < n; i++) {
            sds_text_append(t, scalars[i]);
        }
    }
    if (dsd_utf16_decoder_finish(&decoder, scalars, 1U) > 0U) {
        sds_text_append(t, scalars[0]);
    }
    return 1;
}

/* An 8-bit alphabet of table 29.29 (tetra_sds_charsets.h): each octet maps to Unicode first, so the letters VISCII puts
 * in the C0 range and the PC code pages' graphics in 0x80..0x9F stay letters; sds_text_append() then makes the real
 * controls safe. */
static int
sds_decode_8bit(tetra_bit_reader* r, unsigned coding, tetra_sds_text* t) {
    if (tetra_bits_left(r) % 8 != 0) {
        return 0;
    }
    while (tetra_bits_left(r) > 0 && !t->full) {
        sds_text_append(t, tetra_sds_charset_scalar(coding, (uint8_t)tetra_bits_read(r, 8)));
    }
    return 1;
}

/* Text coding schemes, table 29.29: 0 the GSM 7-bit alphabet, 1 to 25 and 27 8-bit alphabets, 26 UCS-2/UTF-16BE;
 * 28 to 31 reserved, 32 to 126 defined by the user, 127 the extension. */
#define SDS_CODING_GSM7  0u
#define SDS_CODING_UTF16 26u

/* The text from @p r to its end in coding scheme @p coding, appended to @p app's text: TETRA_SDS_CONTENT_TEXT, or
 * TETRA_SDS_CONTENT_TEXT_CODING for a scheme with no decoder here. 0 when the text does not fill whole characters. */
static int
sds_decode_text_body(tetra_bit_reader* r, unsigned coding, tetra_sds_app* app) {
    int ok = 1;
    app->coding = (uint8_t)coding;
    if (coding == SDS_CODING_GSM7) {
        ok = sds_decode_gsm7(r, &app->text);
    } else if (coding == SDS_CODING_UTF16) {
        ok = sds_decode_utf16(r, &app->text);
    } else if (tetra_sds_charset_known(coding)) {
        ok = sds_decode_8bit(r, coding, &app->text);
    } else {
        app->content = TETRA_SDS_CONTENT_TEXT_CODING;
        return 1;
    }
    app->content = TETRA_SDS_CONTENT_TEXT;
    return ok;
}

/* A simple text messaging PDU body (table 29.27) or a text message transfer SDU (table 29.28): the time stamp used
 * flag (reserved for simple text) and the text coding scheme, the time stamp when used and allowed, then the text.
 * 0 when the PDU is malformed. */
static int
sds_decode_text(tetra_bit_reader* r, int timestamp_allowed, tetra_sds_app* app) {
    const uint32_t timestamp_used = tetra_bits_read(r, 1);
    const uint32_t coding = tetra_bits_read(r, 7);
    if (timestamp_allowed && timestamp_used) {
        (void)tetra_bits_skip(r, 24); /* time stamp, table 29.40 */
    }
    if (!tetra_bits_ok(r)) {
        return 0;
    }
    return sds_decode_text_body(r, coding, app);
}

/* Message with User Data Header, clauses 29.5.9 to 29.5.11 and ETSI TS 123 040 clause 9.2.3.24. */

#define SDS_UDH_CONCAT_8BIT  0x00u /* concatenated text, 8-bit reference (table 29.47) */
#define SDS_UDH_CONCAT_16BIT 0x08u /* concatenated text, 16-bit reference */

/* A user data header transfer SDU's header (table 29.45) as walked. */
typedef struct {
    uint16_t reference;
    uint8_t coding;
    uint8_t length;    /* user data header length: octets after the length octet */
    uint8_t malformed; /* an element overran the header, or one octet was left over */
    uint8_t other_ie;  /* the first element other than the two concatenation ones, when other_ie_seen */
    uint8_t other_ie_seen;
    uint8_t concat; /* a valid concatenation element (sds_udh_element()); the last one counts */
    uint8_t wide;   /* ...with a 16-bit reference */
    uint8_t total;
    uint8_t sequence;
} sds_udh;

/* One element of the header: the concatenation elements of their own length are read (TS 123 040 9.2.3.24.1 and
 * 9.2.3.24.8; the 16-bit reference is an integer, most significant octet first, 9.1.2.1), one of another length is
 * ignored, and the first other element is noted. A concatenation element whose total is 0, or whose sequence number is
 * 0 or above the total, is ignored whole (clauses 29.5.11.8 and 29.5.11.9): it replaces no element read before it. */
static void
sds_udh_element(tetra_bit_reader* r, sds_udh* h, uint32_t id, uint32_t length) {
    int wide = 0;
    if (id == SDS_UDH_CONCAT_8BIT && length == 3u) {
        wide = 0;
    } else if (id == SDS_UDH_CONCAT_16BIT && length == 4u) {
        wide = 1;
    } else {
        if (id != SDS_UDH_CONCAT_8BIT && id != SDS_UDH_CONCAT_16BIT && !h->other_ie_seen) {
            h->other_ie_seen = 1;
            h->other_ie = (uint8_t)id;
        }
        (void)tetra_bits_skip(r, (int)(length * 8u));
        return;
    }
    const uint16_t reference = (uint16_t)tetra_bits_read(r, wide ? 16 : 8);
    const uint8_t total = (uint8_t)tetra_bits_read(r, 8);
    const uint8_t sequence = (uint8_t)tetra_bits_read(r, 8);
    if (total == 0u || sequence == 0u || sequence > total) {
        return;
    }
    h->concat = 1;
    h->wide = (uint8_t)wide;
    h->reference = reference;
    h->total = total;
    h->sequence = sequence;
}

/* Read the header of a user data header transfer SDU (table 29.45): time stamp used, text coding scheme, the time stamp
 * when used, the header length, then every element in it (table 29.46). @p r ends at the text. 0 when the header runs
 * past the SDU: the text has no known start. */
static int
sds_read_udh(tetra_bit_reader* r, sds_udh* h) {
    DSD_MEMSET(h, 0, sizeof *h);
    const uint32_t timestamp_used = tetra_bits_read(r, 1);
    h->coding = (uint8_t)tetra_bits_read(r, 7);
    if (timestamp_used) {
        (void)tetra_bits_skip(r, 24); /* time stamp, table 29.40 */
    }
    h->length = (uint8_t)tetra_bits_read(r, 8);
    if (!tetra_bits_ok(r) || (int)h->length * 8 > tetra_bits_left(r)) {
        return 0;
    }
    const int text_pos = r->pos + (int)h->length * 8;
    unsigned remaining = h->length;
    while (remaining > 0u) {
        if (remaining < 2u) {
            h->malformed = 1;
            break;
        }
        const uint32_t id = tetra_bits_read(r, 8);
        const uint32_t length = tetra_bits_read(r, 8);
        remaining -= 2u;
        if (length > remaining) {
            h->malformed = 1;
            break;
        }
        remaining -= length;
        sds_udh_element(r, h, id, length);
    }
    r->pos = text_pos;
    return tetra_bits_ok(r);
}

/* The text after a user data header. GSM 7-bit text: ETSI TS 123 040 9.2.3.24 pads a header that does not end on a
 * septet boundary (counted from the length octet) with fill bits, the TETRA clauses say nothing of them, and the two
 * readings agree only when the header with its length octet is a whole number of septets; otherwise the text is named,
 * not guessed at. */
static int
sds_decode_udh_text(tetra_bit_reader* r, const sds_udh* h, tetra_sds_app* app) {
    app->udh_octets = (uint16_t)(1u + h->length);
    if (h->coding == SDS_CODING_GSM7 && (1u + h->length) % 7u != 0u) {
        if (tetra_bits_left(r) % 8 != 0) {
            return 0; /* either reading packs the septets into whole octets */
        }
        app->coding = h->coding;
        app->content = TETRA_SDS_CONTENT_UDH_7BIT;
        return 1;
    }
    return sds_decode_text_body(r, h->coding, app);
}

/* Whether the text after a user data header fills whole characters of coding scheme @p coding: 16-bit units of
 * UCS-2, octets of an 8-bit alphabet and of 7-bit text (clause 29.5.4.2 packs its septets into octets). A scheme with
 * no decoder here is not checked. */
static int
sds_udh_text_fits(const tetra_bit_reader* r, unsigned coding) {
    const int left = tetra_bits_left(r);
    if (coding == SDS_CODING_UTF16) {
        return left % 16 == 0;
    }
    if (coding == SDS_CODING_GSM7 || tetra_sds_charset_known(coding)) {
        return left % 8 == 0;
    }
    return 1;
}

/* A message with a user data header (PID 138). The header is walked whole and decided once: one that overruns or
 * leaves an octet over is malformed and named. A valid concatenation element of more than one part makes the message a
 * part, whatever else the header holds: its text is checked to fill whole characters now and decoded only once every
 * part is there, and a segment that differs from one already held under its number discards the message
 * (sds_concat_store_part()). Inside a message concatenated with PID 12 or 140 (@p nested) such a part is named, never
 * reassembled again. A header holding any element besides the concatenation ones is not decoded (such an element can
 * make the payload something other than text: an application port, WCMP, compression, a national language table) and
 * names the message. A concatenation element with a total of 0, or a sequence number of 0 or above the total, is
 * ignored (sds_udh_element()): with no other, the message is a single one, like 1 of 1. */
static int
sds_decode_udh(tetra_bit_reader* r, int nested, tetra_sds_app* app) {
    sds_udh h;
    if (!sds_read_udh(r, &h)) {
        return 0;
    }
    app->udh_octets = (uint16_t)(1u + h.length);
    app->coding = h.coding;
    if (h.malformed) {
        app->content = TETRA_SDS_CONTENT_UDH_MALFORMED;
        return 1;
    }
    const int part = h.concat && h.total >= 2u;
    if (h.concat && !part) { /* 1 of 1: its reference still names a message (sds_concat_forget()) */
        app->udh_reference = h.reference;
        app->udh_wide = h.wide;
        app->udh_total = 1;
        app->udh_sequence = 1;
    }
    if (part && !nested) {
        app->content = TETRA_SDS_CONTENT_UDH_PART;
        app->udh_reference = h.reference;
        app->udh_wide = h.wide;
        app->udh_total = h.total;
        app->udh_sequence = h.sequence;
        return h.other_ie_seen || sds_udh_text_fits(r, h.coding);
    }
    if (h.other_ie_seen) {
        app->content = TETRA_SDS_CONTENT_UDH_IE;
        app->udh_ie = h.other_ie;
        return 1;
    }
    if (part) {
        app->content = TETRA_SDS_CONTENT_UDH_NESTED;
        return 1;
    }
    return sds_decode_udh_text(r, &h, app);
}

/* The application SDU under protocol identifier @p pid, from @p r to its end: text (PIDs 2, 9, 130, 137), a LIP PDU
 * (10), location system data (3, 131: its coding scheme, table 29.44), a message with a user data header (138);
 * anything else, and an extended PID, is named by its PID alone. 0 when the SDU is malformed. */
static int
sds_decode_application(tetra_bit_reader* r, uint32_t pid, int extended, int nested, tetra_sds_app* app) {
    app->payload_pos = r->pos;
    app->payload_bits = tetra_bits_left(r);
    if (extended) {
        return 1;
    }
    if (sds_pid_is_simple_text(pid)) {
        return sds_decode_text(r, 0, app);
    }
    if (sds_pid_is_tl_text(pid)) {
        return sds_decode_text(r, 1, app);
    }
    if (pid == SDS_PID_LIP) {
        app->content = TETRA_SDS_CONTENT_LIP;
        return 1;
    }
    if (pid == SDS_PID_SIMPLE_LOCATION || pid == SDS_PID_LOCATION) {
        app->coding = (uint8_t)tetra_bits_read(r, 8);
        app->content = TETRA_SDS_CONTENT_LOCATION;
        return tetra_bits_ok(r);
    }
    if (pid == SDS_PID_UDH) {
        return sds_decode_udh(r, nested, app);
    }
    return 1;
}

/* The reassembly of a concatenated message (table 29.60, or a user data header's concatenation element): how many
 * parts it holds now, whether this part completed or repeated it, and the reassembled message once complete. */
typedef struct {
    uint8_t* assembled;
    int assembled_bits;
    dsd_position_origin origin; /* where the message's first part to arrive was received, when complete */
    uint16_t part_bits[255];    /* each part's length, in sequence order, when complete (the user data header
                                   segments are decoded one by one) */
    uint16_t assembled_pid;     /* the payload PID part 1 named (16 bits when extended); 138 for a user data header */
    uint8_t pid_known;          /* ...once part 1 has arrived */
    uint16_t reference;         /* this part's concatenation reference, total and number, as received (the decoded */
    uint8_t total;              /* message replaces the part's own fields when it completes) */
    uint8_t sequence;
    uint8_t scheme; /* SDS_SCHEME_* */
    uint8_t received;
    uint8_t parts;    /* parts in the message, when complete */
    uint8_t complete; /* this part completed the message */
    uint8_t duplicate;
    uint8_t unresolved; /* the part names no addressed party, so it was not assembled */
} sds_concat_status;

/* Concatenated SDS reassembly: clause 29.5.14 (PIDs 12 and 140) and clauses 29.5.10 and 29.5.11 (PID 138). */

#define SDS_CONCAT_CONTEXTS        4
#define SDS_CONCAT_PARTS           255
#define SDS_CONCAT_PART_BITS       2047
#define SDS_CONCAT_PART_BYTES      ((SDS_CONCAT_PART_BITS + 7) / 8)
#define SDS_CONCAT_TIMEOUT_MS      300000u

/* The network of a calling party of type 1 while the decoder knows none: no 24-bit calling party extension equals it. */
#define SDS_CONCAT_NETWORK_UNKNOWN 0xFFFFFFFFu

/* How a message is concatenated: each scheme numbers its messages on its own, so a reference in one never matches the
 * same number in another. */
enum {
    SDS_SCHEME_PID12 = 0,  /* concatenation without SDS-TL (PID 12) */
    SDS_SCHEME_PID140 = 1, /* concatenation with SDS-TL (PID 140) */
    SDS_SCHEME_UDH8 = 2,   /* a user data header's concatenation element, 8-bit reference */
    SDS_SCHEME_UDH16 = 3,  /* ...16-bit reference */
};

/* The calling party a concatenated message comes from, as its TETRA subscriber identity: the SSI with the MCC and MNC
 * of its network (table 14.44), which a calling party of type 2 (TSI, table 14.43) carries as its extension and one of
 * type 1 (SSI) leaves to the current network (EN 300 392-2 clause 14.2.3). Two senders that share an SSI are kept apart;
 * one sender is one, whether it names its network or not. The reserved types never reach the reassembly. */
typedef struct {
    uint32_t ssi;
    uint32_t network; /* country code (10 bits) and network code (14 bits), as the extension holds them */
    uint8_t type;     /* 1 for an SSI or TSI calling party */
} sds_concat_sender;

/* The party a concatenation part is addressed to: the identity its MAC PDU names in the clear and its identity space
 * (tetra_calls_addressed_party(): an SSI, an SMI or a USSI). A message's parts are its sender's to one party: parts of
 * two messages that share a sender and reference but go to two parties -- an SMI and an SSI of one value among them --
 * are never assembled into one. A part that names no party is never assembled (sds_reassemble()). */
typedef struct {
    uint32_t value;
    uint8_t space; /* tetra_calls_party */
} sds_concat_party;

/* The rest of a part's addressing, as received (clause 29.3.1): the external subscriber number that amends the calling
 * party behind a gateway, the DM-MS address of the destination behind a DM gateway, and the SDS-TL forward address (the
 * original source of a message relayed by a storing/forwarding entity). Two originators behind one relay, or two DM-MS
 * behind one gateway, are two parties; one originator reaching the target through two relays is split, the safe side.
 * Zeroed before it is filled, so a field a part does not carry compares equal (sds_concat_same_route()). */
typedef struct {
    char external[25];
    char forward_external[25];
    uint32_t dmms_ssi;
    uint32_t dmms_extension;
    uint32_t forward_ssi;
    uint32_t forward_extension;
    uint8_t external_valid;
    uint8_t dmms_valid;
    uint8_t dmms_tsi;
    uint8_t forward_valid;
    uint8_t forward_type;
    uint8_t forward_sna;
} sds_concat_route;

/* One message being reassembled; the parts are stored packed, MSB first. */
typedef struct {
    uint64_t updated_ms;        /* decode-clock time of the last accepted part */
    dsd_position_origin origin; /* the reception the first part to arrive came from (dsd_position_origin_capture()) */
    sds_concat_sender src;
    sds_concat_party dst;
    sds_concat_route route;
    uint16_t part_bits[SDS_CONCAT_PARTS];
    uint16_t reference;
    uint16_t payload_pid;
    uint8_t valid;
    uint8_t scheme; /* SDS_SCHEME_* */
    uint8_t total;
    uint8_t received_count;
    uint8_t payload_pid_known;
    uint8_t received[(SDS_CONCAT_PARTS + 7) / 8];
    uint8_t data[SDS_CONCAT_PARTS][SDS_CONCAT_PART_BYTES];
} sds_concat_ctx;

struct tetra_sds_concat_store {
    sds_concat_ctx ctx[SDS_CONCAT_CONTEXTS];
};

/* One concatenation part as received. */
typedef struct {
    tetra_bit_reader data; /* the part's user data: for a user data header, its whole SDU from the time stamp flag */
    sds_concat_sender src;
    sds_concat_party dst;
    sds_concat_route route;
    int payload_pid; /* -1 except in part 1 */
    uint16_t reference;
    uint8_t scheme;
    uint8_t total;
    uint8_t sequence;
} sds_concat_part;

enum { SDS_CONCAT_REJECTED = -1, SDS_CONCAT_PENDING = 0, SDS_CONCAT_COMPLETE = 1, SDS_CONCAT_DUPLICATE = 2 };

static struct tetra_sds_concat_store*
sds_concat_store(tetra_state_t* ts) {
    if (!ts->sds_concat) {
        ts->sds_concat = (struct tetra_sds_concat_store*)calloc(1, sizeof(*ts->sds_concat));
    }
    return ts->sds_concat;
}

static int
sds_concat_has_part(const sds_concat_ctx* c, unsigned index) {
    return (c->received[index >> 3] >> (index & 7u)) & 1u;
}

static void
sds_concat_clear(sds_concat_ctx* c) {
    DSD_MEMSET(c, 0, sizeof(*c));
}

static int
sds_concat_same_sender(const sds_concat_sender* a, const sds_concat_sender* b) {
    return a->type == b->type && a->ssi == b->ssi && a->network == b->network;
}

static int
sds_concat_same_party(const sds_concat_party* a, const sds_concat_party* b) {
    return a->space == b->space && a->value == b->value;
}

static int
sds_concat_same_route(const sds_concat_route* a, const sds_concat_route* b) {
    return a->external_valid == b->external_valid && strcmp(a->external, b->external) == 0
           && a->dmms_valid == b->dmms_valid && a->dmms_tsi == b->dmms_tsi && a->dmms_ssi == b->dmms_ssi
           && a->dmms_extension == b->dmms_extension && a->forward_valid == b->forward_valid
           && a->forward_type == b->forward_type && a->forward_ssi == b->forward_ssi
           && a->forward_extension == b->forward_extension && a->forward_sna == b->forward_sna
           && strcmp(a->forward_external, b->forward_external) == 0;
}

/* The same message: sender, addressed party, the rest of the addressing, scheme and reference. The part count is not
 * part of it: a part that counts another total discards the message (sds_concat_store_part()). */
static int
sds_concat_matches(const sds_concat_ctx* c, const sds_concat_part* part) {
    return c->valid && sds_concat_same_sender(&c->src, &part->src) && sds_concat_same_party(&c->dst, &part->dst)
           && sds_concat_same_route(&c->route, &part->route) && c->reference == part->reference
           && c->scheme == part->scheme;
}

/* The context collecting @p part's message (sds_concat_matches()): the matching one, else a free one, else the
 * stalest. Contexts idle for longer than SDS_CONCAT_TIMEOUT_MS are dropped on the way, and so are those begun on
 * another reception (a retune, a trunk-scan target switch or a received identity change since their first part):
 * their parts are another reception's message, which a part heard now never completes. */
static int
sds_concat_stale(const dsd_state* state, const sds_concat_ctx* c, uint64_t now_ms) {
    return c->valid
           && (now_ms - c->updated_ms > SDS_CONCAT_TIMEOUT_MS
               || (c->received_count > 0 && !dsd_position_origin_matches(state, &c->origin)));
}

static sds_concat_ctx*
sds_concat_find(const dsd_state* state, struct tetra_sds_concat_store* store, const sds_concat_part* part,
                uint64_t now_ms) {
    sds_concat_ctx* free_ctx = NULL;
    sds_concat_ctx* oldest = &store->ctx[0];
    for (unsigned i = 0; i < SDS_CONCAT_CONTEXTS; i++) {
        sds_concat_ctx* c = &store->ctx[i];
        if (sds_concat_stale(state, c, now_ms)) {
            sds_concat_clear(c);
        }
        if (sds_concat_matches(c, part)) {
            return c;
        }
        if (!c->valid && !free_ctx) {
            free_ctx = c;
        }
        if (c->valid && c->updated_ms < oldest->updated_ms) {
            oldest = c;
        }
    }
    sds_concat_ctx* c = free_ctx ? free_ctx : oldest;
    sds_concat_clear(c);
    c->valid = 1;
    c->src = part->src;
    c->dst = part->dst;
    c->route = part->route;
    c->reference = part->reference;
    c->scheme = part->scheme;
    c->total = part->total;
    return c;
}

/* Unpack the complete message into one bit per byte, parts in sequence order, and note each part's length in
 * @p part_bits. NULL when out of memory. */
static uint8_t*
sds_concat_assemble(const sds_concat_ctx* c, int* nbits, uint16_t* part_bits) {
    unsigned total_bits = 0;
    for (unsigned i = 0; i < c->total; i++) {
        total_bits += c->part_bits[i];
        part_bits[i] = c->part_bits[i];
    }
    uint8_t* out = (uint8_t*)malloc(total_bits > 0 ? total_bits : 1u);
    if (!out) {
        return NULL;
    }
    unsigned pos = 0;
    for (unsigned i = 0; i < c->total; i++) {
        for (unsigned bit = 0; bit < c->part_bits[i] && pos < total_bits; bit++) {
            out[pos++] = (uint8_t)((c->data[i][bit >> 3] >> (7u - (bit & 7u))) & 1u);
        }
    }
    *nbits = (int)pos;
    return out;
}

/* Store one part. An identical repeat is a duplicate; a different part under the same sequence number, or a changed
 * part count, discards the whole message. Part 1 is identical only with its payload PID too: the PID says what the
 * whole message is (a LIP PDU under PID 10), so a part 1 of the same bits under another PID is another message's. */
static int
sds_concat_store_part(sds_concat_ctx* c, const sds_concat_part* part) {
    uint8_t packed[SDS_CONCAT_PART_BYTES];
    tetra_bit_reader data = part->data;
    const int part_bits = tetra_bits_left(&data);
    const unsigned index = part->sequence - 1u;
    DSD_MEMSET(packed, 0, sizeof packed);
    for (int i = 0; i < part_bits; i++) {
        packed[i >> 3] = (uint8_t)(packed[i >> 3] | (tetra_bits_read(&data, 1) << (7 - (i & 7))));
    }
    if (c->total != part->total) {
        sds_concat_clear(c);
        return SDS_CONCAT_REJECTED;
    }
    if (sds_concat_has_part(c, index)) {
        if (c->part_bits[index] != (uint16_t)part_bits || memcmp(c->data[index], packed, sizeof packed) != 0
            || (part->sequence == 1 && (int)c->payload_pid != part->payload_pid)) {
            sds_concat_clear(c);
            return SDS_CONCAT_REJECTED;
        }
        return SDS_CONCAT_DUPLICATE;
    }
    DSD_MEMCPY(c->data[index], packed, sizeof packed);
    c->part_bits[index] = (uint16_t)part_bits;
    c->received[index >> 3] = (uint8_t)(c->received[index >> 3] | (1u << (index & 7u)));
    c->received_count++;
    if (part->sequence == 1) {
        c->payload_pid = (uint16_t)part->payload_pid;
        c->payload_pid_known = 1;
    }
    return SDS_CONCAT_PENDING;
}

void
tetra_mle_forget_reassembly(dsd_state* state) {
    tetra_state_t* const ts = tetra_st_existing(state);
    if (ts && ts->sds_concat) {
        for (unsigned i = 0; i < SDS_CONCAT_CONTEXTS; i++) {
            sds_concat_clear(&ts->sds_concat->ctx[i]);
        }
    }
}

/* Add one well-formed part to the reassembly of @p ctx's TETRA state and report the message state in @p status. A
 * message's first part to arrive notes the reception it came from, which a complete message keeps; a part heard on
 * another reception starts the message over (sds_concat_find()), so the parts of one message all come from one
 * reception. */
static int
sds_concat_submit(const mle_ctx* ctx, const sds_concat_part* part, sds_concat_status* status) {
    struct tetra_sds_concat_store* store = sds_concat_store(ctx->ts);
    if (!store) {
        return SDS_CONCAT_REJECTED;
    }
    const uint64_t now_ms = dsd_decode_now_mono_ms();
    sds_concat_ctx* c = sds_concat_find(ctx->state, store, part, now_ms);
    if (c->received_count == 0) {
        /* The part's own reception: a part rebuilt from MAC fragments came from its first fragment's. */
        if (ctx->sdu && ctx->sdu->origin) {
            c->origin = *ctx->sdu->origin;
        } else {
            dsd_position_origin_capture(ctx->opts, ctx->state, &c->origin);
        }
    }
    c->updated_ms = now_ms;
    const int result = sds_concat_store_part(c, part);
    status->received = c->received_count;
    status->assembled_pid = c->payload_pid;
    status->pid_known = c->payload_pid_known;
    if (result != SDS_CONCAT_PENDING || c->received_count != c->total || !c->payload_pid_known) {
        return result;
    }
    status->assembled = sds_concat_assemble(c, &status->assembled_bits, status->part_bits);
    status->assembled_pid = c->payload_pid;
    status->parts = c->total;
    status->origin = c->origin;
    sds_concat_clear(c);
    return status->assembled ? SDS_CONCAT_COMPLETE : SDS_CONCAT_REJECTED;
}

/* SDS-TL, clause 29.4. */

static const char k_sds_digits[] = "0123456789*#+"; /* table 14.59; 13 to 15 are reserved */

/* External subscriber number digits (table 14.59) of an SDS-TL forward address (tables 29.12 and 29.14): a count octet
 * (1 to 24), the digits, and a zero dummy digit after an odd count. */
static void
sds_read_external_number(tetra_bit_reader* r, char* out, size_t out_size) {
    const uint32_t digits = tetra_bits_read(r, 8);
    if (digits == 0 || digits > 24 || digits >= out_size) {
        bits_reject(r);
        return;
    }
    for (uint32_t i = 0; i < digits; i++) {
        const uint32_t value = tetra_bits_read(r, 4);
        if (value > 12) {
            bits_reject(r);
            return;
        }
        out[i] = k_sds_digits[value];
    }
    out[digits] = '\0';
    if ((digits & 1u) != 0 && tetra_bits_read(r, 4) != 0) {
        bits_reject(r);
    }
}

/* Storage/forward control information (tables 29.12 and 29.14): validity period, forward address type (table 29.18)
 * and the address it selects; type 7 says no address follows. */
static void
sds_read_forward_address(tetra_bit_reader* r, tetra_sds_tl* h) {
    h->validity_period = (uint8_t)tetra_bits_read(r, 5);
    h->forward_type = (uint8_t)tetra_bits_read(r, 3);
    switch (h->forward_type) {
        case TETRA_SDS_FORWARD_SNA: h->forward_sna = (uint8_t)tetra_bits_read(r, 8); break;
        case TETRA_SDS_FORWARD_SSI: h->forward_ssi = tetra_bits_read(r, 24); break;
        case TETRA_SDS_FORWARD_TSI:
            h->forward_ssi = tetra_bits_read(r, 24);
            h->forward_extension = tetra_bits_read(r, 24);
            break;
        case TETRA_SDS_FORWARD_EXTERNAL:
            sds_read_external_number(r, h->forward_external, sizeof h->forward_external);
            break;
        case TETRA_SDS_FORWARD_NONE: return;
        default: bits_reject(r); return;
    }
    h->forward_valid = (uint8_t)tetra_bits_ok(r);
}

/* The SDS-TL header after the protocol identifier (table 29.20): SDS-TRANSFER, SDS-REPORT or SDS-ACK. Message types 3
 * to 7 are reserved and 8 to 15 defined by the application: their type is kept and nothing more is read. 0 when the
 * header does not fit. */
static int
sds_read_tl_header(tetra_bit_reader* r, tetra_sds_tl* h) {
    const uint32_t type = tetra_bits_read(r, 4);
    h->message_type = (uint8_t)type;
    if (type > TETRA_SDS_TL_ACK) {
        return tetra_bits_ok(r);
    }
    h->reference_valid = 1;
    if (type == TETRA_SDS_TL_ACK) {
        (void)tetra_bits_skip(r, 4); /* reserved */
        h->status = (uint8_t)tetra_bits_read(r, 8);
        h->reference = (uint8_t)tetra_bits_read(r, 8);
        return tetra_bits_ok(r);
    }
    /* TRANSFER: delivery report request, service selection; REPORT: acknowledgement required, reserved. */
    (void)tetra_bits_skip(r, 3);
    h->storage_forward = (uint8_t)tetra_bits_read(r, 1);
    if (type == TETRA_SDS_TL_REPORT) {
        h->status = (uint8_t)tetra_bits_read(r, 8);
    }
    h->reference = (uint8_t)tetra_bits_read(r, 8);
    if (h->storage_forward) {
        sds_read_forward_address(r, h);
    }
    return tetra_bits_ok(r);
}

/* A protocol identifier (table 29.21): one octet, or the extension escape (127, 255) and the octet that completes a
 * 16-bit one (note 7). @p uses_tl: the SDS-TL header follows (128 to 255, notes 2 and 5). */
static int
sds_read_pid(tetra_bit_reader* r, uint16_t* pid, uint8_t* extended, int* uses_tl) {
    const uint32_t first = tetra_bits_read(r, 8);
    *uses_tl = sds_pid_uses_tl(first);
    *extended = (uint8_t)sds_pid_is_extension(first);
    *pid = (uint16_t)(*extended ? ((first << 8) | tetra_bits_read(r, 8)) : first);
    return tetra_bits_ok(r);
}

/* Concatenation control (table 29.60) and, in part 1, the PID of the user payload; then the part's user data. A part
 * is malformed when its count or number is out of range, or when part 1 names a concatenation PID again. */
static void
sds_read_concat_control(tetra_bit_reader* r, tetra_sds_concat_part* part) {
    if (tetra_bits_read(r, 3) != 0) { /* concatenation control PDU type: only transfer is defined (table 29.61) */
        bits_reject(r);
        return;
    }
    const uint32_t extended = tetra_bits_read(r, 1);
    const uint32_t extension = extended ? tetra_bits_read(r, 8) : 0;
    part->reference = (uint16_t)((extension << 4) | tetra_bits_read(r, 4));
    part->total = (uint8_t)tetra_bits_read(r, 8);
    part->sequence = (uint8_t)tetra_bits_read(r, 8);
    part->payload_pid = -1;
    if (part->sequence == 1) {
        uint16_t pid = 0;
        uint8_t pid_extended = 0;
        int uses_tl = 0;
        (void)sds_read_pid(r, &pid, &pid_extended, &uses_tl);
        part->payload_pid = (int)pid;
        if (!pid_extended && sds_pid_is_concat(pid)) {
            bits_reject(r);
        }
    }
    part->data_pos = r->pos;
    part->data_bits = tetra_bits_left(r);
    if (part->total < 2 || part->sequence == 0 || part->sequence > part->total
        || part->data_bits > SDS_CONCAT_PART_BITS) {
        bits_reject(r);
    }
}

/* A concatenation part (tables 29.62 and 29.63) of the message under @p pid (12 or 140; under 140 only an
 * SDS-TRANSFER reaches here). */
static int
sds_decode_concat(tetra_bit_reader* ud, uint32_t pid, tetra_sds_data* d) {
    sds_read_concat_control(ud, &d->concat);
    d->concat.with_transport = (uint8_t)(pid == SDS_PID_CONCAT_TL);
    d->concat_present = 1;
    return tetra_bits_ok(ud);
}

/* User defined data-4 (short data type identifier 3): the protocol identifier, mandatory (clause 14.8.52), the SDS-TL
 * header for the PIDs that use it, then the application. An SDS-REPORT (with optional user data, table 29.12) or
 * SDS-ACK (which ends at its reference, table 29.11) is a report for every SDS-TL PID, and a reserved or
 * application-defined SDS-TL type carries nothing this decoder reads. */
static int
sds_decode_user_data(tetra_bit_reader* ud, tetra_sds_data* d) {
    int uses_tl = 0;
    if (tetra_bits_left(ud) < 8 || !sds_read_pid(ud, &d->pid, &d->pid_extended, &uses_tl)) {
        return 0;
    }
    d->pid_present = 1;
    if (uses_tl && !sds_read_tl_header(ud, &d->tl)) {
        return 0;
    }
    d->payload_pos = ud->pos;
    d->payload_bits = tetra_bits_left(ud);
    if (uses_tl && d->tl.message_type != TETRA_SDS_TL_TRANSFER) {
        return d->tl.message_type != TETRA_SDS_TL_ACK || d->payload_bits == 0;
    }
    if (!d->pid_extended && sds_pid_is_concat(d->pid)) {
        return sds_decode_concat(ud, d->pid, d);
    }
    return sds_decode_application(ud, d->pid, d->pid_extended, 0, &d->app);
}

/* Type-3 elements of D-SDS-DATA (table 14.86). */
#define SDS_T3_EXTERNAL_NUMBER 2u
#define SDS_T3_DM_MS_ADDRESS   6u

/* The CMCE external subscriber number (clause 14.8.20), which amends the calling party: as many digits of table 14.59
 * as the element's length over four, with no count octet and no dummy digit (unlike sds_read_external_number()). An
 * element that occurs again must name the same number: two numbers leave the calling party unknown. */
static void
sds_read_cmce_external_number(tetra_bit_reader* r, uint32_t length, tetra_sds_address* a) {
    char number[sizeof a->external];
    const uint32_t digits = length / 4u;
    if (length % 4u != 0u || digits > 24u) {
        bits_reject(r);
        return;
    }
    for (uint32_t i = 0; i < digits; i++) {
        const uint32_t value = tetra_bits_read(r, 4);
        if (value > 12u) {
            bits_reject(r);
            return;
        }
        number[i] = k_sds_digits[value];
    }
    number[digits] = '\0';
    if (!tetra_bits_ok(r) || (a->external_valid && strcmp(a->external, number) != 0)) {
        bits_reject(r);
        return;
    }
    DSD_MEMCPY(a->external, number, digits + 1u);
    a->external_valid = 1;
}

/* The DM-MS address (EN 300 396-5 tables B.19 and B.20), the destination behind a DM gateway: its type bit, the SSI
 * and, for a TSI, the extension; 25 or 49 bits. An element that occurs again must name the same address. */
static void
sds_read_dmms_address(tetra_bit_reader* r, uint32_t length, tetra_sds_address* a) {
    const uint8_t tsi = (uint8_t)tetra_bits_read(r, 1);
    if (length != (tsi ? 49u : 25u)) {
        bits_reject(r);
        return;
    }
    const uint32_t ssi = tetra_bits_read(r, 24);
    const uint32_t extension = tsi ? tetra_bits_read(r, 24) : 0u;
    if (!tetra_bits_ok(r)
        || (a->dmms_valid && (a->dmms_tsi != tsi || a->dmms_ssi != ssi || a->dmms_extension != extension))) {
        bits_reject(r);
        return;
    }
    a->dmms_tsi = tsi;
    a->dmms_ssi = ssi;
    a->dmms_extension = extension;
    a->dmms_valid = 1;
}

/* The type-3 elements of D-SDS-DATA and D-STATUS (Annex E.1.1: an M-bit, the identifier, an 11-bit length, the
 * element): the external subscriber number and the DM-MS address are read, every time they occur, the others skipped.
 * An element whose content does not fill its length exactly is malformed. */
static void
sds_read_type3(tetra_bit_reader* r, tetra_sds_address* a) {
    while (tetra_bits_read(r, 1) != 0) {
        const uint32_t id = tetra_bits_read(r, 4);
        const uint32_t length = tetra_bits_read(r, 11);
        if (!tetra_bits_ok(r) || length == 0 || (int)length > tetra_bits_left(r)) {
            bits_reject(r);
            return;
        }
        const int end = r->pos + (int)length;
        if (id == SDS_T3_EXTERNAL_NUMBER) {
            sds_read_cmce_external_number(r, length, a);
        } else if (id == SDS_T3_DM_MS_ADDRESS) {
            sds_read_dmms_address(r, length, a);
        } else {
            (void)tetra_bits_skip(r, (int)length);
        }
        if (tetra_bits_ok(r) && r->pos != end) {
            bits_reject(r);
        }
    }
}

/* What every D-SDS-DATA holds after its calling party address, however long that is: the short data type identifier,
 * at least user defined data-1 (16 bits) and the O-bit (table 14.13). */
#define SDS_DATA_MIN_REST_BITS (2 + 16 + 1)

/* D-SDS-DATA (table 14.13): calling party, short data type identifier and user data, the type-3 elements, then the
 * user data decoded. A reserved calling party type (table 14.43) announces an address of no known length, so nothing
 * after it can be placed: the PDU decodes as far as that type, and is complete only when it still has room for the
 * shortest rest a D-SDS-DATA can have. */
static int
sds_decode_data(tetra_bit_reader* r, tetra_sds_data* d) {
    static const int k_fixed_bits[3] = {16, 32, 64}; /* user defined data-1 to -3 */
    d->tl.message_type = TETRA_SDS_TL_NONE;
    d->calling.type = (uint8_t)tetra_bits_read(r, 2);
    if (!tetra_bits_ok(r)) {
        return 0;
    }
    cmce_read_party_address(r, &d->calling);
    if (d->calling.reserved_type) {
        return tetra_bits_left(r) >= SDS_DATA_MIN_REST_BITS;
    }
    d->sdti = (uint8_t)tetra_bits_read(r, 2);
    d->data_bits = d->sdti < 3 ? k_fixed_bits[d->sdti] : (int)tetra_bits_read(r, 11);
    const int data_pos = r->pos;
    (void)tetra_bits_skip(r, d->data_bits);
    if (tetra_bits_present(r)) { /* no type-2 elements: type-3 elements follow at once */
        sds_read_type3(r, &d->addr);
    }
    if (!tetra_bits_ok(r)) {
        return 0;
    }
    tetra_bit_reader ud = tetra_bits_reader(r->bits, data_pos + d->data_bits, data_pos);
    if (d->sdti == 0) {
        d->short_data = (uint16_t)tetra_bits_read(&ud, 16);
    } else if (d->sdti == 3) {
        return sds_decode_user_data(&ud, d);
    }
    return 1;
}

/* What every D-STATUS holds after its calling party address: the pre-coded status and the O-bit (table 14.14). */
#define SDS_STATUS_MIN_REST_BITS (16 + 1)

/* D-STATUS (table 14.14): calling party, pre-coded status and the type-3 addressing (sds_read_type3()). A reserved
 * calling party type leaves the status at an unknown place: the PDU decodes as far as that type, as a D-SDS-DATA does
 * (sds_decode_data()). */
static int
sds_decode_status(tetra_bit_reader* r, tetra_cmce_status* st) {
    st->calling.type = (uint8_t)tetra_bits_read(r, 2);
    if (!tetra_bits_ok(r)) {
        return 0;
    }
    cmce_read_party_address(r, &st->calling);
    if (st->calling.reserved_type) {
        return tetra_bits_left(r) >= SDS_STATUS_MIN_REST_BITS;
    }
    st->status = (uint16_t)tetra_bits_read(r, 16);
    if (tetra_bits_present(r)) { /* no type-2 elements: type-3 elements follow at once */
        sds_read_type3(r, &st->addr);
    }
    /* Table 29.13: a pre-coded status starting 011111 is an SDS-TL SDS-SHORT REPORT. */
    if ((st->status >> 10) == 0x1fu) {
        st->short_report = 1;
        st->short_report_type = (uint8_t)((st->status >> 8) & 3u);
        st->short_report_msg_ref = (uint8_t)st->status;
    }
    return tetra_bits_ok(r);
}

int
tetra_sds_decode(const uint8_t* bits, int nbits, tetra_sds_pdu* out) {
    if (!out) {
        return 0;
    }
    DSD_MEMSET(out, 0, sizeof *out);
    tetra_bit_reader r = tetra_bits_reader(bits, nbits, 0);
    if (tetra_bits_read(&r, 3) != TETRA_MLE_PD_CMCE) {
        return 0;
    }
    out->type = (uint8_t)tetra_bits_read(&r, 5);
    if (!tetra_bits_ok(&r)) {
        return 0;
    }
    if (out->type == TETRA_CMCE_D_STATUS) {
        return sds_decode_status(&r, &out->status);
    }
    return out->type == TETRA_CMCE_D_SDS_DATA && sds_decode_data(&r, &out->data);
}

/* Acting on a complete D-SDS-DATA. */

/* The sender of @p calling's concatenation part, in the network the decoder is on. */
static sds_concat_sender
sds_concat_sender_of(const tetra_state_t* ts, const tetra_cmce_party* calling) {
    sds_concat_sender from = {calling->ssi, SDS_CONCAT_NETWORK_UNKNOWN, calling->type};
    if (calling->type == 2 && calling->extension_valid) {
        from.network = calling->extension;
        from.type = 1;
    } else if (calling->type == 1 && ts->net_known) {
        from.network = ((uint32_t)ts->mcc << 14) | ts->mnc;
    }
    return from;
}

/* The rest of @p d's addressing (sds_concat_route), as received. */
static void
sds_concat_route_of(const tetra_sds_data* d, sds_concat_route* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    DSD_MEMCPY(out->external, d->addr.external, sizeof out->external);
    out->external_valid = d->addr.external_valid;
    out->dmms_valid = d->addr.dmms_valid;
    out->dmms_tsi = d->addr.dmms_tsi;
    out->dmms_ssi = d->addr.dmms_ssi;
    out->dmms_extension = d->addr.dmms_extension;
    if (d->tl.forward_valid) {
        out->forward_valid = 1;
        out->forward_type = d->tl.forward_type;
        out->forward_ssi = d->tl.forward_ssi;
        out->forward_extension = d->tl.forward_extension;
        out->forward_sna = d->tl.forward_sna;
        DSD_MEMCPY(out->forward_external, d->tl.forward_external, sizeof out->forward_external);
    }
}

/* @p d's part as the reassembly takes it: a PID 12/140 concatenation part, or a part of a message with a user data
 * header (its whole SDU, so each segment keeps its own coding scheme). */
static void
sds_concat_part_of(const mle_ctx* ctx, const tetra_sds_data* d, sds_concat_part* part) {
    DSD_MEMSET(part, 0, sizeof *part);
    part->src = sds_concat_sender_of(ctx->ts, &d->calling);
    part->dst.space = (uint8_t)tetra_calls_addressed_party(ctx->sdu, &part->dst.value);
    sds_concat_route_of(d, &part->route);
    if (d->concat_present) {
        part->data = tetra_bits_reader(ctx->bits, d->concat.data_pos + d->concat.data_bits, d->concat.data_pos);
        part->payload_pid = d->concat.payload_pid;
        part->reference = d->concat.reference;
        part->scheme = (uint8_t)(d->concat.with_transport ? SDS_SCHEME_PID140 : SDS_SCHEME_PID12);
        part->total = d->concat.total;
        part->sequence = d->concat.sequence;
        return;
    }
    part->data = tetra_bits_reader(ctx->bits, d->app.payload_pos + d->app.payload_bits, d->app.payload_pos);
    part->payload_pid = d->app.udh_sequence == 1u ? (int)SDS_PID_UDH : -1;
    part->reference = d->app.udh_reference;
    part->scheme = (uint8_t)(d->app.udh_wide ? SDS_SCHEME_UDH16 : SDS_SCHEME_UDH8);
    part->total = d->app.udh_total;
    part->sequence = d->app.udh_sequence;
}

/* The text of a complete message concatenated by its user data header: each segment decoded on its own (its own
 * coding scheme, its own padding) and the texts joined in sequence order into one budget. A header element other than
 * the concatenation ones, in any segment, names the whole message (sds_decode_udh()); otherwise the first segment that
 * cannot be shown (a coding scheme with no decoder, 7-bit text after an ambiguous header) does. No partial text is
 * kept. 0 when a segment is malformed. */
static int
sds_decode_udh_assembled(const sds_concat_status* concat, tetra_sds_app* app) {
    app->payload_pos = 0;
    app->payload_bits = concat->assembled_bits;
    int pos = 0;
    for (unsigned i = 0; i < concat->parts; i++) { /* first every header: another element in any one names the whole */
        tetra_bit_reader seg = tetra_bits_reader(concat->assembled, pos + concat->part_bits[i], pos);
        pos += concat->part_bits[i];
        sds_udh h;
        if (!sds_read_udh(&seg, &h)) {
            return 0;
        }
        if (h.other_ie_seen) {
            app->coding = h.coding;
            app->udh_octets = (uint16_t)(1u + h.length);
            app->udh_ie = h.other_ie;
            app->content = TETRA_SDS_CONTENT_UDH_IE;
            return 1;
        }
    }
    pos = 0;
    for (unsigned i = 0; i < concat->parts; i++) {
        tetra_bit_reader seg = tetra_bits_reader(concat->assembled, pos + concat->part_bits[i], pos);
        pos += concat->part_bits[i];
        sds_udh h;
        if (!sds_read_udh(&seg, &h) || !sds_decode_udh_text(&seg, &h, app)) {
            return 0;
        }
        if (app->content != TETRA_SDS_CONTENT_TEXT) {
            DSD_MEMSET(&app->text, 0, sizeof app->text);
            return 1;
        }
    }
    return 1;
}

/* Decode a complete message: the payload of a PID 12/140 message under the payload PID part 1 named (no second SDS-TL
 * header inside, clause 29.5.14.5; a user data header inside asking for concatenation is named), or the joined text of
 * a message concatenated by its user data header. */
static int
sds_decode_assembled(const tetra_sds_data* d, const sds_concat_status* concat, tetra_sds_app* app) {
    DSD_MEMSET(app, 0, sizeof *app);
    if (!d->concat_present) {
        return sds_decode_udh_assembled(concat, app);
    }
    tetra_bit_reader assembled = tetra_bits_reader(concat->assembled, concat->assembled_bits, 0);
    return sds_decode_application(&assembled, concat->assembled_pid, concat->assembled_pid > 0xFFu, 1, app);
}

/* Add a concatenation part to the reassembly and, when it completes the message, decode the message into @p d's
 * application. A part that names no addressed party (an event label or an encrypted address alone) is not assembled:
 * two such messages cannot be told apart, so nothing assembled from them could be shown as one. SDS_CONCAT_REJECTED
 * when the part conflicts with the parts already held, or the complete message is malformed. */
static int
sds_reassemble(const mle_ctx* ctx, tetra_sds_data* d, sds_concat_status* concat) {
    sds_concat_part part;
    sds_concat_part_of(ctx, d, &part);
    concat->reference = part.reference;
    concat->total = part.total;
    concat->sequence = part.sequence;
    concat->scheme = part.scheme;
    if (part.dst.space == TETRA_CALLS_PARTY_NONE) {
        concat->unresolved = 1;
        return SDS_CONCAT_PENDING;
    }
    const int result = sds_concat_submit(ctx, &part, concat);
    concat->duplicate = (uint8_t)(result == SDS_CONCAT_DUPLICATE);
    concat->complete = (uint8_t)(result == SDS_CONCAT_COMPLETE);
    if (concat->complete && !sds_decode_assembled(d, concat, &d->app)) {
        return SDS_CONCAT_REJECTED;
    }
    return result;
}

/* A single message whose user data header numbers it 1 of 1 ends any message still collected under the same key: its
 * reference is in use for a whole message now, as a part counting another total would show (sds_concat_store_part()),
 * so the parts held can no longer be told from a reuse of the number. Nothing is collected for it. */
static void
sds_concat_forget(const mle_ctx* ctx, const tetra_sds_data* d) {
    struct tetra_sds_concat_store* const store = ctx->ts->sds_concat;
    if (!store) {
        return;
    }
    sds_concat_part part;
    sds_concat_part_of(ctx, d, &part);
    for (unsigned i = 0; i < SDS_CONCAT_CONTEXTS; i++) {
        if (sds_concat_matches(&store->ctx[i], &part)) {
            sds_concat_clear(&store->ctx[i]);
        }
    }
}

/* One line under construction: each piece is appended while it fits. */
typedef struct {
    char* buf;
    size_t size;
    size_t len;
} sds_line;

static void sds_line_add(sds_line* l, const char* fmt, ...) DSD_ATTR_FORMAT(printf, 2, 3);

static void
sds_line_add(sds_line* l, const char* fmt, ...) {
    if (l->len + 1u >= l->size) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    const int n = DSD_VSNPRINTF(l->buf + l->len, l->size - l->len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        l->len += (size_t)n < l->size - l->len ? (size_t)n : l->size - l->len - 1u;
    }
}

/* The progress of a concatenation part, with the payload PID once part 1 has named it. */
static void
sds_report_concat(const mle_ctx* ctx, const tetra_sds_data* d, const sds_concat_status* concat) {
    char line[256];
    sds_line l = {line, sizeof line, 0};
    line[0] = '\0';
    sds_line_add(&l, "[TETRA SDS CONCAT] CC=%d src_SSI=%u PID=%u", ctx->cc, d->calling.ssi, (unsigned)d->pid);
    if (concat->scheme == SDS_SCHEME_UDH8 || concat->scheme == SDS_SCHEME_UDH16) {
        sds_line_add(&l, " UDH=%s", concat->scheme == SDS_SCHEME_UDH16 ? "16-bit" : "8-bit");
    } else if (concat->pid_known || d->concat.payload_pid >= 0) {
        const unsigned pid = concat->pid_known ? concat->assembled_pid : (unsigned)d->concat.payload_pid;
        sds_line_add(&l, pid > 0xFFu ? " payload_PID=0x%04X" : " payload_PID=%u", pid);
    }
    sds_line_add(&l, " ref=%u part=%u/%u", (unsigned)concat->reference, (unsigned)concat->sequence,
                 (unsigned)concat->total);
    if (concat->unresolved) {
        sds_line_add(&l, " recipient unknown; not assembled");
    } else {
        sds_line_add(&l, " received=%u", (unsigned)concat->received);
        if (concat->complete) {
            sds_line_add(&l, " complete");
        } else if (concat->duplicate) {
            sds_line_add(&l, " duplicate");
        }
    }
    DSD_FPRINTF(stderr, "%s\n", line);
}

/* A location information protocol PDU (TS 100 392-18-1) in an SDS message under PID 10, with no SDS-TL header (EN 300
 * 392-2 table 29.21 note 2, table 29.49): the PDU starts right after the PID. What it was, and for a short location
 * report the admitted record and its text. */
typedef struct {
    char what[64];        /* "short location report", "long location report (not decoded)", ... */
    char position[32];    /* why a short report's position is left out ("refused", ...); empty when admitted */
    char text[192];       /* lip_short_report_text() of an admitted report */
    dsd_position_fix fix; /* the admitted record */
    uint8_t short_report; /* a short location report was decoded */
    uint8_t admitted;     /* ...and admitted */
} sds_lip;

/* The SDS message's LIP PDU, when it is one: a whole message under PID 10, or a complete concatenated message whose
 * payload PID is 10 (clause 29.5.14.1: concatenation carries messages of any PID), with the reception its first part
 * came from (for a whole message rebuilt from MAC fragments, its first fragment's; NULL for one block's). */
static int
sds_lip_pdu(const mle_ctx* ctx, const tetra_sds_data* d, const sds_concat_status* concat, const uint8_t** bits,
            int* nbits, const dsd_position_origin** origin) {
    if (d->concat_present) {
        if (!concat->complete || concat->assembled_pid != SDS_PID_LIP) {
            return 0;
        }
        *bits = concat->assembled;
        *nbits = concat->assembled_bits;
        *origin = &concat->origin;
        return 1;
    }
    if (d->sdti != 3 || !d->pid_present || d->pid != SDS_PID_LIP) {
        return 0;
    }
    *bits = ctx->bits + d->payload_pos;
    *nbits = d->payload_bits;
    *origin = ctx->sdu ? ctx->sdu->origin : NULL; /* a TM-SDU rebuilt from fragments keeps its first one's */
    return 1;
}

/* Admit a short location report as the SDS sender's. The MAC block CRC passed before the MLE was reached, and the LLC
 * FCS too when the PDU carried one (tetra_mac.c llc_deliver()); like the notice that goes with it, the report is
 * published only once an earlier CRC-passed block proved the carrier. The sender and its network come from the same
 * checked SDS: a calling party of type 2 sends its own MCC and MNC (table 14.44), which names the sender's network;
 * type 1 is the network the decoder is on. The record names no target: the MAC address the SDS came with does not say
 * whether its SSI is a radio or a group, and a record's target is a radio unless marked a talkgroup (issue #800, fail
 * closed: the notice still shows the address). A report relayed for another subscriber -- by a storing/forwarding
 * entity (an SDS-TL forward address, clause 29.3.1) or a gateway (an external subscriber number, clause 14.8.20) -- is
 * that subscriber's position, not the calling party's: a record would put it on the relay's track, so none is made
 * (fail closed; the notice names the original source). */
static int
sds_lip_admit(const mle_ctx* ctx, const tetra_sds_data* d, const lip_short_report* r, const dsd_position_origin* origin,
              sds_lip* out) {
    dsd_position_fix* const fix = &out->fix;
    if (!ctx->opts) {
        DSD_SNPRINTF(out->position, sizeof out->position, "%s", "refused");
        return 0;
    }
    if (d->tl.forward_valid || d->addr.external_valid) {
        DSD_SNPRINTF(out->position, sizeof out->position, "%s", "relayed");
        return 0;
    }
    if (!tetra_confirm_carrier_proven(ctx->state)) {
        DSD_SNPRINTF(out->position, sizeof out->position, "%s", "carrier not proven");
        return 0;
    }
    dsd_position_fix_init(fix);
    lip_short_report_to_fix(r, fix);
    fix->kind = DSD_POS_TETRA_LIP;
    fix->protocol = (uint8_t)tetra_calls_protocol(ctx->state);
    fix->slot = 0U;
    fix->source_id = d->calling.ssi;
    if (d->calling.type == 2U && d->calling.extension_valid) {
        fix->sender_scope.kind = DSD_POS_SCOPE_TETRA;
        fix->sender_scope.a = d->calling.extension >> 14;     /* MCC, 10 bits */
        fix->sender_scope.b = d->calling.extension & 0x3FFFu; /* MNC, 14 bits */
    }
    if (dsd_position_admit(ctx->opts, ctx->state, fix, 1, 1, origin) == DSD_POSITION_REFUSED) {
        DSD_SNPRINTF(out->position, sizeof out->position, "%s", "refused");
        return 0;
    }
    lip_short_report_text(r, out->text, sizeof out->text);
    return 1;
}

/* Decode the LIP PDU @p bits: a short location report (table 6.1) is admitted; a long one, and the other PDU types,
 * are named and left undecoded. */
static void
sds_lip_decode(const mle_ctx* ctx, const tetra_sds_data* d, const uint8_t* bits, int nbits,
               const dsd_position_origin* origin, sds_lip* out) {
    tetra_bit_reader rd = tetra_bits_reader(bits, nbits, 0);
    const uint32_t type = tetra_bits_read(&rd, 2); /* table 6.91 */
    if (!tetra_bits_ok(&rd)) {
        DSD_SNPRINTF(out->what, sizeof out->what, "truncated (%d bits)", nbits);
    } else if (type == 0u) {
        lip_short_report r;
        if (lip_parse_short_report(bits, (size_t)nbits, &r) != 1) {
            DSD_SNPRINTF(out->what, sizeof out->what, "short location report truncated (%d bits)", nbits);
            return;
        }
        DSD_SNPRINTF(out->what, sizeof out->what, "%s", "short location report");
        out->short_report = 1;
        out->admitted = (uint8_t)sds_lip_admit(ctx, d, &r, origin, out);
    } else if (type == 1u) {
        /* Table 6.92: PDU type extension 0011 is the long location report (table 6.2). */
        const uint32_t extension = tetra_bits_read(&rd, 4);
        if (!tetra_bits_ok(&rd)) {
            DSD_SNPRINTF(out->what, sizeof out->what, "truncated (%d bits)", nbits);
        } else if (extension == 3u) {
            DSD_SNPRINTF(out->what, sizeof out->what, "%s", "long location report (not decoded)");
        } else {
            DSD_SNPRINTF(out->what, sizeof out->what, "PDU type extension %u (not decoded)", (unsigned)extension);
        }
    } else {
        DSD_SNPRINTF(out->what, sizeof out->what, "reserved PDU type %u (not decoded)", (unsigned)type);
    }
}

static void sds_notice_parties(sds_line* l, const char* kind, uint32_t src, const tetra_sds_address* a, uint32_t dst);
static void sds_notice_forward(sds_line* l, const tetra_sds_tl* tl);

/* A LIP message: printed, with its position only when admitted; the admitted record goes with the message's data
 * notice into the event history (staged right before it), and to the location file. */
static void
sds_lip_report(const mle_ctx* ctx, const tetra_sds_data* d, const uint8_t* bits, int nbits,
               const dsd_position_origin* origin) {
    const uint32_t dst = tetra_calls_addressed_ssi(ctx->sdu);
    if (origin != NULL && !dsd_position_origin_matches(ctx->state, origin)) {
        /* The message's first part came from another reception (a retune or a trunk scan switch since): nothing of it,
           its notice included, belongs to the one the receiver is on now. */
        DSD_FPRINTF(stderr, "[TETRA SDS LIP] CC=%d src_SSI=%u dst_SSI=%u withheld (reception changed)\n", ctx->cc,
                    d->calling.ssi, (unsigned)dst);
        return;
    }
    sds_lip lip;
    DSD_MEMSET(&lip, 0, sizeof lip);
    sds_lip_decode(ctx, d, bits, nbits, origin, &lip);
    if (lip.admitted) {
        DSD_FPRINTF(stderr, "[TETRA SDS LIP] CC=%d src_SSI=%u dst_SSI=%u %s; %s\n", ctx->cc, d->calling.ssi,
                    (unsigned)dst, lip.what, lip.text);
    } else if (lip.short_report) {
        DSD_FPRINTF(stderr, "[TETRA SDS LIP] CC=%d src_SSI=%u dst_SSI=%u %s; Position: (%s)\n", ctx->cc, d->calling.ssi,
                    (unsigned)dst, lip.what, lip.position);
    } else {
        DSD_FPRINTF(stderr, "[TETRA SDS LIP] CC=%d src_SSI=%u dst_SSI=%u %s\n", ctx->cc, d->calling.ssi, (unsigned)dst,
                    lip.what);
    }
    char notice[SDS_NOTICE_MAX];
    sds_line l = {notice, sizeof notice, 0};
    notice[0] = '\0';
    sds_notice_parties(&l, "SDS", d->calling.ssi, &d->addr, dst);
    sds_line_add(&l, " LIP: %s;", lip.what);
    sds_notice_forward(&l, &d->tl);
    if (lip.admitted) {
        (void)dsd_event_stage_position(ctx->state, 0U, &lip.fix, lip.text);
    }
    tetra_calls_notice(ctx->opts, ctx->state, 0, d->calling.ssi, dst, notice, NULL);
    if (lip.admitted) {
        lip_write_location_row(ctx->opts, &lip.fix);
    }
}

/* The SDS-TL message type (table 29.20) as the notice and the summary line name it. */
static void
sds_tl_type_add(sds_line* l, uint32_t type) {
    static const char* const k_types[3] = {"TRANSFER", "REPORT", "ACK"};
    if (type <= TETRA_SDS_TL_ACK) {
        sds_line_add(l, "%s", k_types[type]);
    } else {
        sds_line_add(l, "TYPE %u (%s)", (unsigned)type, type >= 8u ? "application defined" : "reserved");
    }
}

/* The parties of a notice (@p kind "SDS" or "STATUS"): the calling party @p src with the external subscriber number
 * that amends it, the addressed party @p dst, the DM-MS destination behind a DM gateway. */
static void
sds_notice_parties(sds_line* l, const char* kind, uint32_t src, const tetra_sds_address* a, uint32_t dst) {
    sds_line_add(l, "%s SRC: %u;", kind, (unsigned)src);
    if (a->external_valid) {
        sds_line_add(l, " EXT: %s;", a->external);
    }
    sds_line_add(l, " TGT: %u;", (unsigned)dst);
    if (a->dmms_valid && a->dmms_tsi) {
        sds_line_add(l, " DM-MS: %u (MNI 0x%06X);", (unsigned)a->dmms_ssi, (unsigned)a->dmms_extension);
    } else if (a->dmms_valid) {
        sds_line_add(l, " DM-MS: %u;", (unsigned)a->dmms_ssi);
    }
}

/* The SDS-TL fields: type, reference (unless @p show_ref is 0), delivery status and the forward address. */
static void
sds_notice_tl(sds_line* l, const tetra_sds_tl* tl, int show_ref) {
    if (tl->message_type == TETRA_SDS_TL_NONE) {
        return;
    }
    sds_line_add(l, " TL: ");
    sds_tl_type_add(l, tl->message_type);
    sds_line_add(l, ";");
    if (show_ref && tl->reference_valid) {
        sds_line_add(l, " REF: %u;", (unsigned)tl->reference);
    }
    if (tl->message_type == TETRA_SDS_TL_REPORT || tl->message_type == TETRA_SDS_TL_ACK) {
        sds_line_add(l, " STATUS: 0x%02X (%s);", (unsigned)tl->status, sds_delivery_status_name(tl->status));
    }
    sds_notice_forward(l, tl);
}

/* The SDS-TL forward address: the original source of a TRANSFER, the original destination of a REPORT (clause
 * 29.3.1). A short number address is defined only from an MS to the SwMI (table 29.18 note 1), so on the downlink it
 * names no original party and is shown as received. */
static void
sds_notice_forward(sds_line* l, const tetra_sds_tl* tl) {
    if (!tl->forward_valid) {
        return;
    }
    const char* const role = tl->message_type == TETRA_SDS_TL_REPORT ? "ORIG DST" : "ORIG SRC";
    switch (tl->forward_type) {
        case TETRA_SDS_FORWARD_SNA: sds_line_add(l, " FWD ADDR: SNA %u;", (unsigned)tl->forward_sna); break;
        case TETRA_SDS_FORWARD_SSI: sds_line_add(l, " %s: %u;", role, (unsigned)tl->forward_ssi); break;
        case TETRA_SDS_FORWARD_TSI:
            sds_line_add(l, " %s: %u (MNI 0x%06X);", role, (unsigned)tl->forward_ssi, (unsigned)tl->forward_extension);
            break;
        default: sds_line_add(l, " %s: EXT %s;", role, tl->forward_external); break;
    }
}

/* What a text coding scheme without a decoder here is (table 29.29). */
static const char*
sds_coding_class(uint32_t coding) {
    if (coding >= 32u && coding <= 126u) {
        return "user defined";
    }
    return coding == 127u ? "extension" : "reserved";
}

/* What a location system coding scheme is (table 29.44). */
static void
sds_location_coding_add(sds_line* l, uint32_t coding) {
    if (coding == 0u) {
        sds_line_add(l, " CODING: NMEA 0183;");
    } else if (coding == 1u) {
        sds_line_add(l, " CODING: RTCM SC-104;");
    } else {
        sds_line_add(l, " CODING: %u (%s);", (unsigned)coding,
                     coding >= 128u && coding <= 254u ? "user defined" : "reserved");
    }
}

/* What the application SDU held when it is not shown as text. @p data_bits: its length, the bits after the PID and any
 * SDS-TL header (for a complete concatenated message, the payload of all its parts), as in a REPORT's DATA. */
static void
sds_notice_content(sds_line* l, const tetra_sds_app* app, int data_bits) {
    switch (app->content) {
        case TETRA_SDS_CONTENT_TEXT: sds_line_add(l, " TEXT: (empty);"); return;
        case TETRA_SDS_CONTENT_TEXT_CODING:
            sds_line_add(l, " TEXT CODING: %u (%s, not decoded);", (unsigned)app->coding,
                         sds_coding_class(app->coding));
            break;
        case TETRA_SDS_CONTENT_LOCATION: sds_location_coding_add(l, app->coding); break;
        case TETRA_SDS_CONTENT_UDH_IE: sds_line_add(l, " UDH IE: %u (not decoded);", (unsigned)app->udh_ie); break;
        case TETRA_SDS_CONTENT_UDH_MALFORMED: sds_line_add(l, " UDH malformed (not decoded);"); break;
        case TETRA_SDS_CONTENT_UDH_7BIT:
            sds_line_add(l, " TEXT CODING: 7-bit after a %u-octet UDH (not decoded);", (unsigned)app->udh_octets);
            break;
        case TETRA_SDS_CONTENT_UDH_NESTED:
            sds_line_add(l, " UDH concatenation inside concatenated SDS (not decoded);");
            break;
        default: break;
    }
    sds_line_add(l, " DATA: %d bits;", data_bits);
}

/* The user defined data-4 part of a notice: the PID (and a concatenated message's payload PID), the SDS-TL fields,
 * then what the application held. A complete concatenated message shows its concatenation reference: each part has an
 * SDS-TL reference of its own, and the one of the part that happened to arrive last says nothing of the message. */
static void
sds_notice_data4(sds_line* l, const tetra_sds_data* d, const sds_concat_status* concat) {
    char pid[96];
    sds_pid_describe(d->pid, d->pid_extended, pid, sizeof pid);
    sds_line_add(l, " PID: %s;", pid);
    if (concat->complete && d->concat_present) {
        sds_pid_describe(concat->assembled_pid, concat->assembled_pid > 0xFFu, pid, sizeof pid);
        sds_line_add(l, " PAYLOAD PID: %s;", pid);
    }
    sds_notice_tl(l, &d->tl, !concat->complete);
    if (concat->complete) {
        sds_line_add(l, " CONCAT REF: %u;", (unsigned)concat->reference);
    }
    if (d->tl.message_type != TETRA_SDS_TL_NONE && d->tl.message_type != TETRA_SDS_TL_TRANSFER) {
        if (d->payload_bits > 0) {
            sds_line_add(l, " DATA: %d bits;", d->payload_bits);
        }
        return;
    }
    sds_notice_content(l, &d->app, concat->complete ? concat->assembled_bits : d->payload_bits);
}

/* A data notice for the event history (tetra_calls_notice()): who sent the message to whom, and its text as the
 * notice's message; without text, what the message is: the user data form, its PID, the SDS-TL fields and what the
 * application held. */
static void
sds_notice(const mle_ctx* ctx, const tetra_sds_data* d, const sds_concat_status* concat) {
    const uint32_t dst = tetra_calls_addressed_ssi(ctx->sdu);
    char notice[SDS_NOTICE_MAX];
    sds_line l = {notice, sizeof notice, 0};
    notice[0] = '\0';
    const int text = d->app.content == TETRA_SDS_CONTENT_TEXT && d->app.text.len > 0;
    sds_notice_parties(&l, "SDS", d->calling.ssi, &d->addr, dst);
    if (d->calling.reserved_type) {
        sds_line_add(&l, " CALLING PARTY TYPE: %u (reserved, not decoded);", (unsigned)d->calling.type);
    } else if (text) {
        sds_notice_forward(&l, &d->tl);
    } else if (d->sdti == 0) {
        sds_line_add(&l, " DATA: 0x%04X;", (unsigned)d->short_data);
    } else if (d->sdti < 3) {
        sds_line_add(&l, " USER DATA-%u: %d bits;", (unsigned)d->sdti + 1u, d->data_bits);
    } else {
        sds_notice_data4(&l, d, concat);
    }
    tetra_calls_notice(ctx->opts, ctx->state, 0, d->calling.ssi, dst, notice, text ? d->app.text.text : NULL);
}

static void
sds_report(const mle_ctx* ctx, const tetra_sds_data* d, const sds_concat_status* concat) {
    char line[192];
    sds_line l = {line, sizeof line, 0};
    line[0] = '\0';
    if (d->calling.reserved_type) {
        sds_line_add(&l, "[TETRA CMCE D-SDS-DATA] CC=%d CPTI=%u(reserved; rest not read)", ctx->cc,
                     (unsigned)d->calling.type);
    } else {
        sds_line_add(&l, "[TETRA CMCE D-SDS-DATA] CC=%d src_SSI=%u CPTI=%u SDTI=%u data_bits=%d", ctx->cc,
                     d->calling.ssi, d->calling.type, d->sdti, d->data_bits);
    }
    if (d->pid_present) {
        sds_line_add(&l, d->pid_extended ? " PID=0x%04X" : " PID=%u", (unsigned)d->pid);
    }
    if (d->tl.message_type != TETRA_SDS_TL_NONE) {
        sds_line_add(&l, " TL=");
        sds_tl_type_add(&l, d->tl.message_type);
        if (d->tl.reference_valid) {
            sds_line_add(&l, " ref=%u", (unsigned)d->tl.reference);
        }
    }
    DSD_FPRINTF(stderr, "%s\n", line);
    const uint8_t* lip_bits = NULL;
    int lip_nbits = 0;
    const dsd_position_origin* origin = NULL;
    if (sds_lip_pdu(ctx, d, concat, &lip_bits, &lip_nbits, &origin)) {
        sds_lip_report(ctx, d, lip_bits, lip_nbits, origin);
        return;
    }
    sds_notice(ctx, d, concat);
}

/* The user data is one part of a message in parts: PID 12 or 140, or a user data header's concatenation element. */
static int
sds_is_part(const tetra_sds_data* d) {
    return d->concat_present || d->app.content == TETRA_SDS_CONTENT_UDH_PART;
}

/* D-SDS-DATA, table 14.13: a whole message, or a concatenation part, which completes a message when it is the last of
 * its parts to arrive. A part is reported on the progress line only until then. */
static int
parse_cmce_d_sds_data(tetra_bit_reader* r, const mle_ctx* ctx) {
    tetra_sds_data data;
    tetra_sds_data* const d = &data;
    sds_concat_status concat;
    DSD_MEMSET(d, 0, sizeof *d);
    DSD_MEMSET(&concat, 0, sizeof concat);
    int ok = sds_decode_data(r, d);
    const int part = ok && sds_is_part(d);
    if (part) {
        ok = sds_reassemble(ctx, d, &concat) != SDS_CONCAT_REJECTED;
        if (ok) {
            sds_report_concat(ctx, d, &concat);
        }
    }
    if (ok && !part && d->app.udh_total == 1u) {
        sds_concat_forget(ctx, d);
    }
    if (ok && (!part || concat.complete)) {
        sds_report(ctx, d, &concat);
    }
    free(concat.assembled);
    return ok ? 1 : cmce_reject(ctx, "D-SDS-DATA");
}

/* SDS-SHORT REPORT types, table 29.23. */
static const char* const k_sds_short_report[4] = {
    "protocol or encoding not supported",
    "destination memory full",
    "message received",
    "message consumed",
};

/* D-STATUS, table 14.14: a control notice with the parties (the type-3 addressing as D-SDS-DATA shows it) and the
 * status; a pre-coded status that is an SDS-SHORT REPORT (table 29.13) is named as one. After a reserved calling party
 * type the notice says only that. */
static int
parse_cmce_d_status(tetra_bit_reader* r, const mle_ctx* ctx) {
    tetra_cmce_status st;
    DSD_MEMSET(&st, 0, sizeof st);
    if (!sds_decode_status(r, &st)) {
        return cmce_reject(ctx, "D-STATUS");
    }
    const uint32_t dst = tetra_calls_addressed_ssi(ctx->sdu);
    char notice[SDS_NOTICE_MAX];
    sds_line l = {notice, sizeof notice, 0};
    notice[0] = '\0';
    if (st.calling.reserved_type) {
        sds_line_add(&l, "STATUS SRC: 0; TGT: %u; CALLING PARTY TYPE: %u (reserved, not decoded);", (unsigned)dst,
                     (unsigned)st.calling.type);
        DSD_FPRINTF(stderr, "[TETRA CMCE D-STATUS] CC=%d CPTI=%u(reserved; rest not read)\n", ctx->cc,
                    (unsigned)st.calling.type);
        tetra_calls_notice(ctx->opts, ctx->state, 1, 0, dst, notice, NULL);
        return 1;
    }
    sds_notice_parties(&l, "STATUS", st.calling.ssi, &st.addr, dst);
    sds_line_add(&l, " STATUS: 0x%04X;", (unsigned)st.status);
    if (st.short_report) {
        sds_line_add(&l, " SHORT REPORT: %s; REF: %u;", k_sds_short_report[st.short_report_type & 3u],
                     (unsigned)st.short_report_msg_ref);
        DSD_FPRINTF(stderr, "[TETRA CMCE D-STATUS] CC=%d src_SSI=%u status=0x%04X short_report=%s ref=%u\n", ctx->cc,
                    st.calling.ssi, st.status, k_sds_short_report[st.short_report_type & 3u],
                    (unsigned)st.short_report_msg_ref);
    } else {
        DSD_FPRINTF(stderr, "[TETRA CMCE D-STATUS] CC=%d src_SSI=%u status=0x%04X\n", ctx->cc, st.calling.ssi,
                    st.status);
    }
    tetra_calls_notice(ctx->opts, ctx->state, 1, st.calling.ssi, dst, notice, NULL);
    return 1;
}

/* CMCE PDU dispatch, table 14.66. */

typedef int (*cmce_parser)(tetra_bit_reader* r, const mle_ctx* ctx);

static const cmce_parser k_cmce_parsers[32] = {
    [TETRA_CMCE_D_ALERT] = parse_cmce_d_alert,
    [TETRA_CMCE_D_CALL_PROCEEDING] = parse_cmce_d_call_proceeding,
    [TETRA_CMCE_D_CONNECT] = parse_cmce_d_connect,
    [TETRA_CMCE_D_CONNECT_ACK] = parse_cmce_d_connect_ack,
    [TETRA_CMCE_D_DISCONNECT] = parse_cmce_d_disconnect,
    [TETRA_CMCE_D_INFO] = parse_cmce_d_info,
    [TETRA_CMCE_D_RELEASE] = parse_cmce_d_release,
    [TETRA_CMCE_D_SETUP] = parse_cmce_d_setup,
    [TETRA_CMCE_D_STATUS] = parse_cmce_d_status,
    [TETRA_CMCE_D_TX_CEASED] = parse_cmce_d_tx_ceased,
    [TETRA_CMCE_D_TX_CONTINUE] = parse_cmce_d_tx_continue,
    [TETRA_CMCE_D_TX_GRANTED] = parse_cmce_d_tx_granted,
    [TETRA_CMCE_D_TX_WAIT] = parse_cmce_d_tx_wait,
    [TETRA_CMCE_D_TX_INTERRUPT] = parse_cmce_d_tx_interrupt,
    [TETRA_CMCE_D_CALL_RESTORE] = parse_cmce_d_call_restore,
    [TETRA_CMCE_D_SDS_DATA] = parse_cmce_d_sds_data,
    [TETRA_CMCE_D_FACILITY] = parse_cmce_d_facility,
    [TETRA_CMCE_FUNCTION_NOT_SUPPORTED] = parse_cmce_function_not_supported,
};

static void
parse_cmce(tetra_bit_reader* r, const mle_ctx* ctx) {
    const tetra_state_t* const ts = ctx->ts;
    const uint32_t pdu_type = tetra_bits_read(r, 5);
    if (!tetra_bits_ok(r)) {
        TETRA_LOG_PAYLOAD(ts, "[TETRA CMCE] CC=%d (too short: %d bits)\n", ctx->cc, ctx->nbits);
        return;
    }
    const cmce_parser parser = k_cmce_parsers[pdu_type & 31u];
    if (!parser) {
        TETRA_LOG_PAYLOAD(ts, "[TETRA CMCE] CC=%d pdu_type=%u (%d bits)\n", ctx->cc, pdu_type, ctx->nbits);
        return;
    }
    (void)parser(r, ctx);
}

/* SNDCP (clause 28.4.4). */

/* SN PDU types (table 28.121) whose second element is the NSAPI: ACTIVATE PDP CONTEXT ACCEPT, ACTIVATE PDP CONTEXT
 * REJECT, UNITDATA, DATA, DATA TRANSMIT REQUEST, DATA TRANSMIT RESPONSE and PAGE REQUEST. */
static int
sndcp_type_has_nsapi(uint32_t type) {
    static const uint16_t k_mask = (1u << 0) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 10);
    return (k_mask >> type) & 1u;
}

/* The SN PDU type and, for the types that carry one, the NSAPI; @p r is after the protocol discriminator. */
static int
sndcp_read_header(tetra_bit_reader* r, tetra_sndcp_pdu* out) {
    out->nbits = (uint16_t)tetra_bits_left(r);
    out->pdu_type = (uint8_t)tetra_bits_read(r, 4);
    out->nsapi = sndcp_type_has_nsapi(out->pdu_type) ? (uint8_t)tetra_bits_read(r, 4) : 0U;
    return tetra_bits_ok(r);
}

int
tetra_sndcp_decode(const uint8_t* bits, int nbits, tetra_sndcp_pdu* out) {
    if (!out) {
        return 0;
    }
    DSD_MEMSET(out, 0, sizeof *out);
    tetra_bit_reader r = tetra_bits_reader(bits, nbits, 0);
    return tetra_bits_read(&r, 3) == TETRA_MLE_PD_SNDCP && tetra_bits_ok(&r) && sndcp_read_header(&r, out);
}

/* Packet data is not decoded further; an SN-PDU too short for its header is noted with -Z. */
static void
parse_sndcp(tetra_bit_reader* r, const mle_ctx* ctx) {
    const int nbits = tetra_bits_left(r);
    tetra_sndcp_pdu pdu;
    DSD_MEMSET(&pdu, 0, sizeof pdu);
    if (!sndcp_read_header(r, &pdu)) {
        TETRA_LOG_PAYLOAD(ctx->ts, "[TETRA SNDCP] CC=%d (too short: %d bits)\n", ctx->cc, nbits);
    }
}

/* MLE protocol PDUs (clause 18.4.1.4). */

static void
mle_reject(const mle_ctx* ctx, const char* name) {
    TETRA_LOG_PAYLOAD(ctx->ts, "[TETRA MLE %s] CC=%d (truncated or malformed: %d bits)\n", name, ctx->cc, ctx->nbits);
}

/* D-NEW-CELL (table 18.6): channel command valid. No type-2 elements are defined, so the O-bit must be clear; an MM
 * SDU may follow. */
static int
mle_decode_new_cell(tetra_bit_reader* r, tetra_mle_pdu* pdu) {
    pdu->channel_command = (uint8_t)tetra_bits_read(r, 2);
    require_absent_type2(r, 1);
    pdu->sdu_pos = r->pos;
    return tetra_bits_ok(r);
}

/* D-PREPARE-FAIL (table 18.7): fail cause, the clear O-bit, an optional MM SDU. */
static int
mle_decode_prepare_fail(tetra_bit_reader* r, tetra_mle_pdu* pdu) {
    pdu->fail_cause = (uint8_t)tetra_bits_read(r, 2);
    require_absent_type2(r, 1);
    pdu->sdu_pos = r->pos;
    return tetra_bits_ok(r);
}

/* D-RESTORE-ACK (table 18.8): the clear O-bit and a CMCE D-CALL RESTORE SDU (Annex E table E.23). */
static int
mle_decode_restore_ack(tetra_bit_reader* r, tetra_mle_pdu* pdu) {
    require_absent_type2(r, 1);
    if (tetra_bits_read(r, 5) != TETRA_CMCE_D_CALL_RESTORE) {
        bits_reject(r);
    }
    if (!tetra_bits_ok(r)) {
        return 0;
    }
    pdu->restore_ack.call_present = 1;
    return cmce_read_call_restore(r, &pdu->restore_ack.call);
}

/* D-RESTORE-FAIL (table 18.9): fail cause and the clear O-bit. */
static int
mle_decode_restore_fail(tetra_bit_reader* r, tetra_mle_pdu* pdu) {
    pdu->fail_cause = (uint8_t)tetra_bits_read(r, 2);
    require_absent_type2(r, 1);
    return tetra_bits_ok(r);
}

/* D-CHANNEL RESPONSE (table 18.10). Its two type-2 elements shall not be included, so the O-bit must be clear. */
static int
mle_decode_channel_response(tetra_bit_reader* r, tetra_mle_pdu* pdu) {
    tetra_mle_channel_response* const c = &pdu->channel_response;
    c->type = (uint8_t)tetra_bits_read(r, 1);
    c->reason = (uint8_t)tetra_bits_read(r, 3);
    c->retry_delay = (uint8_t)tetra_bits_read(r, 4);
    require_absent_type2(r, 1);
    return tetra_bits_ok(r);
}

/* Network broadcast elements, clause 18.5. */

/* Neighbour cell information for CA (table 18.64): five type-1 elements, then ten type-2 elements of which only their
 * presence is checked. */
static void
mle_read_ca_neighbor(tetra_bit_reader* r, tetra_mle_ca_neighbor* n) {
    static const uint8_t k_type2[10] = {10, 10, 14, 14, 3, 4, 16, 12, 5, 6};
    n->cell_id = (uint8_t)tetra_bits_read(r, 5);
    n->reselect_types = (uint8_t)tetra_bits_read(r, 2);
    (void)tetra_bits_skip(r, 3); /* neighbour cell synchronized, cell load CA */
    n->main_carrier = (uint16_t)tetra_bits_read(r, 12);
    if (tetra_bits_present(r)) {
        uint32_t values[10];
        (void)read_type2_elements(r, k_type2, 10, values);
    }
}

/* Neighbour cell information for DA (table 18.65); its three trailing reserved type-2 elements shall not be used. */
static void
mle_read_da_neighbor(tetra_bit_reader* r, tetra_mle_da_neighbor* n) {
    static const uint8_t k_type2[11] = {10, 10, 14, 14, 8, 3, 4, 16, 7, 3, 6};
    n->cell_id = (uint8_t)tetra_bits_read(r, 8);
    (void)tetra_bits_skip(r, 12); /* reselection types DA, synchronized, wide-area cell, C/I path measurements */
    n->load_known = (uint8_t)tetra_bits_read(r, 1);
    if (n->load_known) {
        n->load = (uint8_t)tetra_bits_read(r, 3);
    }
    n->main_carrier = (uint16_t)tetra_bits_read(r, 12);
    (void)tetra_bits_skip(r, 6); /* main control channel modulation mode, bandwidth */
    if (tetra_bits_present(r)) {
        uint32_t values[11];
        n->optional_mask = (uint16_t)read_type2_elements(r, k_type2, 11, values);
        n->carrier_extension = (uint16_t)values[0];
        n->la = (uint16_t)values[3];
        require_absent_type2(r, 3);
    }
}

static void
mle_read_channel_class(tetra_bit_reader* r, tetra_mle_channel_class* c) {
    c->id = (uint8_t)tetra_bits_read(r, 4);
    c->characteristics = tetra_bits_read(r, 18);
    c->bs_power = (uint8_t)tetra_bits_read(r, 5);
}

static void
mle_read_irregular_channel(tetra_bit_reader* r, tetra_mle_irregular_channel* c) {
    c->channel_id = (uint8_t)tetra_bits_read(r, 5);
    (void)tetra_bits_skip(r, 18); /* channel characteristics */
    c->carrier = (uint16_t)tetra_bits_read(r, 12);
    c->extension_valid = (uint8_t)tetra_bits_read(r, 1);
    c->carrier_extension = c->extension_valid ? (uint16_t)tetra_bits_read(r, 10) : 0;
}

static void
mle_read_serving_classes(tetra_bit_reader* r, tetra_mle_channel_lists* l) {
    l->serving_classes_present = 1;
    l->serving_class_count = (uint8_t)tetra_bits_read(r, 4);
    for (uint8_t i = 0; i < l->serving_class_count; i++) {
        mle_read_channel_class(r, &l->serving_class[i]);
    }
}

static void
mle_read_neighbor_classes(tetra_bit_reader* r, int cell_id_bits, tetra_mle_channel_lists* l) {
    l->neighbor_classes_present = 1;
    l->neighbor_class_count = (uint8_t)tetra_bits_read(r, 5);
    for (uint8_t i = 0; i < l->neighbor_class_count; i++) {
        l->neighbor_class[i].cell_id = (uint8_t)tetra_bits_read(r, cell_id_bits);
        mle_read_channel_class(r, &l->neighbor_class[i].channel_class);
    }
}

static void
mle_read_serving_irregular(tetra_bit_reader* r, tetra_mle_channel_lists* l) {
    l->serving_irregular_present = 1;
    l->serving_irregular_count = (uint8_t)tetra_bits_read(r, 5);
    for (uint8_t i = 0; i < l->serving_irregular_count; i++) {
        mle_read_irregular_channel(r, &l->serving_irregular[i]);
    }
}

static void
mle_read_neighbor_irregular(tetra_bit_reader* r, int cell_id_bits, tetra_mle_channel_lists* l) {
    l->neighbor_irregular_present = 1;
    l->neighbor_irregular_count = (uint8_t)tetra_bits_read(r, 6);
    for (uint8_t i = 0; i < l->neighbor_irregular_count; i++) {
        l->neighbor_irregular[i].cell_id = (uint8_t)tetra_bits_read(r, cell_id_bits);
        mle_read_irregular_channel(r, &l->neighbor_irregular[i].channel);
    }
}

/* The four channel list type-2 elements of tables 18.3 and 18.4; neighbour cells are identified by a cell identifier
 * CA (5 bits) or DA (8 bits). */
static void
mle_read_channel_lists(tetra_bit_reader* r, int cell_id_bits, tetra_mle_channel_lists* l) {
    if (tetra_bits_present(r)) {
        mle_read_serving_classes(r, l);
    }
    if (tetra_bits_present(r)) {
        mle_read_neighbor_classes(r, cell_id_bits, l);
    }
    if (tetra_bits_present(r)) {
        mle_read_serving_irregular(r, l);
    }
    if (tetra_bits_present(r)) {
        mle_read_neighbor_irregular(r, cell_id_bits, l);
    }
}

static void
mle_read_channel_removal(tetra_bit_reader* r, tetra_mle_channel_removal* c) {
    c->class_count = (uint8_t)tetra_bits_read(r, 4);
    for (uint8_t i = 0; i < c->class_count; i++) {
        c->class_id[i] = (uint8_t)tetra_bits_read(r, 4);
    }
    c->channel_count = (uint8_t)tetra_bits_read(r, 5);
    for (uint8_t i = 0; i < c->channel_count; i++) {
        c->channel_id[i] = (uint8_t)tetra_bits_read(r, 5);
    }
}

static void
mle_read_cell_removal(tetra_bit_reader* r, int cell_id_bits, tetra_mle_cell_removal* c) {
    c->cell_id = (uint8_t)tetra_bits_read(r, cell_id_bits);
    c->remove_cell = (uint8_t)tetra_bits_read(r, 1);
    if (!c->remove_cell) {
        mle_read_channel_removal(r, &c->channels);
    }
}

/* D-NWRK-BROADCAST, table 18.2. */

static int
mle_decode_nwrk_broadcast(tetra_bit_reader* r, tetra_mle_pdu* pdu) {
    tetra_mle_nwrk_broadcast* const b = &pdu->nwrk_broadcast;
    b->reselect = (uint16_t)tetra_bits_read(r, 16);
    b->load = (uint8_t)tetra_bits_read(r, 2);
    if (tetra_bits_present(r)) {
        if (tetra_bits_present(r)) {
            b->network_time = tetra_bits_read64(r, 48);
            b->network_time_valid = 1;
        }
        if (tetra_bits_present(r)) {
            b->neighbor_count_valid = 1;
            b->neighbor_count = (uint8_t)tetra_bits_read(r, 3);
            for (uint8_t i = 0; i < b->neighbor_count; i++) {
                mle_read_ca_neighbor(r, &b->neighbor[i]);
            }
        }
    }
    return tetra_bits_ok(r);
}

static void
mle_report_nwrk_broadcast(const mle_ctx* ctx, const tetra_mle_pdu* pdu) {
    const tetra_mle_nwrk_broadcast* const b = &pdu->nwrk_broadcast;
    DSD_FPRINTF(stderr, "[TETRA MLE D-NWRK-BROADCAST] CC=%d reselect=0x%04X load=%u neighbours=%u\n", ctx->cc,
                b->reselect, b->load, b->neighbor_count);
}

/* D-NWRK-BROADCAST EXTENSION, table 18.4. */

static int
mle_decode_nwrk_broadcast_ext(tetra_bit_reader* r, tetra_mle_pdu* pdu) {
    if (tetra_bits_present(r)) {
        mle_read_channel_lists(r, 5, &pdu->ext);
        require_absent_type2(r, 2); /* two reserved elements that shall not be used */
    }
    return tetra_bits_ok(r);
}

static void
mle_report_nwrk_broadcast_ext(const mle_ctx* ctx, const tetra_mle_pdu* pdu) {
    const tetra_mle_channel_lists* const l = &pdu->ext;
    DSD_FPRINTF(stderr, "[TETRA MLE D-NWRK-BROADCAST-EXT] CC=%d classes=%u/%u irregular=%u/%u\n", ctx->cc,
                l->serving_class_count, l->neighbor_class_count, l->serving_irregular_count,
                l->neighbor_irregular_count);
}

/* D-NWRK-BROADCAST-DA, table 18.3. */

static void
mle_read_da_neighbors(tetra_bit_reader* r, tetra_mle_da_broadcast* b) {
    b->neighbor_list_present = 1;
    b->neighbor_count = (uint8_t)tetra_bits_read(r, 3);
    for (uint8_t i = 0; i < b->neighbor_count; i++) {
        mle_read_da_neighbor(r, &b->neighbor[i]);
    }
}

/* The type-2 elements after the O-bit: a reserved one that shall not be used, cell identifier, re-select parameters,
 * cell load, network time, the local CA cell, DA neighbours, the four channel lists, and two more reserved ones. */
static void
mle_read_da_optional(tetra_bit_reader* r, tetra_mle_da_broadcast* b) {
    static const uint8_t k_type2[3] = {8, 16, 3}; /* cell identifier DA, cell re-select parameters, cell load DA */
    uint32_t values[3];
    require_absent_type2(r, 1);
    const unsigned present = read_type2_elements(r, k_type2, 3, values);
    b->cell_id = (uint8_t)values[0];
    b->cell_id_valid = type2_present(present, 0);
    b->reselect = (uint16_t)values[1];
    b->reselect_valid = type2_present(present, 1);
    b->load = (uint8_t)values[2];
    b->load_valid = type2_present(present, 2);
    if (tetra_bits_present(r)) {
        b->network_time = tetra_bits_read64(r, 48);
        b->network_time_valid = 1;
    }
    if (tetra_bits_present(r)) {
        b->local_ca_valid = 1;
        mle_read_ca_neighbor(r, &b->local_ca);
    }
    if (tetra_bits_present(r)) {
        mle_read_da_neighbors(r, b);
    }
    mle_read_channel_lists(r, 8, &b->lists);
    require_absent_type2(r, 2);
}

static int
mle_decode_nwrk_broadcast_da(tetra_bit_reader* r, tetra_mle_pdu* pdu) {
    if (tetra_bits_read(r, 3) != 0) { /* reserved, set to 000 */
        bits_reject(r);
    }
    if (tetra_bits_present(r)) {
        mle_read_da_optional(r, &pdu->da);
    }
    return tetra_bits_ok(r);
}

static void
mle_report_nwrk_broadcast_da(const mle_ctx* ctx, const tetra_mle_pdu* pdu) {
    const tetra_mle_da_broadcast* const b = &pdu->da;
    DSD_FPRINTF(stderr, "[TETRA MLE D-NWRK-BROADCAST-DA] CC=%d neighbours=%u classes=%u/%u irregular=%u/%u\n", ctx->cc,
                b->neighbor_count, b->lists.serving_class_count, b->lists.neighbor_class_count,
                b->lists.serving_irregular_count, b->lists.neighbor_irregular_count);
}

/* D-NWRK-BROADCAST REMOVE, table 18.5. */

static void
mle_read_removal_optional(tetra_bit_reader* r, tetra_mle_broadcast_removal* b) {
    if (tetra_bits_present(r)) {
        b->ca_present = 1;
        b->ca_count = (uint8_t)tetra_bits_read(r, 5);
        for (uint8_t i = 0; i < b->ca_count; i++) {
            mle_read_cell_removal(r, 5, &b->ca[i]);
        }
    }
    if (tetra_bits_present(r)) {
        b->da_present = 1;
        b->da_count = (uint8_t)tetra_bits_read(r, 8);
        for (unsigned i = 0; i < b->da_count; i++) {
            mle_read_cell_removal(r, 8, &b->da[i]);
        }
    }
    if (tetra_bits_present(r)) {
        b->serving_present = 1;
        mle_read_channel_removal(r, &b->serving);
    }
    require_absent_type2(r, 4); /* four reserved elements that shall not be used */
}

static int
mle_decode_nwrk_broadcast_remove(tetra_bit_reader* r, tetra_mle_pdu* pdu) {
    if (tetra_bits_present(r)) {
        mle_read_removal_optional(r, &pdu->remove);
    }
    return tetra_bits_ok(r);
}

static void
mle_report_nwrk_broadcast_remove(const mle_ctx* ctx, const tetra_mle_pdu* pdu) {
    const tetra_mle_broadcast_removal* const b = &pdu->remove;
    DSD_FPRINTF(stderr, "[TETRA MLE D-NWRK-BROADCAST-REMOVE] CC=%d CA=%u DA=%u serving=%u\n", ctx->cc, b->ca_count,
                b->da_count, b->serving_present);
}

/* MLE PDU decoding, tables 18.85 and 18.86. */

typedef int (*mle_decoder)(tetra_bit_reader* r, tetra_mle_pdu* pdu);

static int
mle_decode_extended(tetra_bit_reader* r, tetra_mle_pdu* pdu) {
    pdu->extension = (uint8_t)tetra_bits_read(r, 4);
    if (!tetra_bits_ok(r)) {
        return 0;
    }
    if (pdu->extension == TETRA_MLE_D_NWRK_BROADCAST_DA) {
        return mle_decode_nwrk_broadcast_da(r, pdu);
    }
    if (pdu->extension == TETRA_MLE_D_NWRK_BCAST_REMOVE) {
        return mle_decode_nwrk_broadcast_remove(r, pdu);
    }
    return 0;
}

int
tetra_mle_decode(const uint8_t* bits, int nbits, tetra_mle_pdu* out) {
    static const mle_decoder k_decoders[8] = {
        [TETRA_MLE_D_NEW_CELL] = mle_decode_new_cell,
        [TETRA_MLE_D_PREPARE_FAIL] = mle_decode_prepare_fail,
        [TETRA_MLE_D_NWRK_BROADCAST] = mle_decode_nwrk_broadcast,
        [TETRA_MLE_D_NWRK_BCAST_EXT] = mle_decode_nwrk_broadcast_ext,
        [TETRA_MLE_D_RESTORE_ACK] = mle_decode_restore_ack,
        [TETRA_MLE_D_RESTORE_FAIL] = mle_decode_restore_fail,
        [TETRA_MLE_D_CHANNEL_RESPONSE] = mle_decode_channel_response,
        [TETRA_MLE_EXTENDED_PDU] = mle_decode_extended,
    };
    if (!out) {
        return 0;
    }
    DSD_MEMSET(out, 0, sizeof *out);
    tetra_bit_reader r = tetra_bits_reader(bits, nbits, 0);
    if (tetra_bits_read(&r, 3) != TETRA_MLE_PD_MLE) {
        return 0;
    }
    out->type = (uint8_t)tetra_bits_read(&r, 3);
    return tetra_bits_ok(&r) && k_decoders[out->type & 7u](&r, out);
}

/* The MAC address an MM PDU came with (tetra_mm_addr), with the network of the cell it was decoded on. */
static tetra_mm_addr
mle_mm_addr(const tetra_state_t* ts, const tetra_mac_sdu* sdu) {
    tetra_mm_addr a = {0};
    if (!sdu || !sdu->has_addr) {
        return a; /* no MAC PDU, or one without an address of its own: no address (UNKNOWN, not valid) */
    }
    a.valid = 1;
    if (ts->net_known && !ts->dmo) {
        a.mcc = ts->mcc;
        a.mnc = ts->mnc;
    }
    switch (sdu->addr.type) {
        case TETRA_MAC_ADDR_SSI:
        case TETRA_MAC_ADDR_SSI_EVENT:
        case TETRA_MAC_ADDR_SSI_USAGE: a.type = TETRA_MM_ADDR_SSI; break;
        case TETRA_MAC_ADDR_USSI: a.type = TETRA_MM_ADDR_USSI; break;
        case TETRA_MAC_ADDR_SMI:
        case TETRA_MAC_ADDR_SMI_EVENT: a.type = TETRA_MM_ADDR_SMI; break;
        case TETRA_MAC_ADDR_EVENT_LABEL: a.type = TETRA_MM_ADDR_EVENT_LABEL; return a;
        default: a.type = TETRA_MM_ADDR_UNKNOWN; return a;
    }
    a.encrypted = sdu->addr.esi;
    a.ssi = a.encrypted ? 0u : sdu->addr.ssi;
    return a;
}

/* Acting on a complete MLE PDU. */

/* The SDU after the fields of a D-NEW-CELL or D-PREPARE-FAIL is an MM PDU without its protocol discriminator (tables
 * 18.6 and 18.7). */
static void
mle_report_mm_sdu(const mle_ctx* ctx, const tetra_mle_pdu* pdu) {
    if (ctx->nbits - pdu->sdu_pos > 0) {
        const tetra_mm_addr addr = mle_mm_addr(ctx->ts, ctx->sdu);
        tetra_mm_dispatch_as(ctx->bits + pdu->sdu_pos, ctx->nbits - pdu->sdu_pos, ctx->cc,
                             tetra_mac_sdu_other_cell(ctx->sdu), &addr, ctx->opts, ctx->state);
    }
}

static void
mle_report_restore_ack(const mle_ctx* ctx, const tetra_mle_pdu* pdu) {
    cmce_report_call_restore(ctx, &pdu->restore_ack.call);
}

/* How a downlink MLE PDU is named and acted on. D-RESTORE-FAIL and D-CHANNEL RESPONSE concern one MS's cell
 * reselection or channel request; nothing acts on them. */
typedef struct {
    const char* name; /* in the truncation note */
    void (*report)(const mle_ctx* ctx, const tetra_mle_pdu* pdu);
} mle_kind;

static const mle_kind k_mle_kinds[8] = {
    [TETRA_MLE_D_NEW_CELL] = {"D-NEW-CELL", mle_report_mm_sdu},
    [TETRA_MLE_D_PREPARE_FAIL] = {"D-PREPARE-FAIL", mle_report_mm_sdu},
    [TETRA_MLE_D_NWRK_BROADCAST] = {"D-NWRK-BROADCAST", mle_report_nwrk_broadcast},
    [TETRA_MLE_D_NWRK_BCAST_EXT] = {"D-NWRK-BROADCAST-EXT", mle_report_nwrk_broadcast_ext},
    [TETRA_MLE_D_RESTORE_ACK] = {"D-RESTORE-ACK", mle_report_restore_ack},
    [TETRA_MLE_D_RESTORE_FAIL] = {"D-RESTORE-FAIL", NULL},
    [TETRA_MLE_D_CHANNEL_RESPONSE] = {"D-CHANNEL-RESPONSE", NULL},
    [TETRA_MLE_EXTENDED_PDU] = {NULL, NULL},
};

static const mle_kind k_mle_extended_kinds[2] = {
    [TETRA_MLE_D_NWRK_BROADCAST_DA] = {"D-NWRK-BROADCAST-DA", mle_report_nwrk_broadcast_da},
    [TETRA_MLE_D_NWRK_BCAST_REMOVE] = {"D-NWRK-BROADCAST-REMOVE", mle_report_nwrk_broadcast_remove},
};

/* The kind of the decoded PDU; NULL when the TM-SDU ends before its PDU type, or before or at an extension that is not
 * decoded, which goes unremarked. */
static const mle_kind*
mle_kind_of(const mle_ctx* ctx, const tetra_mle_pdu* pdu) {
    if (ctx->nbits < 6) {
        return NULL;
    }
    if (pdu->type != TETRA_MLE_EXTENDED_PDU) {
        return &k_mle_kinds[pdu->type & 7u];
    }
    if (ctx->nbits < 10 || pdu->extension > TETRA_MLE_D_NWRK_BCAST_REMOVE) {
        return NULL;
    }
    return &k_mle_extended_kinds[pdu->extension];
}

static void
parse_mle(const mle_ctx* ctx) {
    tetra_mle_pdu pdu;
    const int complete = tetra_mle_decode(ctx->bits, ctx->nbits, &pdu);
    const mle_kind* const kind = mle_kind_of(ctx, &pdu);
    if (!kind) {
        return;
    }
    if (complete) {
        if (kind->report) {
            kind->report(ctx, &pdu);
        }
    } else if (pdu.type == TETRA_MLE_D_RESTORE_ACK && pdu.restore_ack.call_present) {
        (void)cmce_reject(ctx, "D-CALL-RESTORE");
    } else {
        mle_reject(ctx, kind->name);
    }
}

/* Entry point. */

void
tetra_mle_dispatch_sdu(const uint8_t* bits, int nbits, int cc, tetra_mac_sdu* sdu, dsd_opts* opts, dsd_state* state) {
    tetra_state_t* const ts = tetra_st(state);
    if (!bits || !ts) {
        return;
    }
    const mle_ctx ctx = {opts, state, ts, sdu, bits, cc, nbits};
    tetra_bit_reader r = tetra_bits_reader(bits, nbits, 0);
    const uint32_t protocol = tetra_bits_read(&r, 3); /* protocol discriminator, table 18.87 */
    if (!tetra_bits_ok(&r)) {
        return;
    }
    switch (protocol) {
        case TETRA_MLE_PD_MM: {
            const tetra_mm_addr addr = mle_mm_addr(ts, sdu);
            tetra_mm_dispatch_as(bits + 3, nbits - 3, cc, tetra_mac_sdu_other_cell(sdu), &addr, opts, state);
            break;
        }
        case TETRA_MLE_PD_CMCE: parse_cmce(&r, &ctx); break;
        case TETRA_MLE_PD_SNDCP: parse_sndcp(&r, &ctx); break;
        case TETRA_MLE_PD_MLE: parse_mle(&ctx); break;
        default:
            TETRA_LOG_PAYLOAD(ts, "[TETRA MLE] CC=%d protocol_discriminator=%u (%d bits)\n", cc, protocol, nbits);
            break;
    }
}

void
tetra_mle_dispatch(const uint8_t* bits, int nbits, int cc, dsd_opts* opts, dsd_state* state) {
    tetra_mle_dispatch_sdu(bits, nbits, cc, NULL, opts, state);
}
