// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #1062: P25 Phase 1 Source ID Extension ($49) pairing, Tait's Subscriber FQ-SUID, and the link control service
 * options octets.
 *
 * A $49 names the talker of the voice user that required it (TIA-102.AABF-D §7.3.1 S=1, §7.3.29), and must be the next
 * link control after it: the next LDU1's, one superframe on, with the LDU2 between them read on the same stream. It
 * fills that call only while the call has no source, and never replaces a source or splits a call. Anything else it
 * follows leaves every call as it is.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/embedded_alias.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_live_position.h>
#include <dsd-neo/core/position_attribution.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_lcw.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "p25p1_sidext.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

static int g_tunes;

dsd_trunk_tune_result
// NOLINTNEXTLINE(misc-use-internal-linkage)
trunk_tune_to_freq(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)request_id;
    (void)ted_sps;
    g_tunes++;
    opts->trunk_is_tuned = 1;
    state->p25_vc_freq[0] = state->p25_vc_freq[1] = freq;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = freq;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

dsd_trunk_tune_result
// NOLINTNEXTLINE(misc-use-internal-linkage)
return_to_cc(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)request_id;
    opts->trunk_is_tuned = 0;
    state->p25_vc_freq[0] = state->p25_vc_freq[1] = 0;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = 0;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

/* How many alias parts the link control decoder handed to the alias assemblers. */
static int g_alias_parts;

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_header_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
    g_alias_parts++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_blocks_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
    g_alias_parts++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
l3h_embedded_alias_blocks_phase1(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
    g_alias_parts++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
tait_iso7_embedded_alias_decode(const dsd_opts* opts, dsd_state* state, uint8_t slot, int16_t len,
                                const uint8_t* input) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)len;
    (void)input;
    g_alias_parts++;
}

/* The Motorola single-message GPS reports the link control decoder made, and whether the last named a checked sender. */
static int g_apx_reports;
static int g_apx_source_verified;

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_gps(const dsd_opts* opts, dsd_state* state, const uint8_t lc_bits[], const dsd_gps_report_ctx* ctx) {
    (void)opts;
    (void)state;
    (void)lc_bits;
    g_apx_reports++;
    g_apx_source_verified = ctx != NULL ? (int)ctx->source_verified : -1;
    return 0;
}

/* The L3Harris GPS reports the link control decoder made, and whether the last named a checked sender. */
static int g_harris_reports;
static int g_harris_source_verified;

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_harris(const dsd_opts* opts, dsd_state* state, const uint8_t* body, const dsd_gps_report_ctx* ctx) {
    (void)opts;
    (void)state;
    (void)body;
    g_harris_reports++;
    g_harris_source_verified = ctx != NULL ? (int)ctx->source_verified : -1;
    return 0;
}

/* Made-up identities. */
enum {
    TG = 1001,
    UNIT = 0x0A0B0C,      /* a private call's target */
    RADIO_A = 0x001234,   /* a local radio */
    RADIO_B = 0x005678,   /* another radio */
    HOME_UNIT = 0x0BEEF1, /* the unit a Source ID Extension names */
    HOME_WACN = 0xBEE00,
    HOME_SYS = 0x123,
    LDU = 864, /* P25P1_LDU_DIBITS */
    BASE_CLOCK = 100000,
};

static int
expect_eq_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL %s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static void
set_bits_msb(uint8_t* bits, int start, int width, unsigned value) {
    for (int i = 0; i < width; i++) {
        bits[start + i] = (uint8_t)((value >> (width - 1 - i)) & 1U);
    }
}

typedef struct {
    dsd_opts* opts;
    dsd_state* st;
} fixture;

static void
install_tuning_hooks(void) {
    dsd_trunk_tuning_hooks hooks = {0};
    hooks.tune_to_freq_request = trunk_tune_to_freq;
    hooks.return_to_cc_request = return_to_cc;
    dsd_trunk_tuning_hooks_set(hooks);
}

/* A conventional P25 Phase 1 receiver (trunking off), no call yet, the symbol clock at BASE_CLOCK. */
static fixture
fixture_open(void) {
    fixture f = {(dsd_opts*)calloc(1, sizeof(dsd_opts)), (dsd_state*)calloc(1, sizeof(dsd_state))};
    Event_History_I* history = (Event_History_I*)calloc(2U, sizeof(Event_History_I));
    if (!f.opts || !f.st || !history) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        exit(2);
    }
    f.st->event_history_s = history;
    init_event_history(&history[0], 0, DSD_EVENT_HISTORY_LEN);
    init_event_history(&history[1], 0, DSD_EVENT_HISTORY_LEN);
    f.st->synctype = DSD_SYNC_P25P1_POS;
    f.st->lastsynctype = DSD_SYNC_P25P1_POS;
    f.st->symbol_clock = BASE_CLOCK;
    f.st->symbol_clock_epoch = 3U;
    f.st->carrier_seq = 5U;
    p25_sm_init_ctx(p25_sm_get_ctx(), f.opts, f.st);
    return f;
}

static void
fixture_close(fixture* f) {
    dsd_state_ext_free_all(f->st);
    free(f->st->event_history_s);
    free(f->st);
    free(f->opts);
}

/* The place of a unit entered @p offset dibits after BASE_CLOCK on the stream the fixture reads now. */
static dsd_p25p1_unit_place
place_at(const fixture* f, int offset) {
    dsd_p25p1_unit_place place = dsd_state_p25p1_unit_place_now(f->st);
    place.clock = (uint64_t)BASE_CLOCK + (uint64_t)offset;
    return place;
}

/* The link control of an LDU1 entered @p offset dibits after BASE_CLOCK, hard-decoded unless @p soft. The symbol clock
 * stands at the LDU1's end when its link control decodes. */
static void
ldu1_lc(fixture* f, const uint8_t* lc, int offset, int soft) {
    uint8_t bits[72];
    DSD_MEMCPY(bits, lc, sizeof bits);
    const dsd_p25p1_unit_place entry = place_at(f, offset);
    f->st->symbol_clock = entry.clock + (uint64_t)LDU;
    f->st->p25_p1_lcw_soft = (uint8_t)(soft != 0);
    p25_lcw_at(f->opts, f->st, bits, 0, &entry);
    f->st->p25_p1_lcw_soft = 0U;
}

/* An LDU2 entered @p offset dibits after BASE_CLOCK and read whole. */
static void
ldu2(fixture* f, int offset) {
    const dsd_p25p1_unit_place entry = place_at(f, offset);
    f->st->symbol_clock = entry.clock + (uint64_t)LDU;
    p25p1_sidext_note_ldu2(f->st, &entry);
}

/* $00 Group Voice Channel User: service options octet 2, S octet 3 bit 0, group octets 4-5, source octets 6-8. */
static void
lc_group(uint8_t* lc, int s_bit, unsigned svc, unsigned group, unsigned source) {
    DSD_MEMSET(lc, 0, 72);
    set_bits_msb(lc, 16, 8, svc);
    set_bits_msb(lc, 31, 1, (unsigned)s_bit);
    set_bits_msb(lc, 32, 16, group);
    set_bits_msb(lc, 48, 24, source);
}

/* Motorola LCGRGR (MFID $90 LCO $00): the $00 layout with the supergroup for the group. */
static void
lc_lcgrgr(uint8_t* lc, int s_bit, unsigned sg, unsigned source) {
    lc_group(lc, s_bit, 0U, sg, source);
    set_bits_msb(lc, 8, 8, 0x90U);
}

/* $03 Unit to Unit Voice Channel User: MFID octet 1, service options octet 2, target 3-5, source 6-8. */
static void
lc_private(uint8_t* lc, unsigned svc, unsigned target, unsigned source) {
    DSD_MEMSET(lc, 0, 72);
    set_bits_msb(lc, 0, 8, 0x03U);
    set_bits_msb(lc, 16, 8, svc);
    set_bits_msb(lc, 24, 24, target);
    set_bits_msb(lc, 48, 24, source);
}

/* $4A Unit to Unit Voice Channel User - Extended (§7.3.29): Reserved and S (1) octet 1, service options octet 2, target
 * 3-5, Source ID 6-8. */
static void
lc_private_ext(uint8_t* lc, unsigned svc, unsigned target, unsigned source_id) {
    DSD_MEMSET(lc, 0, 72);
    set_bits_msb(lc, 0, 8, 0x4AU);
    set_bits_msb(lc, 8, 8, 0x01U);
    set_bits_msb(lc, 16, 8, svc);
    set_bits_msb(lc, 24, 24, target);
    set_bits_msb(lc, 48, 24, source_id);
}

/* $49 Source ID Extension (§7.3.32): WACN bits 16-35, System ID 36-47, unit 48-71. */
static void
lc_extension(uint8_t* lc, unsigned wacn, unsigned sysid, unsigned unit) {
    DSD_MEMSET(lc, 0, 72);
    set_bits_msb(lc, 0, 8, 0x49U);
    set_bits_msb(lc, 16, 20, wacn);
    set_bits_msb(lc, 36, 12, sysid);
    set_bits_msb(lc, 48, 24, unit);
}

/* Tait Subscriber FQ-SUID (MFID $D8 format $01), the $49 layout. */
static void
lc_tait_fq_suid(uint8_t* lc, unsigned wacn, unsigned sysid, unsigned unit) {
    lc_extension(lc, wacn, sysid, unit);
    set_bits_msb(lc, 0, 8, 0x01U);
    set_bits_msb(lc, 8, 8, 0xD8U);
}

static dsd_call_snapshot
slot0(const fixture* f) {
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof call);
    (void)dsd_call_state_get(f->st, 0U, &call);
    return call;
}

static int harris_gps_source_verified(dsd_opts* opts, dsd_state* state);
static int apx_gps_source_verified(fixture* f);
static fixture trunked_fixture_open(int is_private, uint32_t target, uint32_t grant_src);
static void trunked_fixture_close(fixture* f);

/* A requesting voice user @p requester at 0, its LDU2 at +1 LDU (unless @p no_ldu2), and the home $49 at @p ext_offset.
 * Returns the call epoch the requester left. */
/* The request the last superframe()'s requester left (dsd_state::p25_p1_sidext.call_epoch), read before anything else. */
static uint64_t g_requested_epoch;

static uint64_t
superframe(fixture* f, const uint8_t* requester, int no_ldu2, int ext_offset) {
    ldu1_lc(f, requester, 0, 0);
    g_requested_epoch = f->st->p25_p1_sidext.call_epoch;
    const uint64_t epoch = slot0(f).epoch;
    if (!no_ldu2) {
        ldu2(f, LDU);
    }
    uint8_t ext[72];
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(f, ext, ext_offset, 0);
    return epoch;
}

/* The live position of a call that names nobody goes when a paired $49 gives the call its talker. */
static int
test_paired_extension_ends_an_anonymous_position(void) {
    fixture f = fixture_open();
    uint8_t lc[72];
    lc_group(lc, 1, 0U, TG, 0U);
    ldu1_lc(&f, lc, 0, 0);
    const dsd_gps_report_ctx report = {.protocol = DSD_SYNC_P25P1_POS, .pos_verified = 1U};
    int rc = expect_eq_int("anonymous position bound", dsd_p25_live_position_bind(f.st, &report, "fix"), 1);
    ldu2(&f, LDU);
    rc |= expect_eq_int("anonymous position shows", strcmp(dsd_live_position_text(f.st, 0U), "fix"), 0);
    lc_extension(lc, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, lc, 2 * LDU, 0);
    rc |= expect_eq_int("anonymous position: the call filled", (int)slot0(&f).ota_source_id, HOME_UNIT);
    rc |= expect_eq_int("anonymous position gone", dsd_live_position_text(f.st, 0U)[0], '\0');
    fixture_close(&f);
    return rc;
}

/* A paired $49 fills the call its voice user left with no source: the same call, the unit unchecked (no alias learned
 * for it), the crypto not marked inherited. $00 S=1, LCGRGR S=1 and a $4A naming Source ID 0 each ask for it. */
static int
test_paired_extension_fills_an_absent_source(void) {
    int rc = 0;
    for (int kind = 0; kind < 3; kind++) {
        static const char* const names[] = {"$00", "LCGRGR", "$4A"};
        char tag[128];
        fixture f = fixture_open();
        uint8_t req[72];
        uint32_t target = TG;
        if (kind == 0) {
            lc_group(req, 1, 0U, TG, 0U);
        } else if (kind == 1) {
            lc_lcgrgr(req, 1, TG, 0U);
        } else {
            lc_private_ext(req, 0U, UNIT, 0U);
            target = UNIT;
        }
        const uint64_t epoch = superframe(&f, req, 0, 2 * LDU);
        const dsd_call_snapshot call = slot0(&f);
        DSD_SNPRINTF(tag, sizeof tag, "%s request: one call", names[kind]);
        rc |= expect_eq_int(tag, epoch != 0U && call.epoch == epoch && call.phase == DSD_CALL_PHASE_ACTIVE, 1);
        DSD_SNPRINTF(tag, sizeof tag, "%s request: the target kept", names[kind]);
        rc |= expect_eq_int(tag, (int)call.ota_target_id, (int)target);
        DSD_SNPRINTF(tag, sizeof tag, "%s request: filled with the extension's unit", names[kind]);
        rc |= expect_eq_int(tag, (int)call.ota_source_id, HOME_UNIT);
        DSD_SNPRINTF(tag, sizeof tag, "%s request: the unit never checked", names[kind]);
        rc |= expect_eq_int(tag, dsd_call_state_source_learnable(f.st, &call), 0);
        DSD_SNPRINTF(tag, sizeof tag, "%s request: crypto not inherited", names[kind]);
        rc |= expect_eq_int(tag, p25_crypto_live_is_inherited(f.st, 0), 0);
        DSD_SNPRINTF(tag, sizeof tag, "%s request: taken", names[kind]);
        rc |= expect_eq_int(tag, (int)f.st->p25_p1_sidext.call_epoch, 0);
        fixture_close(&f);
    }

    /* The call keeps its service options and the encryption it received: the extension carries none. */
    fixture f = fixture_open();
    uint8_t req[72];
    uint8_t ext[72];
    lc_group(req, 1, 0x85U, TG, 0U); /* emergency, clear, priority 5 */
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, req, 0, 0);
    for (int repeat = 0; repeat < 2; repeat++) {
        (void)p25_crypto_resolve(f.opts, f.st, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x1234, UINT64_C(0x0102030405060708),
                                 TG);
    }
    const dsd_call_snapshot before = slot0(&f);
    rc |= expect_eq_int("metadata fixture",
                        before.service_options == 0x85U && before.algid == 0x84 && before.kid == 0x1234
                            && before.crypto_received == (DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID),
                        1);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    const dsd_call_snapshot after = slot0(&f);
    rc |= expect_eq_int("metadata: filled", after.epoch == before.epoch && after.ota_source_id == HOME_UNIT, 1);
    rc |= expect_eq_int("metadata: service options kept",
                        after.has_service_metadata == 1U && after.service_options == 0x85U && after.emergency == 1U
                            && after.priority == 5U,
                        1);
    rc |= expect_eq_int("metadata: received encryption kept",
                        after.algid == 0x84 && after.kid == 0x1234 && after.crypto == before.crypto
                            && after.crypto_received == before.crypto_received,
                        1);
    fixture_close(&f);
    return rc;
}

/* A call that already has a source keeps it: the voice user named a working address, or the call retained one. */
static int
test_paired_extension_never_replaces_a_source(void) {
    int rc = 0;
    fixture f = fixture_open();
    uint8_t req[72];
    lc_group(req, 1, 0U, TG, RADIO_A);
    const uint64_t epoch = superframe(&f, req, 0, 2 * LDU);
    dsd_call_snapshot call = slot0(&f);
    rc |= expect_eq_int("working address: no request", (int)g_requested_epoch, 0);
    rc |= expect_eq_int("working address kept: one call", call.epoch == epoch, 1);
    rc |= expect_eq_int("working address kept: source", (int)call.ota_source_id, RADIO_A);
    fixture_close(&f);

    /* $4A's Source ID is the call's source: the extension leaves it, whatever unit it names. */
    f = fixture_open();
    lc_private_ext(req, 0U, UNIT, RADIO_B);
    const uint64_t epoch_4a = superframe(&f, req, 0, 2 * LDU);
    call = slot0(&f);
    rc |= expect_eq_int("$4A Source ID: no request", (int)g_requested_epoch, 0);
    rc |= expect_eq_int("$4A Source ID kept: one call", call.epoch == epoch_4a, 1);
    rc |= expect_eq_int("$4A Source ID kept: source", (int)call.ota_source_id, RADIO_B);
    fixture_close(&f);

    /* A voice user naming working address 0 on a call that retained a source asks for nothing. */
    f = fixture_open();
    lc_group(req, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, req, -2 * LDU, 0);
    lc_group(req, 1, 0U, TG, 0U);
    const uint64_t epoch_kept = superframe(&f, req, 0, 2 * LDU);
    call = slot0(&f);
    rc |= expect_eq_int("retained source: no request", (int)g_requested_epoch, 0);
    rc |= expect_eq_int("retained source kept: one call", call.epoch == epoch_kept, 1);
    rc |= expect_eq_int("retained source kept: source", (int)call.ota_source_id, RADIO_A);
    fixture_close(&f);
    return rc;
}

/* The extension is due one superframe after its request: +1728 dibits by the grid's slips (12) at most, on the same
 * clock epoch, carrier and reception, with the stream holding until its link control decodes. */
static int
test_extension_place(void) {
    static const struct {
        int offset;
        int pairs;
    } offsets[] = {
        {2 * LDU, 1},      {2 * LDU + 12, 1}, {2 * LDU - 12, 1}, {2 * LDU + 13, 0},
        {2 * LDU - 13, 0}, {4 * LDU, 0},      {6 * LDU, 0},
    };

    int rc = 0;
    char tag[128];
    for (size_t i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
        fixture f = fixture_open();
        uint8_t req[72];
        lc_group(req, 1, 0U, TG, 0U);
        (void)superframe(&f, req, 0, offsets[i].offset);
        DSD_SNPRINTF(tag, sizeof tag, "extension at %+d dibits", offsets[i].offset);
        rc |= expect_eq_int(tag, (int)slot0(&f).ota_source_id, offsets[i].pairs ? HOME_UNIT : 0);
        fixture_close(&f);
    }

    /* Another clock epoch, carrier or reception generation for the extension's LDU1. */
    for (int change = 0; change < 3; change++) {
        static const char* const names[] = {"clock epoch", "carrier", "reception"};
        fixture f = fixture_open();
        uint8_t req[72];
        uint8_t ext[72];
        lc_group(req, 1, 0U, TG, 0U);
        lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
        ldu1_lc(&f, req, 0, 0);
        ldu2(&f, LDU);
        if (change == 0) {
            f.st->symbol_clock_epoch++;
        } else if (change == 1) {
            f.st->carrier_seq++;
        } else {
            f.st->rx_id.epoch++;
        }
        ldu1_lc(&f, ext, 2 * LDU, 0);
        DSD_SNPRINTF(tag, sizeof tag, "extension on another %s", names[change]);
        rc |= expect_eq_int(tag, (int)slot0(&f).ota_source_id, 0);
        fixture_close(&f);
    }

    /* The stream changed while the extension's LDU1 was read: its entry was on the requester's stream, but not now. */
    fixture f = fixture_open();
    uint8_t req[72];
    uint8_t ext[72];
    lc_group(req, 1, 0U, TG, 0U);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, req, 0, 0);
    ldu2(&f, LDU);
    const dsd_p25p1_unit_place entry = place_at(&f, 2 * LDU);
    f.st->symbol_clock_epoch++;
    p25_lcw_at(f.opts, f.st, ext, 0, &entry);
    rc |= expect_eq_int("stream changed during the extension's LDU1", (int)slot0(&f).ota_source_id, 0);
    fixture_close(&f);

    /* A retune (the reception generation's high half) while the extension's LDU1 was read. */
    f = fixture_open();
    ldu1_lc(&f, req, 0, 0);
    ldu2(&f, LDU);
    const dsd_p25p1_unit_place retuned = place_at(&f, 2 * LDU);
    f.st->rx_tune_seq++;
    p25_lcw_at(f.opts, f.st, ext, 0, &retuned);
    rc |= expect_eq_int("retune during the extension's LDU1", (int)slot0(&f).ota_source_id, 0);
    fixture_close(&f);
    return rc;
}

/* The LDU2 between them must be read, in its place: none (a header, a lost unit or a hunt in between), or one out of
 * place, and the extension pairs with nothing. */
static int
test_extension_needs_the_ldu2_between(void) {
    int rc = 0;
    fixture f = fixture_open();
    uint8_t req[72];
    lc_group(req, 1, 0U, TG, 0U);
    (void)superframe(&f, req, 1, 2 * LDU);
    rc |= expect_eq_int("no LDU2 between", (int)slot0(&f).ota_source_id, 0);
    fixture_close(&f);

    f = fixture_open();
    uint8_t ext[72];
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, req, 0, 0);
    ldu2(&f, LDU + 40);
    rc |= expect_eq_int("LDU2 out of place drops the request", (int)f.st->p25_p1_sidext.call_epoch, 0);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("LDU2 out of place", (int)slot0(&f).ota_source_id, 0);
    fixture_close(&f);

    /* A second LDU2 in the same place (a repeat the decoder read twice) drops it at once. */
    f = fixture_open();
    ldu1_lc(&f, req, 0, 0);
    ldu2(&f, LDU);
    rc |= expect_eq_int("first LDU2 keeps the request", f.st->p25_p1_sidext.ldu2_seen, 1);
    ldu2(&f, LDU + 4);
    rc |= expect_eq_int("second LDU2 drops the request", (int)f.st->p25_p1_sidext.call_epoch, 0);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("second LDU2", (int)slot0(&f).ota_source_id, 0);
    fixture_close(&f);
    return rc;
}

/* Every link control takes the request: another one between the request and the extension (a status update, a
 * protected link control, a vendor one) leaves the extension unpaired, and so does a TDULC. */
static int
test_any_link_control_takes_the_request(void) {
    int rc = 0;
    static const uint8_t between_formats[][2] = {{0x5A, 0x00}, {0x80, 0x00}, {0x00, 0x90}};
    for (size_t i = 0; i < sizeof between_formats / sizeof between_formats[0]; i++) {
        char tag[96];
        fixture f = fixture_open();
        uint8_t req[72];
        uint8_t mid[72];
        uint8_t ext[72];
        lc_group(req, 1, 0U, TG, 0U);
        DSD_MEMSET(mid, 0, sizeof mid);
        set_bits_msb(mid, 0, 8, between_formats[i][0]);
        set_bits_msb(mid, 8, 8, between_formats[i][1]);
        if (between_formats[i][1] == 0x90) {
            set_bits_msb(mid, 0, 8, 0x01); /* MFID $90 LCO $01: LCGRGU, an update */
        }
        lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
        ldu1_lc(&f, req, 0, 0);
        ldu2(&f, LDU);
        p25_lcw(f.opts, f.st, mid, 0);
        ldu1_lc(&f, ext, 2 * LDU, 0);
        DSD_SNPRINTF(tag, sizeof tag, "link control %02X/%02X between", between_formats[i][0], between_formats[i][1]);
        rc |= expect_eq_int(tag, (int)slot0(&f).ota_source_id, 0);
        fixture_close(&f);
    }

    fixture f = fixture_open();
    uint8_t req[72];
    uint8_t ext[72];
    lc_group(req, 1, 0U, TG, 0U);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, req, 0, 0);
    ldu2(&f, LDU); /* the request is ready: only the TDULC keeps it from pairing */
    p25_lcw_from_tdulc(f.opts, f.st, ext, 0, NULL, 0U);
    rc |= expect_eq_int("TDULC takes the request", (int)f.st->p25_p1_sidext.call_epoch, 0);
    rc |= expect_eq_int("TDULC extension fills nothing", (int)slot0(&f).ota_source_id, 0);
    fixture_close(&f);
    return rc;
}

/* A group call with no source and no mark, opened by a local voice user (Motorola LCGRGR, S=0, source 0: no checked
 * 0, which only the standard formats mark) at 2 LDUs before the requester. */
static uint64_t
open_fillable_group_call(fixture* f) {
    uint8_t lc[72];
    lc_lcgrgr(lc, 0, TG, 0U);
    ldu1_lc(f, lc, -2 * LDU, 0);
    const dsd_call_snapshot call = slot0(f);
    return call.phase == DSD_CALL_PHASE_ACTIVE && call.ota_source_id == 0U && call.source_zero_checked == 0U
                   && call.source_absent == 0U
               ? call.epoch
               : 0U;
}

/* Voice users that ask for nothing, each on a call the extension could otherwise fill, so the one reason is all that
 * holds the request back: a local address (S=0), a soft-erasure recovery, no LDU1 place, MFID $01 (no S bit defined),
 * a start the trunk state machine declined, a stream that changed while the requester's LDU1 was read, and a $4A
 * naming target 0, whose conventional start publishes no call of its own. Then the calls the extension may not fill:
 * a checked 0 and a telephone call. A status or answer request with S=1 is no voice user. */
static int
test_requests_that_do_not_arm(void) {
    int rc = 0;
    uint8_t req[72];
    uint8_t ext[72];
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);

    for (int mode = 0; mode < 7; mode++) {
        static const char* const names[] = {"S=0 voice user",       "soft voice user", "no LDU1 place", "MFID $01",
                                            "declined voice start", "stream changed",  "$4A target 0"};
        char tag[128];
        fixture f = fixture_open();
        const uint64_t epoch = open_fillable_group_call(&f);
        DSD_SNPRINTF(tag, sizeof tag, "%s: fillable call", names[mode]);
        rc |= expect_eq_int(tag, epoch != 0U, 1);
        lc_group(req, 1, 0U, TG, 0U);
        if (mode == 0) {
            lc_lcgrgr(req, 0, TG, 0U);
        } else if (mode == 3) {
            set_bits_msb(req, 8, 8, 0x01U);
        } else if (mode == 4) {
            f.opts->trunk_enable = 1; /* no assignment: the state machine declines the start */
        } else if (mode == 6) {
            lc_private_ext(req, 0U, 0U, 0U);
        }
        if (mode == 2) {
            p25_lcw(f.opts, f.st, req, 0);
        } else if (mode == 5) {
            const dsd_p25p1_unit_place entry = place_at(&f, 0);
            f.st->symbol_clock = entry.clock + (uint64_t)LDU;
            f.st->carrier_seq++;
            p25_lcw_at(f.opts, f.st, req, 0, &entry);
        } else {
            ldu1_lc(&f, req, 0, mode == 1);
        }
        DSD_SNPRINTF(tag, sizeof tag, "%s: no request", names[mode]);
        rc |= expect_eq_int(tag, (int)f.st->p25_p1_sidext.call_epoch, 0);
        if (mode != 5) {
            ldu2(&f, LDU);
            ldu1_lc(&f, ext, 2 * LDU, 0);
            const dsd_call_snapshot call = slot0(&f);
            DSD_SNPRINTF(tag, sizeof tag, "%s: nothing filled", names[mode]);
            rc |= expect_eq_int(tag, call.epoch == epoch && call.ota_source_id == 0U, 1);
        }
        fixture_close(&f);
    }

    /* A checked 0 (issue #1036) and a telephone call (issue #1041) are talkers of their own: no request. */
    fixture f = fixture_open();
    lc_group(req, 0, 0U, TG, 0U);
    ldu1_lc(&f, req, -2 * LDU, 0);
    rc |= expect_eq_int("checked 0 call", slot0(&f).source_zero_checked, 1);
    lc_group(req, 1, 0U, TG, 0U);
    ldu1_lc(&f, req, 0, 0);
    rc |= expect_eq_int("checked 0: no request", (int)f.st->p25_p1_sidext.call_epoch, 0);
    fixture_close(&f);

    f = fixture_open();
    DSD_MEMSET(req, 0, sizeof req);
    set_bits_msb(req, 0, 8, 0x46U);
    set_bits_msb(req, 48, 24, UNIT);
    ldu1_lc(&f, req, -2 * LDU, 0);
    rc |= expect_eq_int("telephone call", slot0(&f).source_absent, 1);
    lc_private_ext(req, 0U, UNIT, 0U);
    ldu1_lc(&f, req, 0, 0);
    rc |= expect_eq_int("telephone call: no request", (int)f.st->p25_p1_sidext.call_epoch, 0);
    fixture_close(&f);

    /* A status update, a message update or an extended function command, each with every reserved and S bit set, on a
       fillable call: no voice user, no request. */
    static const uint8_t non_voice[] = {0x5BU, 0x5CU, 0x53U, 0x56U, 0x5AU};
    for (size_t i = 0; i < sizeof non_voice / sizeof non_voice[0]; i++) {
        char tag[96];
        fixture g = fixture_open();
        const uint64_t fillable = open_fillable_group_call(&g);
        uint8_t msg[72];
        DSD_MEMSET(msg, 0, sizeof msg);
        set_bits_msb(msg, 0, 8, non_voice[i]);
        set_bits_msb(msg, 8, 16, 0xFFFFU);
        ldu1_lc(&g, msg, 0, 0);
        DSD_SNPRINTF(tag, sizeof tag, "%02X: no request", non_voice[i]);
        rc |= expect_eq_int(tag, (int)g.st->p25_p1_sidext.call_epoch, 0);
        ldu2(&g, LDU);
        ldu1_lc(&g, ext, 2 * LDU, 0);
        DSD_SNPRINTF(tag, sizeof tag, "%02X: nothing filled", non_voice[i]);
        rc |= expect_eq_int(tag, slot0(&g).epoch == fillable && slot0(&g).ota_source_id == 0U, 1);
        fixture_close(&g);
    }

    /* $45 Unit to Unit Answer Request with S=1 (octet 2 bit 0) on a fillable call. */
    f = fixture_open();
    const uint64_t epoch = open_fillable_group_call(&f);
    uint8_t answer[72];
    DSD_MEMSET(answer, 0, sizeof answer);
    set_bits_msb(answer, 0, 8, 0x45);
    set_bits_msb(answer, 23, 1, 1U);
    set_bits_msb(answer, 24, 24, UNIT);
    ldu1_lc(&f, answer, 0, 0);
    rc |= expect_eq_int("answer request: no request", (int)f.st->p25_p1_sidext.call_epoch, 0);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("answer request: nothing filled", slot0(&f).epoch == epoch && slot0(&f).ota_source_id == 0U, 1);
    fixture_close(&f);
    return rc;
}

/* The call the request was made for must still be the one open, still without a source: another call opened since
 * (its terminator missed, the same target), or a source the requesting call gained another way, and the extension
 * fills nothing. */
static int
test_extension_needs_the_requesting_call(void) {
    int rc = 0;
    uint8_t req[72];
    uint8_t ext[72];
    lc_group(req, 1, 0U, TG, 0U);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);

    fixture f = fixture_open();
    ldu1_lc(&f, req, 0, 0);
    const uint64_t requesting = slot0(&f).epoch;
    ldu2(&f, LDU);
    const dsd_call_observation another = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = TG,
        .policy_target_id = TG,
        .observed_m = 2.0,
    };
    rc |= expect_eq_int("another call begins", dsd_call_state_observe(f.st, &another, DSD_CALL_BOUNDARY_BEGIN) > 0, 1);
    const uint64_t other = slot0(&f).epoch;
    rc |= expect_eq_int("another call is another epoch", other != requesting, 1);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("another call: nothing filled", slot0(&f).epoch == other && slot0(&f).ota_source_id == 0U, 1);
    fixture_close(&f);

    f = fixture_open();
    ldu1_lc(&f, req, 0, 0);
    const uint64_t epoch = slot0(&f).epoch;
    ldu2(&f, LDU);
    const dsd_call_observation sourced = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = TG,
        .policy_target_id = TG,
        .ota_source_id = RADIO_A,
    };
    (void)dsd_call_state_observe(f.st, &sourced, DSD_CALL_BOUNDARY_CONTINUE);
    rc |= expect_eq_int("requesting call gained a source",
                        slot0(&f).epoch == epoch && slot0(&f).ota_source_id == RADIO_A, 1);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("source gained: kept", slot0(&f).epoch == epoch && slot0(&f).ota_source_id == RADIO_A, 1);
    fixture_close(&f);
    return rc;
}

/* The extension must name a radio of a known system, read hard: a soft recovery, WACN or System ID 0, unit 0 or a
 * special address fill nothing. */
static int
test_extension_fields(void) {
    static const struct {
        const char* name;
        unsigned wacn;
        unsigned sysid;
        unsigned unit;
        int soft;
        int doubts; /* a subscriber it does not fill with is a second radio; unit 0 or a special address names none */
    } cases[] = {
        {"soft extension", HOME_WACN, HOME_SYS, HOME_UNIT, 1, 1}, {"WACN 0", 0U, HOME_SYS, HOME_UNIT, 0, 1},
        {"System ID 0", HOME_WACN, 0U, HOME_UNIT, 0, 1},          {"unit 0", HOME_WACN, HOME_SYS, 0U, 0, 0},
        {"special unit", HOME_WACN, HOME_SYS, 0xFFFFFDU, 0, 0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fixture f = fixture_open();
        uint8_t req[72];
        uint8_t ext[72];
        lc_group(req, 1, 0U, TG, 0U);
        lc_extension(ext, cases[i].wacn, cases[i].sysid, cases[i].unit);
        ldu1_lc(&f, req, 0, 0);
        const uint64_t epoch = slot0(&f).epoch;
        ldu2(&f, LDU);
        const uint64_t revision = slot0(&f).revision;
        ldu1_lc(&f, ext, 2 * LDU, cases[i].soft);
        const dsd_call_snapshot call = slot0(&f);
        rc |= expect_eq_int(cases[i].name, call.epoch == epoch && call.ota_source_id == 0U, 1);
        char tag[96];
        DSD_SNPRINTF(tag, sizeof tag, "%s: doubt", cases[i].name);
        rc |= expect_eq_int(tag, f.st->p25_p1_doubt_transmission != 0U, cases[i].doubts);
        if (!cases[i].doubts) {
            DSD_SNPRINTF(tag, sizeof tag, "%s: the call untouched", cases[i].name);
            rc |= expect_eq_int(tag, call.revision == revision && call.source_doubted == 0U, 1);
        }
        fixture_close(&f);
    }

    /* A soft-decoded Tait FQ-SUID doubts too. */
    fixture f = fixture_open();
    uint8_t lc[72];
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    lc_tait_fq_suid(lc, HOME_WACN, HOME_SYS, RADIO_B);
    f.st->p25_p1_lcw_soft = 1U;
    p25_lcw(f.opts, f.st, lc, 0);
    f.st->p25_p1_lcw_soft = 0U;
    rc |= expect_eq_int("soft Tait: doubt", slot0(&f).source_doubted, 1);
    fixture_close(&f);
    return rc;
}

/* A Source ID Extension no voice user asked for, after a local radio's checked call, keeps its talker, epoch and
 * verdict. */
static int
test_orphan_extension_leaves_a_checked_call(void) {
    int rc = 0;
    fixture f = fixture_open();
    f.st->rx_id.valid |= DSD_RXID_P25_WACN;
    f.st->rx_id.p25_wacn = HOME_WACN;
    f.st->rx_id.p25_sysid = HOME_SYS;
    uint8_t lc[72];
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    const dsd_call_snapshot before = slot0(&f);
    rc |= expect_eq_int("checked local call learnable", dsd_call_state_source_learnable(f.st, &before), 1);
    rc |= expect_eq_int("checked local call: GPS names its talker", harris_gps_source_verified(f.opts, f.st), 1);

    /* One naming a special address names no radio: the verdict stays (issue #1041 withdrew it), and so does the GPS
       pairing. */
    lc_extension(lc, HOME_WACN, HOME_SYS, 0xFFFFFDU);
    ldu1_lc(&f, lc, 2 * LDU, 0);
    const dsd_call_snapshot special = slot0(&f);
    rc |= expect_eq_int("special extension: call and talker kept",
                        special.epoch == before.epoch && special.ota_source_id == RADIO_A, 1);
    rc |= expect_eq_int("special extension: still learnable", dsd_call_state_source_learnable(f.st, &special), 1);
    rc |= expect_eq_int("special extension: GPS still names its talker", harris_gps_source_verified(f.opts, f.st), 1);

    /* One naming another radio (after a message update, a status update or an extended function command, with S set
       or not, it names that message's sender) keeps the call and its talker, but shows a second radio on the
       transmission: its talker is in doubt, unchecked, and no two-part GPS update is assembled on it any more. Each on a
       fresh checked call. */
    static const uint8_t requesters[] = {0x5BU, 0x5CU, 0x53U, 0x56U, 0x5AU};
    for (size_t i = 0; i < sizeof requesters / sizeof requesters[0]; i++) {
        char tag[96];
        fixture g = fixture_open();
        lc_group(lc, 0, 0U, TG, RADIO_A);
        ldu1_lc(&g, lc, 0, 0);
        const dsd_call_snapshot fresh = slot0(&g);
        DSD_SNPRINTF(tag, sizeof tag, "extension after %02X: checked first", requesters[i]);
        rc |= expect_eq_int(tag, dsd_call_state_source_learnable(g.st, &fresh), 1);
        uint8_t msg[72];
        DSD_MEMSET(msg, 0, sizeof msg);
        set_bits_msb(msg, 0, 8, requesters[i]);
        set_bits_msb(msg, 8, 16, 0xFFFFU); /* every reserved and S bit set */
        ldu1_lc(&g, msg, 2 * LDU, 0);
        lc_extension(lc, HOME_WACN, HOME_SYS, RADIO_B);
        ldu1_lc(&g, lc, 4 * LDU, 0);
        const dsd_call_snapshot now = slot0(&g);
        DSD_SNPRINTF(tag, sizeof tag, "extension after %02X: call and talker kept", requesters[i]);
        rc |= expect_eq_int(tag, now.epoch == fresh.epoch && now.ota_source_id == RADIO_A, 1);
        DSD_SNPRINTF(tag, sizeof tag, "extension after %02X: verdict withdrawn", requesters[i]);
        rc |= expect_eq_int(tag, dsd_call_state_source_learnable(g.st, &now), 0);
        DSD_SNPRINTF(tag, sizeof tag, "extension after %02X: no two-part GPS", requesters[i]);
        rc |= expect_eq_int(tag, harris_gps_source_verified(g.opts, g.st), -1);
        fixture_close(&g);
    }
    fixture_close(&f);

    /* A special address in the TDULC that ended a checked call leaves its verdict and evidence too. */
    f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    const dsd_position_attribution evidence = f.st->p25_p1_lc_attribution;
    lc_extension(lc, HOME_WACN, HOME_SYS, 0xFFFFFDU);
    rc |= expect_eq_int("call ends", dsd_call_state_end(f.st, 0U, dsd_decode_now_mono_s()) > 0, 1);
    const dsd_call_snapshot ended = slot0(&f);
    rc |= expect_eq_int("ended call learnable", dsd_call_state_source_learnable(f.st, &ended), 1);
    p25_lcw_from_tdulc(f.opts, f.st, lc, 0, NULL, ended.epoch);
    const dsd_call_snapshot after_tdulc = slot0(&f);
    rc |= expect_eq_int("TDULC special extension: talker kept", (int)after_tdulc.ota_source_id, RADIO_A);
    rc |= expect_eq_int("TDULC special extension: still learnable", dsd_call_state_source_learnable(f.st, &after_tdulc),
                        1);
    rc |= expect_eq_int("TDULC special extension: GPS evidence kept",
                        f.st->p25_p1_lc_attribution.source == evidence.source
                            && f.st->p25_p1_lc_attribution.call_epoch == evidence.call_epoch,
                        1);
    fixture_close(&f);
    return rc;
}

/* A followed group call from RADIO_A on a trunked Phase 1 voice channel, its voice user decoded hard. */
static int
init_trunked_call(dsd_opts* opts, dsd_state* state) {
    const long freq = 851125000;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_enc_calls = 1;
    opts->trunk_hangtime = 2.0F;
    state->synctype = DSD_SYNC_P25P1_POS;
    state->lastsynctype = DSD_SYNC_P25P1_POS;
    state->p25_cc_freq = 851000000;
    state->trunk_cc_freq = 851000000;
    state->p25_iden_fdma[1].base_freq = 851000000 / 5;
    state->p25_iden_fdma[1].chan_type = 0;
    state->p25_iden_fdma[1].chan_spac = 100;
    state->p25_iden_fdma[1].trust = 2;
    state->p25_iden_fdma[1].populated = 1;
    state->p25_chan_tdma_explicit[1] = 1;
    g_tunes = 0;
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    p25_sm_init_ctx(sm, opts, state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x100A, freq, TG, RADIO_A, 0);
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(sm, opts, state, &ev);
    uint8_t lc[72];
    lc_group(lc, 0, 0U, TG, RADIO_A);
    p25_lcw(opts, state, lc, 0);
    dsd_call_snapshot call;
    return sm->state == P25_SM_TUNED && g_tunes == 1 && dsd_call_state_get(state, 0U, &call) > 0
           && call.phase == DSD_CALL_PHASE_ACTIVE && call.ota_source_id == RADIO_A
           && dsd_call_state_source_learnable(state, &call);
}

/* An L3Harris GPS update (MFID $A4 LCO 42 then 43) on the open call; returns whether its report named a checked sender
 * (-1 when no report was made). */
static int
harris_gps_source_verified(dsd_opts* opts, dsd_state* state) {
    uint8_t lc[72];
    DSD_MEMSET(lc, 0, sizeof lc);
    set_bits_msb(lc, 0, 8, 0x2AU);
    set_bits_msb(lc, 8, 8, 0xA4U);
    const int before = g_harris_reports;
    p25_lcw(opts, state, lc, 0);
    set_bits_msb(lc, 0, 8, 0x2BU);
    p25_lcw(opts, state, lc, 0);
    return g_harris_reports == before + 1 ? g_harris_source_verified : -1;
}

/* Under a trunk assignment that kept its talker (a grant's, or one held across a fade), a call published with no
 * source is still that talker's as far as the state machine knows: a paired extension changes neither. Nor does it
 * fill an assignment that is a telephone call. An assignment with no talker and no mark is filled with the call. */
static int extension_on_a_trunked_call(int mode, const char* name, char* tag, size_t tag_size);

static int
test_extension_keeps_an_assignments_talker(void) {
    int rc = 0;
    for (int mode = 0; mode < 3; mode++) {
        static const char* const names[] = {"kept talker", "telephone assignment", "no talker"};
        char tag[128];
        rc |= extension_on_a_trunked_call(mode, names[mode], tag, sizeof tag);
    }
    return rc;
}

static int
extension_on_a_trunked_call(int mode, const char* name, char* tag, size_t tag_size) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    rc |= expect_eq_int("trunked fixture", init_trunked_call(opts, state), 1);
    /* The canonical call reopened with no source, the assignment holding its talker. */
    rc |= expect_eq_int("call ends", dsd_call_state_end(state, 0U, dsd_decode_now_mono_s()) > 0, 1);
    const dsd_call_observation reopened = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = TG,
        .policy_target_id = TG,
        .observed_m = 3.0,
    };
    rc |= expect_eq_int("call reopens", dsd_call_state_observe(state, &reopened, DSD_CALL_BOUNDARY_BEGIN) > 0, 1);
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    rc |= expect_eq_int("reopened call has no source", call.ota_source_id == 0U && sm->slots[0].src == RADIO_A, 1);
    if (mode != 0) {
        sm->slots[0].src = 0;
        sm->slots[0].source_absent = (uint8_t)(mode == 1);
    }
    state->symbol_clock_epoch = 3U;
    state->carrier_seq = 5U;
    state->p25_p1_sidext.call_epoch = call.epoch;
    state->p25_p1_sidext.target = TG;
    state->p25_p1_sidext.kind = (uint8_t)DSD_CALL_KIND_GROUP_VOICE;
    state->p25_p1_sidext.ldu2_seen = 1U;
    state->p25_p1_sidext.place = dsd_state_p25p1_unit_place_now(state);
    state->p25_p1_sidext.place.clock = BASE_CLOCK;
    dsd_p25p1_unit_place entry = state->p25_p1_sidext.place;
    entry.clock += (uint64_t)(2 * LDU);
    state->symbol_clock = entry.clock + (uint64_t)LDU;
    uint8_t ext[72];
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    p25_lcw_at(opts, state, ext, 0, &entry);
    (void)dsd_call_state_get(state, 0U, &call);
    const int want_src = mode == 0 ? RADIO_A : mode == 1 ? 0 : HOME_UNIT;
    DSD_SNPRINTF(tag, tag_size, "%s: assignment source", name);
    rc |= expect_eq_int(tag, sm->slots[0].src, want_src);
    DSD_SNPRINTF(tag, tag_size, "%s: call source", name);
    rc |= expect_eq_int(tag, (int)call.ota_source_id, mode == 2 ? HOME_UNIT : 0);
    if (mode == 2) {
        DSD_SNPRINTF(tag, tag_size, "%s: filled source unchecked", name);
        rc |= expect_eq_int(tag, (sm->slots[0].identity_checked & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U, 0);
        rc |= expect_eq_int("filled call not learnable", dsd_call_state_source_learnable(state, &call), 0);
    }
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int locality_across_transmissions(void);
static int locality_of_other_namings(void);

/* The same number switching between an address that needs a Source ID Extension and a local one on one call, with no
 * end decoded between them, is another radio, though the call goes on: nothing the first began sending carries over
 * to the second (its L3Harris GPS Part A, its L3Harris alias fragments, the alias staged on the call's row, the live
 * alias), in either direction. */
static int
test_locality_change_forgets_the_other_radio(void) {
    int rc = 0;
    for (int first_local = 0; first_local < 2; first_local++) {
        char tag[128];
        const char* dir = first_local ? "local then roaming" : "roaming then local";
        fixture f = fixture_open();
        f.st->rx_id.epoch = 7U;
        uint8_t lc[72];
        lc_group(lc, !first_local, 0U, TG, RADIO_A);
        ldu1_lc(&f, lc, 0, 0);
        const uint64_t epoch = slot0(&f).epoch;
        DSD_SNPRINTF(tag, sizeof tag, "%s: alias published", dir);
        rc |= expect_eq_int(tag, dsd_event_enrich_alias(f.st, 0U, DSD_SYNC_P25P1_POS, epoch, "FIRST RADIO") >= 0, 1);
        const Event_History* row = &f.st->event_history_s[0].Event_History_Items[0];
        DSD_SNPRINTF(tag, sizeof tag, "%s: alias staged", dir);
        rc |= expect_eq_int(tag, strcmp(row->alias, "FIRST RADIO") == 0, 1);
        DSD_MEMSET(lc, 0, sizeof lc);
        set_bits_msb(lc, 0, 8, 0x2AU);
        set_bits_msb(lc, 8, 8, 0xA4U);
        p25_lcw(f.opts, f.st, lc, 0);
        DSD_SNPRINTF(tag, sizeof tag, "%s: GPS Part A waits", dir);
        rc |= expect_eq_int(tag, f.st->p25_p1_harris_part_a.valid, 1);
        f.st->p25_l3h_alias_phase1[0].mask = 1U;
        f.st->p25_l3h_alias_phase1[0].src = RADIO_A;
        f.st->p25_l3h_alias_phase1[0].tg = TG;
        f.st->p25_apx_alias_rx[0].valid = 1U;
        f.st->p25_apx_alias_rx[0].epoch = epoch;

        lc_group(lc, first_local, 0U, TG, RADIO_A);
        ldu1_lc(&f, lc, 2 * LDU, 0);
        DSD_SNPRINTF(tag, sizeof tag, "%s: the call goes on", dir);
        rc |= expect_eq_int(tag, slot0(&f).epoch == epoch && slot0(&f).ota_source_id == RADIO_A, 1);
        DSD_SNPRINTF(tag, sizeof tag, "%s: GPS Part A dropped", dir);
        rc |= expect_eq_int(tag, f.st->p25_p1_harris_part_a.valid, 0);
        DSD_SNPRINTF(tag, sizeof tag, "%s: alias fragments dropped", dir);
        rc |=
            expect_eq_int(tag, f.st->p25_l3h_alias_phase1[0].mask == 0U && f.st->p25_l3h_alias_phase1[0].src == 0U, 1);
        DSD_SNPRINTF(tag, sizeof tag, "%s: Motorola alias blocks dropped", dir);
        rc |= expect_eq_int(tag, f.st->p25_apx_alias_rx[0].valid, 0);
        DSD_SNPRINTF(tag, sizeof tag, "%s: staged alias dropped", dir);
        rc |= expect_eq_int(tag, row->alias[0], '\0');
        DSD_SNPRINTF(tag, sizeof tag, "%s: live alias dropped", dir);
        rc |= expect_eq_int(tag, f.st->generic_talker_alias[0][0], '\0');
        const int reports = g_harris_reports;
        set_bits_msb(lc, 0, 8, 0x2BU);
        set_bits_msb(lc, 8, 8, 0xA4U);
        p25_lcw(f.opts, f.st, lc, 0);
        DSD_SNPRINTF(tag, sizeof tag, "%s: no GPS from two radios' halves", dir);
        rc |= expect_eq_int(tag, g_harris_reports, reports);
        fixture_close(&f);
    }

    rc |= locality_across_transmissions();
    rc |= locality_of_other_namings();
    return rc;
}

/* Sends an L3Harris GPS Part A (MFID $A4 LCO 42) on slot 0's open call. */
static void
harris_part_a(fixture* f) {
    uint8_t lc[72];
    DSD_MEMSET(lc, 0, sizeof lc);
    set_bits_msb(lc, 0, 8, 0x2AU);
    set_bits_msb(lc, 8, 8, 0xA4U);
    p25_lcw(f->opts, f->st, lc, 0);
}

/* Sends the matching Part B (LCO 43); returns whether a report was made. */
static int
harris_part_b_reports(fixture* f) {
    uint8_t lc[72];
    DSD_MEMSET(lc, 0, sizeof lc);
    set_bits_msb(lc, 0, 8, 0x2BU);
    set_bits_msb(lc, 8, 8, 0xA4U);
    const int before = g_harris_reports;
    p25_lcw(f->opts, f->st, lc, 0);
    return g_harris_reports != before;
}

/* The comparison follows the call's transmission: a sync loss healed into a new epoch of the same transmission still
 * compares it (the local radio's voice user drops the Part A sent on the reacquired call), and a new transmission never
 * does (its own alias and Part A, received before its first local voice user, stay). */
static int
locality_across_transmissions(void) {
    int rc = 0;
    for (int healed = 1; healed >= 0; healed--) {
        const char* name = healed ? "reacquired" : "new transmission";
        char tag[128];
        fixture f = fixture_open();
        f.st->rx_id.epoch = 7U;
        uint8_t lc[72];
        lc_group(lc, 1, 0U, TG, RADIO_A);
        ldu1_lc(&f, lc, 0, 0);
        const dsd_call_snapshot first = slot0(&f);
        const double now = dsd_decode_now_mono_s();
        DSD_SNPRINTF(tag, sizeof tag, "%s: call ends", name);
        rc |= expect_eq_int(
            tag,
            (healed ? dsd_call_state_end_ex(f.st, 0U, now, DSD_CALL_END_SYNC_LOSS) : dsd_call_state_end(f.st, 0U, now))
                > 0,
            1);
        const dsd_call_observation reopened = {
            .protocol = DSD_SYNC_P25P1_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = TG,
            .policy_target_id = TG,
            .ota_source_id = RADIO_A,
            .observed_m = now + 0.2,
        };
        DSD_SNPRINTF(tag, sizeof tag, "%s: call reopens", name);
        rc |= expect_eq_int(tag, dsd_call_state_observe(f.st, &reopened, DSD_CALL_BOUNDARY_BEGIN) > 0, 1);
        dsd_event_sync_slot(f.opts, f.st, 0U); /* as a publisher renders the reopened call's row */
        const dsd_call_snapshot second = slot0(&f);
        DSD_SNPRINTF(tag, sizeof tag, "%s: another epoch", name);
        rc |= expect_eq_int(tag, second.epoch != first.epoch, 1);
        DSD_SNPRINTF(tag, sizeof tag, "%s: transmission", name);
        rc |= expect_eq_int(tag, dsd_call_snapshot_transmission(&second) == dsd_call_snapshot_transmission(&first),
                            healed);
        rc |= expect_eq_int("alias published",
                            dsd_event_enrich_alias(f.st, 0U, DSD_SYNC_P25P1_POS, second.epoch, "ALIAS") >= 0, 1);
        harris_part_a(&f);
        lc_group(lc, 0, 0U, TG, RADIO_A);
        ldu1_lc(&f, lc, 2 * LDU, 0);
        const Event_History* row = &f.st->event_history_s[0].Event_History_Items[0];
        DSD_SNPRINTF(tag, sizeof tag, "%s: GPS Part A", name);
        rc |= expect_eq_int(tag, f.st->p25_p1_harris_part_a.valid, !healed);
        DSD_SNPRINTF(tag, sizeof tag, "%s: staged alias", name);
        rc |= expect_eq_int(tag, strcmp(row->alias, "ALIAS") == 0, !healed);
        DSD_SNPRINTF(tag, sizeof tag, "%s: GPS report", name);
        rc |= expect_eq_int(tag, harris_part_b_reports(&f), !healed);
        fixture_close(&f);
    }
    return rc;
}

/* The radio compared is not only the one a voice user names: a voice user needing the extension with working address
 * 0 names the radio the call kept, the other system's way; a radio a paired $49 filled was named that way too. MFID
 * $01, whose S bit is undefined, names it neither way. */
static int
locality_of_other_namings(void) {
    int rc = 0;
    uint8_t lc[72];
    uint8_t ext[72];
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);

    /* A local A, then S=1 with working address 0 on A's call (the call keeps A), then local A again. */
    fixture f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    lc_group(lc, 1, 0U, TG, 0U);
    ldu1_lc(&f, lc, 2 * LDU, 0);
    rc |= expect_eq_int("kept radio: call keeps A", (int)slot0(&f).ota_source_id, RADIO_A);
    harris_part_a(&f);
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    rc |= expect_eq_int("kept radio: GPS Part A dropped", f.st->p25_p1_harris_part_a.valid, 0);
    rc |= expect_eq_int("kept radio: no GPS from two radios' halves", harris_part_b_reports(&f), 0);
    fixture_close(&f);

    /* S=1 with working address 0, a paired $49 naming H, then local H. */
    f = fixture_open();
    lc_group(lc, 1, 0U, TG, 0U);
    ldu1_lc(&f, lc, 0, 0);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("filled radio: call filled", (int)slot0(&f).ota_source_id, HOME_UNIT);
    harris_part_a(&f);
    lc_group(lc, 0, 0U, TG, HOME_UNIT);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    rc |= expect_eq_int("filled radio: GPS Part A dropped", f.st->p25_p1_harris_part_a.valid, 0);
    rc |= expect_eq_int("filled radio: no GPS from two radios' halves", harris_part_b_reports(&f), 0);
    fixture_close(&f);

    /* Local A, then $00 with MFID $01 and bit 31 set naming A: no locality change, nothing dropped. */
    f = fixture_open();
    f.st->rx_id.epoch = 7U;
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    const uint64_t epoch = slot0(&f).epoch;
    rc |= expect_eq_int("MFID $01: alias published",
                        dsd_event_enrich_alias(f.st, 0U, DSD_SYNC_P25P1_POS, epoch, "LOCAL A") >= 0, 1);
    harris_part_a(&f);
    lc_group(lc, 1, 0U, TG, RADIO_A);
    set_bits_msb(lc, 8, 8, 0x01U);
    ldu1_lc(&f, lc, 2 * LDU, 0);
    const Event_History* row = &f.st->event_history_s[0].Event_History_Items[0];
    rc |= expect_eq_int("MFID $01: GPS Part A kept", f.st->p25_p1_harris_part_a.valid, 1);
    rc |= expect_eq_int("MFID $01: staged alias kept", strcmp(row->alias, "LOCAL A") == 0, 1);
    fixture_close(&f);

    /* MFID $01 with bit 31 clear after a roaming A, and $03 under MFID $01: the undefined S bit never checks a source. */
    for (int format = 0; format < 2; format++) {
        f = fixture_open();
        lc_group(lc, 1, 0U, TG, RADIO_A);
        ldu1_lc(&f, lc, 0, 0);
        if (format == 0) {
            lc_group(lc, 0, 0U, TG, RADIO_A);
        } else {
            lc_private(lc, 0U, UNIT, RADIO_A);
        }
        set_bits_msb(lc, 8, 8, 0x01U);
        ldu1_lc(&f, lc, 2 * LDU, 0);
        const dsd_call_snapshot call = slot0(&f);
        rc |= expect_eq_int(format == 0 ? "MFID $01 $00: source not checked" : "MFID $01 $03: source not checked",
                            dsd_call_state_source_learnable(f.st, &call), 0);
        rc |= expect_eq_int(format == 0 ? "MFID $01 $00: no GPS evidence" : "MFID $01 $03: no GPS evidence",
                            (int)f.st->p25_p1_lc_attribution.call_epoch, 0);
        rc |= expect_eq_int(format == 0 ? "MFID $01 $00: GPS names no sender" : "MFID $01 $03: GPS names no sender",
                            harris_gps_source_verified(f.opts, f.st), 0);
        fixture_close(&f);
    }
    return rc;
}

/* Sends the alias parts the assemblers take (an L3Harris alias block, a Motorola header and block); returns how many
 * reached them. */
static int
alias_parts_assembled(fixture* f) {
    uint8_t lc[72];
    const int before = g_alias_parts;
    DSD_MEMSET(lc, 0, sizeof lc);
    set_bits_msb(lc, 0, 8, 0x32U);
    set_bits_msb(lc, 8, 8, 0xA4U);
    p25_lcw(f->opts, f->st, lc, 0);
    DSD_MEMSET(lc, 0, sizeof lc);
    set_bits_msb(lc, 0, 8, 0x15U);
    set_bits_msb(lc, 8, 8, 0x90U);
    p25_lcw(f->opts, f->st, lc, 0);
    set_bits_msb(lc, 0, 8, 0x17U);
    p25_lcw(f->opts, f->st, lc, 0);
    return g_alias_parts - before;
}

/* A transmission that shows two radios under one call puts its talker in doubt: for its remainder no two-part L3Harris
 * GPS update is paired and no multi-block alias is assembled, whatever comes after (the first radio's extension
 * returning, the talker's voice user reconfirming it), while the call keeps its talker. A roaming radio repeating its
 * own extension, or a new transmission, is no doubt. */
static int
test_conflicting_identity_puts_the_talker_in_doubt(void) {
    int rc = 0;
    uint8_t lc[72];
    uint8_t ext[72];

    /* Control: a roaming radio with working address 0 repeats, every superframe, the extension that filled its call. */
    fixture f = fixture_open();
    lc_group(lc, 1, 0U, TG, 0U);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    for (int sf = 0; sf < 3; sf++) {
        ldu1_lc(&f, lc, 4 * sf * LDU, 0);
        ldu2(&f, (4 * sf + 1) * LDU);
        ldu1_lc(&f, ext, (4 * sf + 2) * LDU, 0);
    }
    rc |= expect_eq_int("roaming radio: call filled", (int)slot0(&f).ota_source_id, HOME_UNIT);
    rc |= expect_eq_int("roaming radio: no doubt from its own repeats", f.st->p25_p1_doubt_transmission != 0U, 0);
    harris_part_a(&f);
    rc |= expect_eq_int("roaming radio: two-part GPS pairs", harris_part_b_reports(&f), 1);
    rc |= expect_eq_int("roaming radio: alias parts assembled", alias_parts_assembled(&f), 3);
    fixture_close(&f);

    /* A roaming radio with a working address A: its extension names H, no fill; the call keeps A and the extension
       counts as a second radio (decided limit, fail closed). */
    f = fixture_open();
    lc_group(lc, 1, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("working address: call keeps A", (int)slot0(&f).ota_source_id, RADIO_A);
    rc |= expect_eq_int("working address: doubt", slot0(&f).source_doubted, 1);
    fixture_close(&f);

    /* Two roaming radios with working address 0 on one talkgroup, the terminator between them missed: 3001's extension
       fills the call, 3002's shows a second radio, 3001's returns. */
    f = fixture_open();
    lc_group(lc, 1, 0U, TG, 0U);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, lc, 0, 0);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("two roaming radios: first fills", (int)slot0(&f).ota_source_id, HOME_UNIT);
    harris_part_a(&f);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT + 1U);
    ldu1_lc(&f, ext, 6 * LDU, 0);
    rc |= expect_eq_int("two roaming radios: call keeps the first", (int)slot0(&f).ota_source_id, HOME_UNIT);
    rc |= expect_eq_int("two roaming radios: pending GPS half dropped", f.st->p25_p1_harris_part_a.valid, 0);
    harris_part_a(&f);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, ext, 8 * LDU, 0);
    rc |= expect_eq_int("two roaming radios: no GPS after the first returns", harris_part_b_reports(&f), 0);
    rc |= expect_eq_int("two roaming radios: no alias assembled", alias_parts_assembled(&f), 0);
    fixture_close(&f);

    /* A local checked talker, then an extension naming the same unit with another system's home. */
    f = fixture_open();
    f.st->rx_id.valid |= DSD_RXID_P25_WACN;
    f.st->rx_id.p25_wacn = HOME_WACN;
    f.st->rx_id.p25_sysid = HOME_SYS;
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    harris_part_a(&f);
    lc_extension(ext, HOME_WACN + 1U, HOME_SYS + 1U, RADIO_A);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    rc |= expect_eq_int("foreign home, same unit: call and talker kept", (int)slot0(&f).ota_source_id, RADIO_A);
    rc |= expect_eq_int("foreign home, same unit: no GPS", harris_part_b_reports(&f), 0);
    fixture_close(&f);

    /* A Tait FQ-SUID that does not corroborate, then a GPS Part A, the talker's voice user and the Part B. */
    f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    lc_tait_fq_suid(ext, HOME_WACN, HOME_SYS, RADIO_B);
    p25_lcw(f.opts, f.st, ext, 0);
    harris_part_a(&f);
    ldu1_lc(&f, lc, 2 * LDU, 0);
    rc |= expect_eq_int("Tait then halves: no GPS", harris_part_b_reports(&f), 0);
    rc |= expect_eq_int("Tait then halves: no alias assembled", alias_parts_assembled(&f), 0);

    /* The next transmission is no longer in doubt. */
    rc |= expect_eq_int("transmission ends", dsd_call_state_end(f.st, 0U, dsd_decode_now_mono_s()) > 0, 1);
    ldu1_lc(&f, lc, 8 * LDU, 0);
    harris_part_a(&f);
    rc |= expect_eq_int("next transmission: GPS pairs", harris_part_b_reports(&f), 1);
    rc |= expect_eq_int("next transmission: alias assembled", alias_parts_assembled(&f), 3);
    fixture_close(&f);
    return rc;
}

/* A Motorola single-message GPS report (MFID $90 LCO $06) on the open call; returns whether it named a checked sender
 * (-1 when none was made). */
static int
apx_gps_source_verified(fixture* f) {
    uint8_t lc[72];
    DSD_MEMSET(lc, 0, sizeof lc);
    set_bits_msb(lc, 0, 8, 0x06U);
    set_bits_msb(lc, 8, 8, 0x90U);
    const int before = g_apx_reports;
    p25_lcw(f->opts, f->st, lc, 0);
    return g_apx_reports == before + 1 ? g_apx_source_verified : -1;
}

/* Doubt is fail closed for attribution and fires on every conflict: a cached first full SUID that a talker checked
 * later contradicts, a talker checked by its grant alone, an extension differing only in its home (WACN or System ID);
 * it outlives a sync-loss reacquire, and a roaming radio repeating its own extension keeps what it is assembling. */
static int
test_doubt_details(void) {
    int rc = 0;
    uint8_t lc[72];
    uint8_t ext[72];

    /* Doubt withdraws the verdict: a later local voice user's verdict is mirrored again, but the call's learning mark
       keeps it unlearnable, and a single-message GPS names no sender. The conflicting extension also drops a Soft ID
       being assembled at once. */
    fixture f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    rc |= expect_eq_int("checked: single-message GPS names the talker", apx_gps_source_verified(&f), 1);
    f.st->dmr_alias_format[0] = 0x02;
    f.st->dmr_alias_block_len[0] = 4;
    f.st->data_block_counter[0] = 2;
    f.st->dmr_alias_block_segment[0][0][0][0] = 'B';
    /* A position published while the call was already marked: the mark alone would not hide it. */
    f.st->p25_live_position[0].call_epoch = slot0(&f).epoch;
    f.st->p25_live_position[0].source_doubted = 1U;
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("doubt: the live position goes", (int)f.st->p25_live_position[0].call_epoch, 0);
    rc |= expect_eq_int("doubt: Soft ID being assembled goes",
                        f.st->dmr_alias_format[0] == 0 && f.st->dmr_alias_block_len[0] == 0
                            && f.st->data_block_counter[0] == 0 && f.st->dmr_alias_block_segment[0][0][0][0] == 0,
                        1);
    rc |= expect_eq_int("doubt: GPS evidence goes at once", (int)f.st->p25_p1_lc_attribution.call_epoch, 0);
    rc |= expect_eq_int("doubt: the call is marked", slot0(&f).source_doubted, 1);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    const dsd_call_snapshot doubted = slot0(&f);
    rc |= expect_eq_int("doubt: local voice user's verdict mirrored, call marked",
                        doubted.source_checked == 1U && doubted.source_doubted == 1U, 1);
    rc |= expect_eq_int("doubt: local voice user's talker not learnable",
                        dsd_call_state_source_learnable(f.st, &doubted), 0);
    rc |=
        expect_eq_int("doubt: local voice user leaves no GPS evidence", (int)f.st->p25_p1_lc_attribution.call_epoch, 0);
    rc |= expect_eq_int("doubt: single-message GPS names no sender", apx_gps_source_verified(&f), 0);
    fixture_close(&f);

    /* A local talker's transmission repeats no extension of its own (only a roaming radio's does): one naming the
       talker itself with this system's home is a second radio's as well (fail closed). */
    f = fixture_open();
    f.st->rx_id.valid |= DSD_RXID_P25_WACN;
    f.st->rx_id.p25_wacn = HOME_WACN;
    f.st->rx_id.p25_sysid = HOME_SYS;
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_A);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("local talker, its own full SUID: doubt", slot0(&f).source_doubted, 1);
    fixture_close(&f);

    /* A first extension on a call whose last voice user named its source locally (unchecked), then a checked local
       talker: the extension already put the transmission in doubt. */
    f = fixture_open();
    lc_lcgrgr(lc, 0, TG, 0U);
    ldu1_lc(&f, lc, 0, 0);
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    const dsd_call_snapshot cached = slot0(&f);
    rc |= expect_eq_int("cached SUID: transmission in doubt",
                        cached.ota_source_id == RADIO_A && cached.source_doubted == 1U
                            && dsd_call_state_source_learnable(f.st, &cached) == 0,
                        1);
    harris_part_a(&f);
    ldu1_lc(&f, ext, 6 * LDU, 0);
    rc |= expect_eq_int("cached SUID: no GPS", harris_part_b_reports(&f), 0);
    fixture_close(&f);

    /* A talker checked by its grant alone (an anonymous voice start), then an extension naming another radio. */
    f = trunked_fixture_open(0, TG, RADIO_A);
    rc |= expect_eq_int("grant talker: anonymous voice start", p25_sm_emit_active(f.opts, f.st, 0) != 0, 1);
    const dsd_call_snapshot granted = slot0(&f);
    rc |= expect_eq_int("grant talker: checked",
                        granted.ota_source_id == RADIO_A && dsd_call_state_source_learnable(f.st, &granted), 1);
    harris_part_a(&f);
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    const dsd_call_snapshot grant_doubted = slot0(&f);
    rc |= expect_eq_int("grant talker: verdict withdrawn", dsd_call_state_source_learnable(f.st, &grant_doubted), 0);
    rc |= expect_eq_int("grant talker: no GPS", harris_part_b_reports(&f), 0);
    trunked_fixture_close(&f);

    /* After a genuine fill, an extension with the same unit differing only in WACN or only in System ID is no repeat of
       the fill. */
    for (int field = 0; field < 2; field++) {
        f = fixture_open();
        lc_group(lc, 1, 0U, TG, 0U);
        ldu1_lc(&f, lc, 0, 0);
        ldu2(&f, LDU);
        lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
        ldu1_lc(&f, ext, 2 * LDU, 0);
        harris_part_a(&f);
        rc |= expect_eq_int(field == 0 ? "WACN differs: filled, GPS half pending"
                                       : "System ID differs: filled, GPS half pending",
                            (int)slot0(&f).ota_source_id == HOME_UNIT && f.st->p25_p1_harris_part_a.valid == 1U, 1);
        lc_extension(ext, field == 0 ? HOME_WACN + 1U : HOME_WACN, field == 1 ? HOME_SYS + 1U : HOME_SYS, HOME_UNIT);
        ldu1_lc(&f, ext, 4 * LDU, 0);
        rc |= expect_eq_int(field == 0 ? "WACN differs: pending GPS half dropped"
                                       : "System ID differs: pending GPS half dropped",
                            f.st->p25_p1_harris_part_a.valid, 0);
        rc |= expect_eq_int(field == 0 ? "WACN differs: no alias" : "System ID differs: no alias",
                            alias_parts_assembled(&f), 0);
        fixture_close(&f);
    }

    /* The same full SUID as a fill on an earlier transmission is no repeat on this one. */
    f = fixture_open();
    lc_group(lc, 1, 0U, TG, 0U);
    ldu1_lc(&f, lc, 0, 0);
    ldu2(&f, LDU);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |=
        expect_eq_int("earlier transmission: call ends", dsd_call_state_end(f.st, 0U, dsd_decode_now_mono_s()) > 0, 1);
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    rc |= expect_eq_int("earlier transmission: a new call", slot0(&f).source_doubted, 0);
    ldu1_lc(&f, ext, 6 * LDU, 0);
    rc |= expect_eq_int("earlier transmission's SUID: doubt", slot0(&f).source_doubted, 1);
    fixture_close(&f);

    /* An extension naming another subscriber with an incomplete home (WACN 0 or System ID 0) is a second radio too. */
    for (int field = 0; field < 2; field++) {
        f = fixture_open();
        lc_group(lc, 0, 0U, TG, RADIO_A);
        ldu1_lc(&f, lc, 0, 0);
        harris_part_a(&f);
        lc_extension(ext, field == 0 ? 0U : HOME_WACN, field == 1 ? 0U : HOME_SYS, RADIO_B);
        ldu1_lc(&f, ext, 2 * LDU, 0);
        rc |= expect_eq_int(field == 0 ? "WACN 0: doubt" : "System ID 0: doubt", slot0(&f).source_doubted, 1);
        ldu1_lc(&f, lc, 4 * LDU, 0);
        rc |= expect_eq_int(field == 0 ? "WACN 0: no GPS" : "System ID 0: no GPS", harris_part_b_reports(&f), 0);
        fixture_close(&f);
    }

    /* A Tait FQ-SUID on a call an encryption sync opened before any voice user (no target yet) doubts it, and the voice
       user that gives it its identity keeps the epoch and the mark. */
    f = fixture_open();
    const dsd_call_observation provisional = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
        .observed_m = dsd_decode_now_mono_s(),
    };
    rc |= expect_eq_int("provisional call opens",
                        dsd_call_state_observe(f.st, &provisional, DSD_CALL_BOUNDARY_BEGIN) > 0, 1);
    const uint64_t provisional_epoch = slot0(&f).epoch;
    lc_tait_fq_suid(ext, HOME_WACN, HOME_SYS, RADIO_B);
    p25_lcw(f.opts, f.st, ext, 0);
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    const dsd_call_snapshot specialized = slot0(&f);
    rc |= expect_eq_int("provisional, Tait: same epoch, doubted",
                        specialized.epoch == provisional_epoch && specialized.source_doubted == 1U, 1);
    rc |= expect_eq_int("provisional, Tait: not learnable", dsd_call_state_source_learnable(f.st, &specialized), 0);
    fixture_close(&f);

    /* A roaming radio's repeat of the extension that filled its call keeps what it is assembling. */
    f = fixture_open();
    lc_group(lc, 1, 0U, TG, 0U);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, lc, 0, 0);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    harris_part_a(&f);
    f.st->p25_l3h_alias_phase1[0].mask = 1U;
    f.st->p25_apx_alias_rx[0].valid = 1U;
    ldu1_lc(&f, lc, 4 * LDU, 0);
    ldu1_lc(&f, ext, 6 * LDU, 0);
    rc |= expect_eq_int("repeated extension: alias assemblies kept",
                        f.st->p25_l3h_alias_phase1[0].mask == 1U && f.st->p25_apx_alias_rx[0].valid == 1U, 1);
    rc |= expect_eq_int("repeated extension: GPS halves pair", harris_part_b_reports(&f), 1);
    fixture_close(&f);

    /* Doubt raised before a sync loss outlives the reacquire of the same transmission; an explicit end does not. */
    for (int healed = 1; healed >= 0; healed--) {
        f = fixture_open();
        lc_group(lc, 0, 0U, TG, RADIO_A);
        ldu1_lc(&f, lc, 0, 0);
        lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
        ldu1_lc(&f, ext, 2 * LDU, 0);
        const double now = dsd_decode_now_mono_s();
        (void)(healed ? dsd_call_state_end_ex(f.st, 0U, now, DSD_CALL_END_SYNC_LOSS)
                      : dsd_call_state_end(f.st, 0U, now));
        const dsd_call_observation reopened = {
            .protocol = DSD_SYNC_P25P1_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = TG,
            .policy_target_id = TG,
            .ota_source_id = RADIO_A,
            .observed_m = now + 0.2,
        };
        (void)dsd_call_state_observe(f.st, &reopened, DSD_CALL_BOUNDARY_BEGIN);
        ldu1_lc(&f, lc, 4 * LDU, 0);
        harris_part_a(&f);
        rc |= expect_eq_int(healed ? "reacquired: still no GPS" : "new transmission: GPS pairs",
                            harris_part_b_reports(&f), !healed);
        rc |= expect_eq_int(healed ? "reacquired: still no alias" : "new transmission: alias assembled",
                            alias_parts_assembled(&f), healed ? 0 : 3);
        fixture_close(&f);
    }

    /* Motorola alias parts a TDULC carries after the doubted call ended (no call of its own) are not assembled. */
    f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("hangtime: call ends", dsd_call_state_end(f.st, 0U, dsd_decode_now_mono_s()) > 0, 1);
    DSD_MEMSET(lc, 0, sizeof lc);
    set_bits_msb(lc, 0, 8, 0x15U);
    set_bits_msb(lc, 8, 8, 0x90U);
    const int parts = g_alias_parts;
    p25_lcw_from_tdulc(f.opts, f.st, lc, 0, NULL, 0U);
    rc |= expect_eq_int("hangtime: Motorola alias header not assembled", g_alias_parts, parts);
    set_bits_msb(lc, 0, 8, 0x17U);
    p25_lcw_from_tdulc(f.opts, f.st, lc, 0, NULL, 0U);
    rc |= expect_eq_int("hangtime: Motorola alias block not assembled", g_alias_parts, parts);
    fixture_close(&f);
    return rc;
}

/* The call-level mark (dsd_call_snapshot::source_doubted) keeps doubt fail closed wherever the verdict could come back: a
 * sync-loss reacquire (also for detecting the conflict), a voice user that itself reopens the doubted transmission, a
 * checked grant repeat. A voice user opening another transmission is not in doubt. A soft local voice user is no
 * exemption either; a $4A asks for the extension whatever its S bit. */
static int
test_call_level_doubt(void) {
    int rc = 0;
    uint8_t lc[72];
    uint8_t ext[72];

    /* Checked A, a sync-loss reacquire of the same transmission, a GPS Part A, an extension naming B, checked A again
       and the Part B: the conflict is seen though the reacquire dropped the verdict. */
    fixture f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    double now = dsd_decode_now_mono_s();
    (void)dsd_call_state_end_ex(f.st, 0U, now, DSD_CALL_END_SYNC_LOSS);
    const dsd_call_observation heal = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = TG,
        .policy_target_id = TG,
        .ota_source_id = RADIO_A,
        .observed_m = now + 0.2,
    };
    (void)dsd_call_state_observe(f.st, &heal, DSD_CALL_BOUNDARY_BEGIN);
    harris_part_a(&f);
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    const dsd_call_snapshot healed = slot0(&f);
    rc |= expect_eq_int("reacquired: conflict seen", healed.source_doubted, 1);
    rc |= expect_eq_int("reacquired: not learnable", dsd_call_state_source_learnable(f.st, &healed), 0);
    rc |= expect_eq_int("reacquired: no GPS", harris_part_b_reports(&f), 0);

    /* The doubted transmission ends on a sync loss and a voice user reopens it: still not learnable. */
    now = dsd_decode_now_mono_s();
    (void)dsd_call_state_end_ex(f.st, 0U, now, DSD_CALL_END_SYNC_LOSS);
    ldu1_lc(&f, lc, 6 * LDU, 0);
    const dsd_call_snapshot reopened = slot0(&f);
    rc |= expect_eq_int("reopened by a voice user: same transmission",
                        dsd_call_snapshot_transmission(&reopened) == dsd_call_snapshot_transmission(&healed), 1);
    rc |= expect_eq_int("reopened by a voice user: still marked", reopened.source_doubted, 1);
    rc |= expect_eq_int("reopened by a voice user: not learnable", dsd_call_state_source_learnable(f.st, &reopened), 0);

    /* A checked voice user of another radio opens another transmission: it is checked, and names a GPS sender. */
    lc_group(lc, 0, 0U, TG, RADIO_A + 7U);
    ldu1_lc(&f, lc, 8 * LDU, 0);
    const dsd_call_snapshot other = slot0(&f);
    rc |= expect_eq_int("another talker: new call", other.epoch != reopened.epoch && other.source_doubted == 0U, 1);
    rc |= expect_eq_int("another talker: learnable", dsd_call_state_source_learnable(f.st, &other), 1);
    rc |= expect_eq_int("another talker: GPS names it", apx_gps_source_verified(&f), 1);
    fixture_close(&f);

    /* A checked grant repeat after the doubt restores nothing. */
    f = trunked_fixture_open(0, TG, RADIO_A);
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x100A, 851125000, TG, RADIO_A, 0);
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(p25_sm_get_ctx(), f.opts, f.st, &ev);
    const dsd_call_snapshot regranted = slot0(&f);
    rc |= expect_eq_int("grant repeat: still not learnable", dsd_call_state_source_learnable(f.st, &regranted), 0);
    rc |= expect_eq_int("grant repeat: GPS names no sender", apx_gps_source_verified(&f), 0);
    trunked_fixture_close(&f);

    /* Detection reads how voice users named the source, not verdicts: a soft local voice user, then an extension naming
       B, then a hard local voice user and the halves around it: the extension already put the transmission in doubt. */
    f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 1);
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("soft local talker: doubt", slot0(&f).source_doubted, 1);
    harris_part_a(&f);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    rc |= expect_eq_int("soft local talker: no GPS", harris_part_b_reports(&f), 0);
    fixture_close(&f);

    /* A grant-checked talker, a sync-loss reacquire, then an extension naming B: no roaming voice user, so doubt. */
    f = trunked_fixture_open(0, TG, RADIO_A);
    rc |= expect_eq_int("grant, reacquire: anonymous voice start", p25_sm_emit_active(f.opts, f.st, 0) != 0, 1);
    now = dsd_decode_now_mono_s();
    (void)dsd_call_state_end_ex(f.st, 0U, now, DSD_CALL_END_SYNC_LOSS);
    const dsd_call_observation regained = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = TG,
        .policy_target_id = TG,
        .ota_source_id = RADIO_A,
        .observed_m = now + 0.2,
    };
    (void)dsd_call_state_observe(f.st, &regained, DSD_CALL_BOUNDARY_BEGIN);
    harris_part_a(&f);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    rc |= expect_eq_int("grant, reacquire: doubt", slot0(&f).source_doubted, 1);
    rc |= expect_eq_int("grant, reacquire: no GPS", harris_part_b_reports(&f), 0);
    trunked_fixture_close(&f);

    /* A roaming radio whose extension filled its source-less assignment, a checked grant repeat naming the filled unit,
       the same extension again: one roaming radio, no doubt. */
    f = trunked_fixture_open(0, TG, 0U);
    lc_group(lc, 1, 0U, TG, 0U);
    ldu1_lc(&f, lc, 0, 0);
    ldu2(&f, LDU);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    p25_sm_event_t repeat = p25_sm_ev_group_grant(0x100A, 851125000, TG, HOME_UNIT, 0);
    repeat.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(p25_sm_get_ctx(), f.opts, f.st, &repeat);
    ldu1_lc(&f, ext, 4 * LDU, 0);
    rc |= expect_eq_int("roaming, grant repeat: no doubt", f.st->p25_p1_doubt_transmission != 0U, 0);
    rc |= expect_eq_int("roaming, grant repeat: alias assembled", alias_parts_assembled(&f), 3);
    trunked_fixture_close(&f);

    /* A filled home unit ID is never learnable, even after a checked grant repeat naming the same number. */
    f = trunked_fixture_open(0, TG, 0U);
    lc_group(lc, 1, 0U, TG, 0U);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, lc, 0, 0);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    p25_sm_event_t filled_repeat = p25_sm_ev_group_grant(0x100A, 851125000, TG, HOME_UNIT, 0);
    filled_repeat.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(p25_sm_get_ctx(), f.opts, f.st, &filled_repeat);
    const dsd_call_snapshot filled = slot0(&f);
    rc |= expect_eq_int("filled, grant repeat: source kept", (int)filled.ota_source_id, HOME_UNIT);
    rc |= expect_eq_int("filled, grant repeat: not learnable", dsd_call_state_source_learnable(f.st, &filled), 0);
    trunked_fixture_close(&f);

    /* On a roaming radio's transmission a Tait FQ-SUID corroborates nothing, even one naming its working address with
       this system's home. */
    f = fixture_open();
    f.st->rx_id.valid |= DSD_RXID_P25_WACN;
    f.st->rx_id.p25_wacn = HOME_WACN;
    f.st->rx_id.p25_sysid = HOME_SYS;
    lc_group(lc, 1, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    lc_tait_fq_suid(ext, HOME_WACN, HOME_SYS, RADIO_A);
    p25_lcw(f.opts, f.st, ext, 0);
    rc |= expect_eq_int("roaming, Tait naming the working address: doubt", slot0(&f).source_doubted, 1);
    fixture_close(&f);

    /* A voice user with S set naming a special address, or working address 0 with nothing filled, makes no extension
       the talker's own: one naming B puts the transmission in doubt. */
    for (int form = 0; form < 2; form++) {
        f = fixture_open();
        lc_group(lc, 0, 0U, TG, RADIO_A);
        ldu1_lc(&f, lc, 0, 0);
        lc_group(lc, 1, 0U, TG, form == 0 ? 0xFFFFFDU : 0U);
        ldu1_lc(&f, lc, 2 * LDU, 0);
        lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
        ldu1_lc(&f, ext, 4 * LDU, 0);
        rc |= expect_eq_int(form == 0 ? "special address with S set: doubt" : "working address 0, unpaired: doubt",
                            slot0(&f).source_doubted, 1);
        fixture_close(&f);
    }

    /* A $4A's Source ID is a home unit ID: a checked private grant repeat naming the same number leaves it unlearnable. */
    f = trunked_fixture_open(1, UNIT, RADIO_A);
    lc_private_ext(lc, 0U, UNIT, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    p25_sm_event_t private_repeat = p25_sm_ev_indiv_grant(0x100A, 851125000, UNIT, RADIO_A, 0);
    private_repeat.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(p25_sm_get_ctx(), f.opts, f.st, &private_repeat);
    const dsd_call_snapshot home_id = slot0(&f);
    rc |= expect_eq_int("$4A Source ID, grant repeat: not learnable",
                        home_id.ota_source_id == RADIO_A && dsd_call_state_source_learnable(f.st, &home_id) == 0, 1);
    trunked_fixture_close(&f);

    /* A subscriber extension in the TDULC that ended a checked local call withdraws its verdict, keeps its talker. */
    f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    rc |= expect_eq_int("TDULC extension: call ends", dsd_call_state_end(f.st, 0U, dsd_decode_now_mono_s()) > 0, 1);
    const dsd_call_snapshot ended_call = slot0(&f);
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
    p25_lcw_from_tdulc(f.opts, f.st, ext, 0, NULL, ended_call.epoch);
    const dsd_call_snapshot after_ext = slot0(&f);
    rc |= expect_eq_int("TDULC extension: talker and epoch kept",
                        after_ext.epoch == ended_call.epoch && after_ext.ota_source_id == RADIO_A, 1);
    rc |= expect_eq_int("TDULC extension: verdict withdrawn", dsd_call_state_source_learnable(f.st, &after_ext), 0);
    rc |= expect_eq_int(
        "TDULC extension: mirrored verdict and mark",
        ended_call.source_checked == 1U && after_ext.source_checked == 0U && after_ext.source_doubted == 1U, 1);
    fixture_close(&f);

    /* A TDULC that ended no call while the call stays open names nothing on it. */
    f = fixture_open();
    lc_group(lc, 1, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
    p25_lcw_from_tdulc(f.opts, f.st, ext, 0, NULL, 0U);
    rc |= expect_eq_int("unbound TDULC: no doubt", slot0(&f).source_doubted, 0);
    rc |= expect_eq_int("unbound TDULC: no assembly doubt", f.st->p25_p1_doubt_transmission != 0U, 0);
    fixture_close(&f);

    /* A $4A with octet 1 clear (S always 1 by §7.3.29) still asks for the extension. */
    f = fixture_open();
    lc_private_ext(lc, 0U, UNIT, 0U);
    set_bits_msb(lc, 8, 8, 0x00U);
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(&f, lc, 0, 0);
    rc |= expect_eq_int("$4A with S clear: request", f.st->p25_p1_sidext.call_epoch != 0U, 1);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("$4A with S clear: filled", (int)slot0(&f).ota_source_id, HOME_UNIT);
    fixture_close(&f);
    return rc;
}

/* Round of issue #1062 gaps: a conflicting full SUID heard while a sync loss has briefly ended the call is kept for the
 * reacquire; a voice user naming a special address asks for no extension; a doubted transmission shows no Tait alias;
 * a target-0 $4A over a checked private call of the same Source ID leaves it learnable. */
static int
test_more_doubt_paths(void) {
    int rc = 0;
    uint8_t lc[72];
    uint8_t ext[72];

    fixture f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    const double now = dsd_decode_now_mono_s();
    (void)dsd_call_state_end_ex(f.st, 0U, now, DSD_CALL_END_SYNC_LOSS);
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    const dsd_call_observation heal = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = TG,
        .policy_target_id = TG,
        .ota_source_id = RADIO_A,
        .observed_m = now + 0.2,
    };
    (void)dsd_call_state_observe(f.st, &heal, DSD_CALL_BOUNDARY_BEGIN);
    harris_part_a(&f);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    const dsd_call_snapshot healed = slot0(&f);
    rc |= expect_eq_int("conflict during the gap: doubted", healed.source_doubted, 1);
    rc |= expect_eq_int("conflict during the gap: not learnable", dsd_call_state_source_learnable(f.st, &healed), 0);
    rc |= expect_eq_int("conflict during the gap: no GPS", harris_part_b_reports(&f), 0);
    fixture_close(&f);

    f = trunked_fixture_open(0, TG, 0U);
    lc_group(lc, 1, 0U, TG, 0xFFFFFDU);
    ldu1_lc(&f, lc, 0, 0);
    rc |= expect_eq_int("special address with S set: no request", (int)f.st->p25_p1_sidext.call_epoch, 0);
    trunked_fixture_close(&f);

    f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    lc_extension(ext, HOME_WACN, HOME_SYS, RADIO_B);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    const int parts = g_alias_parts;
    DSD_MEMSET(lc, 0, sizeof lc);
    set_bits_msb(lc, 0, 8, 0x00U);
    set_bits_msb(lc, 8, 8, 0xD8U);
    p25_lcw(f.opts, f.st, lc, 0);
    rc |= expect_eq_int("doubted: no Tait alias", g_alias_parts, parts);
    fixture_close(&f);

    f = fixture_open();
    lc_private(lc, 0U, UNIT, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    const dsd_call_snapshot private_call = slot0(&f);
    lc_private_ext(lc, 0U, 0U, RADIO_A);
    ldu1_lc(&f, lc, 2 * LDU, 0);
    const dsd_call_snapshot still = slot0(&f);
    rc |= expect_eq_int("target-0 $4A over a private call: still learnable",
                        still.epoch == private_call.epoch && still.source_doubted == 0U
                            && dsd_call_state_source_learnable(f.st, &still),
                        1);
    fixture_close(&f);
    return rc;
}

/* A trunk assignment from a grant naming @p grant_src (0: none) for @p target (a group, or a unit when @p is_private),
 * tuned on a fixture whose symbol clock stands at BASE_CLOCK. */
static fixture
trunked_fixture_open(int is_private, uint32_t target, uint32_t grant_src) {
    fixture f = {(dsd_opts*)calloc(1, sizeof(dsd_opts)), (dsd_state*)calloc(1, sizeof(dsd_state))};
    if (!f.opts || !f.st) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        exit(2);
    }
    f.opts->trunk_enable = 1;
    f.opts->trunk_tune_group_calls = 1;
    f.opts->trunk_tune_private_calls = 1;
    f.opts->trunk_tune_enc_calls = 1;
    f.opts->trunk_hangtime = 2.0F;
    f.st->synctype = DSD_SYNC_P25P1_POS;
    f.st->lastsynctype = DSD_SYNC_P25P1_POS;
    f.st->p25_cc_freq = 851000000;
    f.st->trunk_cc_freq = 851000000;
    f.st->symbol_clock = BASE_CLOCK;
    f.st->symbol_clock_epoch = 3U;
    f.st->carrier_seq = 5U;
    f.st->p25_iden_fdma[1].base_freq = 851000000 / 5;
    f.st->p25_iden_fdma[1].chan_spac = 100;
    f.st->p25_iden_fdma[1].trust = 2;
    f.st->p25_iden_fdma[1].populated = 1;
    f.st->p25_chan_tdma_explicit[1] = 1;
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    p25_sm_init_ctx(sm, f.opts, f.st);
    p25_sm_event_t ev = is_private ? p25_sm_ev_indiv_grant(0x100A, 851125000, (int)target, (int)grant_src, 0)
                                   : p25_sm_ev_group_grant(0x100A, 851125000, (int)target, (int)grant_src, 0);
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(sm, f.opts, f.st, &ev);
    return f;
}

static void
trunked_fixture_close(fixture* f) {
    dsd_state_ext_free_all(f->st);
    free(f->st);
    free(f->opts);
}

/* On a trunk assignment, a requesting voice user asks for the extension only when the assignment holds no talker and
 * no telephone mark: a grant's talker is the call's, and a telephone call has none to fill. */
static int
test_trunked_requests(void) {
    int rc = 0;
    uint8_t req[72];
    uint8_t ext[72];
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);

    fixture f = trunked_fixture_open(0, TG, RADIO_A);
    rc |= expect_eq_int("grant's talker: tuned", p25_sm_get_ctx()->state, P25_SM_TUNED);
    lc_group(req, 1, 0U, TG, 0U);
    ldu1_lc(&f, req, 0, 0);
    rc |= expect_eq_int("grant's talker: no request", (int)f.st->p25_p1_sidext.call_epoch, 0);
    trunked_fixture_close(&f);

    f = trunked_fixture_open(0, TG, 0U);
    ldu1_lc(&f, req, 0, 0);
    rc |= expect_eq_int("no talker: request", f.st->p25_p1_sidext.call_epoch != 0U, 1);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    const dsd_call_snapshot call = slot0(&f);
    rc |= expect_eq_int("no talker: call filled", (int)call.ota_source_id, HOME_UNIT);
    rc |= expect_eq_int("no talker: assignment filled", p25_sm_get_ctx()->slots[0].src, HOME_UNIT);
    trunked_fixture_close(&f);

    /* The same with the extension's home the received system's: still filled, still never checked. */
    f = trunked_fixture_open(0, TG, 0U);
    f.st->rx_id.valid |= DSD_RXID_P25_WACN;
    f.st->rx_id.p25_wacn = HOME_WACN;
    f.st->rx_id.p25_sysid = HOME_SYS;
    lc_group(req, 1, 0U, TG, 0U);
    ldu1_lc(&f, req, 0, 0);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    const dsd_call_snapshot local_home = slot0(&f);
    rc |= expect_eq_int("local home: call filled", (int)local_home.ota_source_id, HOME_UNIT);
    rc |= expect_eq_int("local home: assignment filled", p25_sm_get_ctx()->slots[0].src, HOME_UNIT);
    rc |= expect_eq_int("local home: assignment unchecked",
                        (p25_sm_get_ctx()->slots[0].identity_checked & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U, 0);
    rc |= expect_eq_int("local home: not learnable", dsd_call_state_source_learnable(f.st, &local_home), 0);
    trunked_fixture_close(&f);

    f = trunked_fixture_open(1, UNIT, 0U);
    DSD_MEMSET(req, 0, sizeof req);
    set_bits_msb(req, 0, 8, 0x46U);
    set_bits_msb(req, 48, 24, UNIT);
    ldu1_lc(&f, req, -2 * LDU, 0);
    rc |= expect_eq_int("telephone assignment", p25_sm_get_ctx()->slots[0].source_absent, 1);
    lc_private_ext(req, 0U, UNIT, 0U);
    ldu1_lc(&f, req, 0, 0);
    rc |= expect_eq_int("telephone assignment: no request", (int)f.st->p25_p1_sidext.call_epoch, 0);
    trunked_fixture_close(&f);
    return rc;
}

/* Private trunk assignments: a $4A naming Source ID 0 on a source-less private assignment asks for the extension, which
 * fills the call and the assignment, unchecked; a Tait FQ-SUID that does not corroborate a checked private call's
 * talker withdraws the verdict on the call and the assignment, which keep their source. */
static int
test_private_trunk_assignments(void) {
    int rc = 0;
    uint8_t lc[72];
    uint8_t ext[72];
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);

    fixture f = trunked_fixture_open(1, UNIT, 0U);
    lc_private_ext(lc, 0U, UNIT, 0U);
    ldu1_lc(&f, lc, 0, 0);
    const uint64_t epoch = slot0(&f).epoch;
    rc |= expect_eq_int("private $4A: request", f.st->p25_p1_sidext.call_epoch == epoch && epoch != 0U, 1);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    const dsd_call_snapshot filled = slot0(&f);
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    rc |= expect_eq_int("private $4A: call filled", filled.epoch == epoch && filled.ota_source_id == HOME_UNIT, 1);
    rc |= expect_eq_int("private $4A: assignment filled", sm->slots[0].src, HOME_UNIT);
    rc |= expect_eq_int("private $4A: unchecked",
                        (sm->slots[0].identity_checked & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U
                            || dsd_call_state_source_learnable(f.st, &filled),
                        0);
    trunked_fixture_close(&f);

    f = trunked_fixture_open(1, UNIT, RADIO_A);
    lc_private(lc, 0U, UNIT, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    sm = p25_sm_get_ctx();
    const dsd_call_snapshot checked = slot0(&f);
    rc |= expect_eq_int("private Tait: checked",
                        (sm->slots[0].identity_checked & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U
                            && dsd_call_state_source_learnable(f.st, &checked),
                        1);
    lc_tait_fq_suid(lc, HOME_WACN, HOME_SYS, RADIO_B);
    p25_lcw(f.opts, f.st, lc, 0);
    const dsd_call_snapshot doubted = slot0(&f);
    rc |= expect_eq_int(
        "private Tait: sources kept",
        doubted.ota_source_id == RADIO_A && sm->slots[0].src == RADIO_A && doubted.epoch == checked.epoch, 1);
    rc |= expect_eq_int("private Tait: verdicts withdrawn",
                        (sm->slots[0].identity_checked & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U
                            || dsd_call_state_source_learnable(f.st, &doubted),
                        0);
    trunked_fixture_close(&f);
    return rc;
}

/* Under a trunk assignment an encrypted voice user marks the slot's encryption pending even when its start left no open
 * call of its own (the canonical call ended on a sync loss): the tuned channel's traffic is the assignment's. */
static int
test_tuned_encrypted_voice_user_marks_pending(void) {
    int rc = 0;
    fixture f = trunked_fixture_open(0, TG, 0U);
    uint8_t lc[72];
    lc_group(lc, 1, 0x40U, TG, 0U);
    ldu1_lc(&f, lc, 0, 0);
    f.st->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    f.st->p25_p2_audio_allowed[0] = 1;
    rc |= expect_eq_int("tuned: call ends on a sync loss",
                        dsd_call_state_end_ex(f.st, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS) > 0, 1);
    ldu1_lc(&f, lc, 2 * LDU, 0);
    rc |= expect_eq_int("tuned: encryption pending", f.st->p25_crypto_state[0], DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    trunked_fixture_close(&f);
    return rc;
}

/* A voice user whose start published no call of its own (a conventional $4A naming target 0) says nothing of the call
 * that is open: it neither records how it named its source nor counts as that call's talker switching locality, so
 * the open call keeps its staged alias, its L3Harris GPS Part A and alias fragments, also past the next voice user of
 * its own talker. */
static int
test_unpublished_voice_user_leaves_the_open_call(void) {
    int rc = 0;
    fixture f = fixture_open();
    f.st->rx_id.epoch = 7U;
    uint8_t lc[72];
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    const uint64_t epoch = slot0(&f).epoch;
    rc |= expect_eq_int("alias published", dsd_event_enrich_alias(f.st, 0U, DSD_SYNC_P25P1_POS, epoch, "LOCAL A") >= 0,
                        1);
    const Event_History* row = &f.st->event_history_s[0].Event_History_Items[0];
    uint8_t gps[72];
    DSD_MEMSET(gps, 0, sizeof gps);
    set_bits_msb(gps, 0, 8, 0x2AU);
    set_bits_msb(gps, 8, 8, 0xA4U);
    p25_lcw(f.opts, f.st, gps, 0);
    f.st->p25_l3h_alias_phase1[0].mask = 1U;
    f.st->p25_l3h_alias_phase1[0].src = RADIO_A;
    lc_private_ext(lc, 0U, 0U, RADIO_A);
    ldu1_lc(&f, lc, 2 * LDU, 0);
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 4 * LDU, 0);
    rc |= expect_eq_int("open call kept", slot0(&f).epoch == epoch && slot0(&f).ota_source_id == RADIO_A, 1);
    const dsd_call_snapshot kept_call = slot0(&f);
    rc |= expect_eq_int("open call still learnable",
                        kept_call.source_doubted == 0U && dsd_call_state_source_learnable(f.st, &kept_call), 1);
    rc |= expect_eq_int("staged alias kept", strcmp(row->alias, "LOCAL A") == 0, 1);
    rc |= expect_eq_int("GPS Part A kept", f.st->p25_p1_harris_part_a.valid, 1);
    rc |= expect_eq_int("alias fragments kept", (int)f.st->p25_l3h_alias_phase1[0].mask, 1);
    fixture_close(&f);
    return rc;
}

/* p25_sm_withdraw_call_source() takes the verdict only from the call of the target and kind it names. */
static int
test_withdrawal_names_its_call(void) {
    int rc = 0;
    fixture f = fixture_open();
    uint8_t lc[72];
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    dsd_call_snapshot call = slot0(&f);
    rc |= expect_eq_int("checked call", dsd_call_state_source_learnable(f.st, &call), 1);
    p25_sm_withdraw_call_source(f.st, 0, TG + 1U, 1);
    p25_sm_withdraw_call_source(f.st, 0, TG, 0);
    call = slot0(&f);
    rc |= expect_eq_int("another target or kind withdraws nothing", dsd_call_state_source_learnable(f.st, &call), 1);
    p25_sm_withdraw_call_source(f.st, 0, TG, 1);
    call = slot0(&f);
    rc |= expect_eq_int("its own call's verdict withdrawn", dsd_call_state_source_learnable(f.st, &call), 0);
    fixture_close(&f);

    /* A trunk assignment holding a checked group call, while the slot's call is another (a private call): withdrawing
       from that call leaves the assignment's talker and its flags. */
    f = trunked_fixture_open(0, TG, RADIO_A);
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    const uint8_t checked = sm->slots[0].identity_checked;
    rc |= expect_eq_int("assignment checked", (checked & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U, 1);
    rc |= expect_eq_int("group call ends", dsd_call_state_end(f.st, 0U, dsd_decode_now_mono_s()) > 0, 1);
    const dsd_call_observation other = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_PRIVATE_VOICE,
        .ota_target_id = UNIT,
        .policy_target_id = UNIT,
        .ota_source_id = RADIO_B,
        .observed_m = dsd_decode_now_mono_s() + 1.0,
    };
    rc |= expect_eq_int("private call opens", dsd_call_state_observe(f.st, &other, DSD_CALL_BOUNDARY_BEGIN) > 0, 1);
    p25_sm_withdraw_call_source(f.st, 0, UNIT, 0);
    rc |= expect_eq_int("assignment keeps its talker", sm->slots[0].src, RADIO_A);
    rc |= expect_eq_int("assignment keeps its flags", sm->slots[0].identity_checked, checked);
    trunked_fixture_close(&f);
    return rc;
}

/* Tait's Subscriber FQ-SUID never names the call's talker: it neither replaces the source nor splits the call, and
 * withdraws the talker's checked verdict, whatever radio and home it names (issue #1062). A later grant repeat naming no
 * source does not restore it. */
static int
test_tait_fq_suid(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    rc |= expect_eq_int("trunked fixture", init_trunked_call(opts, state), 1);
    rc |= expect_eq_int("GPS names the checked talker", harris_gps_source_verified(opts, state), 1);
    dsd_call_snapshot before;
    (void)dsd_call_state_get(state, 0U, &before);
    uint8_t lc[72];
    lc_tait_fq_suid(lc, HOME_WACN, HOME_SYS, RADIO_B);
    p25_lcw(opts, state, lc, 0);
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    dsd_call_snapshot after;
    (void)dsd_call_state_get(state, 0U, &after);
    rc |= expect_eq_int("Tait: one call", after.epoch == before.epoch, 1);
    rc |= expect_eq_int("Tait: talker kept", (int)after.ota_source_id, RADIO_A);
    rc |= expect_eq_int("Tait: assignment source kept", sm->slots[0].src, RADIO_A);
    rc |= expect_eq_int("Tait: assignment source unchecked",
                        (sm->slots[0].identity_checked & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U, 0);
    rc |= expect_eq_int("Tait: verdict withdrawn", dsd_call_state_source_learnable(state, &after), 0);
    rc |= expect_eq_int("Tait: no crypto inherited", p25_crypto_live_is_inherited(state, 0), 0);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x100A, 851125000, TG, 0, 0);
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(sm, opts, state, &ev);
    (void)dsd_call_state_get(state, 0U, &after);
    rc |= expect_eq_int("Tait: a source-less grant repeat restores nothing",
                        dsd_call_state_source_learnable(state, &after), 0);
    rc |= expect_eq_int("Tait: talker and assignment still A",
                        after.ota_source_id == RADIO_A && sm->slots[0].src == RADIO_A, 1);
    rc |=
        expect_eq_int("Tait: no two-part GPS on the doubted transmission", harris_gps_source_verified(opts, state), -1);
    /* An anonymous voice start after it continues the call and its talker, without restoring the verdict. */
    rc |= expect_eq_int("Tait: anonymous voice start accepted", p25_sm_emit_active(opts, state, 0) != 0, 1);
    (void)dsd_call_state_get(state, 0U, &after);
    rc |= expect_eq_int("Tait: anonymous start keeps call and talker",
                        after.epoch == before.epoch && after.ota_source_id == RADIO_A, 1);
    rc |=
        expect_eq_int("Tait: anonymous start restores no learning", dsd_call_state_source_learnable(state, &after), 0);
    rc |= expect_eq_int("Tait: anonymous start restores no GPS", harris_gps_source_verified(opts, state), -1);
    fixture tait_f = {opts, state};
    rc |= expect_eq_int("Tait: single-message GPS names no sender", apx_gps_source_verified(&tait_f), 0);
    dsd_state_ext_free_all(state);

    /* Conventional: a Tait FQ-SUID withdraws the verdict whichever radio and home it names (issue #1062). */
    for (int mode = 0; mode < 3; mode++) {
        static const char* const names[] = {"own radio, local home", "another radio, local home",
                                            "own radio, foreign home"};
        fixture f = fixture_open();
        f.st->rx_id.valid |= DSD_RXID_P25_WACN;
        f.st->rx_id.p25_wacn = HOME_WACN;
        f.st->rx_id.p25_sysid = HOME_SYS;
        lc_group(lc, 0, 0U, TG, RADIO_A);
        ldu1_lc(&f, lc, 0, 0);
        const dsd_call_snapshot open = slot0(&f);
        lc_tait_fq_suid(lc, mode == 2 ? HOME_WACN + 1U : HOME_WACN, HOME_SYS, mode == 1 ? RADIO_B : RADIO_A);
        p25_lcw(f.opts, f.st, lc, 0);
        const dsd_call_snapshot now = slot0(&f);
        char tag[128];
        DSD_SNPRINTF(tag, sizeof tag, "Tait %s: call and talker kept", names[mode]);
        rc |= expect_eq_int(tag, now.epoch == open.epoch && now.ota_source_id == RADIO_A, 1);
        DSD_SNPRINTF(tag, sizeof tag, "Tait %s: verdict withdrawn", names[mode]);
        rc |= expect_eq_int(tag, dsd_call_state_source_learnable(f.st, &now), 0);
        fixture_close(&f);
    }

    /* A checked private call: the same withdrawal, on the private call's own kind and target. */
    {
        fixture p = fixture_open();
        lc_private(lc, 0U, UNIT, RADIO_A);
        ldu1_lc(&p, lc, 0, 0);
        const dsd_call_snapshot private_call = slot0(&p);
        rc |= expect_eq_int("Tait private: checked", dsd_call_state_source_learnable(p.st, &private_call), 1);
        rc |= expect_eq_int("Tait private: GPS names the talker", harris_gps_source_verified(p.opts, p.st), 1);
        lc_tait_fq_suid(lc, HOME_WACN, HOME_SYS, RADIO_B);
        p25_lcw(p.opts, p.st, lc, 0);
        const dsd_call_snapshot doubted = slot0(&p);
        rc |= expect_eq_int("Tait private: call and talker kept",
                            doubted.epoch == private_call.epoch && doubted.ota_source_id == RADIO_A, 1);
        rc |= expect_eq_int("Tait private: verdict withdrawn", dsd_call_state_source_learnable(p.st, &doubted), 0);
        rc |= expect_eq_int("Tait private: no two-part GPS", harris_gps_source_verified(p.opts, p.st), -1);
        fixture_close(&p);
    }

    /* Carried by the TDULC that ended the call: the ended call loses the verdict, keeps its talker. A TDULC that ended
       no call (ended_epoch 0) speaks for none, and the retained call keeps its verdict. */
    fixture f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    rc |= expect_eq_int("Tait TDULC: call ends", dsd_call_state_end(f.st, 0U, dsd_decode_now_mono_s()) > 0, 1);
    const dsd_call_snapshot ended = slot0(&f);
    lc_tait_fq_suid(lc, HOME_WACN, HOME_SYS, RADIO_B);
    p25_lcw_from_tdulc(f.opts, f.st, lc, 0, NULL, 0U);
    const dsd_call_snapshot unrelated = slot0(&f);
    rc |= expect_eq_int("Tait TDULC of no call: retained call keeps its verdict",
                        dsd_call_state_source_learnable(f.st, &unrelated), 1);
    p25_lcw_from_tdulc(f.opts, f.st, lc, 0, NULL, ended.epoch);
    const dsd_call_snapshot now = slot0(&f);
    rc |= expect_eq_int("Tait TDULC: talker kept", (int)now.ota_source_id, RADIO_A);
    rc |= expect_eq_int("Tait TDULC: verdict withdrawn", dsd_call_state_source_learnable(f.st, &now), 0);
    rc |= expect_eq_int("Tait TDULC: mirrored verdict and mark",
                        ended.source_checked == 1U && now.source_checked == 0U && now.source_doubted == 1U, 1);
    fixture_close(&f);

    /* A call whose identity is still pending (a header's, no voice user yet) leaves the assignment's talker alone. */
    rc |= expect_eq_int("trunked fixture again", init_trunked_call(opts, state), 1);
    rc |= expect_eq_int("call ends again", dsd_call_state_end(state, 0U, dsd_decode_now_mono_s()) > 0, 1);
    const dsd_call_observation pending = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
        .observed_m = 4.0,
    };
    rc |= expect_eq_int("pending call opens", dsd_call_state_observe(state, &pending, DSD_CALL_BOUNDARY_BEGIN) > 0, 1);
    const uint8_t flags = p25_sm_get_ctx()->slots[0].identity_checked;
    lc_tait_fq_suid(lc, HOME_WACN, HOME_SYS, RADIO_B);
    p25_lcw(opts, state, lc, 0);
    rc |= expect_eq_int("Tait on an anonymous call: assignment talker kept", p25_sm_get_ctx()->slots[0].src, RADIO_A);
    rc |= expect_eq_int("Tait on an anonymous call: assignment flags kept", p25_sm_get_ctx()->slots[0].identity_checked,
                        flags);
    dsd_state_ext_free_all(state);

    /* A call of the assignment's group whose identity is pending again (a header after a missed terminator): the Tait
       message casts doubt on its talker, which keeps its number and loses its verdict (fail closed). */
    rc |= expect_eq_int("trunked fixture, pending identity", init_trunked_call(opts, state), 1);
    state->p25_p1_identity_pending = 1;
    lc_tait_fq_suid(lc, HOME_WACN, HOME_SYS, RADIO_B);
    p25_lcw(opts, state, lc, 0);
    dsd_call_snapshot pending_call;
    (void)dsd_call_state_get(state, 0U, &pending_call);
    rc |= expect_eq_int("Tait on a pending call: talker kept",
                        pending_call.ota_source_id == RADIO_A && p25_sm_get_ctx()->slots[0].src == RADIO_A, 1);
    rc |= expect_eq_int("Tait on a pending call: verdict withdrawn",
                        (p25_sm_get_ctx()->slots[0].identity_checked & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U
                            || dsd_call_state_source_learnable(state, &pending_call),
                        0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
capture_lc(fixture* f, uint8_t* lc, char* out, size_t out_size) {
    out[0] = '\0';
    dsd_test_capture_stderr cap;
    (void)fflush(stderr);
    if (dsd_test_capture_stderr_begin(&cap, "p25_p1_source_extension") != 0) {
        return -1;
    }
    p25_lcw(f->opts, f->st, lc, 0);
    (void)dsd_test_capture_stderr_end(&cap);
    return dsd_test_capture_stderr_read(&cap, out, out_size);
}

static int
expect_text(const char* tag, const char* text, const char* needle, int present) {
    if ((strstr(text, needle) != NULL) != present) {
        DSD_FPRINTF(stderr, "FAIL %s: '%s' %s in '%s'\n", tag, needle, present ? "missing" : "present", text);
        return 1;
    }
    return 0;
}

/* $45 Unit to Unit Answer Request (§7.3.5): service options in octet 1, Reserved and S in octet 2. $4A (§7.3.29): service
 * options in octet 2. */
static int
test_service_options_octets(void) {
    int rc = 0;
    char out[1024];
    fixture f = fixture_open();
    f.opts->payload = 1;
    uint8_t lc[72];
    DSD_MEMSET(lc, 0, sizeof lc);
    set_bits_msb(lc, 0, 8, 0x45);
    set_bits_msb(lc, 8, 8, 0xC5);
    set_bits_msb(lc, 16, 8, 0x01);
    rc |= expect_eq_int("$45 captured", capture_lc(&f, lc, out, sizeof out), 0);
    rc |= expect_text("$45 emergency", out, "Emergency", 1);
    rc |= expect_text("$45 encrypted", out, "Encrypted", 1);
    rc |= expect_text("$45 priority", out, "Priority 5", 1);
    set_bits_msb(lc, 8, 8, 0x00);
    rc |= expect_eq_int("$45 clear captured", capture_lc(&f, lc, out, sizeof out), 0);
    rc |= expect_text("$45 clear: no emergency", out, "Emergency", 0);
    rc |= expect_text("$45 clear: no encrypted", out, "Encrypted", 0);
    rc |= expect_text("$45 clear: priority 0", out, "Priority 0", 1);

    lc_private_ext(lc, 0xC3U, UNIT, RADIO_B);
    rc |= expect_eq_int("$4A captured", capture_lc(&f, lc, out, sizeof out), 0);
    rc |= expect_text("$4A emergency", out, "Emergency", 1);
    rc |= expect_text("$4A encrypted", out, "Encrypted", 1);
    rc |= expect_text("$4A priority", out, "Priority 3", 1);
    rc |= expect_eq_int("$4A service options", f.st->dmr_so, 0xC3);
    fixture_close(&f);
    return rc;
}

/* Conventional Fallback (§7.3.34): LCO 42 with SF=0 and MFID $00 ($2A). $2A with MFID $01 defines nothing. The SF=1
 * form ($6A) is not in §7.3.34; it was decoded before and still is. */
static int
test_conventional_fallback(void) {
    int rc = 0;
    char out[1024];
    fixture f = fixture_open();
    uint8_t lc[72];
    DSD_MEMSET(lc, 0, sizeof lc);
    set_bits_msb(lc, 0, 8, 0x2A);
    rc |= expect_eq_int("$2A captured", capture_lc(&f, lc, out, sizeof out), 0);
    rc |= expect_text("$2A MFID $00", out, "Conventional Fallback", 1);
    set_bits_msb(lc, 8, 8, 0x01);
    rc |= expect_eq_int("$2A/$01 captured", capture_lc(&f, lc, out, sizeof out), 0);
    rc |= expect_text("$2A MFID $01", out, "Unknown Format 2A", 1);
    DSD_MEMSET(lc, 0, sizeof lc);
    set_bits_msb(lc, 0, 8, 0x6A);
    rc |= expect_eq_int("$6A captured", capture_lc(&f, lc, out, sizeof out), 0);
    rc |= expect_text("$6A", out, "Conventional Fallback", 1);
    fixture_close(&f);
    return rc;
}

/* A conventional voice user naming target 0 publishes no call: its encrypted service option says nothing of the clear
 * call open on the slot, which stays clear and audible. One naming a target marks its own call pending. */
static int
test_target_zero_voice_user_leaves_the_open_call_clear(void) {
    int rc = 0;
    for (int mode = 0; mode < 4; mode++) {
        static const char* const names[] = {"$03 target 0", "$4A target 0", "$03 own call", "$00 group 0"};
        fixture f = fixture_open();
        uint8_t lc[72];
        lc_group(lc, 0, 0U, TG, RADIO_A);
        ldu1_lc(&f, lc, 0, 0);
        f.st->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
        f.st->p25_p2_audio_allowed[0] = 1;
        if (mode == 0) {
            lc_private(lc, 0x40U, 0U, RADIO_B);
        } else if (mode == 1) {
            lc_private_ext(lc, 0x40U, 0U, RADIO_B);
        } else if (mode == 2) {
            lc_private(lc, 0x40U, UNIT, RADIO_B);
        } else {
            lc_group(lc, 0, 0x40U, 0U, RADIO_B);
        }
        ldu1_lc(&f, lc, 2 * LDU, 0);
        char tag[128];
        DSD_SNPRINTF(tag, sizeof tag, "%s: crypto state", names[mode]);
        rc |= expect_eq_int(tag, f.st->p25_crypto_state[0],
                            mode == 2 ? DSD_P25_CRYPTO_ENCRYPTED_PENDING : DSD_P25_CRYPTO_CLEAR);
        DSD_SNPRINTF(tag, sizeof tag, "%s: audio gate", names[mode]);
        rc |= expect_eq_int(tag, f.st->p25_p2_audio_allowed[0], mode == 2 ? 0 : 1);
        fixture_close(&f);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    dsd_decode_clock_use_test(43000000000ULL);
    install_tuning_hooks();
    rc |= test_paired_extension_ends_an_anonymous_position();
    rc |= test_paired_extension_fills_an_absent_source();
    rc |= test_paired_extension_never_replaces_a_source();
    rc |= test_extension_place();
    rc |= test_extension_needs_the_ldu2_between();
    rc |= test_any_link_control_takes_the_request();
    rc |= test_requests_that_do_not_arm();
    rc |= test_extension_needs_the_requesting_call();
    rc |= test_extension_fields();
    rc |= test_orphan_extension_leaves_a_checked_call();
    rc |= test_extension_keeps_an_assignments_talker();
    rc |= test_locality_change_forgets_the_other_radio();
    rc |= test_trunked_requests();
    rc |= test_conflicting_identity_puts_the_talker_in_doubt();
    rc |= test_doubt_details();
    rc |= test_call_level_doubt();
    rc |= test_more_doubt_paths();
    rc |= test_private_trunk_assignments();
    rc |= test_tuned_encrypted_voice_user_marks_pending();
    rc |= test_unpublished_voice_user_leaves_the_open_call();
    rc |= test_withdrawal_names_its_call();
    rc |= test_tait_fq_suid();
    rc |= test_service_options_octets();
    rc |= test_conventional_fallback();
    rc |= test_target_zero_voice_user_leaves_the_open_call_clear();
    dsd_decode_clock_use_system();
    if (rc == 0) {
        DSD_FPRINTF(stderr, "P25 P1 source extension: OK\n");
    }
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
