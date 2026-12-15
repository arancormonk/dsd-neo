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
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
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

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_header_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_blocks_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
l3h_embedded_alias_blocks_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
tait_iso7_embedded_alias_decode(dsd_opts* opts, dsd_state* state, uint8_t slot, int16_t len, uint8_t* input) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)len;
    (void)input;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_gps(const dsd_opts* opts, dsd_state* state, const uint8_t lc_bits[], const dsd_gps_report_ctx* ctx) {
    (void)opts;
    (void)state;
    (void)lc_bits;
    (void)ctx;
    return 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_harris(const dsd_opts* opts, dsd_state* state, const uint8_t* body, const dsd_gps_report_ctx* ctx) {
    (void)opts;
    (void)state;
    (void)body;
    (void)ctx;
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

/* A requesting voice user @p requester at 0, its LDU2 at +1 LDU (unless @p no_ldu2), and the home $49 at @p ext_offset.
 * Returns the call epoch the requester left. */
static uint64_t
superframe(fixture* f, const uint8_t* requester, int no_ldu2, int ext_offset) {
    ldu1_lc(f, requester, 0, 0);
    const uint64_t epoch = slot0(f).epoch;
    if (!no_ldu2) {
        ldu2(f, LDU);
    }
    uint8_t ext[72];
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);
    ldu1_lc(f, ext, ext_offset, 0);
    return epoch;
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
    rc |= expect_eq_int("working address kept: one call", call.epoch == epoch, 1);
    rc |= expect_eq_int("working address kept: source", (int)call.ota_source_id, RADIO_A);
    fixture_close(&f);

    /* $4A's Source ID is the call's source: the extension leaves it, whatever unit it names. */
    f = fixture_open();
    lc_private_ext(req, 0U, UNIT, RADIO_B);
    const uint64_t epoch_4a = superframe(&f, req, 0, 2 * LDU);
    call = slot0(&f);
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

    /* Two LDU2s (the second a superframe on, its LDU1 lost) drop it too. */
    f = fixture_open();
    ldu1_lc(&f, req, 0, 0);
    ldu2(&f, LDU);
    ldu2(&f, 3 * LDU);
    ldu1_lc(&f, ext, 4 * LDU, 0);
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
    p25_lcw_from_tdulc(f.opts, f.st, ext, 0, NULL, 0U);
    rc |= expect_eq_int("TDULC takes the request", (int)f.st->p25_p1_sidext.call_epoch, 0);
    rc |= expect_eq_int("TDULC extension fills nothing", (int)slot0(&f).ota_source_id, 0);
    fixture_close(&f);
    return rc;
}

/* Voice users that ask for nothing: S=0, a soft-erasure recovery, one with no LDU1 place, a status or answer request
 * with S=1, and a $4A naming target 0 whose conventional start opened no call of its own over another call. */
static int
test_requests_that_do_not_arm(void) {
    int rc = 0;
    uint8_t req[72];
    uint8_t ext[72];
    lc_extension(ext, HOME_WACN, HOME_SYS, HOME_UNIT);

    fixture f = fixture_open();
    lc_group(req, 0, 0U, TG, 0U);
    (void)superframe(&f, req, 0, 2 * LDU);
    rc |= expect_eq_int("S=0 voice user", (int)slot0(&f).ota_source_id, 0);
    fixture_close(&f);

    f = fixture_open();
    lc_group(req, 1, 0U, TG, 0U);
    ldu1_lc(&f, req, 0, 1);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("soft voice user", (int)slot0(&f).ota_source_id, 0);
    fixture_close(&f);

    f = fixture_open();
    p25_lcw(f.opts, f.st, req, 0);
    rc |= expect_eq_int("voice user with no LDU1 place", (int)f.st->p25_p1_sidext.call_epoch, 0);
    fixture_close(&f);

    /* $45 Unit to Unit Answer Request with S=1 (octet 2 bit 0), on an open call with no source. */
    f = fixture_open();
    lc_group(req, 0, 0U, TG, 0U);
    ldu1_lc(&f, req, -2 * LDU, 0);
    uint8_t answer[72];
    DSD_MEMSET(answer, 0, sizeof answer);
    set_bits_msb(answer, 0, 8, 0x45);
    set_bits_msb(answer, 23, 1, 1U);
    set_bits_msb(answer, 24, 24, UNIT);
    ldu1_lc(&f, answer, 0, 0);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    rc |= expect_eq_int("answer request", (int)slot0(&f).ota_source_id, 0);
    fixture_close(&f);

    /* A conventional $4A naming target 0 publishes no call; the group call open on the slot is not its own. */
    f = fixture_open();
    lc_group(req, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, req, -2 * LDU, 0);
    const dsd_call_snapshot before = slot0(&f);
    lc_private_ext(req, 0U, 0U, 0U);
    ldu1_lc(&f, req, 0, 0);
    rc |= expect_eq_int("$4A target 0 asks for nothing", (int)f.st->p25_p1_sidext.call_epoch, 0);
    ldu2(&f, LDU);
    ldu1_lc(&f, ext, 2 * LDU, 0);
    const dsd_call_snapshot after = slot0(&f);
    rc |= expect_eq_int("$4A target 0: the open call kept", after.epoch == before.epoch, 1);
    rc |= expect_eq_int("$4A target 0: its source kept", (int)after.ota_source_id, RADIO_A);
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
    } cases[] = {
        {"soft extension", HOME_WACN, HOME_SYS, HOME_UNIT, 1}, {"WACN 0", 0U, HOME_SYS, HOME_UNIT, 0},
        {"System ID 0", HOME_WACN, 0U, HOME_UNIT, 0},          {"unit 0", HOME_WACN, HOME_SYS, 0U, 0},
        {"special unit", HOME_WACN, HOME_SYS, 0xFFFFFDU, 0},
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
        ldu1_lc(&f, ext, 2 * LDU, cases[i].soft);
        const dsd_call_snapshot call = slot0(&f);
        rc |= expect_eq_int(cases[i].name, call.epoch == epoch && call.ota_source_id == 0U, 1);
        fixture_close(&f);
    }
    return rc;
}

/* A Source ID Extension no voice user asked for, after a local radio's checked call, keeps its talker, epoch and
 * verdict. */
static int
test_orphan_extension_leaves_a_checked_call(void) {
    int rc = 0;
    fixture f = fixture_open();
    uint8_t lc[72];
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    const dsd_call_snapshot before = slot0(&f);
    rc |= expect_eq_int("checked local call learnable", dsd_call_state_source_learnable(f.st, &before), 1);
    ldu2(&f, LDU);
    lc_extension(lc, HOME_WACN, HOME_SYS, RADIO_B);
    ldu1_lc(&f, lc, 2 * LDU, 0);
    const dsd_call_snapshot after = slot0(&f);
    rc |= expect_eq_int("orphan extension: one call", after.epoch == before.epoch, 1);
    rc |= expect_eq_int("orphan extension: talker kept", (int)after.ota_source_id, RADIO_A);
    rc |= expect_eq_int("orphan extension: still learnable", dsd_call_state_source_learnable(f.st, &after), 1);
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

/* Tait's Subscriber FQ-SUID never names the call's talker: it neither replaces the source nor splits the call, and
 * withdraws the talker's checked verdict unless it names the call's own radio of this system. A later grant repeat
 * naming no source does not restore it. */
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
    dsd_state_ext_free_all(state);

    /* Conventional: the call's own radio of this system corroborates; another radio, or another system, withdraws. */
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
        DSD_SNPRINTF(tag, sizeof tag, "Tait %s: learnable", names[mode]);
        rc |= expect_eq_int(tag, dsd_call_state_source_learnable(f.st, &now), mode == 0);
        fixture_close(&f);
    }

    /* Carried by the TDULC that ended the call: the ended call loses the verdict, keeps its talker. */
    fixture f = fixture_open();
    lc_group(lc, 0, 0U, TG, RADIO_A);
    ldu1_lc(&f, lc, 0, 0);
    rc |= expect_eq_int("Tait TDULC: call ends", dsd_call_state_end(f.st, 0U, dsd_decode_now_mono_s()) > 0, 1);
    const dsd_call_snapshot ended = slot0(&f);
    lc_tait_fq_suid(lc, HOME_WACN, HOME_SYS, RADIO_B);
    p25_lcw_from_tdulc(f.opts, f.st, lc, 0, NULL, ended.epoch);
    const dsd_call_snapshot now = slot0(&f);
    rc |= expect_eq_int("Tait TDULC: talker kept", (int)now.ota_source_id, RADIO_A);
    rc |= expect_eq_int("Tait TDULC: verdict withdrawn", dsd_call_state_source_learnable(f.st, &now), 0);
    fixture_close(&f);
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

/* Conventional Fallback (§7.3.34): LCO 42 with SF=0 and MFID $00 ($2A), and with SF=1 ($6A). $2A with MFID $01
 * defines nothing. */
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
    for (int mode = 0; mode < 3; mode++) {
        static const char* const names[] = {"$03 target 0", "$4A target 0", "$03 own call"};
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
        } else {
            lc_private(lc, 0x40U, UNIT, RADIO_B);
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
    rc |= test_paired_extension_fills_an_absent_source();
    rc |= test_paired_extension_never_replaces_a_source();
    rc |= test_extension_place();
    rc |= test_extension_needs_the_ldu2_between();
    rc |= test_any_link_control_takes_the_request();
    rc |= test_requests_that_do_not_arm();
    rc |= test_extension_fields();
    rc |= test_orphan_extension_leaves_a_checked_call();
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
