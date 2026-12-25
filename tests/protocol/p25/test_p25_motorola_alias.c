// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Over-the-air talker aliases through the real P25 protocol and event layers: Motorola (MFID 0x90) records sent as
 * Phase 1 LCWs and Phase 2 MAC messages, and the Harris (MFID 0xA4) Phase 2 alias.
 *
 * The alias octets are scrambled over the air. apx_embedded_alias_unscramble() is the pure inverse step, so records
 * are built by searching for the encoding of the wanted text through it (each decoded octet depends only on its own
 * encoded octet and the ones before it), then framed and CRC'd the way the decoder reads them.
 */

#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/embedded_alias.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_live_position.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_lcw.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/protocol/p25/p25_xcch.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

void p25_lcw(dsd_opts* opts, dsd_state* state, uint8_t LCW_bits[], uint8_t irrecoverable_errors);

static int g_fail;

static void
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", tag);
        g_fail = 1;
    }
}

static void
set_bits(uint8_t* bits, size_t start, size_t len, uint32_t value) {
    for (size_t i = 0; i < len; i++) {
        bits[start + i] = (uint8_t)((value >> (len - 1U - i)) & 1U);
    }
}

/* ---- Record encoder ---------------------------------------------------------------------------------------- */

enum { RECORD_MAX_BITS = 56 + (200 * 8) + 16 };

typedef struct {
    uint8_t bits[RECORD_MAX_BITS];
    size_t nbits;
} alias_record;

/* The encoded octets that descramble to @p text (UTF-16BE octets). */
static void
find_encoding(const uint8_t* text, size_t count, uint8_t* encoded) {
    uint8_t decoded[200];
    DSD_MEMSET(encoded, 0, count);
    for (size_t i = 0; i < count; i++) {
        int found = 0;
        for (unsigned candidate = 0; candidate < 256U && !found; candidate++) {
            encoded[i] = (uint8_t)candidate;
            apx_embedded_alias_unscramble(encoded, count, (uint16_t)count, decoded, sizeof decoded);
            found = decoded[i] == text[i];
        }
        if (!found) {
            DSD_FPRINTF(stderr, "find_encoding: no encoding for octet %zu\n", i);
            exit(2);
        }
    }
}

/* FQ-SUID, the encoded alias octets, then the CRC the decoder checks. */
static void
build_record_encoded(alias_record* r, uint32_t wacn, uint32_t sys, uint32_t rid, const uint8_t* encoded, size_t count) {
    DSD_MEMSET(r, 0, sizeof(*r));
    set_bits(r->bits, 0, 20, wacn);
    set_bits(r->bits, 20, 12, sys);
    set_bits(r->bits, 32, 24, rid);
    for (size_t i = 0; i < count; i++) {
        set_bits(r->bits, 56U + (i * 8U), 8, encoded[i]);
    }
    const size_t body = 56U + (count * 8U);
    set_bits(r->bits, body, 16, dsd_crc_ccitt16_bits(r->bits, body));
    r->nbits = body + 16U;
}

static void
build_record_units(alias_record* r, uint32_t wacn, uint32_t sys, uint32_t rid, const uint16_t* units, size_t n) {
    uint8_t text[200];
    uint8_t encoded[200];
    for (size_t i = 0; i < n; i++) {
        text[(i * 2U) + 0U] = (uint8_t)(units[i] >> 8);
        text[(i * 2U) + 1U] = (uint8_t)(units[i] & 0xFFU);
    }
    find_encoding(text, n * 2U, encoded);
    build_record_encoded(r, wacn, sys, rid, encoded, n * 2U);
}

static void
build_record_ascii(alias_record* r, uint32_t rid, const char* ascii) {
    uint16_t units[100];
    size_t n = strlen(ascii);
    for (size_t i = 0; i < n; i++) {
        units[i] = (uint16_t)(unsigned char)ascii[i];
    }
    build_record_units(r, 0xBEE00U, 0x4C9U, rid, units, n);
}

/* ---- Phase 1: LCWs through p25_lcw() ----------------------------------------------------------------------- */

static size_t
p1_block_count(const alias_record* r) {
    return (r->nbits + 43U) / 44U;
}

static void
p1_send_header(dsd_opts* opts, dsd_state* st, const alias_record* r, uint8_t sn) {
    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof lcw);
    set_bits(lcw, 0, 8, 0x15U);
    set_bits(lcw, 8, 8, 0x90U);
    set_bits(lcw, 32, 8, (uint32_t)p1_block_count(r));
    set_bits(lcw, 56, 4, sn);
    p25_lcw(opts, st, lcw, 0);
}

static void
p1_send_block(dsd_opts* opts, dsd_state* st, const alias_record* r, uint8_t sn, size_t bn) {
    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof lcw);
    set_bits(lcw, 0, 8, 0x17U);
    set_bits(lcw, 8, 8, 0x90U);
    set_bits(lcw, 16, 8, (uint32_t)bn);
    set_bits(lcw, 24, 4, sn);
    for (size_t i = 0; i < 44U; i++) {
        const size_t at = ((bn - 1U) * 44U) + i;
        lcw[28U + i] = at < r->nbits ? r->bits[at] : 0U;
    }
    p25_lcw(opts, st, lcw, 0);
}

static void
p1_send_call_termination(dsd_opts* opts, dsd_state* st, uint32_t tgt) {
    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof lcw);
    set_bits(lcw, 0, 8, 0x4FU);
    set_bits(lcw, 48, 24, tgt);
    p25_lcw(opts, st, lcw, 0);
}

/* ---- The decode clock -------------------------------------------------------------------------------------- */

/* The clock every decoder read sees in a fixture, whatever the machine does: each case starts at TEST_T0_NS
 * (2026-01-01T10:00:00Z), and only a Phase 2 MAC PDU moves it, by the 30 ms a voice slot's bursts are apart. A case
 * stays inside the windows the decoder measures (a call start's coalescing, an END's repeat tail, a tune's grace, the
 * hang time) as it would on the air. */
#define TEST_T0_NS UINT64_C(1767261600000000000)
#define MAC_PDU_NS UINT64_C(30000000)

static uint64_t g_now_ns = TEST_T0_NS;

static void
clock_start(void) {
    g_now_ns = TEST_T0_NS;
    dsd_decode_clock_use_test(g_now_ns);
}

static void
clock_next_mac_pdu(void) {
    g_now_ns += MAC_PDU_NS;
    dsd_decode_clock_test_set_ns(g_now_ns);
}

/* ---- Phase 2: MAC messages through process_MAC_VPDU_crc() ------------------------------------------------- */

static void
p2_send_pdu(dsd_opts* opts, dsd_state* st, int currentslot, p25_mac_pdu_type pdu_type, const uint8_t* msg_bits,
            size_t octets, int crc_ok) {
    unsigned long long mac[24] = {0};
    for (size_t j = 0; j < octets && (1U + j) < 24U; j++) {
        mac[1U + j] = convert_bits_into_output(&msg_bits[j * 8U], 8);
    }
    clock_next_mac_pdu();
    st->currentslot = currentslot;
    process_MAC_VPDU_crc(opts, st, 1, pdu_type, mac, crc_ok);
}

static void
p2_send_bits(dsd_opts* opts, dsd_state* st, int currentslot, const uint8_t* msg_bits, size_t octets, int crc_ok) {
    p2_send_pdu(opts, st, currentslot, P25_MAC_PDU_SIGNAL, msg_bits, octets, crc_ok);
}

static size_t
p2_block_count(const alias_record* r) {
    return r->nbits <= 64U ? 0U : ((r->nbits - 64U) + 99U) / 100U;
}

static void
p2_send_header(dsd_opts* opts, dsd_state* st, int currentslot, const alias_record* r, uint8_t sn) {
    uint8_t bits[136];
    DSD_MEMSET(bits, 0, sizeof bits);
    set_bits(bits, 0, 8, 0x91U);
    set_bits(bits, 8, 8, 0x90U);
    set_bits(bits, 16, 8, 17U);
    set_bits(bits, 40, 8, (uint32_t)p2_block_count(r));
    set_bits(bits, 64, 4, sn);
    for (size_t i = 0; i < 64U && i < r->nbits; i++) {
        bits[72U + i] = r->bits[i];
    }
    p2_send_bits(opts, st, currentslot, bits, 17U, 1);
}

static void
p2_send_block(dsd_opts* opts, dsd_state* st, int currentslot, const alias_record* r, uint8_t sn, size_t bn) {
    uint8_t bits[136];
    DSD_MEMSET(bits, 0, sizeof bits);
    set_bits(bits, 0, 8, 0x95U);
    set_bits(bits, 8, 8, 0x90U);
    set_bits(bits, 16, 8, 17U);
    set_bits(bits, 24, 8, (uint32_t)bn);
    set_bits(bits, 32, 4, sn);
    for (size_t i = 0; i < 100U; i++) {
        const size_t at = 64U + ((bn - 1U) * 100U) + i;
        bits[36U + i] = at < r->nbits ? r->bits[at] : 0U;
    }
    p2_send_bits(opts, st, currentslot, bits, 17U, 1);
}

static void
p2_send_record(dsd_opts* opts, dsd_state* st, int currentslot, const alias_record* r, uint8_t sn) {
    p2_send_header(opts, st, currentslot, r, sn);
    for (size_t bn = 1U; bn <= p2_block_count(r); bn++) {
        p2_send_block(opts, st, currentslot, r, sn, bn);
    }
}

/* Harris 0xA8: seven alias characters after the opcode, MFID and length octets. */
static void
p2_send_harris(dsd_opts* opts, dsd_state* st, int currentslot, const char text[7], int crc_ok) {
    uint8_t bits[24 * 8];
    DSD_MEMSET(bits, 0, sizeof bits);
    set_bits(bits, 0, 8, 0xA8U);
    set_bits(bits, 8, 8, 0xA4U);
    set_bits(bits, 16, 8, 10U);
    for (size_t i = 0; i < 7U; i++) {
        set_bits(bits, 24U + (i * 8U), 8, (uint8_t)text[i]);
    }
    p2_send_bits(opts, st, currentslot, bits, 10U, crc_ok);
}

/* Harris 0xAA GPS location: 22 N, 45 E with quality %01 (fix) in the 14-octet body (TIA-102.AABF-D-1 §7.3.35-36). */
static void
p2_send_harris_gps(dsd_opts* opts, dsd_state* st, int currentslot, int crc_ok) {
    uint8_t bits[24 * 8];
    DSD_MEMSET(bits, 0, sizeof bits);
    set_bits(bits, 0, 8, 0xAAU);
    set_bits(bits, 8, 8, 0xA4U);
    set_bits(bits, 16, 8, 17U);
    set_bits(bits, 24U + (3U * 8U), 8, 22U);
    set_bits(bits, 24U + (7U * 8U), 8, 45U);
    set_bits(bits, 24U + (13U * 8U), 8, 0x10U);
    p2_send_bits(opts, st, currentslot, bits, 17U, crc_ok);
}

/* ---- Fixture ----------------------------------------------------------------------------------------------- */

typedef struct {
    dsd_opts* opts;
    dsd_state* st;
    char group_path[DSD_TEST_PATH_MAX];
    char log_path[DSD_TEST_PATH_MAX];
} fixture;

static void
temp_path(char* out, size_t out_size, const char* prefix) {
    int fd = dsd_test_mkstemp(out, out_size, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "mkstemp failed for %s\n", prefix);
        exit(2);
    }
    (void)dsd_close(fd);
    (void)remove(out);
}

static void
fixture_open(fixture* f) {
    DSD_MEMSET(f, 0, sizeof(*f));
    clock_start();
    f->opts = (dsd_opts*)calloc(1, sizeof(*f->opts));
    f->st = (dsd_state*)calloc(1, sizeof(*f->st));
    Event_History_I* history = (Event_History_I*)calloc(2U, sizeof(Event_History_I));
    if (!f->opts || !f->st || !history) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        exit(2);
    }
    f->st->event_history_s = history;
    init_event_history(&history[0], 0, DSD_EVENT_HISTORY_LEN);
    init_event_history(&history[1], 0, DSD_EVENT_HISTORY_LEN);
    temp_path(f->group_path, sizeof f->group_path, "p25_alias_group");
    temp_path(f->log_path, sizeof f->log_path, "p25_alias_log");
    DSD_SNPRINTF(f->opts->group_in_file, sizeof f->opts->group_in_file, "%s", f->group_path);
    DSD_SNPRINTF(f->opts->event_out_file, sizeof f->opts->event_out_file, "%s", f->log_path);
}

static void
fixture_close(fixture* f) {
    dsd_decode_clock_use_system();
    dsd_state_ext_free_all(f->st);
    free(f->st->event_history_s);
    free(f->st);
    free(f->opts);
    (void)remove(f->group_path);
    (void)remove(f->log_path);
}

static void
begin_call(fixture* f, int protocol, uint8_t slot, uint32_t tg, uint32_t src) {
    const dsd_call_observation observation = {
        .protocol = protocol,
        .slot = slot,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = tg,
        .policy_target_id = tg,
        .ota_source_id = src,
    };
    if (dsd_call_state_observe(f->st, &observation, DSD_CALL_BOUNDARY_BEGIN) <= 0) {
        DSD_FPRINTF(stderr, "call did not begin\n");
        exit(2);
    }
    /* The trunk state machine's #800 verdict on a checked voice user's source, mirrored on the call
       (dsd_call_state_note_source_verdict()): a P25 alias is learned only for such a source. */
    dsd_call_snapshot opened;
    if (dsd_call_state_get(f->st, slot, &opened) > 0) {
        (void)dsd_call_state_note_source_verdict(f->st, slot, opened.epoch, (uint32_t)src, 1,
                                                 dsd_state_reception_generation(f->st));
    }
    dsd_event_sync_slot(f->opts, f->st, slot);
}

static int
history_has_alias(const dsd_state* st, uint8_t slot, const char* needle) {
    for (int i = 0; i < DSD_EVENT_HISTORY_LEN; i++) {
        if (strstr(st->event_history_s[slot].Event_History_Items[i].alias, needle) != NULL) {
            return 1;
        }
    }
    return 0;
}

static int
policy_name_is(const dsd_state* st, uint32_t id, const char* want) {
    dsd_tg_policy_lookup lookup;
    return dsd_tg_policy_lookup_id(st, id, &lookup) == 0 && lookup.match == DSD_TG_POLICY_MATCH_EXACT
           && strcmp(lookup.entry.name, want) == 0;
}

static int
policy_has_exact(const dsd_state* st, uint32_t id) {
    dsd_tg_policy_lookup lookup;
    return dsd_tg_policy_lookup_id(st, id, &lookup) == 0 && lookup.match == DSD_TG_POLICY_MATCH_EXACT;
}

/* Bytes of @p path that contain @p needle, counted per occurrence. */
static int
file_count(const char* path, const char* needle) {
    FILE* fp = dsd_fopen_private(path, "r");
    if (fp == NULL) {
        return 0;
    }
    static char buf[65536];
    size_t n = fread(buf, 1, sizeof buf - 1U, fp);
    fclose(fp);
    buf[n] = '\0';
    int count = 0;
    for (const char* p = strstr(buf, needle); p != NULL; p = strstr(p + 1, needle)) {
        count++;
    }
    return count;
}

/* ---- Tests ------------------------------------------------------------------------------------------------- */

/* A Phase 2 SACCH message describes the other slot's call: the alias attaches to that voice slot, never to the slot
 * the SACCH was received on. */
static void
test_phase2_sacch_alias_uses_voice_slot(void) {
    fixture f;
    fixture_open(&f);
    const uint32_t rid = 0x0012D1U;
    begin_call(&f, DSD_SYNC_P25P2_POS, 1U, 5204U, rid);
    alias_record r;
    build_record_ascii(&r, rid, "VOICE ONE");
    /* SACCH on slot 0 carries slot 1's signalling. */
    p2_send_record(f.opts, f.st, 0, &r, 0x3U);
    expect_true("p2 SACCH alias lands on the voice slot's row", history_has_alias(f.st, 1U, "VOICE ONE"));
    expect_true("p2 SACCH alias never lands on the receiving slot", !history_has_alias(f.st, 0U, "VOICE ONE"));
    expect_true("p2 SACCH alias learned for the voice slot's talker", policy_name_is(f.st, rid, "VOICE ONE"));
    fixture_close(&f);
}

/* An LCW Call Termination between the blocks (the call ends, the alias goes on in hangtime) keeps the record. */
static void
test_phase1_call_termination_between_blocks_keeps_record(void) {
    fixture f;
    fixture_open(&f);
    const uint32_t rid = 0x00A001U;
    begin_call(&f, DSD_SYNC_P25P1_POS, 0U, 300U, rid);
    alias_record r;
    build_record_ascii(&r, rid, "ENGINE 7");
    const size_t blocks = p1_block_count(&r);
    expect_true("p1 record spans several blocks", blocks >= 2U);
    p1_send_header(f.opts, f.st, &r, 0x5U);
    p1_send_block(f.opts, f.st, &r, 0x5U, 1U);
    p1_send_call_termination(f.opts, f.st, 300U);
    for (size_t bn = 2U; bn <= blocks; bn++) {
        p1_send_block(f.opts, f.st, &r, 0x5U, bn);
    }
    expect_true("p1 alias completes after a Call Termination", history_has_alias(f.st, 0U, "ENGINE 7"));
    fixture_close(&f);
}

/* A repeated identical header mid-record keeps the blocks already stored; a different header restarts. */
static void
test_phase1_repeated_and_changed_headers(void) {
    fixture f;
    fixture_open(&f);
    const uint32_t rid = 0x00A002U;
    begin_call(&f, DSD_SYNC_P25P1_POS, 0U, 301U, rid);
    alias_record r;
    build_record_ascii(&r, rid, "LADDER 12");
    const size_t blocks = p1_block_count(&r);
    p1_send_header(f.opts, f.st, &r, 0x6U);
    p1_send_block(f.opts, f.st, &r, 0x6U, 1U);
    p1_send_header(f.opts, f.st, &r, 0x6U);
    for (size_t bn = 2U; bn <= blocks; bn++) {
        p1_send_block(f.opts, f.st, &r, 0x6U, bn);
    }
    expect_true("p1 repeated header completes the record", history_has_alias(f.st, 0U, "LADDER 12"));

    fixture_close(&f);
    fixture_open(&f);
    begin_call(&f, DSD_SYNC_P25P1_POS, 0U, 301U, rid);
    p1_send_header(f.opts, f.st, &r, 0x6U);
    p1_send_block(f.opts, f.st, &r, 0x6U, 1U);
    p1_send_header(f.opts, f.st, &r, 0x7U);
    for (size_t bn = 2U; bn <= blocks; bn++) {
        p1_send_block(f.opts, f.st, &r, 0x7U, bn);
    }
    expect_true("p1 changed header restarts the record", !history_has_alias(f.st, 0U, "LADDER 12"));
    p1_send_block(f.opts, f.st, &r, 0x7U, 1U);
    expect_true("p1 restarted record completes on its own blocks", history_has_alias(f.st, 0U, "LADDER 12"));
    fixture_close(&f);
}

/* An identical header heard in another call is that call's record: blocks of the earlier call do not complete it. */
static void
test_phase1_identical_header_in_new_call_restarts(void) {
    fixture f;
    fixture_open(&f);
    const uint32_t rid = 0x00A003U;
    begin_call(&f, DSD_SYNC_P25P1_POS, 0U, 302U, rid);
    alias_record r;
    build_record_ascii(&r, rid, "MEDIC 4");
    const size_t blocks = p1_block_count(&r);
    p1_send_header(f.opts, f.st, &r, 0x8U);
    p1_send_block(f.opts, f.st, &r, 0x8U, 1U);
    expect_true("first call ends", dsd_call_state_end_ex(f.st, 0U, 0.0, DSD_CALL_END_TERMINATOR) > 0);
    dsd_event_sync_slot(f.opts, f.st, 0U);
    begin_call(&f, DSD_SYNC_P25P1_POS, 0U, 302U, rid);
    p1_send_header(f.opts, f.st, &r, 0x8U);
    for (size_t bn = 2U; bn <= blocks; bn++) {
        p1_send_block(f.opts, f.st, &r, 0x8U, bn);
    }
    expect_true("p1 header in a new call does not reuse the old call's blocks",
                !history_has_alias(f.st, 0U, "MEDIC 4"));
    fixture_close(&f);
}

/* A Harris alias or position from a MAC that failed its CRC (-F) reaches no event row, no learned policy, no group
 * file and no position. */
static void
test_phase2_harris_failed_crc_publishes_nothing(void) {
    fixture f;
    fixture_open(&f);
    const uint32_t rid = 0x00B001U;
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 400U, rid);
    /* SACCH on slot 1 describes slot 0. */
    p2_send_harris(f.opts, f.st, 1, "GARBLED", 0);
    expect_true("failed-CRC Harris alias reaches no event row", !history_has_alias(f.st, 0U, "GARBLED"));
    expect_true("failed-CRC Harris alias learns no policy", !policy_has_exact(f.st, rid));
    expect_true("failed-CRC Harris alias writes no group file row", file_count(f.group_path, "GARBLED") == 0);
    p2_send_harris(f.opts, f.st, 1, "CHECKED", 1);
    dsd_p25_l3h_alias_talker_named(f.opts, f.st, 0U, rid);
    expect_true("checked Harris alias reaches the event row", history_has_alias(f.st, 0U, "CHECKED"));
    expect_true("checked Harris alias learns the policy", policy_name_is(f.st, rid, "CHECKED"));

    /* A call naming no radio: a report whose sender nothing checked shows only on such a call. */
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 401U, 0U);
    p2_send_harris_gps(f.opts, f.st, 1, 0);
    expect_true("failed-CRC Harris GPS reaches no position", dsd_live_position_text(f.st, 0U)[0] == '\0');
    expect_true("failed-CRC Harris GPS reaches no event row",
                f.st->event_history_s[0].Event_History_Items[0].gps_s[0] == '\0');
    p2_send_harris_gps(f.opts, f.st, 1, 1);
    expect_true("checked Harris GPS reaches the position", dsd_live_position_text(f.st, 0U)[0] != '\0');
    fixture_close(&f);
}

static void
p1_send_record(dsd_opts* opts, dsd_state* st, const alias_record* r, uint8_t sn) {
    p1_send_header(opts, st, r, sn);
    for (size_t bn = 1U; bn <= p1_block_count(r); bn++) {
        p1_send_block(opts, st, r, sn, bn);
    }
}

/* The record ends at its CRC, not at the first zero word: a scrambled alias octet pair can be 0x0000, and so can the
 * CRC itself. Both decode on both phases. */
static void
test_record_length_with_zero_words(void) {
    /* FQ-SUID ABCDE.123.000001, encoded alias octets 07 8A 00 00, CRC 0x0000. */
    static const uint8_t zero_crc_octets[] = {0x07U, 0x8AU, 0x00U, 0x00U};
    alias_record zero_crc;
    build_record_encoded(&zero_crc, 0xABCDEU, 0x123U, 0x000001U, zero_crc_octets, sizeof zero_crc_octets);
    expect_true("vector CRC is zero", convert_bits_into_output(&zero_crc.bits[zero_crc.nbits - 16U], 16) == 0U);
    /* An interior zero word between non-zero alias octets. */
    static const uint8_t interior_octets[] = {0x41U, 0x42U, 0x00U, 0x00U, 0x43U, 0x44U};
    alias_record interior;
    build_record_encoded(&interior, 0x12345U, 0x678U, 0x00C001U, interior_octets, sizeof interior_octets);

    for (int phase = 1; phase <= 2; phase++) {
        fixture f;
        fixture_open(&f);
        char tag[96];
        begin_call(&f, phase == 1 ? DSD_SYNC_P25P1_POS : DSD_SYNC_P25P2_POS, 0U, 500U, 0x000001U);
        if (phase == 1) {
            p1_send_record(f.opts, f.st, &zero_crc, 0x1U);
        } else {
            p2_send_record(f.opts, f.st, 1, &zero_crc, 0x1U);
        }
        DSD_SNPRINTF(tag, sizeof tag, "phase %d zero-CRC record decodes", phase);
        expect_true(tag, history_has_alias(f.st, 0U, "FQ-SUID: ABCDE:123.000001"));
        DSD_SNPRINTF(tag, sizeof tag, "phase %d zero-CRC record learns the talker", phase);
        expect_true(tag, policy_has_exact(f.st, 0x000001U));

        begin_call(&f, phase == 1 ? DSD_SYNC_P25P1_POS : DSD_SYNC_P25P2_POS, 0U, 501U, 0x00C001U);
        if (phase == 1) {
            p1_send_record(f.opts, f.st, &interior, 0x2U);
        } else {
            p2_send_record(f.opts, f.st, 1, &interior, 0x2U);
        }
        DSD_SNPRINTF(tag, sizeof tag, "phase %d interior zero word record decodes", phase);
        expect_true(tag, history_has_alias(f.st, 0U, "FQ-SUID: 12345:678.00C001"));
        fixture_close(&f);
    }
}

/* The stored name is the decoded UTF-16 as UTF-8: controls (C0, NUL, C1) become spaces, a comma a dot, a surrogate
 * pair one scalar and an unpaired half U+FFFD. */
static void
test_stored_name_is_utf8(void) {
    static const uint16_t units[] = {'A', 0x001BU, 0x0000U, 0x0085U, 'B', 0x00E9U, ',', 0xD83DU, 0xDE00U, 0xD800U, 'C'};
    static const char want[] = "A   B\xC3\xA9."
                               "\xF0\x9F\x98\x80"
                               "\xEF\xBF\xBD"
                               "C";
    fixture f;
    fixture_open(&f);
    const uint32_t rid = 0x00D001U;
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 600U, rid);
    alias_record r;
    build_record_units(&r, 0xBEE00U, 0x4C9U, rid, units, sizeof units / sizeof units[0]);
    p2_send_record(f.opts, f.st, 1, &r, 0x4U);
    char want_row[64];
    DSD_SNPRINTF(want_row, sizeof want_row, "%s; ", want);
    expect_true("UTF-16 alias stored as UTF-8 in the learned policy", policy_name_is(f.st, rid, want));
    expect_true("UTF-16 alias stored as UTF-8 in the event row", history_has_alias(f.st, 0U, want_row));
    expect_true("UTF-16 alias stored as UTF-8 in the group file", file_count(f.group_path, want) == 1);
    fixture_close(&f);
}

static unsigned int
policy_generation(const dsd_state* st) {
    uint64_t context = 0;
    unsigned int generation = 0;
    dsd_tg_policy_table_version(st, &context, &generation);
    return generation;
}

/* The learned row follows the radio's alias: a repeat changes nothing (the policy generation stays put), a renamed
 * radio's alias replaces the learned name, and an imported row for the radio always wins. */
static void
test_learned_alias_row(void) {
    fixture f;
    fixture_open(&f);
    const uint32_t rid = 0x00E001U;
    alias_record first;
    alias_record renamed;
    build_record_ascii(&first, rid, "BATT 3");
    build_record_ascii(&renamed, rid, "BATT 3 CHIEF");

    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 700U, rid);
    p2_send_record(f.opts, f.st, 1, &first, 0x1U);
    expect_true("first alias learned", policy_name_is(f.st, rid, "BATT 3"));
    const unsigned int learned_generation = policy_generation(f.st);
    p2_send_record(f.opts, f.st, 1, &first, 0x1U);
    p2_send_record(f.opts, f.st, 1, &first, 0x2U);
    expect_true("repeated alias keeps the policy generation", policy_generation(f.st) == learned_generation);
    expect_true("repeated alias writes one group file row", file_count(f.group_path, "BATT 3") == 1);

    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 700U, rid);
    p2_send_record(f.opts, f.st, 1, &renamed, 0x3U);
    expect_true("renamed radio's alias replaces the learned one", policy_name_is(f.st, rid, "BATT 3 CHIEF"));
    fixture_close(&f);

    fixture_open(&f);
    dsd_tg_policy_entry imported;
    if (dsd_tg_policy_make_exact_entry(rid, "A", "Chief Battalion 3", DSD_TG_POLICY_SOURCE_IMPORTED, &imported) != 0
        || dsd_tg_policy_append_exact(f.st, &imported) != 0) {
        DSD_FPRINTF(stderr, "imported row not stored\n");
        exit(2);
    }
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 700U, rid);
    p2_send_record(f.opts, f.st, 1, &first, 0x1U);
    expect_true("imported row wins over the alias", policy_name_is(f.st, rid, "Chief Battalion 3"));
    expect_true("alias still reaches the event row", history_has_alias(f.st, 0U, "BATT 3; "));
    fixture_close(&f);
}

/* A list that loaded incomplete is never written back to its file, not even one learned row at a time: an alias row
 * appended to a file none of whose rows loaded (an Excel CSV with ';' separators) would be the only row the next
 * reload keeps. The alias still names the radio for the session. */
static void
test_incomplete_list_appends_no_alias(void) {
    fixture f;
    fixture_open(&f);
    const char* excel_csv = "id;mode;name\n100;A;Dispatch\n";
    FILE* fp = dsd_fopen_private(f.group_path, "w");
    if (fp == NULL || fputs(excel_csv, fp) < 0 || fclose(fp) != 0) {
        DSD_FPRINTF(stderr, "group file not written\n");
        exit(2);
    }
    expect_true("';' group file loads at startup", csvGroupImport(f.opts, f.st) == 0);
    const uint32_t rid = 0x00E002U;
    alias_record record;
    build_record_ascii(&record, rid, "ENGINE 9");
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 700U, rid);
    p2_send_record(f.opts, f.st, 1, &record, 0x1U);
    expect_true("alias names the radio for the session", policy_name_is(f.st, rid, "ENGINE 9"));
    expect_true("alias is not appended to an incomplete list's file", file_count(f.group_path, "ENGINE 9") == 0);
    expect_true("the file keeps its own rows", file_count(f.group_path, "100;A;Dispatch") == 1);
    fixture_close(&f);
}

/* The committed row the slot's last call pushed, right behind the staged row. */
static const Event_History*
committed_row(const fixture* f, uint8_t slot) {
    return &f->st->event_history_s[slot].Event_History_Items[1];
}

static void
end_call_and_commit(fixture* f, uint8_t slot) {
    if (dsd_call_state_end_ex(f->st, slot, 0.0, DSD_CALL_END_TERMINATOR) <= 0) {
        DSD_FPRINTF(stderr, "call did not end\n");
        exit(2);
    }
    dsd_event_sync_slot(f->opts, f->st, slot);
}

static void
held_view(const fixture* f, uint8_t slot, dsd_app_slot_call* out) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(f->st, slot, &call) <= 0) {
        DSD_FPRINTF(stderr, "no call to view\n");
        exit(2);
    }
    dsd_app_slot_call_view(f->st, slot, call.ended_m + 0.5, out);
}

/* Motorola sends the alias in hangtime, after the call's row has committed. The alias still names that row (its source
 * label, its re-rendered line and one continuation in the event log, on the row's own stamp) and the held view of the
 * ended call, which reads the label the event layer cached rather than resolving it per render. */
static void
test_late_alias_names_the_committed_call(void) {
    fixture f;
    fixture_open(&f);
    const uint32_t rid = 0x00F001U;
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 800U, rid);
    end_call_and_commit(&f, 0U);
    expect_true("call row committed", committed_row(&f, 0U)->source_id == rid);
    expect_true("committed row has no name yet", committed_row(&f, 0U)->s_name[0] == '\0');

    alias_record r;
    build_record_ascii(&r, rid, "TRUCK 9");
    p2_send_record(f.opts, f.st, 1, &r, 0x1U);
    expect_true("late alias reaches the committed row", strstr(committed_row(&f, 0U)->alias, "TRUCK 9; ") != NULL);
    expect_true("late alias names the committed row", strcmp(committed_row(&f, 0U)->s_name, "TRUCK 9") == 0);
    expect_true("late alias re-renders the committed row",
                strstr(committed_row(&f, 0U)->event_string, "SName: TRUCK 9;") != NULL);
    expect_true("late alias logged once", file_count(f.log_path, "Talker Alias: TRUCK 9") == 1);
    expect_true("late alias continuation logged once", file_count(f.log_path, "Enriched: ") == 1);
    expect_true("late alias continuation carries the new name", file_count(f.log_path, "SName: TRUCK 9;") == 1);

    dsd_app_slot_call view;
    held_view(&f, 0U, &view);
    expect_true("held view of the ended call is still held", view.state == DSD_APP_CALL_LINE_ENDED);
    expect_true("held view names the late alias", strstr(view.src_text, "TRUCK 9") != NULL);

    /* The repeated alias Motorola sends through hangtime changes nothing and logs nothing more. */
    p2_send_record(f.opts, f.st, 1, &r, 0x2U);
    expect_true("repeated late alias logged once", file_count(f.log_path, "Talker Alias: TRUCK 9") == 1);
    expect_true("repeated late alias adds no continuation", file_count(f.log_path, "Enriched: ") == 1);

    /* The held view reads the cached label: with the source tables emptied, it still names the talker. */
    (void)dsd_tg_policy_clear(f.st);
    held_view(&f, 0U, &view);
    expect_true("held view needs no source lookup per render", strstr(view.src_text, "TRUCK 9") != NULL);
    fixture_close(&f);
}

/* Issue #773 B11, through the real event layer and call view: once the row commits, the held view of the ended call
 * still names the group (here from a range row, D4), from the label cached on the epoch rather than a lookup. */
static void
test_ended_hold_names_the_group(void) {
    fixture f;
    fixture_open(&f);
    dsd_tg_policy_entry range;
    if (dsd_tg_policy_make_exact_entry(900U, "A", "Fireground", DSD_TG_POLICY_SOURCE_IMPORTED, &range) != 0) {
        DSD_FPRINTF(stderr, "range row not built\n");
        exit(2);
    }
    range.id_end = 999U;
    range.kind = DSD_TG_POLICY_ROW_RANGE;
    if (dsd_tg_policy_add_range_entry(f.st, &range) != 0) {
        DSD_FPRINTF(stderr, "range row not stored\n");
        exit(2);
    }
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 950U, 0x00F010U);
    end_call_and_commit(&f, 0U);
    expect_true("group row committed", committed_row(&f, 0U)->target_id == 950U);
    expect_true("committed row named by the range", strcmp(committed_row(&f, 0U)->t_name, "Fireground") == 0);
    dsd_app_slot_call view;
    held_view(&f, 0U, &view);
    expect_true("held view of the ended group call", view.state == DSD_APP_CALL_LINE_ENDED);
    expect_true("held view names the group", strcmp(view.name, "Fireground") == 0);
    (void)dsd_tg_policy_clear(f.st);
    held_view(&f, 0U, &view);
    expect_true("held view needs no group lookup per render", strcmp(view.name, "Fireground") == 0);
    fixture_close(&f);
}

/* An imported name keeps precedence over the learned alias on the committed row: a source alias list entry, then an
 * imported group-list row. */
static void
test_late_alias_keeps_imported_names(void) {
    fixture f;
    fixture_open(&f);
    const uint32_t rid = 0x00F002U;
    dsd_source_alias_store* store = dsd_source_alias_store_create();
    dsd_source_alias_entry entry;
    DSD_MEMSET(&entry, 0, sizeof entry);
    entry.id_start = entry.id_end = rid;
    DSD_SNPRINTF(entry.name, sizeof entry.name, "%s", "Rescue Two");
    if (store == NULL || dsd_source_alias_store_append(store, &entry) != 0) {
        DSD_FPRINTF(stderr, "source alias store not built\n");
        exit(2);
    }
    dsd_source_alias_install(f.st, store);
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 801U, rid);
    end_call_and_commit(&f, 0U);
    alias_record r;
    build_record_ascii(&r, rid, "RESCUE 2 OTA");
    p2_send_record(f.opts, f.st, 1, &r, 0x1U);
    expect_true("late alias reaches the row under a source alias",
                strstr(committed_row(&f, 0U)->alias, "RESCUE 2 OTA") != NULL);
    expect_true("source alias keeps the row's name", strcmp(committed_row(&f, 0U)->s_name, "Rescue Two") == 0);
    fixture_close(&f);

    fixture_open(&f);
    dsd_tg_policy_entry imported;
    if (dsd_tg_policy_make_exact_entry(rid, "A", "Rescue Imported", DSD_TG_POLICY_SOURCE_IMPORTED, &imported) != 0
        || dsd_tg_policy_append_exact(f.st, &imported) != 0) {
        DSD_FPRINTF(stderr, "imported row not stored\n");
        exit(2);
    }
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 801U, rid);
    end_call_and_commit(&f, 0U);
    dsd_app_slot_call view;
    held_view(&f, 0U, &view);
    expect_true("held view keeps a known name once the row commits", strstr(view.src_text, "Rescue Imported") != NULL);
    p2_send_record(f.opts, f.st, 1, &r, 0x1U);
    expect_true("imported group-list row keeps the row's name",
                strcmp(committed_row(&f, 0U)->s_name, "Rescue Imported") == 0);
    fixture_close(&f);
}

/* A renamed radio: its next call's row commits under the old learned name, and the alias that follows renames it. */
static void
test_late_alias_renames_a_learned_name(void) {
    fixture f;
    fixture_open(&f);
    const uint32_t rid = 0x00F003U;
    alias_record old_name;
    alias_record new_name;
    build_record_ascii(&old_name, rid, "UNIT OLD");
    build_record_ascii(&new_name, rid, "UNIT NEW");
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 802U, rid);
    p2_send_record(f.opts, f.st, 1, &old_name, 0x1U);
    end_call_and_commit(&f, 0U);
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 802U, rid);
    end_call_and_commit(&f, 0U);
    expect_true("next call commits under the learned name", strcmp(committed_row(&f, 0U)->s_name, "UNIT OLD") == 0);
    p2_send_record(f.opts, f.st, 1, &new_name, 0x2U);
    expect_true("renamed alias renames the committed row", strcmp(committed_row(&f, 0U)->s_name, "UNIT NEW") == 0);
    dsd_app_slot_call view;
    held_view(&f, 0U, &view);
    expect_true("held view follows the rename", strstr(view.src_text, "UNIT NEW") != NULL);
    fixture_close(&f);
}

/* Issue #782: a call is named the same while it is held as while it is on air. A talkgroup with no name of its own is
 * named for the channel it was heard on (a trunk-scan target's id, which the Qt frontend names for display), and a
 * listed talkgroup by its group-list name; both are read from the staged row while the call is active, and that row
 * commits when the call ends, so the held view reads the names the event layer cached on the call. Without them the
 * headline flipped from the target's name to "TG <n>" for the hold after every transmission. */
static void
test_held_call_keeps_its_names(void) {
    fixture f;
    fixture_open(&f);
    f.opts->trunk_scan_enabled = 1;
    DSD_SNPRINTF(f.st->trunk_scan_active_id, sizeof f.st->trunk_scan_active_id, "%s",
                 "f4c3562f-afab-49ee-bc0a-1f8df9845cb3");
    DSD_SNPRINTF(f.st->trunk_scan_active_label, sizeof f.st->trunk_scan_active_label, "%s", "M0D");
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 100U, 1001U);
    dsd_call_snapshot call;
    dsd_app_slot_call view;
    if (dsd_call_state_get(f.st, 0U, &call) <= 0) {
        DSD_FPRINTF(stderr, "no call to view\n");
        exit(2);
    }
    dsd_app_slot_call_view(f.st, 0U, call.started_m + 0.5, &view);
    expect_true("an active call with no name of its own is named for the target",
                strcmp(view.name, "f4c3562f-afab-49ee-bc0a-1f8df9845cb3") == 0);
    end_call_and_commit(&f, 0U);
    held_view(&f, 0U, &view);
    expect_true("the held call is still held", view.state == DSD_APP_CALL_LINE_ENDED);
    expect_true("the held call keeps the target's name",
                strcmp(view.name, "f4c3562f-afab-49ee-bc0a-1f8df9845cb3") == 0);

    // A listed talkgroup keeps its group-list name while held.
    dsd_tg_policy_entry entry;
    if (dsd_tg_policy_make_exact_entry(200U, "A", "Fire Dispatch", DSD_TG_POLICY_SOURCE_IMPORTED, &entry) != 0
        || dsd_tg_policy_append_exact(f.st, &entry) != 0) {
        DSD_FPRINTF(stderr, "group row not stored\n");
        exit(2);
    }
    begin_call(&f, DSD_SYNC_P25P2_POS, 0U, 200U, 1002U);
    if (dsd_call_state_get(f.st, 0U, &call) <= 0) {
        DSD_FPRINTF(stderr, "no call to view\n");
        exit(2);
    }
    dsd_app_slot_call_view(f.st, 0U, call.started_m + 0.5, &view);
    expect_true("an active listed talkgroup is named by the group list", strcmp(view.name, "Fire Dispatch") == 0);
    end_call_and_commit(&f, 0U);
    held_view(&f, 0U, &view);
    expect_true("the held listed talkgroup keeps its name", strcmp(view.name, "Fire Dispatch") == 0);
    fixture_close(&f);
}

/* ---- A home and an alias an earlier talker left on the call ------------------------------------------------- */

enum {
    HOME_TG = 0x1234,
    HOME_RADIO = 3001,      /* a local radio's working address */
    HOME_UNIT = 1234567,    /* a roaming radio's unit ID on its home system */
    HOME_CHANNEL = 0x100A,  /* iden 1, TDMA: voice slot 0 */
    HOME_CHANNEL_2 = 0x100B /* voice slot 1 */
};

#define HOME_WACN 0xABCDEU
#define HOME_SYS  0x2A7U

static dsd_trunk_tune_result
tune_ok(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)ted_sps;
    (void)request_id;
    if (freq <= 0) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    opts->trunk_is_tuned = 1;
    state->p25_vc_freq[0] = state->p25_vc_freq[1] = freq;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = freq;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static dsd_trunk_tune_result
return_ok(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)state;
    (void)request_id;
    opts->trunk_is_tuned = 0;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

/* Trunking on, on the control channel of a two-slot system. */
static void
trunked_fixture_open(fixture* f) {
    enum { CC_HZ = 851000000 };

    fixture_open(f);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .tune_to_freq_request = tune_ok, .tune_to_cc_request = tune_ok, .return_to_cc_request = return_ok});
    f->opts->trunk_enable = 1;
    f->opts->trunk_hangtime = 2.0f;
    f->opts->trunk_tune_group_calls = 1;
    f->opts->trunk_tune_enc_calls = 1;
    f->st->p25_cc_freq = CC_HZ;
    f->st->trunk_cc_freq = CC_HZ;
    f->st->synctype = DSD_SYNC_P25P2_POS;
    f->st->lastsynctype = DSD_SYNC_P25P2_POS;
    f->st->p25_chan_iden = 1;
    f->st->p25_iden_tdma[1].base_freq = CC_HZ / 5;
    f->st->p25_iden_tdma[1].chan_type = 3;
    f->st->p25_iden_tdma[1].chan_spac = 100;
    f->st->p25_iden_tdma[1].trust = 2;
    f->st->p25_iden_tdma[1].populated = 1;
    f->st->p25_chan_tdma_explicit[1] = 2;
    f->st->p2_wacn = 0xBEE00;
    f->st->p2_sysid = 0x1A2;
    f->st->p2_cc = 0x293;
    p25_sm_init_ctx(p25_sm_get_ctx(), f->opts, f->st);
}

static void
trunked_fixture_close(fixture* f) {
    p25_sm_init_ctx(p25_sm_get_ctx(), f->opts, f->st);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    fixture_close(f);
}

/* Group Voice Channel Grant (0x40) of @p tg by @p src on @p channel, its MAC's CRC @p crc_ok. */
static void
home_grant(fixture* f, int channel, uint32_t tg, uint32_t src, int crc_ok) {
    uint8_t bits[72] = {0};
    set_bits(bits, 0, 8, 0x40U);
    set_bits(bits, 16, 16, (uint32_t)channel);
    set_bits(bits, 32, 16, tg);
    set_bits(bits, 48, 24, src);
    p2_send_bits(f->opts, f->st, 0, bits, 9U, crc_ok);
}

/* A FACCH MAC PDU on @p slot (MAC octets 0-17) with a valid CRC-12, or a wrong one. */
static void
send_facch(fixture* f, int slot, const uint8_t mac[18], int crc_ok) {
    int payload[156] = {0};
    for (int i = 0; i < 144; i++) {
        payload[i] = (mac[i / 8] >> (7 - (i % 8))) & 1;
    }
    for (int crc = 0; crc < 4096; crc++) {
        for (int i = 0; i < 12; i++) {
            payload[144 + i] = (crc >> (11 - i)) & 1;
        }
        if (crc12_xb_bridge(payload, 144) == 0) {
            break;
        }
    }
    payload[155] ^= crc_ok ? 0 : 1;
    clock_next_mac_pdu();
    f->st->currentslot = slot;
    process_FACCH_MAC_PDU(f->opts, f->st, payload);
    f->st->currentslot = 0;
}

static void
home_ptt(fixture* f, int slot, uint32_t src, int crc_ok) {
    const uint8_t mac[18] = {[0] = 0x20,          [13] = (uint8_t)(src >> 16),    [14] = (uint8_t)(src >> 8),
                             [15] = (uint8_t)src, [16] = (uint8_t)(HOME_TG >> 8), [17] = (uint8_t)(HOME_TG & 0xFF)};
    send_facch(f, slot, mac, crc_ok);
}

/* MAC_ACTIVE with an extended Group Voice Channel User (0x21): the working address @p src (0: named by its home alone)
 * and the roaming radio's home. */
static void
home_voice_user(fixture* f, int slot, uint32_t src) {
    const uint8_t mac[18] = {0x80,
                             0x21,
                             0x00,
                             (uint8_t)(HOME_TG >> 8),
                             (uint8_t)(HOME_TG & 0xFF),
                             (uint8_t)(src >> 16),
                             (uint8_t)(src >> 8),
                             (uint8_t)src,
                             (uint8_t)(HOME_WACN >> 12),
                             (uint8_t)((HOME_WACN >> 4) & 0xFFU),
                             (uint8_t)(((HOME_WACN & 0x0FU) << 4) | (HOME_SYS >> 8)),
                             (uint8_t)(HOME_SYS & 0xFFU),
                             (uint8_t)(HOME_UNIT >> 16),
                             (uint8_t)((HOME_UNIT >> 8) & 0xFF),
                             (uint8_t)(HOME_UNIT & 0xFF)};
    send_facch(f, slot, mac, 1);
}

/* What slot @p slot's call and its row say of the talker. */
typedef struct {
    uint64_t epoch;
    uint32_t source;
    int home;
    int live_alias; /* the terminal's line: the alias published for this call */
    int row_alias;
} home_view;

static home_view
home_view_of(const fixture* f, int slot) {
    home_view v = {0};
    dsd_call_snapshot call;
    if (dsd_call_state_get(f->st, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE) {
        v.epoch = call.epoch;
        v.source = (uint32_t)call.ota_source_id;
        v.home = call.source_home.valid != 0U;
        v.live_alias =
            f->st->generic_talker_alias_epoch[slot] == call.epoch && f->st->generic_talker_alias[slot][0] != '\0';
    }
    v.row_alias = history_has_alias(f->st, (uint8_t)slot, "ROAMER1");
    return v;
}

/* A roaming radio named by its home alone opens slot @p slot's call, and its alias is shown on it. */
static home_view
open_roamers_call(fixture* f, int slot) {
    home_grant(f, slot ? HOME_CHANNEL_2 : HOME_CHANNEL, HOME_TG, 0U, 1);
    home_voice_user(f, slot, 0U);
    p2_send_harris(f->opts, f->st, slot ^ 1, "ROAMER1", 1);
    const home_view v = home_view_of(f, slot);
    expect_true("roamer: its call, home and alias", v.epoch != 0U && v.home && v.live_alias && v.row_alias);
    return v;
}

/* A MAC_PTT or a grant repeat that names a radio by its working address on the open call of a roaming radio named by
 * its home alone: another radio talks, as when a voice user names it so. The roamer's home and alias leave the call and its
 * row, a Motorola alias naming the roamer's SUID no longer lands on it, and the new radio's own one does. */
static void
test_address_ends_an_earlier_radios_home(void) {
    alias_record roamers;
    alias_record radios;
    uint16_t units[2] = {'R', '1'};
    build_record_units(&roamers, HOME_WACN, HOME_SYS, HOME_UNIT, units, 2U);
    build_record_ascii(&radios, HOME_RADIO, "OWN");
    for (int k = 0; k < 4; k++) {
        const int by_grant = k & 1;
        const int slot = k >> 1;
        const char* tag = by_grant ? "grant repeat" : "MAC_PTT";
        char label[128];
        fixture f;
        trunked_fixture_open(&f);
        const home_view before = open_roamers_call(&f, slot);
        if (by_grant) {
            home_grant(&f, slot ? HOME_CHANNEL_2 : HOME_CHANNEL, HOME_TG, HOME_RADIO, 1);
        } else {
            home_ptt(&f, slot, HOME_RADIO, 1);
        }
        const home_view after = home_view_of(&f, slot);
        DSD_SNPRINTF(label, sizeof label, "%s, slot %d: the call goes on with the address", tag, slot);
        expect_true(label, after.epoch == before.epoch && after.source == HOME_RADIO);
        DSD_SNPRINTF(label, sizeof label, "%s, slot %d: the roamer's home goes", tag, slot);
        expect_true(label, !after.home);
        DSD_SNPRINTF(label, sizeof label, "%s, slot %d: the roamer's alias leaves the live line", tag, slot);
        expect_true(label, !after.live_alias);
        DSD_SNPRINTF(label, sizeof label, "%s, slot %d: the roamer's alias leaves the row", tag, slot);
        expect_true(label, !after.row_alias);
        p2_send_record(f.opts, f.st, slot ^ 1, &roamers, 0x1U);
        DSD_SNPRINTF(label, sizeof label, "%s, slot %d: an alias naming the roamer does not land", tag, slot);
        expect_true(label, !history_has_alias(f.st, (uint8_t)slot, "R1;"));
        p2_send_record(f.opts, f.st, slot ^ 1, &radios, 0x2U);
        DSD_SNPRINTF(label, sizeof label, "%s, slot %d: the radio's own alias lands and is learned", tag, slot);
        expect_true(label, history_has_alias(f.st, (uint8_t)slot, "OWN;") && policy_name_is(f.st, HOME_RADIO, "OWN"));
        trunked_fixture_close(&f);
    }
}

/* What must leave a home and its alias on the call: a MAC_PTT or a grant repeat naming the radio the home was named
 * with, one naming no radio, one whose check failed, and a grant repeat of the talker the assignment already had, which
 * says nothing new (a roaming radio granted by its address, then named by its home alone). The other slot's call is
 * another transmission. */
static void
test_home_kept_without_another_radio(void) {
    static const struct {
        const char* tag;
        uint32_t grant_src;   /* the grant that opened the assignment */
        uint32_t home_src;    /* the address the home is named with */
        uint32_t message_src; /* what the message names */
        int by_grant, slot, crc_ok;
    } cases[] = {
        {"the same radio's MAC_PTT", 0U, HOME_RADIO, HOME_RADIO, 0, 0, 1},
        {"the same radio's grant repeat", 0U, HOME_RADIO, HOME_RADIO, 1, 0, 1},
        {"a MAC_PTT with no source", 0U, 0U, 0U, 0, 0, 1},
        {"a grant repeat with no source", 0U, 0U, 0U, 1, 0, 1},
        {"a MAC_PTT that failed its CRC", 0U, 0U, HOME_RADIO, 0, 0, 0},
        {"a grant repeat that failed its CRC", 0U, 0U, HOME_RADIO, 1, 0, 0},
        {"a repeat of the assignment's own talker", HOME_RADIO, 0U, HOME_RADIO, 1, 0, 1},
        {"the other slot's MAC_PTT", 0U, 0U, HOME_RADIO, 0, 1, 1},
        {"the other slot's grant", 0U, 0U, HOME_RADIO, 1, 1, 1},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fixture f;
        trunked_fixture_open(&f);
        f.opts->aggressive_framesync = 0; /* -F: a grant whose CRC failed is still followed */
        home_grant(&f, HOME_CHANNEL, HOME_TG, cases[i].grant_src, 1);
        home_voice_user(&f, 0, cases[i].home_src);
        p2_send_harris(f.opts, f.st, 1, "ROAMER1", 1);
        const home_view before = home_view_of(&f, 0);
        expect_true("kept: before", before.epoch != 0U && before.home && before.live_alias && before.row_alias);
        if (cases[i].by_grant) {
            home_grant(&f, cases[i].slot ? HOME_CHANNEL_2 : HOME_CHANNEL, HOME_TG + cases[i].slot, cases[i].message_src,
                       cases[i].crc_ok);
        } else {
            home_ptt(&f, cases[i].slot, cases[i].message_src, cases[i].crc_ok);
        }
        const home_view after = home_view_of(&f, 0);
        char label[160];
        DSD_SNPRINTF(label, sizeof label, "%s: the same call", cases[i].tag);
        expect_true(label, after.epoch == before.epoch);
        DSD_SNPRINTF(label, sizeof label, "%s: the home stays", cases[i].tag);
        expect_true(label, after.home);
        DSD_SNPRINTF(label, sizeof label, "%s: the row's alias stays", cases[i].tag);
        expect_true(label, after.row_alias);
        /* A MAC_PTT the slot takes starts its media again, which blanks the live line until the alias repeats. */
        if (cases[i].by_grant || cases[i].slot != 0 || !cases[i].crc_ok) {
            DSD_SNPRINTF(label, sizeof label, "%s: the live alias stays", cases[i].tag);
            expect_true(label, after.live_alias);
        }
        trunked_fixture_close(&f);
    }
}

/* A MAC_PTT naming the address the call already names, after a roaming radio was named by its home alone on it: that
 * radio talks again, as when a voice user names it. And a grant repeat heard before the slot's voice start names the
 * talker the start then gives the call. */
static void
test_address_named_again_or_before_the_start(void) {
    fixture f;
    trunked_fixture_open(&f);
    home_grant(&f, HOME_CHANNEL, HOME_TG, HOME_RADIO, 1);
    home_ptt(&f, 0, HOME_RADIO, 1);
    home_voice_user(&f, 0, 0U);
    p2_send_harris(f.opts, f.st, 1, "ROAMER1", 1);
    home_view v = home_view_of(&f, 0);
    expect_true("named again: the roamer's home on the call", v.source == HOME_RADIO && v.home && v.row_alias);
    home_ptt(&f, 0, HOME_RADIO, 1);
    v = home_view_of(&f, 0);
    expect_true("named again: the home and alias go",
                v.source == HOME_RADIO && !v.home && !v.live_alias && !v.row_alias);
    trunked_fixture_close(&f);

    trunked_fixture_open(&f);
    home_grant(&f, HOME_CHANNEL, HOME_TG, 0U, 1);
    /* The voice user of a MAC_ACTIVE opens the call; the trunk state machine has taken no voice start from that PDU
       (encryption lockout can hold it). */
    uint8_t bits[112] = {0};
    set_bits(bits, 0, 8, 0x21U);
    set_bits(bits, 16, 16, HOME_TG);
    set_bits(bits, 56, 20, HOME_WACN);
    set_bits(bits, 76, 12, HOME_SYS);
    set_bits(bits, 88, 24, HOME_UNIT);
    p2_send_pdu(f.opts, f.st, 1, P25_MAC_PDU_ACTIVE, bits, 14U, 1);
    p2_send_harris(f.opts, f.st, 1, "ROAMER1", 1);
    v = home_view_of(&f, 0);
    expect_true("before the start: the roamer's call", v.source == 0U && v.home && v.live_alias && v.row_alias);
    home_grant(&f, HOME_CHANNEL, HOME_TG, HOME_RADIO, 1);
    const uint8_t active[18] = {0x80};
    send_facch(&f, 0, active, 1);
    v = home_view_of(&f, 0);
    expect_true("before the start: the start names the granted radio", v.source == HOME_RADIO);
    expect_true("before the start: the home and alias go", !v.home && !v.live_alias && !v.row_alias);
    trunked_fixture_close(&f);
}

/* The same through the voice channel's other paths. With encrypted calls not followed the PTT and the grant repeat name the
 * radio just as well. A MAC_SIGNAL voice user naming the radio describes the open call, so the roamer's home and alias go;
 * one naming another radio than the call's only withdraws its talker, whose own home and alias stay beside its address.
 * After a MAC Release inside a MAC_ACTIVE the next PTT opens a call with neither. */
static void
test_home_on_the_voice_channels_other_paths(void) {
    for (int by_grant = 0; by_grant <= 1; by_grant++) {
        fixture f;
        trunked_fixture_open(&f);
        f.opts->trunk_tune_enc_calls = 0;
        const home_view before = open_roamers_call(&f, 0);
        if (by_grant) {
            home_grant(&f, HOME_CHANNEL, HOME_TG, HOME_RADIO, 1);
        } else {
            home_ptt(&f, 0, HOME_RADIO, 1);
        }
        const home_view v = home_view_of(&f, 0);
        expect_true("encrypted calls not followed: the call names the radio",
                    v.epoch == before.epoch && v.source == HOME_RADIO);
        expect_true("encrypted calls not followed: the home and alias go", !v.home && !v.live_alias && !v.row_alias);
        trunked_fixture_close(&f);
    }

    uint8_t user[56] = {0};
    set_bits(user, 0, 8, 0x01U);
    set_bits(user, 16, 16, HOME_TG);
    set_bits(user, 32, 24, HOME_RADIO);
    fixture f;
    trunked_fixture_open(&f);
    const home_view roamers = open_roamers_call(&f, 0);
    p2_send_bits(f.opts, f.st, 1, user, 7U, 1);
    home_view v = home_view_of(&f, 0);
    expect_true("signal voice user: the call names the radio", v.epoch == roamers.epoch && v.source == HOME_RADIO);
    expect_true("signal voice user: the home and alias go", !v.home && !v.live_alias && !v.row_alias);
    trunked_fixture_close(&f);

    trunked_fixture_open(&f);
    home_grant(&f, HOME_CHANNEL, HOME_TG, 0U, 1);
    home_voice_user(&f, 0, HOME_RADIO);
    p2_send_harris(f.opts, f.st, 1, "ROAMER1", 1);
    set_bits(user, 32, 24, HOME_RADIO + 1U);
    p2_send_bits(f.opts, f.st, 1, user, 7U, 1);
    v = home_view_of(&f, 0);
    dsd_call_snapshot call;
    expect_true("signal voice user of another radio: only the talker's verdict goes",
                dsd_call_state_get(f.st, 0U, &call) > 0 && call.source_checked == 0U && v.source == HOME_RADIO && v.home
                    && v.live_alias && v.row_alias);
    trunked_fixture_close(&f);

    trunked_fixture_open(&f);
    const home_view ended = open_roamers_call(&f, 0);
    f.st->p25_last_vc_tune_time_m = dsd_decode_now_mono_s(); /* inside the tune's grace: the carrier stays */
    const uint8_t release[18] = {0x80, 0x31, 0x80, 0x00, 0x00, 0x01, 0x02, 0x93};
    send_facch(&f, 0, release, 1);
    expect_true("release: the roamer's call ended", home_view_of(&f, 0).epoch == 0U);
    home_ptt(&f, 0, HOME_RADIO, 1);
    v = home_view_of(&f, 0);
    expect_true("release: the next call has neither home nor alias",
                v.epoch != 0U && v.epoch != ended.epoch && v.source == HOME_RADIO && !v.home && !v.live_alias);
    trunked_fixture_close(&f);
}

/* A short sync loss ends the roamer's call and keeps the assignment, and a grant repeat takes the transmission up again
 * in a new call, seeded with the lost one's home. Naming a radio the lost call did not, it ends the home and alias as
 * it does on an open call; naming no radio, or the address the lost call already had, it changes nothing. */
static void
test_grant_repeat_after_a_sync_loss(void) {
    static const struct {
        const char* tag;
        uint32_t home_src, grant_src;
        int keeps;
    } cases[] = {
        {"names the radio", 0U, HOME_RADIO, 0},
        {"names no radio", 0U, 0U, 1},
        {"names the address the home was named with", HOME_RADIO, HOME_RADIO, 1},
        {"names the assignment's own talker", 0U, HOME_RADIO, 1},
    };

    alias_record radios;
    build_record_ascii(&radios, HOME_RADIO, "OWN");
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const int granted =
            i == 3U; /* the assignment named the radio, whose call the roamer's home alone then came on */
        fixture f;
        trunked_fixture_open(&f);
        home_grant(&f, HOME_CHANNEL, HOME_TG, granted ? HOME_RADIO : 0U, 1);
        home_voice_user(&f, 0, cases[i].home_src);
        p2_send_harris(f.opts, f.st, 1, "ROAMER1", 1);
        dsd_call_snapshot lost;
        expect_true("sync loss: the roamer's call and home", dsd_call_state_get(f.st, 0U, &lost) > 0
                                                                 && lost.source_home.valid == 1U
                                                                 && history_has_alias(f.st, 0U, "ROAMER1"));
        expect_true("sync loss: the call ends",
                    dsd_call_state_end_ex(f.st, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS) > 0);
        dsd_event_sync_slot(f.opts, f.st, 0U);
        home_grant(&f, HOME_CHANNEL, HOME_TG, cases[i].grant_src, 1);
        dsd_call_snapshot call;
        char label[160];
        DSD_SNPRINTF(label, sizeof label, "sync loss, the repeat %s: the transmission goes on", cases[i].tag);
        const int reopened = dsd_call_state_get(f.st, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
                             && call.epoch != lost.epoch
                             && dsd_call_snapshot_transmission(&call) == dsd_call_snapshot_transmission(&lost);
        /* A repeat that names no radio does not reopen an ended call. */
        expect_true(label, cases[i].grant_src != 0U ? reopened : call.epoch == lost.epoch);
        DSD_SNPRINTF(label, sizeof label, "sync loss, the repeat %s: the home", cases[i].tag);
        expect_true(label, (call.source_home.valid == 1U) == (cases[i].keeps != 0));
        if (!cases[i].keeps) {
            p2_send_record(f.opts, f.st, 1, &radios, 0x3U);
            expect_true("sync loss: the radio's own alias is learned", policy_name_is(f.st, HOME_RADIO, "OWN"));
        }
        if (cases[i].grant_src != 0U) {
            end_call_and_commit(&f, 0U);
        }
        DSD_SNPRINTF(label, sizeof label, "sync loss, the repeat %s: the roamer's alias on the row", cases[i].tag);
        expect_true(label, history_has_alias(f.st, 0U, "ROAMER1") == (cases[i].keeps != 0));
        trunked_fixture_close(&f);
    }
}

/* Phase 1 names no home on a call, and nothing there takes one away: on a followed Phase 1 call that names no radio, a
 * grant repeat that names one keeps the alias, and even a home put on the call by hand. */
static void
test_phase1_grant_repeat_leaves_the_alias(void) {
    enum { CHANNEL = 0x200A };

    fixture f;
    trunked_fixture_open(&f);
    f.st->synctype = DSD_SYNC_P25P1_POS;
    f.st->lastsynctype = DSD_SYNC_P25P1_POS;
    f.st->p25_iden_fdma[2].base_freq = f.st->p25_iden_tdma[1].base_freq;
    f.st->p25_iden_fdma[2].chan_type = 1;
    f.st->p25_iden_fdma[2].chan_spac = 100;
    f.st->p25_iden_fdma[2].trust = 2;
    f.st->p25_iden_fdma[2].populated = 1;
    f.st->p25_chan_tdma_explicit[2] = 1;
    home_grant(&f, CHANNEL, HOME_TG, 0U, 1);
    uint8_t lcw[72] = {0};
    set_bits(lcw, 32, 16, HOME_TG);
    p25_lcw(f.opts, f.st, lcw, 0);
    dsd_call_snapshot call;
    expect_true("phase 1: the call opens", dsd_call_state_get(f.st, 0U, &call) > 0
                                               && call.phase == DSD_CALL_PHASE_ACTIVE
                                               && DSD_SYNC_IS_P25P1(call.protocol) && call.ota_source_id == 0U);
    const uint64_t epoch = call.epoch;
    dsd_event_sync_slot(f.opts, f.st, 0U);
    const dsd_call_source_home home = {.wacn = HOME_WACN, .sysid = HOME_SYS, .unit = HOME_UNIT, .valid = 1U};
    (void)dsd_call_state_note_source_home(f.st, 0U, DSD_SYNC_P25P1_POS, &home, NULL);
    (void)dsd_event_enrich_alias_ex(f.opts, f.st, 0U, DSD_SYNC_P25P1_POS, epoch, "ROAMER1");
    home_grant(&f, CHANNEL, HOME_TG, HOME_RADIO, 1);
    const home_view v = home_view_of(&f, 0);
    expect_true("phase 1: the repeat names the radio on the same call", v.epoch == epoch && v.source == HOME_RADIO);
    expect_true("phase 1: nothing is withdrawn", v.home && v.live_alias && v.row_alias);
    trunked_fixture_close(&f);
}

/* ---- Whose an L3Harris alias is: the alias names no radio, the messages around it do ------------------------ */

enum { OTHER_RADIO = 3002 };

/* MAC_ACTIVE on @p slot with an abbreviated Group Voice Channel User (0x01) naming @p src, and, with @p alias, the
 * L3Harris alias in the same PDU after it. */
static void
local_voice_user(fixture* f, int slot, uint32_t src, const char* alias) {
    uint8_t mac[18] = {0x80,
                       0x01,
                       0x00,
                       (uint8_t)(HOME_TG >> 8),
                       (uint8_t)(HOME_TG & 0xFF),
                       (uint8_t)(src >> 16),
                       (uint8_t)(src >> 8),
                       (uint8_t)src};
    if (alias != NULL) {
        mac[8] = 0xA8U;
        mac[9] = 0xA4U;
        mac[10] = 10U;
        DSD_MEMCPY(&mac[11], alias, 7U);
    }
    send_facch(f, slot, mac, 1);
}

/* A MAC_ACTIVE with the L3Harris alias alone. */
static void
alias_alone(fixture* f, int slot, const char alias[7]) {
    uint8_t mac[18] = {0x80, 0xA8U, 0xA4U, 10U};
    DSD_MEMCPY(&mac[4], alias, 7U);
    send_facch(f, slot, mac, 1);
}

static void
talker_fixture_open(fixture* f, int trunked) {
    if (trunked) {
        trunked_fixture_open(f);
        home_grant(f, HOME_CHANNEL, HOME_TG, HOME_RADIO, 1);
    } else {
        fixture_open(f);
        f->st->synctype = DSD_SYNC_P25P2_POS;
        f->st->lastsynctype = DSD_SYNC_P25P2_POS;
        p25_sm_init_ctx(p25_sm_get_ctx(), f->opts, f->st);
    }
}

/* The slot 0 call's alias on the live line and on its row, and the name @p id has. */
static int
talker_alias_is(const fixture* f, const char* want) {
    return strcmp(f->st->generic_talker_alias[0], want) == 0
           && strcmp(f->st->event_history_s[0].Event_History_Items[0].alias, want) == 0;
}

/* The order a site was recorded sending: the radio's alias, the radio named, then a console's alias on the same slot
 * just before the END. The call, its row and the radio's name keep the radio's alias; the group file gets one row. */
static void
test_harris_next_talkers_alias_on_the_air(void) {
    for (int trunked = 0; trunked <= 1; trunked++) {
        fixture f;
        talker_fixture_open(&f, trunked);
        local_voice_user(&f, 0, HOME_RADIO, NULL);
        alias_alone(&f, 0, "PORT 03");
        expect_true("harris alias shows at once", talker_alias_is(&f, "PORT 03"));
        expect_true("a MAC_ACTIVE with the alias alone names nobody", !policy_has_exact(f.st, HOME_RADIO));
        home_ptt(&f, 0, 0U, 1);
        expect_true("a MAC_PTT with no source names nobody", !policy_has_exact(f.st, HOME_RADIO));
        /* With trunking off the PTT opened a call with no source, which the voice user fills. */
        local_voice_user(&f, 0, HOME_RADIO, NULL);
        alias_alone(&f, 0, "PORT 03");
        local_voice_user(&f, 0, HOME_RADIO, NULL);
        expect_true("the voice user after it makes it the radio's", policy_name_is(f.st, HOME_RADIO, "PORT 03"));
        alias_alone(&f, 0, "CONSOLE");
        expect_true("a console's alias does not show on the radio's call", !history_has_alias(f.st, 0U, "CONSOLE"));
        expect_true("a console's alias does not rename the radio", policy_name_is(f.st, HOME_RADIO, "PORT 03"));
        expect_true("the group file has the radio's row alone",
                    file_count(f.group_path, "PORT 03") == 1 && file_count(f.group_path, "CONSOLE") == 0);
        local_voice_user(&f, 0, OTHER_RADIO, NULL);
        alias_alone(&f, 0, "CONSOLE");
        local_voice_user(&f, 0, OTHER_RADIO, NULL);
        expect_true("the console's own call takes it", policy_name_is(f.st, OTHER_RADIO, "CONSOLE"));
        trunked_fixture_close(&f);
    }
}

/* The other messages that name a talker, or take one away. */
static void
test_harris_alias_and_the_other_messages(void) {
    fixture f;
    /* A roaming radio named by its home alone talks on the call: its alias shows, and the local radio never gets it. */
    talker_fixture_open(&f, 1);
    local_voice_user(&f, 0, HOME_RADIO, NULL);
    alias_alone(&f, 0, "PORT 03");
    local_voice_user(&f, 0, HOME_RADIO, NULL);
    home_voice_user(&f, 0, 0U);
    alias_alone(&f, 0, "ROAMER1");
    expect_true("a roaming radio's alias shows on the call it took", talker_alias_is(&f, "ROAMER1"));
    local_voice_user(&f, 0, HOME_RADIO, NULL);
    expect_true("a roaming radio's alias is not the local radio's", policy_name_is(f.st, HOME_RADIO, "PORT 03"));
    trunked_fixture_close(&f);

    /* A MAC_SIGNAL naming another radio withdraws the talker, and the alias nothing had confirmed with it. */
    talker_fixture_open(&f, 1);
    local_voice_user(&f, 0, HOME_RADIO, NULL);
    alias_alone(&f, 0, "CONSOLE");
    uint8_t user[56] = {0};
    set_bits(user, 0, 8, 0x01U);
    set_bits(user, 16, 16, HOME_TG);
    set_bits(user, 32, 24, OTHER_RADIO);
    p2_send_bits(f.opts, f.st, 1, user, 7U, 1);
    local_voice_user(&f, 0, HOME_RADIO, NULL);
    expect_true("a withdrawn talker's alias is not learned when the radio is named again",
                !policy_has_exact(f.st, HOME_RADIO));
    trunked_fixture_close(&f);

    /* An individual PTT of another radio or a dispatcher, which with no destination starts no call, still says who
       talks. */
    static const uint32_t others[2] = {OTHER_RADIO, 0xFFFFFEU};
    for (int k = 0; k <= 1; k++) {
        talker_fixture_open(&f, 1);
        local_voice_user(&f, 0, HOME_RADIO, NULL);
        alias_alone(&f, 0, "CONSOLE");
        const uint8_t individual[18] = {[0] = 0x20,
                                        [13] = (uint8_t)(others[k] >> 16),
                                        [14] = (uint8_t)((others[k] >> 8) & 0xFFU),
                                        [15] = (uint8_t)(others[k] & 0xFFU)};
        send_facch(&f, 0, individual, 1);
        alias_alone(&f, 0, "CONSOLE");
        set_bits(user, 32, 24, HOME_RADIO);
        p2_send_bits(f.opts, f.st, 1, user, 7U, 1);
        expect_true("an alias around another talker's PTT is not learned", !policy_has_exact(f.st, HOME_RADIO));
        trunked_fixture_close(&f);
    }

    /* A voice user with no source names nobody, and takes nothing away; nor does an alias cut off by its MAC. */
    for (int trunked = 0; trunked <= 1; trunked++) {
        talker_fixture_open(&f, trunked);
        local_voice_user(&f, 0, HOME_RADIO, NULL);
        alias_alone(&f, 0, "PORT 03");
        uint8_t oversized[18] = {0x80, 0xA8U, 0xA4U, 19U, 'C', 'U', 'T', ' ', 'O',
                                 'F',  'F',   ' ',   'A', 'L', 'I', 'A', 'S', '!'};
        send_facch(&f, 0, oversized, 1);
        expect_true("an alias longer than its MAC is not applied", talker_alias_is(&f, "PORT 03"));
        local_voice_user(&f, 0, 0U, NULL);
        expect_true("a voice user with no source names nobody", !policy_has_exact(f.st, HOME_RADIO));
        local_voice_user(&f, 0, HOME_RADIO, NULL);
        expect_true("the alias waits past it", policy_name_is(f.st, HOME_RADIO, "PORT 03"));
        trunked_fixture_close(&f);
    }

    /* A MAC that failed its CRC names nobody. */
    talker_fixture_open(&f, 1);
    local_voice_user(&f, 0, HOME_RADIO, NULL);
    alias_alone(&f, 0, "PORT 03");
    set_bits(user, 32, 24, HOME_RADIO);
    p2_send_bits(f.opts, f.st, 1, user, 7U, 0);
    expect_true("a failed MAC names nobody", !policy_has_exact(f.st, HOME_RADIO));
    p2_send_bits(f.opts, f.st, 1, user, 7U, 1);
    expect_true("a checked MAC_SIGNAL of the call names its talker", policy_name_is(f.st, HOME_RADIO, "PORT 03"));
    trunked_fixture_close(&f);
}

/* An L3Harris Phase 1 alias block (LCO 0x32 + @p block), in an LDU1's or a TDULC's link control. */
static void
p1_send_harris_block(fixture* f, unsigned block, const char text[7], int tdulc, uint64_t ended_epoch) {
    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof lcw);
    set_bits(lcw, 0, 8, 0x32U + block);
    set_bits(lcw, 8, 8, 0xA4U);
    for (size_t i = 0; i < 7U; i++) {
        set_bits(lcw, 16U + (i * 8U), 8, (uint8_t)text[i]);
    }
    if (tdulc) {
        p25_lcw_from_tdulc(f->opts, f->st, lcw, 0, NULL, ended_epoch);
    } else {
        p25_lcw(f->opts, f->st, lcw, 0);
    }
}

/* A Phase 1 Group Voice Channel User (LCO 0) naming @p src, its RS decode hard or @p soft. */
static void
p1_voice_user(fixture* f, uint32_t src, int soft) {
    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof lcw);
    set_bits(lcw, 32, 16, HOME_TG);
    set_bits(lcw, 48, 24, src);
    f->st->p25_p1_lcw_soft = (uint8_t)soft;
    p25_lcw(f->opts, f->st, lcw, 0);
    f->st->p25_p1_lcw_soft = 0U;
}

/* Phase 1: blocks and voice users take turns in the LDU1s. */
static void
test_harris_phase1_alias_on_the_air(void) {
    static const char* const own[4] = {"UNIT-07", "       ", "UNIT-07", "       "};
    fixture f;
    fixture_open(&f);
    f.st->synctype = DSD_SYNC_P25P1_POS;
    f.st->lastsynctype = DSD_SYNC_P25P1_POS;
    p25_sm_init_ctx(p25_sm_get_ctx(), f.opts, f.st);
    p1_voice_user(&f, HOME_RADIO, 0);
    for (unsigned i = 0; i < 4U; i++) {
        p1_send_harris_block(&f, i, own[i], 0, 0U);
        if (i == 1U) {
            p1_voice_user(&f, HOME_RADIO, 1);
        }
    }
    expect_true("phase 1 alias shows", history_has_alias(f.st, 0U, "UNIT-07"));
    expect_true("a soft-decoded voice user names nobody", !policy_has_exact(f.st, HOME_RADIO));
    for (unsigned i = 0; i < 4U; i++) {
        p1_send_harris_block(&f, i, own[i], 0, 0U);
        p1_voice_user(&f, HOME_RADIO, 0);
    }
    expect_true("the voice users in the next one make it the radio's", policy_name_is(f.st, HOME_RADIO, "UNIT-07"));
    p1_send_harris_block(&f, 0U, "CONSOLE", 0, 0U);
    p1_send_harris_block(&f, 1U, "1      ", 0, 0U);
    expect_true("another talker's blocks do not show", !history_has_alias(f.st, 0U, "CONSOLE"));

    /* A terminator's block 0 never heads the next transmission's alias. */
    dsd_call_snapshot call;
    (void)dsd_call_state_get(f.st, 0U, &call);
    end_call_and_commit(&f, 0U);
    p1_send_harris_block(&f, 0U, "TERMINA", 1, call.epoch);
    p1_voice_user(&f, HOME_RADIO, 0);
    p1_send_harris_block(&f, 1U, "TOR    ", 0, 0U);
    expect_true("a terminator's block heads no alias", !history_has_alias(f.st, 0U, "TERMINATOR"));
    fixture_close(&f);

    /* After the call: its own terminator completes its alias; an LDU1's block, or a terminator's of no call, does not. */
    for (int k = 0; k < 3; k++) {
        fixture_open(&f);
        f.st->synctype = DSD_SYNC_P25P1_POS;
        f.st->lastsynctype = DSD_SYNC_P25P1_POS;
        p25_sm_init_ctx(p25_sm_get_ctx(), f.opts, f.st);
        p1_voice_user(&f, HOME_RADIO, 0);
        for (unsigned i = 0; i < 3U; i++) {
            p1_send_harris_block(&f, i, own[i], 0, 0U);
            p1_voice_user(&f, HOME_RADIO, 0);
        }
        (void)dsd_call_state_get(f.st, 0U, &call);
        end_call_and_commit(&f, 0U);
        p1_send_harris_block(&f, 3U, k == 0 ? "END    " : "CONSOLE", k != 1, k == 0 ? call.epoch : 0U);
        expect_true("a block after the call joins it only from its own terminator",
                    k == 0 ? policy_name_is(f.st, HOME_RADIO, "UNIT-07END") : !policy_has_exact(f.st, HOME_RADIO));
        expect_true("another transmission's block stays off the row", !history_has_alias(f.st, 0U, "CONSOLE"));
        fixture_close(&f);
    }
}

int
main(void) {
    test_phase2_sacch_alias_uses_voice_slot();
    test_phase1_call_termination_between_blocks_keeps_record();
    test_phase1_repeated_and_changed_headers();
    test_phase1_identical_header_in_new_call_restarts();
    test_phase2_harris_failed_crc_publishes_nothing();
    test_record_length_with_zero_words();
    test_stored_name_is_utf8();
    test_learned_alias_row();
    test_incomplete_list_appends_no_alias();
    test_late_alias_names_the_committed_call();
    test_ended_hold_names_the_group();
    test_late_alias_keeps_imported_names();
    test_late_alias_renames_a_learned_name();
    test_held_call_keeps_its_names();
    test_address_ends_an_earlier_radios_home();
    test_home_kept_without_another_radio();
    test_address_named_again_or_before_the_start();
    test_home_on_the_voice_channels_other_paths();
    test_grant_repeat_after_a_sync_loss();
    test_phase1_grant_repeat_leaves_the_alias();
    test_harris_next_talkers_alias_on_the_air();
    test_harris_alias_and_the_other_messages();
    test_harris_phase1_alias_on_the_air();
    if (g_fail) {
        return 1;
    }
    DSD_FPRINTF(stderr, "P25_MOTOROLA_ALIAS: PASS\n");
    return 0;
}
