// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Focused P25p2 MAC VPDU tests to exercise additional opcode paths
 * and unknown-length fallback handling.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/protocol/p25/p25_xcch.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_cc_candidates.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <unistd.h>
#endif
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_env.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

#define setenv dsd_test_setenv

typedef struct dsdneoRuntimeConfig dsdneoRuntimeConfig;

static int g_nmea_harris_calls;
static uint32_t g_nmea_harris_src;
static int g_nmea_harris_slot;
static int g_nmea_harris_source_verified;
static int g_nmea_harris_pos_verified;
static uint8_t g_nmea_harris_last_octet;

// Runtime config
void dsd_neo_config_init(void);
const dsdneoRuntimeConfig* dsd_neo_get_config(void);

// Test shims
void p25_test_process_mac_vpdu_ex(int type, const unsigned char* mac_bytes, int mac_len, int is_lcch, int currentslot);

// Stubs referenced by MAC VPDU path
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_header_phase2(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_blocks_phase2(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
l3h_embedded_alias_decode(dsd_opts* opts, dsd_state* state, uint8_t slot, int16_t len, uint8_t* input) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)len;
    (void)input;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_harris(const dsd_opts* opts, dsd_state* state, const uint8_t* body, const dsd_gps_report_ctx* ctx) {
    (void)opts;
    (void)state;
    g_nmea_harris_calls++;
    g_nmea_harris_src = ctx ? ctx->source_id : 0U;
    g_nmea_harris_slot = ctx ? ctx->slot : -1;
    g_nmea_harris_source_verified = ctx ? ctx->source_verified : -1;
    g_nmea_harris_pos_verified = ctx ? ctx->pos_verified : -1;
    g_nmea_harris_last_octet = body ? body[DSD_HARRIS_GPS_BODY_OCTETS - 1] : 0U;
    return 0;
}

static int
expect_eq_long(const char* tag, long got, long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %ld want %ld\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "%s: failed\n", tag);
        return 1;
    }
    return 0;
}

static int
expect_contains(const char* tag, const char* haystack, const char* needle) {
    if (!haystack || !needle || strstr(haystack, needle) == NULL) {
        DSD_FPRINTF(stderr, "%s: missing '%s' in '%s'\n", tag, needle ? needle : "(null)",
                    haystack ? haystack : "(null)");
        return 1;
    }
    return 0;
}

static const dsd_recent_activity_entry*
recent_activity(const dsd_state* state, uint8_t index) {
    static dsd_recent_activity_snapshot recent;
    DSD_MEMSET(&recent, 0, sizeof recent);
    if (index >= DSD_RECENT_ACTIVITY_COUNT || dsd_recent_activity_copy_snapshot(state, &recent) <= 0) {
        return NULL;
    }
    return &recent.entries[index];
}

static const char*
recent_notice(const dsd_state* state, uint8_t index) {
    const dsd_recent_activity_entry* entry = recent_activity(state, index);
    return entry ? entry->notice : "";
}

static int
seed_identity_calls(dsd_state* state) {
    const dsd_call_observation left = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 0x1111U,
        .policy_target_id = 0x1111U,
        .ota_source_id = 0x010203U,
    };
    const dsd_call_observation right = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 1U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 0x2222U,
        .policy_target_id = 0x2222U,
        .ota_source_id = 0x040506U,
    };
    return dsd_call_state_observe(state, &left, DSD_CALL_BOUNDARY_BEGIN) > 0
           && dsd_call_state_observe(state, &right, DSD_CALL_BOUNDARY_BEGIN) > 0;
}

static int
expect_identity_calls(const char* tag, const dsd_state* state) {
    dsd_call_snapshot left = {0};
    dsd_call_snapshot right = {0};
    int rc = 0;
    char label[128];
    DSD_SNPRINTF(label, sizeof label, "%s canonical slots", tag);
    rc |= expect_true(label, dsd_call_state_get(state, 0U, &left) > 0 && dsd_call_state_get(state, 1U, &right) > 0);
    DSD_SNPRINTF(label, sizeof label, "%s slot0 target", tag);
    rc |= expect_eq_long(label, (long)left.ota_target_id, 0x1111);
    DSD_SNPRINTF(label, sizeof label, "%s slot1 target", tag);
    rc |= expect_eq_long(label, (long)right.ota_target_id, 0x2222);
    DSD_SNPRINTF(label, sizeof label, "%s slot0 source", tag);
    rc |= expect_eq_long(label, (long)left.ota_source_id, 0x010203);
    DSD_SNPRINTF(label, sizeof label, "%s slot1 source", tag);
    rc |= expect_eq_long(label, (long)right.ota_source_id, 0x040506);
    return rc;
}

static int
expect_file_contains(const char* tag, const char* path, const char* needle) {
    FILE* f = path ? fopen(path, "rb") : NULL;
    if (!f) {
        DSD_FPRINTF(stderr, "%s: failed to open capture %s\n", tag, path ? path : "(null)");
        return 1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return 1;
    }
    long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return 1;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return 1;
    }
    char* buf = (char*)calloc((size_t)sz + 1U, 1);
    if (!buf) {
        fclose(f);
        return 1;
    }
    // The buffer is calloc'd one byte longer than the file and therefore
    // already terminated; what the read owes is the count, since
    // _FORTIFY_SOURCE declares fread __wur and a short read here means the
    // capture never landed.
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        free(buf);
        return 1;
    }
    fclose(f);

    int rc = expect_contains(tag, buf, needle);
    free(buf);
    return rc;
}

static void
put_u16_ull(unsigned long long int* mac, int pos, unsigned value) {
    mac[pos + 0] = (unsigned long long int)((value >> 8) & 0xFFU);
    mac[pos + 1] = (unsigned long long int)(value & 0xFFU);
}

static void
put_u24_ull(unsigned long long int* mac, int pos, unsigned value) {
    mac[pos + 0] = (unsigned long long int)((value >> 16) & 0xFFU);
    mac[pos + 1] = (unsigned long long int)((value >> 8) & 0xFFU);
    mac[pos + 2] = (unsigned long long int)(value & 0xFFU);
}

static int
test_lcch_voice_user_does_not_reopen_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    MAC[1] = 0x01; // Group Voice Channel User, abbreviated
    MAC[2] = 0x44; // Encrypted, priority 4
    put_u16_ull(MAC, 3, 20601U);
    put_u24_ull(MAC, 5, 618620U);

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 0;
    state.currentslot = 0;
    state.p2_is_lcch = 1;
    state.synctype = DSD_SYNC_P25P2_POS;
    state.dmr_so = 0x12U;
    const dsd_call_observation ended = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 20601U,
        .policy_target_id = 20601U,
        .ota_source_id = 618620U,
    };
    rc |= expect_true("lcch voice fixture begin", dsd_call_state_observe(&state, &ended, DSD_CALL_BOUNDARY_BEGIN) > 0);
    rc |= expect_true("lcch voice fixture end", dsd_call_state_end(&state, 0U, 0.0) > 0);

    dsd_call_snapshot before = {0};
    rc |= expect_true("lcch voice fixture snapshot", dsd_call_state_get(&state, 0U, &before) > 0);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);

    dsd_call_snapshot after = {0};
    rc |= expect_true("lcch voice canonical preserved", dsd_call_state_get(&state, 0U, &after) > 0);
    rc |= expect_eq_long("lcch voice phase preserved", after.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_eq_long("lcch voice revision preserved", (long)after.revision, (long)before.revision);
    rc |= expect_eq_long("lcch voice epoch preserved", (long)after.epoch, (long)before.epoch);
    rc |= expect_eq_long("lcch voice service preserved", state.dmr_so, 0x12);
    rc |= expect_eq_long("lcch voice crypto preserved", state.p25_crypto_state[0], DSD_P25_CRYPTO_UNKNOWN);
    rc |= expect_eq_long("lcch voice timestamp preserved", state.p25_p2_last_mac_active[0], 0);
    rc |= expect_eq_long("lcch marker reset", state.p2_is_lcch, 0);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    state.currentslot = 0;
    state.synctype = DSD_SYNC_P25P2_POS;
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);

    dsd_call_snapshot conventional = {0};
    rc |= expect_true("conventional voice canonical call", dsd_call_state_get(&state, 0U, &conventional) > 0);
    rc |= expect_eq_long("conventional voice phase", conventional.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_eq_long("conventional voice target", (long)conventional.ota_target_id, 20601);
    rc |= expect_eq_long("conventional voice source", (long)conventional.ota_source_id, 618620);
    rc |= expect_eq_long("conventional voice service", state.dmr_so, 0x44);
    rc |= expect_true("conventional voice timestamp", state.p25_p2_last_mac_active[0] != 0);
    dsd_state_ext_free_all(&state);

    return rc;
}

/* GVCU is legal inside ACTIVE, IDLE, and HANGTIME PDUs. Only ACTIVE is live
 * transmission evidence; IDLE/HANGTIME copies must not reopen an ended call. */
static int
test_hangtime_sourced_voice_user_does_not_reopen_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    MAC[1] = 0x01; // Group Voice Channel User, abbreviated
    MAC[2] = 0x00; // Clear service options
    put_u16_ull(MAC, 3, 20601U);
    put_u24_ull(MAC, 5, 618620U);

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    state.currentslot = 0;
    state.synctype = DSD_SYNC_P25P2_POS;
    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);

    const dsd_call_observation ended = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 20601U,
        .policy_target_id = 20601U,
        .ota_source_id = 618620U,
    };
    rc |=
        expect_true("hangtime gvcu fixture begin", dsd_call_state_observe(&state, &ended, DSD_CALL_BOUNDARY_BEGIN) > 0);
    rc |= expect_true("hangtime gvcu fixture end", dsd_call_state_end(&state, 0U, 0.0) > 0);

    dsd_call_snapshot before = {0};
    rc |= expect_true("hangtime gvcu snapshot", dsd_call_state_get(&state, 0U, &before) > 0);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_HANGTIME, MAC);

    dsd_call_snapshot after = {0};
    rc |= expect_true("hangtime gvcu canonical preserved", dsd_call_state_get(&state, 0U, &after) > 0);
    rc |= expect_eq_long("hangtime gvcu phase preserved", after.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_eq_long("hangtime gvcu epoch preserved", (long)after.epoch, (long)before.epoch);
    rc |= expect_eq_long("hangtime gvcu revision preserved", (long)after.revision, (long)before.revision);
    rc |= expect_eq_long("hangtime gvcu crypto unchanged", state.p25_crypto_state[0], DSD_P25_CRYPTO_UNKNOWN);
    rc |= expect_eq_long("hangtime gvcu service unchanged", state.dmr_so, 0);

    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_IDLE, MAC);
    rc |= expect_true("idle gvcu canonical preserved", dsd_call_state_get(&state, 0U, &after) > 0);
    rc |= expect_eq_long("idle gvcu remains ended", after.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_eq_long("idle gvcu epoch preserved", (long)after.epoch, (long)before.epoch);

    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_true("active gvcu call exists", dsd_call_state_get(&state, 0U, &after) > 0);
    rc |= expect_eq_long("active gvcu call active", after.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_eq_long("active gvcu source", (long)after.ota_source_id, 618620);
    rc |= expect_true("active gvcu new epoch", after.epoch != before.epoch);
    dsd_state_ext_free_all(&state);

    return rc;
}

/* ---- A MAC_SIGNAL voice user acts only on the call its slot has open ---- */

/* A Group Voice Channel User (abbreviated) for @p tg and @p src with service options @p svc in MAC[1..]. */
static void
gvcu_mac(unsigned long long int* mac, unsigned tg, unsigned src, unsigned svc) {
    DSD_MEMSET(mac, 0, sizeof(unsigned long long int) * 24U);
    mac[1] = 0x01;
    mac[2] = svc;
    put_u16_ull(mac, 3, tg);
    put_u24_ull(mac, 5, src);
}

/* A Unit to Unit Voice Channel User (abbreviated) for @p target from @p src in MAC[1..]. */
static void
u2u_mac(unsigned long long int* mac, unsigned target, unsigned src, unsigned svc) {
    DSD_MEMSET(mac, 0, sizeof(unsigned long long int) * 24U);
    mac[1] = 0x02;
    mac[2] = svc;
    put_u24_ull(mac, 3, target);
    put_u24_ull(mac, 6, src);
}

/* A Telephone Interconnect Voice Channel User for @p target with service options @p svc in MAC[1..]: no source field. */
static void
tele_mac(unsigned long long int* mac, unsigned target, unsigned svc) {
    DSD_MEMSET(mac, 0, sizeof(unsigned long long int) * 24U);
    mac[1] = 0x03;
    mac[2] = svc;
    put_u16_ull(mac, 3, 100U);
    put_u24_ull(mac, 5, target);
}

/* A SACCH MAC PDU of @p pdu_type for voice slot 0 through the VPDU: a SACCH burst carries the other slot's signalling. */
static void
sacch_slot0(dsd_opts* opts, dsd_state* state, p25_mac_pdu_type pdu_type, unsigned long long int* mac) {
    state->currentslot = 1;
    process_MAC_VPDU(opts, state, 1 /* SACCH */, pdu_type, mac);
    state->currentslot = 0;
}

static void
signal_fixture(dsd_opts* opts, dsd_state* state) {
    dsd_state_ext_free_all(state);
    DSD_MEMSET(opts, 0, sizeof *opts);
    DSD_MEMSET(state, 0, sizeof *state);
    state->currentslot = 0;
    state->synctype = DSD_SYNC_P25P2_POS;
    p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);
}

/* Slot 0's open call: a checked MAC_ACTIVE voice user for TG 20601 by 618620 (clear), its talker's verdict published. */
static uint64_t
open_group_call(dsd_opts* opts, dsd_state* state) {
    unsigned long long int mac[24];
    gvcu_mac(mac, 20601U, 618620U, 0x00);
    process_MAC_VPDU(opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, mac);
    dsd_call_snapshot call = {0};
    return dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE ? call.epoch : 0U;
}

/* Whether slot 0 still holds the call of @p epoch, open. */
static int
slot0_keeps_open_call(const dsd_state* state, uint64_t epoch) {
    dsd_call_snapshot call = {0};
    return dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE && call.epoch == epoch;
}

/* Whether slot 0's call names a checked talker that a Phase 2 report may borrow. */
static int
slot0_talker_checked(const dsd_state* state) {
    p25_sm_published_identity identity;
    return p25_sm_checked_call_identity(state, 0, DSD_SYNC_P25P2_POS, &identity);
}

/* A MAC_SIGNAL is no voice channel PDU (BBAD-A 2.3): a voice user in it may describe the call its slot has open, by the
 * call store's own identity rule, never open one or add to what is known of it. The same blocks in a MAC_ACTIVE act as
 * they always have. */
static int
test_signal_voice_user_acts_on_the_open_call_only(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    unsigned long long int mac[24];
    int rc = 0;

    // No open call: nothing opens, and in a MAC_ACTIVE the same block opens the call.
    signal_fixture(opts, state);
    gvcu_mac(mac, 20601U, 618620U, 0x00);
    sacch_slot0(opts, state, P25_MAC_PDU_SIGNAL, mac);
    dsd_call_snapshot call = {0};
    rc |= expect_true("signal, no open call: opens nothing",
                      dsd_call_state_get(state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE);
    sacch_slot0(opts, state, P25_MAC_PDU_ACTIVE, mac);
    rc |= expect_true("active, no open call: opens the call",
                      dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);

    // Another talkgroup while a call is open: no epoch for it, and the open clear call keeps its classification and gate.
    signal_fixture(opts, state);
    uint64_t epoch = open_group_call(opts, state);
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state->p25_p2_audio_allowed[0] = 1;
    gvcu_mac(mac, 30000U, 12345U, 0x40);
    sacch_slot0(opts, state, P25_MAC_PDU_SIGNAL, mac);
    rc |= expect_true("signal, another talkgroup: the open call stays",
                      epoch != 0U && slot0_keeps_open_call(state, epoch));
    rc |= expect_eq_long("signal, another talkgroup: the clear call stays clear", state->p25_crypto_state[0],
                         DSD_P25_CRYPTO_CLEAR);
    rc |= expect_eq_long("signal, another talkgroup: the gate stays open", state->p25_p2_audio_allowed[0], 1);

    // The open group call's number in a unit-to-unit voice user (another kind): ignored.
    signal_fixture(opts, state);
    epoch = open_group_call(opts, state);
    u2u_mac(mac, 20601U, 12345U, 0x00);
    sacch_slot0(opts, state, P25_MAC_PDU_SIGNAL, mac);
    rc |= expect_true("signal, same number, another kind: the open call stays", slot0_keeps_open_call(state, epoch));

    // Another talker on the open call: the store would take it as another call, so the talker is only withdrawn.
    signal_fixture(opts, state);
    epoch = open_group_call(opts, state);
    rc |= expect_true("signal fixture: the open call's talker is checked", slot0_talker_checked(state));
    gvcu_mac(mac, 20601U, 12345U, 0x00);
    sacch_slot0(opts, state, P25_MAC_PDU_SIGNAL, mac);
    rc |= expect_true("signal, another talker: no new call", slot0_keeps_open_call(state, epoch));
    rc |= expect_true("signal, another talker: the talker is withdrawn", !slot0_talker_checked(state));

    // The open call's own talker: the call continues, its talker still checked, and the voice user describes it (its
    // emergency service option reaches the call) as a live one would (control).
    signal_fixture(opts, state);
    epoch = open_group_call(opts, state);
    gvcu_mac(mac, 20601U, 618620U, 0x80);
    sacch_slot0(opts, state, P25_MAC_PDU_SIGNAL, mac);
    rc |= expect_true("signal, the call's talker: it continues", slot0_keeps_open_call(state, epoch));
    rc |= expect_true("signal, the call's talker: still checked", slot0_talker_checked(state));
    rc |= expect_true("signal, the call's talker: describes the call",
                      dsd_call_state_get(state, 0U, &call) > 0 && call.emergency == 1U);

    // The special address withdraws the talker, and describes the call as the call's own talker does (control).
    signal_fixture(opts, state);
    epoch = open_group_call(opts, state);
    gvcu_mac(mac, 20601U, 0xFFFFFFU, 0x80);
    sacch_slot0(opts, state, P25_MAC_PDU_SIGNAL, mac);
    rc |= expect_true("signal, special address: the call continues", slot0_keeps_open_call(state, epoch));
    rc |= expect_true("signal, special address: the talker is withdrawn", !slot0_talker_checked(state));
    rc |= expect_true("signal, special address: describes the call",
                      dsd_call_state_get(state, 0U, &call) > 0 && call.emergency == 1U);

    // The reception changed since the call opened (a checked broadcast proved another NAC): the store would take even
    // the call's own talker for another call, so the voice user only withdraws the talker.
    signal_fixture(opts, state);
    (void)dsd_state_note_p2_proven_nac(state, 0x123ULL);
    epoch = open_group_call(opts, state);
    rc |= expect_true("reception fixture: the talker is checked", slot0_talker_checked(state));
    (void)dsd_state_note_p2_proven_nac(state, 0x456ULL);
    gvcu_mac(mac, 20601U, 618620U, 0x00);
    sacch_slot0(opts, state, P25_MAC_PDU_SIGNAL, mac);
    rc |= expect_true("signal after a reception change: no new call", slot0_keeps_open_call(state, epoch));
    rc |= expect_true("signal after a reception change: the talker is withdrawn", !slot0_talker_checked(state));

    // A radio's open unit-to-unit call: another radio's unit-to-unit voice user, and a telephone interconnect voice user
    // to its target (no source by design), are other calls by the store's rule: no new call, the talker withdrawn.
    for (int tele = 0; tele < 2; tele++) {
        signal_fixture(opts, state);
        u2u_mac(mac, 500U, 4242U, 0x00);
        process_MAC_VPDU(opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, mac);
        rc |= expect_true("private fixture open",
                          dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
        epoch = call.epoch;
        rc |= expect_true("private fixture: the talker is checked", slot0_talker_checked(state));
        if (tele) {
            tele_mac(mac, 500U, 0x00);
        } else {
            u2u_mac(mac, 500U, 4343U, 0x00);
        }
        sacch_slot0(opts, state, P25_MAC_PDU_SIGNAL, mac);
        rc |= expect_true(tele ? "signal, a telephone voice user on a radio's call: no new call"
                               : "signal, another radio's unit-to-unit voice user: no new call",
                          slot0_keeps_open_call(state, epoch));
        rc |= expect_true(tele ? "signal, a telephone voice user on a radio's call: the talker is withdrawn"
                               : "signal, another radio's unit-to-unit voice user: the talker is withdrawn",
                          !slot0_talker_checked(state));
    }

    // A telephone call (no source by design) and a radio's unit-to-unit voice user to its address: no new call.
    signal_fixture(opts, state);
    const dsd_call_observation telephone = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_PRIVATE_VOICE,
        .ota_target_id = 500U,
        .policy_target_id = 500U,
        .source_absent = 1U,
    };
    rc |= expect_true("telephone fixture", dsd_call_state_observe(state, &telephone, DSD_CALL_BOUNDARY_BEGIN) > 0);
    rc |= expect_true("telephone fixture open", dsd_call_state_get(state, 0U, &call) > 0);
    epoch = call.epoch;
    u2u_mac(mac, 500U, 4242U, 0x00);
    sacch_slot0(opts, state, P25_MAC_PDU_SIGNAL, mac);
    rc |= expect_true("signal, a radio on a telephone call: no new call", slot0_keeps_open_call(state, epoch));

    // A Phase 1 call open in conventional decoding, and a Phase 2 MAC_SIGNAL naming it: no Phase 2 call.
    signal_fixture(opts, state);
    const dsd_call_observation phase1 = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 20601U,
        .policy_target_id = 20601U,
        .ota_source_id = 618620U,
    };
    rc |= expect_true("phase 1 fixture", dsd_call_state_observe(state, &phase1, DSD_CALL_BOUNDARY_BEGIN) > 0);
    rc |= expect_true("phase 1 fixture open", dsd_call_state_get(state, 0U, &call) > 0);
    epoch = call.epoch;
    // The Phase 1 call's talker, checked (as its link control would name it).
    p25_sm_note_call_identity(state, 0, 618620U, 20601U, 1, P25_SM_IDENTITY_CHECKED_ALL, 0U);
    p25_sm_published_identity identity;
    rc |= expect_true("phase 1 fixture talker checked",
                      p25_sm_checked_call_identity(state, 0, DSD_SYNC_P25P1_POS, &identity) == 1);
    gvcu_mac(mac, 20601U, 12345U, 0x00);
    sacch_slot0(opts, state, P25_MAC_PDU_SIGNAL, mac);
    rc |= expect_true("signal, a Phase 1 call open: no Phase 2 call", slot0_keeps_open_call(state, epoch)
                                                                          && dsd_call_state_get(state, 0U, &call) > 0
                                                                          && call.protocol == DSD_SYNC_P25P1_POS);
    rc |= expect_true("signal, a Phase 1 call open: its talker stays checked",
                      p25_sm_checked_call_identity(state, 0, DSD_SYNC_P25P1_POS, &identity) == 1);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A retained ended snapshot from another protocol family cannot be a Phase 2
 * hangtime repeat, even when its kind and numeric IDs happen to match. */
static int
test_voice_user_protocol_change_opens_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    MAC[1] = 0x01; // Group Voice Channel User, abbreviated
    MAC[2] = 0x00; // Clear service options
    put_u16_ull(MAC, 3, 20601U);
    put_u24_ull(MAC, 5, 618620U);

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.trunk_hangtime = 2.0f;
    state.currentslot = 0;
    state.synctype = DSD_SYNC_P25P2_POS;
    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);

    const dsd_call_observation p1_call = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 20601U,
        .policy_target_id = 20601U,
        .ota_source_id = 618620U,
    };
    rc |= expect_true("protocol change fixture begin",
                      dsd_call_state_observe(&state, &p1_call, DSD_CALL_BOUNDARY_BEGIN) > 0);
    rc |= expect_true("protocol change fixture end", dsd_call_state_end(&state, 0U, 0.0) > 0);

    dsd_call_snapshot before = {0};
    rc |= expect_true("protocol change fixture snapshot", dsd_call_state_get(&state, 0U, &before) > 0);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);

    dsd_call_snapshot after = {0};
    rc |= expect_true("protocol change p2 call exists", dsd_call_state_get(&state, 0U, &after) > 0);
    rc |= expect_eq_long("protocol change p2 call active", after.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_true("protocol change p2 protocol", DSD_SYNC_IS_P25P2(after.protocol));
    rc |= expect_eq_long("protocol change target", (long)after.ota_target_id, 20601);
    rc |= expect_eq_long("protocol change source", (long)after.ota_source_id, 618620);
    rc |= expect_true("protocol change new epoch", after.epoch != before.epoch);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* A valid ACTIVE GVCU is live even without a source. Fixed-network controller
 * values are normalized to an unavailable source rather than a subscriber. */
static int
test_source_less_conventional_voice_user_requires_matching_end(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    MAC[1] = 0x01; // Group Voice Channel User, abbreviated
    MAC[2] = 0x00; // Clear service options
    put_u16_ull(MAC, 3, 20601U);

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    state.currentslot = 0;
    state.synctype = DSD_SYNC_P25P2_POS;
    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);

    dsd_call_snapshot call = {0};
    rc |= expect_true("source-less conventional call exists", dsd_call_state_get(&state, 0U, &call) > 0);
    rc |= expect_eq_long("source-less conventional call active", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_eq_long("source-less conventional target", (long)call.ota_target_id, 20601);
    rc |= expect_eq_long("source-less conventional source unavailable", (long)call.ota_source_id, 0);
    rc |= expect_true("source-less conventional timestamp", state.p25_p2_last_mac_active[0] != 0);

    rc |= expect_true("source-less conventional end", dsd_call_state_end(&state, 0U, 0.0) > 0);
    const uint64_t ended_epoch = call.epoch;
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_true("source-less same-target call exists", dsd_call_state_get(&state, 0U, &call) > 0);
    rc |= expect_eq_long("source-less same-target active", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_true("source-less same-target new epoch", call.epoch != ended_epoch);

    rc |= expect_true("source-less second end", dsd_call_state_end(&state, 0U, 0.0) > 0);
    put_u24_ull(MAC, 5, 0xFFFFFDU);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_true("controller-one call exists", dsd_call_state_get(&state, 0U, &call) > 0);
    rc |= expect_eq_long("controller-one source unavailable", (long)call.ota_source_id, 0);

    rc |= expect_true("controller-one end", dsd_call_state_end(&state, 0U, 0.0) > 0);
    put_u24_ull(MAC, 5, 0xFFFFFFU);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_true("controller-two call exists", dsd_call_state_get(&state, 0U, &call) > 0);
    rc |= expect_eq_long("controller-two source unavailable", (long)call.ota_source_id, 0);
    dsd_state_ext_free_all(&state);

    return rc;
}

static void
put_fqid_tail_ull(unsigned long long int* mac, int pos, unsigned wacn, unsigned sysid, unsigned source) {
    mac[pos + 0] = (unsigned long long int)((wacn >> 12) & 0xFFU);
    mac[pos + 1] = (unsigned long long int)((wacn >> 4) & 0xFFU);
    mac[pos + 2] = (unsigned long long int)(((wacn & 0x0FU) << 4) | ((sysid >> 8) & 0x0FU));
    mac[pos + 3] = (unsigned long long int)(sysid & 0xFFU);
    put_u24_ull(mac, pos + 4, source);
}

static void
seed_metadata_only_state(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof *opts);
    DSD_MEMSET(state, 0, sizeof *state);
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_private_calls = 1;
    state->p25_cc_freq = 851000000L;
    (void)seed_identity_calls(state);
    state->p25_aff_count = 1;
    state->p25_aff_rid[0] = 0x112233;
    state->p25_ga_count = 1;
    state->p25_ga_rid[0] = 0x112233;
    state->p25_ga_tg[0] = 0x3344;
    state->p25_patch_count = 1;
    state->p25_patch_sgid[0] = 0x4567;
    state->p25_patch_active[0] = 1;
    const dsd_call_observation recent = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 0U, 0U, 0U);
    (void)dsd_recent_activity_publish(state, 0U, &recent, "KEEP", 0U);
}

static int
expect_metadata_only_state(const char* tag, const dsd_opts* opts, const dsd_state* state) {
    int rc = 0;
    char label[128];

    DSD_SNPRINTF(label, sizeof label, "%s trunk tuned", tag);
    rc |= expect_eq_long(label, opts->trunk_is_tuned, 0);
    DSD_SNPRINTF(label, sizeof label, "%s vc0", tag);
    rc |= expect_eq_long(label, state->p25_vc_freq[0], 0);
    DSD_SNPRINTF(label, sizeof label, "%s vc1", tag);
    rc |= expect_eq_long(label, state->p25_vc_freq[1], 0);
    DSD_SNPRINTF(label, sizeof label, "%s active channel", tag);
    rc |= expect_contains(label, recent_notice(state, 0U), "KEEP");
    rc |= expect_identity_calls(tag, state);
    DSD_SNPRINTF(label, sizeof label, "%s aff count", tag);
    rc |= expect_eq_long(label, state->p25_aff_count, 1);
    DSD_SNPRINTF(label, sizeof label, "%s ga count", tag);
    rc |= expect_eq_long(label, state->p25_ga_count, 1);
    DSD_SNPRINTF(label, sizeof label, "%s patch count", tag);
    rc |= expect_eq_long(label, state->p25_patch_count, 1);
    DSD_SNPRINTF(label, sizeof label, "%s patch sg", tag);
    rc |= expect_eq_long(label, state->p25_patch_sgid[0], 0x4567);
    DSD_SNPRINTF(label, sizeof label, "%s patch active", tag);
    rc |= expect_eq_long(label, state->p25_patch_active[0], 1);
    return rc;
}

/* 1 while run_sccb_tsbk_candidate_case() runs: the case's octets are a Phase 1 TSBK in MAC form, decoded as the TSBK
   decoder hands it over (process_MAC_VPDU_bridged_p1()), not a FACCH MAC PDU. */
static int g_sccb_case_is_tsbk;
/* 1 while a case needs IDEN 0 too (851.000 MHz, as IDEN 1). */
static int g_sccb_seed_iden0;

static int
run_sccb_candidate_case(const unsigned char* mac_bytes, int current_rfss, int current_site, long* out_freqs,
                        int out_cap, int* out_rfss, int* out_site, int* out_lcn_count, long* out_lcn_freqs,
                        int out_lcn_cap) {
    static dsd_opts opts;
    dsd_state* state = NULL;
    DSD_MEMSET(&opts, 0, sizeof opts);
    state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return -1;
    }

    const int iden = 1;
    state->p25_iden_fdma[iden].chan_type = 1;
    state->p25_iden_fdma[iden].chan_spac = 100;
    state->p25_iden_fdma[iden].base_freq = 851000000 / 5;
    state->p25_iden_fdma[iden].populated = 1;
    state->p25_chan_tdma_explicit[iden] = 1;
    if (g_sccb_seed_iden0) {
        state->p25_iden_fdma[0] = state->p25_iden_fdma[iden];
        state->p25_chan_tdma_explicit[0] = 1;
    }
    state->p2_rfssid = current_rfss;
    state->p2_siteid = current_site;

    unsigned long long int MAC[24] = {0};
    for (int i = 0; i < 24; i++) {
        MAC[i] = mac_bytes[i];
    }

    if (g_sccb_case_is_tsbk) {
        process_MAC_VPDU_bridged_p1(&opts, state, MAC);
    } else {
        process_MAC_VPDU(&opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    }

    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(state);
    int count = (cc != NULL) ? cc->count : 0;
    for (int i = 0; i < count && i < out_cap; i++) {
        out_freqs[i] = cc->candidates[i];
    }
    if (out_rfss) {
        *out_rfss = (int)state->p2_rfssid;
    }
    if (out_site) {
        *out_site = (int)state->p2_siteid;
    }
    if (out_lcn_count) {
        *out_lcn_count = state->lcn_freq_count;
    }
    if (out_lcn_freqs) {
        for (int i = 0; i < out_lcn_cap && i < 3; i++) {
            out_lcn_freqs[i] = state->trunk_lcn_freq[i];
        }
    }
    dsd_state_ext_free_all(state);
    free(state);
    return count;
}

static int
run_sccb_tsbk_candidate_case(const unsigned char* mac_bytes, int current_rfss, int current_site, long* out_freqs,
                             int out_cap, int* out_rfss, int* out_site, int* out_lcn_count, long* out_lcn_freqs,
                             int out_lcn_cap) {
    g_sccb_case_is_tsbk = 1;
    int count = run_sccb_candidate_case(mac_bytes, current_rfss, current_site, out_freqs, out_cap, out_rfss, out_site,
                                        out_lcn_count, out_lcn_freqs, out_lcn_cap);
    g_sccb_case_is_tsbk = 0;
    return count;
}

static int
write_full_sccb_cache_fixture(const char* path, long first_freq) {
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        DSD_FPRINTF(stderr, "failed to write SCCB cache fixture: %s\n", strerror(errno));
        return 0;
    }
    for (int i = 0; i < DSD_TRUNK_CC_CANDIDATES_MAX; i++) {
        DSD_FPRINTF(fp, "cc %ld\n", first_freq + (long)i * 12500L);
    }
    fclose(fp);
    return 1;
}

static int
cc_candidates_contains(const dsd_trunk_cc_candidates* cc, long freq) {
    if (!cc || cc->count <= 0 || cc->count > DSD_TRUNK_CC_CANDIDATES_MAX) {
        return 0;
    }
    for (int i = 0; i < cc->count; i++) {
        if (cc->candidates[i] == freq) {
            return 1;
        }
    }
    return 0;
}

/* SCCB_EXP as a TSBK (TIA-102.AABC-D Fig. 6.2.28-1): CHAN-T octets 4-5, a reserved octet 6, CHAN-R octets 7-8 and the
   service class octet 9. The Phase 2 form (0xE9) has no reserved octet, so the bridge must not read it that way. */
static int
run_bridged_sccb_explicit_layout_case(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    state->p25_iden_fdma[1].chan_type = 1;
    state->p25_iden_fdma[1].chan_spac = 100;
    state->p25_iden_fdma[1].base_freq = 851000000 / 5;
    state->p25_iden_fdma[1].populated = 1;
    state->p2_rfssid = 2;
    state->p2_siteid = 3;

    unsigned long long int MAC[24] = {0};
    MAC[0] = 0x07;
    MAC[1] = 0x69;
    MAC[2] = 0x02; // RFSS
    MAC[3] = 0x03; // SITE
    MAC[4] = 0x10; // CHAN-T 0x100A
    MAC[5] = 0x0A;
    MAC[6] = 0xFF; // reserved
    MAC[7] = 0x10; // CHAN-R 0x1005
    MAC[8] = 0x05;
    MAC[9] = 0x5A; // service class
    process_MAC_VPDU_bridged_p1(opts, state, MAC);

    const p25_secondary_cc_entry_t* entry = &state->p25_secondary_cc_entries[0];
    rc |= expect_eq_long("p1_bridge_sccb_explicit_layout_freq", entry->freq, 851000000 + 10 * 100 * 125);
    rc |= expect_eq_long("p1_bridge_sccb_explicit_layout_channel", entry->channel, 0x100A);
    rc |= expect_eq_long("p1_bridge_sccb_explicit_layout_ssc", entry->ssc, 0x5A);
    /* CH-R is looked up too (without a line when it does not resolve) and learned. */
    rc |= expect_eq_long("p1_bridge_sccb_explicit_layout_chr_row", state->trunk_chan_map[0x1005],
                         851000000 + 5 * 100 * 125);

    /* Phase 2 sends SCCB_EXP as 0xE9 only: a 0x69 trailing a nine-octet message in a FACCH PDU is no secondary
       control channel. */
    dsd_state_ext_free_all(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    state->p25_iden_fdma[1].chan_type = 1;
    state->p25_iden_fdma[1].chan_spac = 100;
    state->p25_iden_fdma[1].base_freq = 851000000 / 5;
    state->p25_iden_fdma[1].populated = 1;
    state->p2_rfssid = 2;
    state->p2_siteid = 3;
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xD6; // SNDCP announcement (nine octets), AA clear
    MAC[10] = 0x69;
    MAC[11] = 0x02; // RFSS
    MAC[12] = 0x03; // SITE
    MAC[13] = 0x10; // CHAN-T 0x100A
    MAC[14] = 0x0A;
    process_MAC_VPDU(opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_eq_long("p2_mac_0x69_is_no_sccb", state->p25_secondary_cc_entries[0].freq, 0);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* SNDCP channel fields are valid only with AA set (TIA-102.AABC-D 5.2.7): with AA clear nothing is resolved. */
static int
run_sndcp_announcement_autonomous_access_case(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    for (int aa = 0; aa <= 1; aa++) {
        DSD_MEMSET(state, 0, sizeof(*state));
        state->p25_iden_fdma[1].chan_type = 1;
        state->p25_iden_fdma[1].chan_spac = 100;
        state->p25_iden_fdma[1].base_freq = 851000000 / 5;
        state->p25_iden_fdma[1].populated = 1;
        unsigned long long int MAC[24] = {0};
        MAC[0] = 0x07;
        MAC[1] = 0x56;
        MAC[2] = 0x01;
        MAC[3] = aa ? 0xC0 : 0x40; // RA set either way
        MAC[4] = 0x10;             // CHAN-T 0x100A
        MAC[5] = 0x0A;
        MAC[6] = 0x10; // CHAN-R 0x1005
        MAC[7] = 0x05;
        process_MAC_VPDU_bridged_p1(opts, state, MAC);
        const long want_t = aa ? 851000000 + 10 * 100 * 125 : 0;
        const long want_r = aa ? 851000000 + 5 * 100 * 125 : 0;
        rc |= expect_eq_long(aa ? "sndcp aa chan-t resolved" : "sndcp no aa chan-t not resolved",
                             state->trunk_chan_map[0x100A], want_t);
        rc |= expect_eq_long(aa ? "sndcp aa chan-r resolved" : "sndcp no aa chan-r not resolved",
                             state->trunk_chan_map[0x1005], want_r);
        dsd_state_ext_free_all(state);
    }
    /* With AA set, channel 0x0000 is IDEN 0 channel 0; a Phase 2 announcement that failed its CRC (-F) caches it not. */
    for (int crc_ok = 0; crc_ok <= 1; crc_ok++) {
        DSD_MEMSET(state, 0, sizeof(*state));
        state->p25_iden_fdma[0].chan_type = 1;
        state->p25_iden_fdma[0].chan_spac = 100;
        state->p25_iden_fdma[0].base_freq = 851000000 / 5;
        state->p25_iden_fdma[0].populated = 1;
        unsigned long long int MAC[24] = {0};
        MAC[1] = 0xD6;
        MAC[3] = 0x80; // AA; CHAN-T and CHAN-R 0x0000
        process_MAC_VPDU_crc(opts, state, 1 /* SACCH */, P25_MAC_PDU_SIGNAL, MAC, crc_ok);
        rc |=
            expect_eq_long(crc_ok ? "sndcp checked channel zero resolved" : "sndcp failed crc channel zero not cached",
                           state->trunk_chan_map[0x0000], crc_ok ? 851000000 : 0);
        dsd_state_ext_free_all(state);
    }
    free(state);
    free(opts);
    return rc;
}

static int
run_bridged_sccb_zero_channel_b_case(void) {
    static dsd_opts opts;
    dsd_state* state = NULL;
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof opts);
    state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }

    state->p25_iden_fdma[0].chan_type = 1;
    state->p25_iden_fdma[0].chan_spac = 100;
    state->p25_iden_fdma[0].base_freq = 800000000 / 5;
    state->p25_iden_fdma[0].populated = 1;
    state->p25_iden_fdma[1].chan_type = 1;
    state->p25_iden_fdma[1].chan_spac = 100;
    state->p25_iden_fdma[1].base_freq = 851000000 / 5;
    state->p25_iden_fdma[1].populated = 1;
    state->p25_chan_tdma_explicit[1] = 1;

    unsigned long long int MAC[24] = {0};
    MAC[0] = 0x07;
    MAC[1] = 0x79;
    MAC[2] = 0x02;
    MAC[3] = 0x03;
    MAC[4] = 0x10;
    MAC[5] = 0x0A;
    MAC[6] = 0x01;
    MAC[7] = 0x00;
    MAC[8] = 0x00;
    MAC[9] = 0x00;

    process_MAC_VPDU_bridged_p1(&opts, state, MAC);

    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(state);
    const int count = (cc != NULL) ? cc->count : 0;
    rc |= expect_eq_long("p1_bridge_sccb_zero_ch_b_count", count, 1);
    rc |= expect_true("p1_bridge_sccb_zero_ch_b_has_ch1", cc_candidates_contains(cc, 851000000 + 10 * 100 * 125));
    rc |= expect_eq_long("p1_bridge_sccb_zero_ch_b_no_chan0_cache", state->trunk_chan_map[0], 0);
    rc |= expect_eq_long("p1_bridge_sccb_zero_ch_b_no_second_lcn", state->trunk_lcn_freq[2], 0);

    dsd_state_ext_free_all(state);
    free(state);
    return rc;
}

static int
run_native_sccb_zero_channel_b_case(void) {
    static dsd_opts opts;
    dsd_state* state = NULL;
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof opts);
    state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }

    state->p25_iden_fdma[0].chan_type = 1;
    state->p25_iden_fdma[0].chan_spac = 100;
    state->p25_iden_fdma[0].base_freq = 800000000 / 5;
    state->p25_iden_fdma[0].populated = 1;
    state->p25_iden_fdma[1].chan_type = 1;
    state->p25_iden_fdma[1].chan_spac = 100;
    state->p25_iden_fdma[1].base_freq = 851000000 / 5;
    state->p25_iden_fdma[1].populated = 1;
    state->p25_chan_tdma_explicit[1] = 1;

    unsigned long long int MAC[24] = {0};
    MAC[1] = 0x79;
    MAC[2] = 0x02;
    MAC[3] = 0x03;
    MAC[4] = 0x10;
    MAC[5] = 0x0A;
    MAC[6] = 0x01;
    MAC[7] = 0x00;
    MAC[8] = 0x00;
    MAC[9] = 0x01;

    process_MAC_VPDU(&opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);

    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(state);
    const int count = (cc != NULL) ? cc->count : 0;
    rc |= expect_eq_long("p2_sccb_zero_ch_b_count", count, 2);
    rc |= expect_true("p2_sccb_zero_ch_b_has_ch1", cc_candidates_contains(cc, 851000000 + 10 * 100 * 125));
    rc |= expect_true("p2_sccb_zero_ch_b_has_ch0", cc_candidates_contains(cc, 800000000));
    rc |= expect_eq_long("p2_sccb_zero_ch_b_chan0_cache", state->trunk_chan_map[0], 800000000);
    rc |= expect_eq_long("p2_sccb_zero_ch_b_second_lcn", state->trunk_lcn_freq[2], 800000000);

    dsd_state_ext_free_all(state);
    free(state);
    return rc;
}

/*
 * SCCB-Explicit (0x69) seeds the low scan-list slots for control-channel hunting. It must only
 * ever raise lcn_freq_count, and must leave an operator-supplied list alone: such a list is
 * positional, so a 0 in slot 1 is an unparseable CSV row holding LCN 2's place, not a free slot.
 */
static int
run_sccb_explicit_scan_list_case(int imported, int seeded_count, const char* tag) {
    static dsd_opts opts;
    dsd_state* state = NULL;
    int rc = 0;
    char label[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }

    state->p25_iden_fdma[1].chan_type = 1;
    state->p25_iden_fdma[1].chan_spac = 100;
    state->p25_iden_fdma[1].base_freq = 851000000 / 5;
    state->p25_iden_fdma[1].populated = 1;
    state->p25_chan_tdma_explicit[1] = 1;
    state->p2_rfssid = 0x02;
    state->p2_siteid = 0x03;

    if (imported) {
        DSD_SNPRINTF(opts.chan_in_file, sizeof opts.chan_in_file, "%s", "imported.csv");
    }
    for (int i = 0; i < seeded_count; i++) {
        if (dsd_state_trunk_lcn_reserve(state, (size_t)i + 1U) != 0) {
            DSD_FPRINTF(stderr, "%s: scan-list reserve failed at %d\n", tag, i);
            free(state);
            return 1;
        }
        /* Slot 1 is the deliberate placeholder an unparseable row leaves behind. */
        *dsd_state_trunk_lcn_slot(state, i) = (i == 1) ? 0L : (851000000L + (long)i * 12500L);
    }
    state->lcn_freq_count = seeded_count;

    unsigned long long int MAC[24] = {0};
    MAC[0] = 0x07; /* P1 TSBK bridge marker this decoder path requires */
    MAC[1] = 0x69;
    MAC[2] = 0x02; /* RFSS matches the current site */
    MAC[3] = 0x03; /* SITE matches the current site */
    MAC[4] = 0x10; /* CHAN-T iden 1, channel 0x00A */
    MAC[5] = 0x0A;
    MAC[6] = 0x00; /* reserved */
    MAC[7] = 0x10; /* CHAN-R 0x1005 (uplink) */
    MAC[8] = 0x05;
    MAC[9] = 0x01; /* service class */

    process_MAC_VPDU_bridged_p1(&opts, state, MAC);

    DSD_SNPRINTF(label, sizeof label, "%s_count_not_lowered", tag);
    rc |= expect_true(label, state->lcn_freq_count >= seeded_count);
    if (imported) {
        DSD_SNPRINTF(label, sizeof label, "%s_count_preserved", tag);
        rc |= expect_eq_long(label, state->lcn_freq_count, seeded_count);
        int intact = 1;
        for (int i = 0; i < seeded_count; i++) {
            const long want = (i == 1) ? 0L : (851000000L + (long)i * 12500L);
            if (*dsd_state_trunk_lcn_slot(state, i) != want) {
                DSD_FPRINTF(stderr, "%s: slot %d clobbered: got %ld want %ld\n", tag, i,
                            *dsd_state_trunk_lcn_slot(state, i), want);
                intact = 0;
            }
        }
        DSD_SNPRINTF(label, sizeof label, "%s_entries_untouched", tag);
        rc |= expect_true(label, intact);
    } else {
        /* No operator list: the announced frequency still lands in the first free low slot. */
        DSD_SNPRINTF(label, sizeof label, "%s_seeded_slot1", tag);
        rc |= expect_eq_long(label, state->trunk_lcn_freq[1], 851000000L + 10L * 100L * 125L);
    }

    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    return rc;
}

static void
put_iden_base(unsigned char* mac, int pos, long base_freq) {
    mac[pos + 0] = (unsigned char)((base_freq >> 24) & 0xFF);
    mac[pos + 1] = (unsigned char)((base_freq >> 16) & 0xFF);
    mac[pos + 2] = (unsigned char)((base_freq >> 8) & 0xFF);
    mac[pos + 3] = (unsigned char)(base_freq & 0xFF);
}

static void
build_standard_iden(unsigned char* mac, int iden, int spacing, long base_freq) {
    DSD_MEMSET(mac, 0, 24);
    mac[1] = 0x7D;
    mac[2] = (unsigned char)((iden & 0x0F) << 4);
    mac[3] = 0x00;
    mac[4] = (unsigned char)((spacing >> 8) & 0x03);
    mac[5] = (unsigned char)(spacing & 0xFF);
    put_iden_base(mac, 6, base_freq);
}

static int
run_deferred_sccb_resolution_case(void) {
    int rc = 0;
    static dsd_opts opts;
    dsd_state* state = NULL;
    DSD_MEMSET(&opts, 0, sizeof opts);
    state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }

    unsigned long long int MAC[24] = {0};
    MAC[1] = 0xE9;
    MAC[2] = 0x02;
    MAC[3] = 0x03;
    MAC[4] = 0x10;
    MAC[5] = 0x0A;
    MAC[6] = 0x10;
    MAC[7] = 0x05;
    MAC[8] = 0x01;
    process_MAC_VPDU(&opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);

    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(state);
    rc |= expect_eq_long("p2_sccb_deferred_initial_candidates", cc ? cc->count : 0, 0);
    rc |= expect_eq_long("p2_sccb_deferred_initial_pending", state->p25_pending_announcement_count, 1);

    unsigned char iden_mac[24];
    build_standard_iden(iden_mac, 1, 100, 851000000L / 5L);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    for (int i = 0; i < 24; i++) {
        MAC[i] = iden_mac[i];
    }
    process_MAC_VPDU(&opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);

    const long want = 851000000L + 10L * 100L * 125L;
    cc = dsd_trunk_cc_candidates_peek(state);
    rc |= expect_true("p2_sccb_deferred_resolved_candidate", cc_candidates_contains(cc, want));
    rc |= expect_eq_long("p2_sccb_deferred_pending_empty", state->p25_pending_announcement_count, 0);
    rc |= expect_eq_long("p2_sccb_deferred_rfss", state->p2_rfssid, 0x02);
    rc |= expect_eq_long("p2_sccb_deferred_site", state->p2_siteid, 0x03);

    dsd_state_ext_free_all(state);
    free(state);
    return rc;
}

static int
run_deferred_adjacent_wacn_resolution_case(void) {
    int rc = 0;
    static dsd_opts opts;
    dsd_state* state = NULL;
    DSD_MEMSET(&opts, 0, sizeof opts);
    state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }

    /* TIA-102.BBAD-A Figure 55: the opcode, Reserved and Length = 15, then LRA, C/F/V/A and System ID, RFSS ID, Site ID,
       Channel (T), Channel (R), System Service Class, and the WACN ID over the last 20 bits but four. Before, the
       Length octet was read as the LRA and every field after it one octet early. */
    static const unsigned char fe[15] = {0xFE, 0x0F, 0x01, 0x21, 0x23, 0x04, 0x05, 0x10,
                                         0x0A, 0x10, 0x05, 0x01, 0xAB, 0xCD, 0xE0};
    unsigned long long int MAC[24] = {0};
    for (size_t i = 0; i < sizeof fe; i++) {
        MAC[1 + i] = fe[i];
    }
    process_MAC_VPDU(&opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);

    rc |= expect_eq_long("p2_adj_deferred_initial_neighbors", state->p25_nb_count, 0);
    rc |= expect_eq_long("p2_adj_deferred_initial_pending", state->p25_pending_announcement_count, 1);
    const p25_pending_announcement_t* parked = &state->p25_pending_announcements[0];
    rc |= expect_eq_long("p2_adj_deferred_lra", parked->lra, 0x01);
    rc |= expect_eq_long("p2_adj_deferred_cfva", parked->cfva, 0x2);
    rc |= expect_eq_long("p2_adj_deferred_sysid", parked->sysid, 0x123);
    rc |= expect_eq_long("p2_adj_deferred_rfss", parked->rfss, 0x04);
    rc |= expect_eq_long("p2_adj_deferred_site", parked->site, 0x05);
    rc |= expect_eq_long("p2_adj_deferred_channel", parked->channel, 0x100A);
    rc |= expect_eq_long("p2_adj_deferred_wacn", (long)parked->wacn, 0xABCDE);

    unsigned char iden_mac[24];
    build_standard_iden(iden_mac, 1, 100, 851000000L / 5L);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    for (int i = 0; i < 24; i++) {
        MAC[i] = iden_mac[i];
    }
    process_MAC_VPDU(&opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);

    const long want = 851000000L + 10L * 100L * 125L;
    rc |= expect_eq_long("p2_adj_deferred_pending_empty", state->p25_pending_announcement_count, 0);
    rc |= expect_eq_long("p2_adj_deferred_neighbor_count", state->p25_nb_count, 1);
    rc |= expect_eq_long("p2_adj_deferred_neighbor_freq", state->p25_nb_entries[0].freq, want);
    rc |= expect_eq_long("p2_adj_deferred_neighbor_wacn_valid", state->p25_nb_entries[0].wacn_valid, 1);
    rc |= expect_eq_long("p2_adj_deferred_neighbor_wacn", state->p25_nb_entries[0].wacn, 0xABCDE);

    dsd_state_ext_free_all(state);
    free(state);
    return rc;
}

static int
run_p1_bridged_adjacent_system_id_case(void) {
    int rc = 0;
    static dsd_opts opts;
    dsd_state* state = NULL;
    DSD_MEMSET(&opts, 0, sizeof opts);
    state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }

    const int iden = 1;
    state->p25_iden_fdma[iden].chan_type = 1;
    state->p25_iden_fdma[iden].chan_spac = 100;
    state->p25_iden_fdma[iden].base_freq = 851000000 / 5;
    state->p25_iden_fdma[iden].populated = 1;
    state->p25_chan_tdma_explicit[iden] = 1;

    unsigned long long int MAC[24] = {0};
    MAC[0] = 0x07;
    MAC[1] = 0x7C;
    MAC[2] = 0x02; /* LRA */
    MAC[3] = 0xAF; /* CFVA=0xA, then the System ID's high four bits (TIA-102.AABC-D Fig. 6.2.2-1) */
    MAC[4] = 0xEE; /* the System ID's low eight bits */
    MAC[5] = 0x04; /* RFSS */
    MAC[6] = 0x05; /* SITE */
    MAC[7] = 0x10;
    MAC[8] = 0x0A; /* CHAN-T 0x100A */
    MAC[9] = 0x01;
    process_MAC_VPDU_bridged_p1(&opts, state, MAC);

    const long want = 851000000L + 10L * 100L * 125L;
    rc |= expect_eq_long("p1_bridge_adjacent_neighbor_count", state->p25_nb_count, 1);
    rc |= expect_eq_long("p1_bridge_adjacent_neighbor_freq", state->p25_nb_entries[0].freq, want);
    /* The TSBK names the neighbor's system: two neighbors with one RFSS and site in different systems stay apart. */
    rc |= expect_eq_long("p1_bridge_adjacent_neighbor_sysid", state->p25_nb_entries[0].sysid, 0xFEE);
    rc |= expect_eq_long("p1_bridge_adjacent_neighbor_wacn_invalid", state->p25_nb_entries[0].wacn_valid, 0);
    rc |= expect_eq_long("p1_bridge_adjacent_neighbor_lra", state->p25_nb_entries[0].lra, 0x02);
    rc |= expect_eq_long("p1_bridge_adjacent_neighbor_lra_valid", state->p25_nb_entries[0].lra_valid, 1);
    rc |= expect_eq_long("p1_bridge_adjacent_neighbor_cfva", state->p25_nb_entries[0].cfva, 0x0A);
    rc |= expect_eq_long("p1_bridge_adjacent_neighbor_cfva_valid", state->p25_nb_entries[0].cfva_valid, 1);

    dsd_state_ext_free_all(state);
    free(state);
    return rc;
}

static int
run_sccb_full_cache_preservation_case(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof(dir), "dsdneo_p2_sccb_cache")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    setenv("DSD_NEO_CACHE_DIR", dir, 1);
    setenv("DSD_NEO_CC_CACHE", "1", 1);
    dsd_neo_config_init();

    static dsd_opts opts;
    dsd_state* state = NULL;
    DSD_MEMSET(&opts, 0, sizeof opts);
    state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
#if DSD_PLATFORM_WIN_NATIVE
        (void)_rmdir(dir);
#else
        (void)rmdir(dir);
#endif
        (void)dsd_test_unsetenv("DSD_NEO_CACHE_DIR");
        (void)dsd_test_unsetenv("DSD_NEO_CC_CACHE");
        return 1;
    }

    const int iden = 1;
    state->p25_iden_fdma[iden].chan_type = 1;
    state->p25_iden_fdma[iden].chan_spac = 100;
    state->p25_iden_fdma[iden].base_freq = 851000000 / 5;
    state->p25_iden_fdma[iden].populated = 1;
    state->p25_chan_tdma_explicit[iden] = 1;
    state->p2_wacn = 0xABCDE;
    state->p2_sysid = 0x123;
    state->p2_rfssid = 0x02;
    state->p2_siteid = 0x03;

    char cache_path[1024];
    int n = DSD_SNPRINTF(cache_path, sizeof cache_path, "%s/p25_cc_%05llX_%03llX_R%03llu_S%03llu.txt", dir,
                         state->p2_wacn, state->p2_sysid, state->p2_rfssid, state->p2_siteid);
    if (n <= 0 || (size_t)n >= sizeof cache_path) {
        dsd_state_ext_free_all(state);
        free(state);
#if DSD_PLATFORM_WIN_NATIVE
        (void)_rmdir(dir);
#else
        (void)rmdir(dir);
#endif
        (void)dsd_test_unsetenv("DSD_NEO_CACHE_DIR");
        (void)dsd_test_unsetenv("DSD_NEO_CC_CACHE");
        return 1;
    }
    if (!write_full_sccb_cache_fixture(cache_path, 852000000L)) {
        dsd_state_ext_free_all(state);
        free(state);
        (void)remove(cache_path);
#if DSD_PLATFORM_WIN_NATIVE
        (void)_rmdir(dir);
#else
        (void)rmdir(dir);
#endif
        (void)dsd_test_unsetenv("DSD_NEO_CACHE_DIR");
        (void)dsd_test_unsetenv("DSD_NEO_CC_CACHE");
        return 1;
    }

    unsigned long long int MAC[24] = {0};
    MAC[1] = 0xE9;
    MAC[2] = 0x02;
    MAC[3] = 0x03;
    MAC[4] = 0x10;
    MAC[5] = 0x0A;
    MAC[6] = 0x10;
    MAC[7] = 0x05;
    MAC[8] = 0x01;
    process_MAC_VPDU(&opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);

    const long sccb_freq = 851000000 + 10 * 100 * 125;
    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(state);
    rc |= expect_eq_long("p2_sccb_cache_loaded", state->p25_cc_cache_loaded, 1);
    rc |= expect_eq_long("p2_sccb_full_cache_count", cc ? cc->count : 0, DSD_TRUNK_CC_CANDIDATES_MAX);
    rc |= expect_true("p2_sccb_preserved_after_full_cache_load", cc_candidates_contains(cc, sccb_freq));

    dsd_state_ext_free_all(state);
    free(state);
    (void)remove(cache_path);
#if DSD_PLATFORM_WIN_NATIVE
    (void)_rmdir(dir);
#else
    (void)rmdir(dir);
#endif
    (void)dsd_test_unsetenv("DSD_NEO_CACHE_DIR");
    (void)dsd_test_unsetenv("DSD_NEO_CC_CACHE");
    return rc;
}

/*
 * Under -F an LCCH MAC_SIGNAL that failed its CRC still reaches the VPDU decoder (process_MAC_VPDU_crc() with
 * crc_ok 0) for its grants and voice. It never changes what the decoder holds about the system: the WACN/SYSID/NAC
 * seed, the control channel anchor, the site and its LRA, the channel identifier (IDEN) tables and their trust,
 * pending announcements, control channel candidates, the scan-list fallback or the neighbour list.
 */
#define FAILED_CRC_CC_HZ 851012500L

/* A known system A on its control channel: IDEN 1 mapped (trust 1, site 2/3 so a site match would promote it), IDEN 2
   unknown with an announcement waiting for it. */
static dsd_state*
failed_crc_seed_state(dsd_opts* opts, int with_site) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    opts->aggressive_framesync = 0; /* -F */
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        return NULL;
    }
    state->p2_is_lcch = 1;
    state->p2_wacn = 0xABCDE;
    state->p2_sysid = 0x123;
    state->p2_cc = 0x293;
    state->p2_cc_verified = 1U;
    state->p2_rfssid = with_site ? 1 : 0;
    state->p2_siteid = with_site ? 1 : 0;
    state->p25_site_lra = 0x05;
    state->p25_site_lra_valid = 1;
    state->p25_cc_freq = FAILED_CRC_CC_HZ;
    state->trunk_cc_freq = FAILED_CRC_CC_HZ;
    p25_iden_entry_t* e = &state->p25_iden_fdma[1];
    e->chan_type = 1;
    e->chan_spac = 100;
    e->base_freq = 851000000 / 5;
    e->trust = 1;
    e->populated = 1;
    e->wacn = state->p2_wacn;
    e->sysid = state->p2_sysid;
    e->rfss = 2;
    e->site = 3;
    state->p25_chan_tdma_explicit[1] = 1;
    if (with_site) {
        p25_pending_announcement_t* pending = &state->p25_pending_announcements[0];
        pending->populated = 1;
        pending->kind = P25_PENDING_ANNOUNCEMENT_SECONDARY_CC;
        pending->rfss = 1;
        pending->site = 1;
        pending->channel = 0x200A;
        pending->last_seen_ms = dsd_decode_now_mono_ms(); /* announced just now: within its time */
        state->p25_pending_announcement_count = 1;
    }
    return state;
}

static void
failed_crc_free_state(dsd_state* state) {
    if (state) {
        dsd_state_ext_free_all(state);
        free(state);
    }
}

static void
failed_crc_process(dsd_opts* opts, dsd_state* state, const unsigned char* mac_bytes, int crc_ok) {
    unsigned long long int MAC[24] = {0};
    for (int i = 0; i < 24; i++) {
        MAC[i] = mac_bytes[i];
    }
    process_MAC_VPDU_crc(opts, state, 1 /* SACCH */, P25_MAC_PDU_SIGNAL, MAC, crc_ok);
}

/* Protection Parameter Update is a Phase 1 TSBK (0x3F): it reaches the handlers only from the TSBK decoder, whose blocks
   passed their CRC, so no failed-CRC form of it exists. The crc_ok = 0 case feeds the same octets as a failed-CRC
   SACCH instead, which shows that a Phase 2 MAC opcode 0x7F is no protection update at all: no handler runs, and the
   case asserts only that nothing is applied. */
static void
protection_update_process(dsd_opts* opts, dsd_state* state, const unsigned char* mac_bytes, int crc_ok) {
    if (!crc_ok) {
        failed_crc_process(opts, state, mac_bytes, crc_ok);
        return;
    }
    unsigned long long int tsbk[24] = {0};
    for (int i = 0; i < 24; i++) {
        tsbk[i] = mac_bytes[i];
    }
    process_MAC_VPDU_bridged_p1(opts, state, tsbk);
}

/* System A as failed_crc_seed_state() built it, untouched. */
static int
expect_failed_crc_tables_unchanged(const char* tag, const dsd_state* state) {
    char label[128];
    int rc = 0;
    DSD_SNPRINTF(label, sizeof label, "%s keeps the WACN/SYSID/NAC", tag);
    rc |= expect_true(label, state->p2_wacn == 0xABCDE && state->p2_sysid == 0x123 && state->p2_cc == 0x293);
    DSD_SNPRINTF(label, sizeof label, "%s keeps the NAC proof", tag);
    rc |= expect_eq_long(label, state->p2_cc_verified, 1);
    DSD_SNPRINTF(label, sizeof label, "%s keeps the CC anchor", tag);
    rc |= expect_true(label, state->p25_cc_freq == FAILED_CRC_CC_HZ && state->trunk_cc_freq == FAILED_CRC_CC_HZ);
    DSD_SNPRINTF(label, sizeof label, "%s keeps the site", tag);
    rc |= expect_true(label, state->p2_rfssid == 1 && state->p2_siteid == 1);
    DSD_SNPRINTF(label, sizeof label, "%s keeps the LRA", tag);
    rc |= expect_true(label, state->p25_site_lra == 0x05 && state->p25_site_lra_valid == 1);
    DSD_SNPRINTF(label, sizeof label, "%s keeps the system's TDMA marks", tag);
    rc |= expect_true(label, state->p25_sys_is_tdma == 0 && state->p25_cc_is_tdma == 0);
    const p25_iden_entry_t* e = &state->p25_iden_fdma[1];
    DSD_SNPRINTF(label, sizeof label, "%s keeps IDEN 1", tag);
    rc |= expect_true(label, e->populated == 1 && e->base_freq == 851000000 / 5 && e->chan_spac == 100
                                 && e->wacn == 0xABCDE && e->sysid == 0x123 && e->rfss == 2 && e->site == 3);
    DSD_SNPRINTF(label, sizeof label, "%s keeps IDEN 1 trust", tag);
    rc |= expect_eq_long(label, e->trust, 1);
    DSD_SNPRINTF(label, sizeof label, "%s learns no IDEN 2", tag);
    rc |= expect_true(label, state->p25_iden_fdma[2].populated == 0 && state->p25_iden_tdma[2].populated == 0
                                 && state->p25_chan_tdma_explicit[2] == 0);
    DSD_SNPRINTF(label, sizeof label, "%s keeps the pending announcement", tag);
    rc |= expect_true(label, state->p25_pending_announcement_count == 1
                                 && state->p25_pending_announcements[0].channel == 0x200A);
    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(state);
    DSD_SNPRINTF(label, sizeof label, "%s adds no CC candidate", tag);
    rc |= expect_eq_long(label, cc ? cc->count : 0, 0);
    DSD_SNPRINTF(label, sizeof label, "%s adds no neighbour", tag);
    rc |= expect_eq_long(label, state->p25_nb_count, 0);
    return rc;
}

/* A network status naming system B on a mapped channel: abbreviated (0x7B) or extended (0xFB). */
static void
build_failed_crc_nsb(unsigned char* mac, unsigned char opcode) {
    DSD_MEMSET(mac, 0, 24);
    mac[1] = opcode;
    mac[2] = 0x09; // LRA
    mac[3] = 0xBE; // WACN BEE00
    mac[4] = 0xE0;
    mac[5] = 0x04; // SYSID 456
    mac[6] = 0x56;
    mac[7] = 0x10; // CHAN-T 0x1010
    mac[8] = 0x10;
    if (opcode == 0xFB) {
        mac[9] = 0x10; // CHAN-R
        mac[10] = 0x10;
        mac[12] = 0x07; // NAC 777
        mac[13] = 0x77;
    } else {
        mac[10] = 0x07; // NAC 777
        mac[11] = 0x77;
    }
}

/* An RFSS status naming site 2/3 (IDEN 1's site): abbreviated (0x7A) or explicit (0xFA). */
static void
build_failed_crc_rfss(unsigned char* mac, unsigned char opcode) {
    DSD_MEMSET(mac, 0, 24);
    mac[1] = opcode;
    mac[2] = 0x09; // LRA
    mac[3] = 0x01; // SYSID 123
    mac[4] = 0x23;
    mac[5] = 0x02; // RFSS
    mac[6] = 0x03; // SITE
    mac[7] = 0x10; // CHAN-T
    mac[8] = 0x10;
}

/* An identifier update for @p iden at 852 MHz: 0x74 (VHF/UHF), 0x7D (standard), 0x73/0xF3 (TDMA, FDMA channel type).
   The extended 0xF3 names system A, so a trusted entry would be possible. */
static void
build_failed_crc_iden(unsigned char* mac, unsigned char opcode, int iden) {
    DSD_MEMSET(mac, 0, 24);
    mac[1] = opcode;
    const int p = (opcode == 0xF3) ? 3 : 2;
    mac[p] = (unsigned char)(((iden & 0x0F) << 4) | 0x01);
    mac[p + 2] = 0x00;
    mac[p + 3] = 100; // spacing
    put_iden_base(mac, p + 4, 852000000L / 5L);
    if (opcode == 0xF3) {
        mac[11] = 0xAB; // WACN ABCDE, SYSID 123
        mac[12] = 0xCD;
        mac[13] = 0xE1;
        mac[14] = 0x23;
    }
}

/* A CRC-good network status in MAC form naming @p wacn / @p sysid (NAC 293, channel 0x1010): abbreviated (0x7B) or
   extended (0xFB). */
static void
build_nsb(unsigned char* mac, unsigned char opcode, uint32_t wacn, uint16_t sysid) {
    DSD_MEMSET(mac, 0, 24);
    mac[1] = opcode;
    mac[2] = 0x09; // LRA
    mac[3] = (unsigned char)((wacn >> 12) & 0xFFU);
    mac[4] = (unsigned char)((wacn >> 4) & 0xFFU);
    mac[5] = (unsigned char)(((wacn & 0xFU) << 4) | ((sysid >> 8) & 0xFU));
    mac[6] = (unsigned char)(sysid & 0xFFU);
    mac[7] = 0x10; // CHAN-T 0x1010
    mac[8] = 0x10;
    const int nac_at = opcode == 0xFB ? 12 : 10;
    if (opcode == 0xFB) {
        mac[9] = 0x10; // CHAN-R
        mac[10] = 0x10;
    }
    mac[nac_at] = 0x02; // NAC 293
    mac[nac_at + 1] = 0x93;
}

/* The patch table belongs to the system a CRC-good Phase 2 network status names, whatever the seed: with a hand-set
   one (p2_hardset), which the broadcast does not replace, system A becomes the owner and keeps the table, A again keeps
   it, and system B empties it. */
static int
run_nsb_patch_owner_cases(void) {
    int rc = 0;
    static dsd_opts opts;
    char label[96];
    unsigned char mac[24];
    static const unsigned char opcodes[] = {0x7B, 0xFB};
    for (size_t i = 0; i < sizeof opcodes; i++) {
        dsd_state* state = failed_crc_seed_state(&opts, 0);
        if (!state) {
            return 1;
        }
        state->p2_hardset = 1;
        p25_patch_add_wgid(state, 1400, 1401);
        build_nsb(mac, opcodes[i], 0xA1001U, 0x101U);
        failed_crc_process(&opts, state, mac, 1);
        DSD_SNPRINTF(label, sizeof label, "nsb %02X: system A becomes the owner", opcodes[i]);
        rc |= expect_true(label, state->p25_patch_owner_known == 1 && state->p25_patch_owner_wacn == 0xA1001U
                                     && state->p25_patch_owner_sysid == 0x101U);
        DSD_SNPRINTF(label, sizeof label, "nsb %02X: system A keeps the table", opcodes[i]);
        rc |= expect_true(label, state->p25_patch_count == 1 && state->p25_patch_wgid_count[0] == 1);
        failed_crc_process(&opts, state, mac, 1);
        DSD_SNPRINTF(label, sizeof label, "nsb %02X: system A again keeps the members", opcodes[i]);
        rc |= expect_true(label, state->p25_patch_count == 1 && state->p25_patch_wgid[0][0] == 1401);
        build_nsb(mac, opcodes[i], 0xA1001U, 0x102U);
        failed_crc_process(&opts, state, mac, 1);
        DSD_SNPRINTF(label, sizeof label, "nsb %02X: system B empties the table", opcodes[i]);
        rc |= expect_true(label, state->p25_patch_count == 0 && state->p25_patch_active[0] == 0
                                     && state->p25_patch_owner_sysid == 0x102U);
        DSD_SNPRINTF(label, sizeof label, "nsb %02X: the hand-set seed stays", opcodes[i]);
        rc |= expect_true(label, state->p2_wacn == 0xABCDE && state->p2_sysid == 0x123);
        failed_crc_free_state(state);
    }
    return rc;
}

static int
run_failed_crc_system_broadcast_cases(void) {
    int rc = 0;
    static dsd_opts opts;
    char tag[64];
    unsigned char mac[24];

    static const unsigned char nsb_opcodes[] = {0x7B, 0xFB};
    for (size_t i = 0; i < sizeof nsb_opcodes; i++) {
        dsd_state* state = failed_crc_seed_state(&opts, 1);
        if (!state) {
            return 1;
        }
        build_failed_crc_nsb(mac, nsb_opcodes[i]);
        failed_crc_process(&opts, state, mac, 0);
        DSD_SNPRINTF(tag, sizeof tag, "failed-crc nsb %02X", nsb_opcodes[i]);
        rc |= expect_failed_crc_tables_unchanged(tag, state);
        failed_crc_free_state(state);
    }

    static const unsigned char rfss_opcodes[] = {0x7A, 0xFA};
    for (size_t i = 0; i < sizeof rfss_opcodes; i++) {
        dsd_state* state = failed_crc_seed_state(&opts, 1);
        if (!state) {
            return 1;
        }
        build_failed_crc_rfss(mac, rfss_opcodes[i]);
        failed_crc_process(&opts, state, mac, 0);
        DSD_SNPRINTF(tag, sizeof tag, "failed-crc rfss %02X", rfss_opcodes[i]);
        rc |= expect_failed_crc_tables_unchanged(tag, state);
        failed_crc_free_state(state);
    }

    static const unsigned char iden_opcodes[] = {0x74, 0x7D, 0x73, 0xF3};
    for (size_t i = 0; i < sizeof iden_opcodes; i++) {
        for (int iden = 1; iden <= 2; iden++) {
            dsd_state* state = failed_crc_seed_state(&opts, 1);
            if (!state) {
                return 1;
            }
            build_failed_crc_iden(mac, iden_opcodes[i], iden);
            failed_crc_process(&opts, state, mac, 0);
            DSD_SNPRINTF(tag, sizeof tag, "failed-crc iden %02X for %d", iden_opcodes[i], iden);
            rc |= expect_failed_crc_tables_unchanged(tag, state);
            failed_crc_free_state(state);
        }
    }

    // A neighbour: abbreviated adjacent status on a mapped channel, explicit on an unmapped one.
    {
        dsd_state* state = failed_crc_seed_state(&opts, 1);
        if (!state) {
            return 1;
        }
        build_failed_crc_rfss(mac, 0x7C);
        mac[5] = 0x04; // another site
        mac[6] = 0x05;
        failed_crc_process(&opts, state, mac, 0);
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0xFE;
        mac[2] = 0x0F; // Length
        mac[3] = 0x01;
        mac[4] = 0x21;
        mac[5] = 0x23;
        mac[6] = 0x04;
        mac[7] = 0x05;
        mac[8] = 0x30; // CHAN-T 0x300A, IDEN 3 unknown
        mac[9] = 0x0A;
        mac[10] = 0x30;
        mac[11] = 0x05;
        mac[12] = 0x01;
        mac[13] = 0xAB;
        mac[14] = 0xCD;
        mac[15] = 0xE0;
        failed_crc_process(&opts, state, mac, 0);
        rc |= expect_failed_crc_tables_unchanged("failed-crc adjacent status", state);
        failed_crc_free_state(state);
    }

    // The same broadcast that passed its CRC still applies (the gate is the CRC, not the opcode).
    {
        dsd_state* state = failed_crc_seed_state(&opts, 1);
        if (!state) {
            return 1;
        }
        build_failed_crc_iden(mac, 0x7D, 2);
        failed_crc_process(&opts, state, mac, 1);
        rc |= expect_eq_long("checked iden learns IDEN 2", state->p25_iden_fdma[2].populated, 1);
        rc |= expect_eq_long("checked iden resolves the announcement", state->p25_pending_announcement_count, 0);
        /* Resolved, not aged out: the secondary control channel is stored with its frequency. */
        rc |= expect_eq_long("checked iden promotes the announcement", state->p25_secondary_cc_count, 1);
        rc |= expect_eq_long("checked iden announcement channel", state->p25_secondary_cc_entries[0].channel, 0x200A);
        rc |= expect_eq_long("checked iden announcement freq", state->p25_secondary_cc_entries[0].freq > 0, 1);
        failed_crc_free_state(state);
    }
    return rc;
}

/* Secondary control channel broadcasts that failed their CRC, with the site still unknown: explicit (0xE9, and the
   bridged 0x69) and implicit (0x79), naming a mapped channel and one whose IDEN is unknown, then a checked IDEN that
   maps the second. Nothing fills the site, becomes a candidate, waits for the IDEN or lands in the scan-list
   fallback. */
static int
run_failed_crc_sccb_case(void) {
    int rc = 0;
    static dsd_opts opts;
    dsd_state* state = failed_crc_seed_state(&opts, 0);
    if (!state) {
        return 1;
    }
    unsigned char mac[24];
    static const unsigned char explicit_opcodes[] = {0xE9, 0x69};
    static const unsigned char channel_hi[] = {0x10, 0x20};
    for (size_t i = 0; i < sizeof explicit_opcodes; i++) {
        for (size_t c = 0; c < sizeof channel_hi; c++) {
            DSD_MEMSET(mac, 0, sizeof mac);
            mac[0] = explicit_opcodes[i] == 0x69 ? 0x07 : 0x00;
            mac[1] = explicit_opcodes[i];
            mac[2] = 0x02; // RFSS
            mac[3] = 0x03; // SITE
            mac[4] = channel_hi[c];
            mac[5] = 0x0A;
            /* CHAN-R and the service class: the TSBK form has a reserved octet 6 that the MAC form lacks. */
            const int r = explicit_opcodes[i] == 0x69 ? 7 : 6;
            mac[r] = channel_hi[c];
            mac[r + 1] = 0x05;
            mac[r + 2] = 0x01;
            failed_crc_process(&opts, state, mac, 0);
        }
    }
    DSD_MEMSET(mac, 0, sizeof mac);
    mac[1] = 0x79;
    mac[2] = 0x02; // RFSS
    mac[3] = 0x03; // SITE
    mac[4] = 0x10; // CHAN1 0x100A (mapped)
    mac[5] = 0x0A;
    mac[6] = 0x01;
    mac[7] = 0x20; // CHAN2 0x200C (IDEN 2 unknown)
    mac[8] = 0x0C;
    mac[9] = 0x01;
    failed_crc_process(&opts, state, mac, 0);

    build_failed_crc_iden(mac, 0x7D, 2);
    failed_crc_process(&opts, state, mac, 1);

    rc |= expect_true("failed-crc sccb fills no site", state->p2_rfssid == 0 && state->p2_siteid == 0);
    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(state);
    rc |= expect_eq_long("failed-crc sccb adds no candidate", cc ? cc->count : 0, 0);
    rc |= expect_eq_long("failed-crc sccb stores no secondary cc", state->p25_secondary_cc_count, 0);
    rc |= expect_eq_long("failed-crc sccb leaves nothing pending", state->p25_pending_announcement_count, 0);
    rc |= expect_true("failed-crc sccb seeds no fallback",
                      state->lcn_freq_count == 0 && state->trunk_lcn_freq[1] == 0 && state->trunk_lcn_freq[2] == 0);
    rc |= expect_eq_long("checked iden after failed-crc sccb is learned", state->p25_iden_fdma[2].populated, 1);
    failed_crc_free_state(state);
    return rc;
}

static void
failed_crc_set_bits(unsigned char* mac, int start_bit, int bit_count, unsigned value) {
    for (int i = 0; i < bit_count; i++) {
        const int bit = start_bit + i;
        const int octet = 1 + (bit / 8);
        const unsigned char mask = (unsigned char)(1U << (7 - (bit % 8)));
        if ((value >> (bit_count - 1 - i)) & 1U) {
            mac[octet] |= mask;
        } else {
            mac[octet] &= (unsigned char)~mask;
        }
    }
}

/* The system's status broadcasts: services (0x78, shown on the terminal's P25 panel), date/time and local offset
   (0x75) and the bridged protection parameters (0x7F). One that failed its CRC sets none of them; the same broadcast
   that passed it does. */
static int
run_failed_crc_status_broadcast_cases(void) {
    int rc = 0;
    static dsd_opts opts;
    unsigned char services[24];
    DSD_MEMSET(services, 0, sizeof services);
    services[1] = 0x78;
    services[2] = 0x01; // TWV
    services[3] = 0x12; // SSA
    services[4] = 0x34;
    services[5] = 0x56;
    services[6] = 0x65; // SSS
    services[7] = 0x43;
    services[8] = 0x21;
    services[9] = 0x02; // RPL

    unsigned char time_date[24];
    DSD_MEMSET(time_date, 0, sizeof time_date);
    time_date[1] = 0x75;
    failed_crc_set_bits(time_date, 8, 3, 0x7U); // date, time and offset valid
    failed_crc_set_bits(time_date, 12, 12, 330U);
    failed_crc_set_bits(time_date, 24, 4, 6U);     // month
    failed_crc_set_bits(time_date, 28, 5, 15U);    // day
    failed_crc_set_bits(time_date, 33, 13, 2026U); // year
    failed_crc_set_bits(time_date, 48, 5, 12U);    // hours

    unsigned char protection[24];
    DSD_MEMSET(protection, 0, sizeof protection);
    protection[0] = 0x07; // bridged Phase 1 header
    protection[1] = 0x7F;
    protection[4] = 0x84; // ALGID
    protection[5] = 0x12; // KID
    protection[6] = 0x34;

    for (int crc_ok = 0; crc_ok <= 1; crc_ok++) {
        dsd_state* state = failed_crc_seed_state(&opts, 1);
        if (!state) {
            return 1;
        }
        failed_crc_process(&opts, state, services, crc_ok);
        failed_crc_process(&opts, state, time_date, crc_ok);
        protection_update_process(&opts, state, protection, crc_ok);
        if (crc_ok) {
            rc |= expect_true("checked service broadcast applies",
                              state->p25_sys_services_valid == 1 && state->p25_sys_services_available == 0x123456U);
            rc |= expect_true("checked time broadcast applies",
                              state->p25_sys_time_valid == 1 && state->p25_sys_time_offset_valid == 1);
            rc |= expect_true("checked protection broadcast applies",
                              state->p25_prot_valid == 1 && state->p25_prot_kid == 0x1234);
        } else {
            rc |= expect_true("failed-crc service broadcast sets no services",
                              state->p25_sys_services_valid == 0 && state->p25_sys_services_available == 0
                                  && state->p25_sys_services_supported == 0
                                  && state->p25_sys_services_request_priority == 0);
            rc |= expect_true("failed-crc time broadcast sets no time",
                              state->p25_sys_time_valid == 0 && state->p25_sys_time == 0);
            rc |= expect_true("failed-crc time broadcast sets no offset",
                              state->p25_sys_time_offset_valid == 0 && state->p25_sys_time_offset == 0);
            rc |= expect_true("failed-crc SACCH 0x7F (no Phase 2 protection update) sets no parameters",
                              state->p25_prot_valid == 0 && state->p25_prot_algid == 0 && state->p25_prot_kid == 0);
            rc |= expect_failed_crc_tables_unchanged("failed-crc status broadcasts", state);
        }
        failed_crc_free_state(state);
    }
    return rc;
}

static int
run_tdma_paging_and_sndcp_metadata_cases(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    seed_metadata_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0x11;
    MAC[2] = 0x03;
    MAC[3] = 0x12;
    MAC[4] = 0x34;
    MAC[5] = 0x45;
    MAC[6] = 0x67;
    MAC[7] = 0x89;
    MAC[8] = 0xAB;
    MAC[9] = 0xCD;
    MAC[10] = 0xEF;
    process_MAC_VPDU(&opts, &state, 1 /* SACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_metadata_only_state("tdma 0x11 paging", &opts, &state);
    dsd_state_ext_free_all(&state);

    seed_metadata_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0x12;
    MAC[2] = 0xA3;
    put_u24_ull(MAC, 3, 0x010203);
    put_u24_ull(MAC, 6, 0x040506);
    put_u24_ull(MAC, 9, 0x070809);
    put_u24_ull(MAC, 12, 0x0A0B0C);
    process_MAC_VPDU(&opts, &state, 1 /* SACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_metadata_only_state("tdma 0x12 paging", &opts, &state);
    dsd_state_ext_free_all(&state);

    seed_metadata_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    /* SNDCP Data Channel Request (TIA-102.BBAD-A Fig. 128): length octet 2, DSO 3, DAC 4-5, Source 6-8. */
    MAC[1] = 0x52;
    MAC[2] = 0x08;
    MAC[3] = 0xAA;
    MAC[4] = 0x12;
    MAC[5] = 0x34;
    put_u24_ull(MAC, 6, 0x012345);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_metadata_only_state("mac 0x52 sndcp request", &opts, &state);
    dsd_state_ext_free_all(&state);

    seed_metadata_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    /* SNDCP Data Page Response (TIA-102.BBAD-A Fig. 129): length octet 2, DSO 3, Answer Response 4, DAC 5-6, Source
       7-9. */
    MAC[1] = 0x53;
    MAC[2] = 0x09;
    MAC[3] = 0xBB;
    MAC[4] = 0x55;
    MAC[5] = 0x45;
    MAC[6] = 0x67;
    put_u24_ull(MAC, 7, 0x654321);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_metadata_only_state("mac 0x53 sndcp response", &opts, &state);
    dsd_state_ext_free_all(&state);

    seed_metadata_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0x85;
    MAC[2] = 0x90;
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_metadata_only_state("mfid90 0x85 no regroup alias", &opts, &state);
    dsd_state_ext_free_all(&state);

    /* SNDCP Data Channel Announcement - Explicit (TIA-102.BBAD-A Fig. 52): octet 2 DSO, octet 3 AA (bit 7) and RA
       (bit 6), CHAN-T octets 4-5, CHAN-R 6-7, DAC 8-9. The DSO's own top bits are the opposite of AA/RA here. */
    seed_metadata_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xD6;
    MAC[2] = 0x95;
    MAC[3] = 0x40;
    MAC[4] = 0x10;
    MAC[5] = 0x0A;
    MAC[6] = 0x10;
    MAC[7] = 0x05;
    MAC[8] = 0x0B;
    MAC[9] = 0xCD;
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_metadata_only_state("mac 0xD6 sndcp announcement", &opts, &state);
    dsd_state_ext_free_all(&state);

    /* The TSBK form (TIA-102.AABC-D 5.2.7) reaches the bridge as 0x56 with TSBK octet n at MAC[n]: the same layout. */
    seed_metadata_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[0] = 0x07;
    MAC[1] = 0x56;
    MAC[2] = 0x6A;
    MAC[3] = 0x80;
    MAC[4] = 0x20;
    MAC[5] = 0x0B;
    MAC[6] = 0x20;
    MAC[7] = 0x06;
    MAC[8] = 0x12;
    MAC[9] = 0x34;
    process_MAC_VPDU_bridged_p1(&opts, &state, MAC);
    rc |= expect_metadata_only_state("tsbk 0x56 sndcp announcement", &opts, &state);
    dsd_state_ext_free_all(&state);

    /* Network Status Broadcast - Explicit (TIA-102.BBAD-A Fig. 68): the service class is octet 11, after CHAN-R. */
    seed_metadata_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xFB;
    MAC[2] = 0x21;
    MAC[3] = 0xBE;
    MAC[4] = 0xE0;
    MAC[5] = 0x01;
    MAC[6] = 0xA3;
    MAC[7] = 0x10;
    MAC[8] = 0x0A;
    MAC[9] = 0x10;
    MAC[10] = 0x05;
    MAC[11] = 0x7C;
    MAC[12] = 0x02;
    MAC[13] = 0x93;
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    dsd_state_ext_free_all(&state);

    return rc;
}

static int
run_standard_mac_supplemental_display_cases(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0x03;
    MAC[2] = 0x90;
    MAC[4] = 0x0A;
    put_u24_ull(MAC, 5, 0x010203);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0x03 telephone user active", recent_notice(&state, 0U), "TELE Target: 66051");
    const dsd_recent_activity_entry* telephone = recent_activity(&state, 0U);
    rc |= expect_true("0x03 telephone user activity timestamp", telephone && telephone->updated_m_ms != 0U);
    dsd_call_snapshot telephone_call = {0};
    rc |= expect_true("0x03 telephone canonical call", dsd_call_state_get(&state, 0U, &telephone_call) > 0);
    rc |= expect_eq_long("0x03 telephone phase", telephone_call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_eq_long("0x03 telephone kind", telephone_call.kind, DSD_CALL_KIND_PRIVATE_VOICE);
    rc |= expect_eq_long("0x03 telephone target", (long)telephone_call.ota_target_id, 66051);
    rc |= expect_eq_long("0x03 telephone source unavailable", (long)telephone_call.ota_source_id, 0);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0x4C;
    MAC[3] = 0x12;
    MAC[4] = 0x81;
    put_u24_ull(MAC, 5, 0x123456);
    put_u24_ull(MAC, 8, 0x654321);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0x4C RUM target", recent_notice(&state, 0U), "RUM Target: 1193046");
    rc |= expect_contains("0x4C RUM source", recent_notice(&state, 0U), "Source: 6636321");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0x5E;
    put_u24_ull(MAC, 2, 0x010203);
    put_u16_ull(MAC, 5, 0x4567);
    put_u24_ull(MAC, 7, 0x89ABCD);
    MAC[10] = 0x40;
    MAC[11] = 0x05;
    MAC[12] = 0x12;
    MAC[13] = 0x34;
    MAC[14] = 0x80;
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0x5E RUM enhanced target", recent_notice(&state, 0U), "RUM-E Target: 66051");
    rc |= expect_contains("0x5E RUM enhanced tg", recent_notice(&state, 0U), "TG: 17767");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[0] = 0x07;
    MAC[1] = 0x58;
    MAC[2] = 0x21;
    MAC[3] = 0x43;
    put_u24_ull(MAC, 4, 0x0ABCDE);
    put_u24_ull(MAC, 7, 0x012345);
    process_MAC_VPDU_bridged_p1(&opts, &state, MAC);
    rc |= expect_contains("p1 bridged 0x18 status target", recent_notice(&state, 0U), "STATUS Target: 703710");
    rc |= expect_contains("p1 bridged 0x18 status source", recent_notice(&state, 0U), "Source: 74565");
    rc |= expect_contains("p1 bridged 0x18 status codes", recent_notice(&state, 0U), "User: 21 Unit: 43");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[0] = 0x07;
    MAC[1] = 0x5A;
    put_u24_ull(MAC, 4, 0x0ABCDE);
    put_u24_ull(MAC, 7, 0x012345);
    process_MAC_VPDU_bridged_p1(&opts, &state, MAC);
    rc |= expect_contains("p1 bridged 0x1A query target", recent_notice(&state, 0U), "Status Query Target: 703710");
    rc |= expect_contains("p1 bridged 0x1A query source", recent_notice(&state, 0U), "Source: 74565");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[0] = 0x07;
    MAC[1] = 0x5C;
    MAC[2] = 0xBE;
    MAC[3] = 0xEF;
    put_u24_ull(MAC, 4, 0x0ABCDE);
    put_u24_ull(MAC, 7, 0x012345);
    process_MAC_VPDU_bridged_p1(&opts, &state, MAC);
    rc |= expect_contains("p1 bridged 0x1C message target", recent_notice(&state, 0U), "MSG Target: 703710");
    rc |= expect_contains("p1 bridged 0x1C message source", recent_notice(&state, 0U), "Source: 74565");
    rc |= expect_contains("p1 bridged 0x1C message body", recent_notice(&state, 0U), "Message: BEEF");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[0] = 0x07;
    MAC[1] = 0x5F;
    put_u24_ull(MAC, 4, 0x0ABCDE);
    put_u24_ull(MAC, 7, 0x012345);
    process_MAC_VPDU_bridged_p1(&opts, &state, MAC);
    rc |= expect_contains("p1 bridged 0x1F alert target", recent_notice(&state, 0U), "Call Alert Target: 703710");
    rc |= expect_contains("p1 bridged 0x1F alert source", recent_notice(&state, 0U), "Source: 74565");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[0] = 0x07;
    MAC[1] = 0x6A;
    put_u24_ull(MAC, 4, 0x0ABCDE);
    put_u24_ull(MAC, 7, 0x012345);
    process_MAC_VPDU_bridged_p1(&opts, &state, MAC);
    rc |= expect_contains("p1 bridged 0x2A affiliation target", recent_notice(&state, 0U),
                          "Group Affiliation Query Target: 703710");
    rc |= expect_contains("p1 bridged 0x2A affiliation source", recent_notice(&state, 0U), "Source: 74565");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xCC;
    MAC[3] = 0x20;
    MAC[4] = 0x82;
    put_u24_ull(MAC, 5, 0x010203);
    put_fqid_tail_ull(MAC, 8, 0xABCDE, 0x123, 0x112233);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0xCC RUM extended target", recent_notice(&state, 0U), "RUM-X Target: 66051");
    rc |= expect_contains("0xCC RUM extended source", recent_notice(&state, 0U), "Source: 1122867");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xD8;
    MAC[3] = 0x12;
    MAC[4] = 0x34;
    put_u24_ull(MAC, 5, 0x010203);
    put_fqid_tail_ull(MAC, 8, 0xABCDE, 0x123, 0x112233);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0xD8 status extended", recent_notice(&state, 0U), "STATUS-X Target: 66051");
    rc |= expect_contains("0xD8 status source", recent_notice(&state, 0U), "Source: 1122867");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xDA;
    put_u24_ull(MAC, 2, 0x010203);
    put_fqid_tail_ull(MAC, 5, 0xABCDE, 0x123, 0x112233);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0xDA query extended", recent_notice(&state, 0U), "Status Query-X Target: 66051");
    rc |= expect_contains("0xDA query source", recent_notice(&state, 0U), "Source: 1122867");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xDC;
    MAC[3] = 0xCA;
    MAC[4] = 0xFE;
    put_u24_ull(MAC, 5, 0x010203);
    put_fqid_tail_ull(MAC, 8, 0xABCDE, 0x123, 0x112233);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0xDC message extended", recent_notice(&state, 0U), "MSG-X Target: 66051");
    rc |= expect_contains("0xDC message payload", recent_notice(&state, 0U), "Message: CAFE");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xDF;
    put_u24_ull(MAC, 2, 0x010203);
    put_fqid_tail_ull(MAC, 5, 0xABCDE, 0x123, 0x112233);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0xDF alert extended", recent_notice(&state, 0U), "Call Alert-X Target: 66051");
    rc |= expect_contains("0xDF alert source", recent_notice(&state, 0U), "Source: 1122867");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xE4;
    MAC[3] = 0x00;
    MAC[4] = 0x10;
    put_u24_ull(MAC, 5, 0x0BADF0);
    put_u24_ull(MAC, 8, 0x010203);
    put_fqid_tail_ull(MAC, 11, 0xABCDE, 0x123, 0x112233);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0xE4 extfunc target", recent_notice(&state, 0U), "EXTFUNC-X Target: 66051");
    rc |= expect_contains("0xE4 extfunc source", recent_notice(&state, 0U), "Source: 1122867");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xE5;
    MAC[3] = 0x00;
    MAC[4] = 0x10;
    put_u24_ull(MAC, 5, 0x0BADF0);
    put_u24_ull(MAC, 8, 0x010203);
    MAC[11] = 0xAB;
    MAC[12] = 0xCD;
    MAC[13] = 0xE1;
    MAC[14] = 0x23;
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0xE5 extfunc lcch target", recent_notice(&state, 0U), "EXTFUNC-L Target: 66051");
    rc |= expect_contains("0xE5 extfunc lcch source", recent_notice(&state, 0U), "Source: ABCDE:123");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xEA;
    put_u24_ull(MAC, 2, 0x010203);
    put_fqid_tail_ull(MAC, 5, 0xABCDE, 0x123, 0x112233);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0xEA affiliation query extended", recent_notice(&state, 0U),
                          "Group Affiliation Query-X Target: 66051");
    rc |= expect_contains("0xEA affiliation query source", recent_notice(&state, 0U), "Source: 1122867");
    dsd_state_ext_free_all(&state);

    return rc;
}

static int
run_standard_mac_unit_to_unit_extended_cases(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xC4;
    MAC[2] = 0x10;
    MAC[3] = 0x0A;
    MAC[4] = 0x10;
    MAC[5] = 0x05;
    put_fqid_tail_ull(MAC, 6, 0xABCDE, 0x123, 0xAABBCC);
    put_u24_ull(MAC, 13, 0x010203);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0xC4 corrected target", recent_notice(&state, 0U), "TGT: 66051");
    rc |= expect_contains("0xC4 corrected source", recent_notice(&state, 0U), "SRC: 11189196");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xC6;
    MAC[2] = 0x10;
    MAC[3] = 0x0B;
    MAC[4] = 0x10;
    MAC[5] = 0x06;
    put_fqid_tail_ull(MAC, 6, 0xABCDE, 0x123, 0x112233);
    put_u24_ull(MAC, 13, 0x445566);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0xC6 update target", recent_notice(&state, 0U), "TGT: 4478310");
    rc |= expect_contains("0xC6 update source", recent_notice(&state, 0U), "SRC: 1122867");
    dsd_state_ext_free_all(&state);

    return rc;
}

static int
run_group_affiliation_response_extended_case(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    MAC[1] = 0xE8;
    MAC[3] = 0x00; // global/local flag clear and response accepted
    MAC[4] = 0x12;
    MAC[5] = 0x34; // announcement group
    MAC[6] = 0x45;
    MAC[7] = 0x67; // local group
    MAC[8] = 0xAB;
    MAC[9] = 0xCD;
    MAC[10] = 0xE1;
    MAC[11] = 0x23;
    MAC[12] = 0x45;
    MAC[13] = 0x67; // source GID tail
    put_u24_ull(MAC, 14, 0x010203);

    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("0xE8 affiliation active", recent_notice(&state, 0U), "AFF-X Target: 66051");
    rc |= expect_eq_long("0xE8 accepted aff count", state.p25_aff_count, 1);
    rc |= expect_eq_long("0xE8 accepted ga count", state.p25_ga_count, 1);
    rc |= expect_eq_long("0xE8 accepted target", state.p25_aff_rid[0], 0x010203);
    rc |= expect_eq_long("0xE8 accepted ga rid", state.p25_ga_rid[0], 0x010203);
    rc |= expect_eq_long("0xE8 accepted ga tg", state.p25_ga_tg[0], 0x4567);

    dsd_state_ext_free_all(&state);
    return rc;
}

static void
seed_vendor_display_only_state(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof *opts);
    DSD_MEMSET(state, 0, sizeof *state);
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 0;
    state->p25_cc_freq = 851000000L;
    (void)seed_identity_calls(state);
    state->p25_aff_count = 1;
    state->p25_aff_rid[0] = 0x112233;
    state->p25_ga_count = 1;
    state->p25_ga_rid[0] = 0x112233;
    state->p25_ga_tg[0] = 0x3344;
    state->p25_patch_count = 1;
    state->p25_patch_sgid[0] = 0x4567;
    state->p25_patch_active[0] = 1;
}

static int
expect_vendor_display_only_state(const char* tag, const dsd_opts* opts, const dsd_state* state) {
    int rc = 0;
    char label[128];

    DSD_SNPRINTF(label, sizeof label, "%s trunk tuned", tag);
    rc |= expect_eq_long(label, opts->trunk_is_tuned, 0);
    DSD_SNPRINTF(label, sizeof label, "%s cc freq", tag);
    rc |= expect_eq_long(label, state->p25_cc_freq, 851000000L);
    rc |= expect_identity_calls(tag, state);
    DSD_SNPRINTF(label, sizeof label, "%s aff count", tag);
    rc |= expect_eq_long(label, state->p25_aff_count, 1);
    DSD_SNPRINTF(label, sizeof label, "%s ga count", tag);
    rc |= expect_eq_long(label, state->p25_ga_count, 1);
    DSD_SNPRINTF(label, sizeof label, "%s patch count", tag);
    rc |= expect_eq_long(label, state->p25_patch_count, 1);
    DSD_SNPRINTF(label, sizeof label, "%s patch sg", tag);
    rc |= expect_eq_long(label, state->p25_patch_sgid[0], 0x4567);
    return rc;
}

/* An L3Harris GPS MAC (`AA A4 11`, 17 octets) at MAC[1 + offset], body octets 0x11..0x1E. */
static void
put_harris_gps(unsigned long long int* mac, int offset, int length_octet) {
    mac[1 + offset] = 0xAA;
    mac[2 + offset] = 0xA4;
    mac[3 + offset] = (unsigned long long int)length_octet;
    for (int i = 0; i < DSD_HARRIS_GPS_BODY_OCTETS; i++) {
        mac[4 + offset + i] = 0x11ULL + (unsigned long long int)i;
    }
}

/* Issue #800 (2.1): the GPS body is decoded only from a MAC whose CRC passed and a segment that holds all 17 octets:
   never from zero padding or from octets past the transport. */
static int
run_harris_gps_incomplete_cases(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24];

    struct {
        const char* tag;
        int type;
        int crc_ok;
        int offset;
        int length_octet;
        int calls;
    } cases[] = {
        {"harris gps whole on facch", 0, 1, 0, 0x11, 1},
        {"harris gps crc failed", 0, 0, 0, 0x11, 0},
        {"harris gps declares fewer octets", 0, 1, 0, 0x05, 0},
        {"harris gps declares more octets", 1, 1, 0, 0x12, 0},
        // After a 5-octet segment, 17 octets end at MAC[22]: past the 20-octet SACCH span.
        {"harris gps past the sacch span", 1, 1, 5, 0x11, 0},
        {"harris gps fits the sacch span", 1, 1, 3, 0x11, 1},
    };

    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        seed_vendor_display_only_state(&opts, &state);
        g_nmea_harris_calls = 0;
        g_nmea_harris_last_octet = 0;
        DSD_MEMSET(MAC, 0, sizeof MAC);
        if (cases[c].offset > 0) {
            MAC[1] = 0x08; // Null Avoid Zero Bias: its length octet sizes the first segment
            MAC[2] = (unsigned long long int)cases[c].offset;
        }
        put_harris_gps(MAC, cases[c].offset, cases[c].length_octet);
        process_MAC_VPDU_crc(&opts, &state, cases[c].type, P25_MAC_PDU_SIGNAL, MAC, cases[c].crc_ok);
        rc |= expect_eq_long(cases[c].tag, g_nmea_harris_calls, cases[c].calls);
        if (cases[c].calls == 1) {
            rc |= expect_eq_long(cases[c].tag, g_nmea_harris_last_octet, 0x1E);
        }
        dsd_state_ext_free_all(&state);
    }
    return rc;
}

static int
run_vendor_mac_display_only_cases(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    seed_vendor_display_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    opts.frontend_display.show_p25_callsign_decode = 1;
    state.p2_wacn = 0x92493;
    state.p2_sysid = 0x796;
    MAC[1] = 0x85;
    MAC[2] = 0x90;
    MAC[3] = 0x09;
    MAC[4] = 0xA1;
    MAC[5] = 0xEA;
    MAC[6] = 0x5A;
    MAC[7] = 0x18;
    MAC[8] = 0x72;
    MAC[9] = 0x09;
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_vendor_display_only_state("moto 0x85 bsi", &opts, &state);
    dsd_state_ext_free_all(&state);

    seed_vendor_display_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0x82;
    MAC[2] = 0x90;
    MAC[3] = 0x11;
    MAC[4] = 0x09;
    put_u24_ull(MAC, 5, 0x010203);
    put_u24_ull(MAC, 8, 0x040506);
    MAC[11] = 0x09;
    put_u24_ull(MAC, 12, 0x070809);
    put_u24_ull(MAC, 15, 0x0A0B0C);
    process_MAC_VPDU(&opts, &state, 1 /* SACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("moto 0x82 active radios label", recent_notice(&state, 0U), "MOT AGR 130");
    rc |= expect_contains("moto 0x82 active radios rid1", recent_notice(&state, 0U), "66051");
    rc |= expect_contains("moto 0x82 active radios rid4", recent_notice(&state, 0U), "658188");
    rc |= expect_vendor_display_only_state("moto 0x82", &opts, &state);
    dsd_state_ext_free_all(&state);

    seed_vendor_display_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0x8F;
    MAC[2] = 0x90;
    MAC[3] = 0x0B;
    MAC[4] = 0x80;
    MAC[5] = 0x09;
    put_u24_ull(MAC, 6, 0x010203);
    put_u24_ull(MAC, 9, 0x040506);
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("moto 0x8F active radios label", recent_notice(&state, 0U), "MOT AGR 143");
    rc |= expect_contains("moto 0x8F active radios status", recent_notice(&state, 0U), "Status: 80");
    rc |= expect_contains("moto 0x8F active radios rid2", recent_notice(&state, 0U), "263430");
    rc |= expect_vendor_display_only_state("moto 0x8F", &opts, &state);
    dsd_state_ext_free_all(&state);

    seed_vendor_display_only_state(&opts, &state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xBF;
    MAC[2] = 0x90;
    MAC[3] = 0x03;
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_contains("moto 0xBF feature marker", recent_notice(&state, 0U), "MOT AGR Feature Active");
    rc |= expect_vendor_display_only_state("moto 0xBF", &opts, &state);
    dsd_state_ext_free_all(&state);

    seed_vendor_display_only_state(&opts, &state);
    g_nmea_harris_calls = 0;
    g_nmea_harris_src = 0;
    g_nmea_harris_slot = -1;
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xAA;
    MAC[2] = 0xA4;
    MAC[3] = 0x11;
    MAC[4] = 0x06;
    MAC[5] = 0xCC;
    MAC[6] = 0x03;
    MAC[7] = 0x1E;
    MAC[8] = 0x15;
    MAC[9] = 0x0E;
    MAC[10] = 0x8A;
    MAC[11] = 0x53;
    MAC[12] = 0xC0;
    MAC[13] = 0xE6;
    MAC[14] = 0x92;
    MAC[15] = 0x00;
    MAC[16] = 0x06;
    MAC[17] = 0x1C;
    process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_eq_long("harris 0xAA gps calls", g_nmea_harris_calls, 1);
    // The seeded call's identity was never published by the trunk state machine from a checked message (spec 2.19).
    rc |= expect_eq_long("harris 0xAA gps source", g_nmea_harris_src, 0);
    rc |= expect_eq_long("harris 0xAA gps source unverified", g_nmea_harris_source_verified, 0);
    rc |= expect_eq_long("harris 0xAA gps position checked", g_nmea_harris_pos_verified, 1);
    rc |= expect_eq_long("harris 0xAA gps slot", g_nmea_harris_slot, 0);
    rc |= expect_eq_long("harris 0xAA gps last body octet", g_nmea_harris_last_octet, 0x1C);
    rc |= expect_vendor_display_only_state("harris 0xAA", &opts, &state);
    dsd_state_ext_free_all(&state);

    return rc | run_harris_gps_incomplete_cases();
}

/* A Harris GPS PDU names no radio of its own: it speaks for the open P25 call on its slot. An ended call, or another
   protocol's, keeps its source in the slot after it is over, and a position must not be filed under that radio. Even
   the open P25 call names its source only when checked messages gave it (p25_sm_checked_call_identity(), issue #800):
   one only observed, as here, names none. */
static int
test_harris_gps_source_comes_from_the_open_p25_call_only(void) {
    static const struct {
        const char* name;
        int protocol;
        int ended;
        uint32_t want_src;
    } cases[] = {
        {"open dmr call", DSD_SYNC_DMR_BS_VOICE_POS, 0, 0U},
        {"ended p25 call", DSD_SYNC_P25P2_POS, 1, 0U},
        {"open p25 call, unchecked identity", DSD_SYNC_P25P2_POS, 0, 0U},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24];
        char label[96];
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        const dsd_call_observation call = {
            .protocol = cases[i].protocol,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = 0x1111U,
            .policy_target_id = 0x1111U,
            .ota_source_id = 0x0A0B0CU,
        };
        (void)dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN);
        if (cases[i].ended) {
            (void)dsd_call_state_end(&state, 0U, 0.0);
        }
        g_nmea_harris_calls = 0;
        g_nmea_harris_src = 0xFFFFFFFFU;
        DSD_MEMSET(MAC, 0, sizeof MAC);
        MAC[1] = 0xAA;
        MAC[2] = 0xA4;
        MAC[3] = 0x11;
        MAC[4] = 0x06;
        MAC[5] = 0xCC;
        MAC[6] = 0x03;
        MAC[7] = 0x1E;
        MAC[8] = 0x15;
        MAC[9] = 0x0E;
        MAC[10] = 0x8A;
        MAC[11] = 0x53;
        MAC[12] = 0xC0;
        MAC[13] = 0xE6;
        MAC[14] = 0x92;
        MAC[15] = 0x00;
        MAC[16] = 0x06;
        MAC[17] = 0x1C;
        process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
        DSD_SNPRINTF(label, sizeof label, "harris gps after %s: calls", cases[i].name);
        rc |= expect_eq_long(label, g_nmea_harris_calls, 1);
        DSD_SNPRINTF(label, sizeof label, "harris gps after %s: source", cases[i].name);
        rc |= expect_eq_long(label, (long)g_nmea_harris_src, (long)cases[i].want_src);
        DSD_SNPRINTF(label, sizeof label, "harris gps after %s: source unverified", cases[i].name);
        rc |= expect_eq_long(label, g_nmea_harris_source_verified, 0);
        dsd_state_ext_free_all(&state);
    }
    return rc;
}

static void
init_multifragment_base(unsigned long long int* mac, int opcode, unsigned data_len) {
    DSD_MEMSET(mac, 0, sizeof(unsigned long long int) * 24U);
    mac[1] = (unsigned long long int)(opcode & 0xFF);
    mac[2] = 18; // base structure length, matching fixed multi-fragment opcode length
    mac[3] = (unsigned long long int)(data_len & 0xFFU);
}

static void
init_length_coded_tdma_segment(unsigned long long int* mac, unsigned opcode, unsigned len) {
    DSD_MEMSET(mac, 0, sizeof(unsigned long long int) * 24U);
    mac[1] = (unsigned long long int)(opcode & 0xFFU);
    mac[2] = (unsigned long long int)(len & 0x3FU);
}

static void
init_multifragment_continuation(unsigned long long int* mac, unsigned len) {
    init_length_coded_tdma_segment(mac, 0x10U, len);
}

/* Writes the Multi-Fragment CRC-16 (TIA-102.BBAD-A §4.7: x^16 + x^12 + x^5 + 1, inverted, MSB first) into the last two
   data octets of the message @p frags[0..count-1] carry, over every data octet before them. Each fragment's data
   octets follow its B1/B2/MCO and Length octets, Data Length (the base's third octet) of them in all. */
static void
seal_multifragment(unsigned long long int* const* frags, int count) {
    unsigned long long int* octet[256];
    const int data_len = (int)(frags[0][3] & 0xFFU);
    int n = 0;
    for (int f = 0; f < count; f++) {
        const int len = (int)(frags[f][2] & 0x3FU);
        for (int i = 0; i + 2 < len && n < data_len && 3 + i < 24; i++) {
            octet[n++] = &frags[f][3 + i];
        }
    }
    if (n != data_len || n < 3) {
        return;
    }
    uint16_t crc = 0U;
    for (int i = 0; i < n - 2; i++) {
        for (int b = 7; b >= 0; b--) {
            const unsigned feedback = ((crc >> 15U) & 1U) ^ (unsigned)((*octet[i] >> b) & 1U);
            crc = (uint16_t)(crc << 1U);
            if (feedback) {
                crc ^= 0x1021U;
            }
        }
    }
    crc ^= 0xFFFFU;
    *octet[n - 2] = (crc >> 8) & 0xFFU;
    *octet[n - 1] = crc & 0xFFU;
}

static void
seal_two_fragments(unsigned long long int* base, unsigned long long int* cont) {
    unsigned long long int* frags[2] = {base, cont};
    seal_multifragment(frags, 2);
}

/* An LCCH MAC_SIGNAL on logical channel @p lch whose CRC-16 passed: multi-fragment messages are only available on the
   LCCH (TIA-102.BBAD-A §3), and the assembly is that channel's. */
static void
lcch_vpdu(dsd_opts* opts, dsd_state* state, int lch, unsigned long long int* mac) {
    state->p2_is_lcch = 1;
    state->currentslot = lch;
    process_MAC_VPDU(opts, state, 1 /* SACCH layout */, P25_MAC_PDU_SIGNAL, mac);
}

/* The same LCCH MAC PDU through the real SACCH handler: its 164 bits and their CRC-16, the PDU marked an LCCH for its
   dispatch, as the frame marks it. */
static void
lcch_handler(dsd_opts* opts, dsd_state* state, int lch, const unsigned long long int* mac) {
    int payload[180] = {0};
    uint8_t bits[164];
    for (int i = 0; i < 164; i++) {
        bits[i] = (uint8_t)((mac[i / 8] >> (7 - (i % 8))) & 1U);
        payload[i] = bits[i];
    }
    const uint16_t crc = ComputeCrcCCITT16b(bits, 164U);
    for (int i = 0; i < 16; i++) {
        payload[164 + i] = (crc >> (15 - i)) & 1;
    }
    state->p2_is_lcch = 1;
    state->currentslot = lch;
    process_SACCH_MAC_PDU(opts, state, payload);
    state->p2_is_lcch = 0;
}

/* Status Update - Extended LCCH (TIA-102.BBAD-A §3.41, Figures 93-94): Data Length 25, the continuation Length 11. */
static void
init_status_update_fragments(unsigned long long int* base, unsigned long long int* cont) {
    init_multifragment_base(base, 0xD9, 25);
    base[4] = 0x12;
    base[5] = 0x34;
    put_u24_ull(base, 6, 0x010203);
    put_fqid_tail_ull(base, 9, 0xABCDE, 0x123, 0x112233);
    put_u24_ull(base, 16, 0x445566);
    init_multifragment_continuation(cont, 11);
    put_fqid_tail_ull(cont, 3, 0x0BCDE, 0x234, 0x778899);
    seal_two_fragments(base, cont);
}

/* A multi-fragment Unit to Unit Voice Channel Grant Update - Extended LCCH (0xC7) through the real LCCH handler: it
   completes over consecutive bursts of its logical channel (control). A checked LCCH between its fragments whose opcode
   the LCCH does not carry (MAC_IDLE) is ignored and is no fragment either: the message is not completed across it. */
static int
test_lcch_multifragment_grant_through_the_handler(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    unsigned long long int base[24];
    unsigned long long int cont[24];
    unsigned long long int idle[24];
    int rc = 0;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    for (int interrupted = 0; interrupted < 2; interrupted++) {
        DSD_MEMSET(state, 0, sizeof(*state));
        init_multifragment_base(base, 0xC7, 24);
        base[4] = 0x91;
        base[5] = 0x02;
        base[6] = 0x03;
        base[7] = 0x04;
        put_fqid_tail_ull(base, 8, 0xABCDE, 0x123, 0x112233);
        base[15] = 0x10;
        base[16] = 0x0A;
        base[17] = 0x10;
        base[18] = 0x05;
        init_multifragment_continuation(cont, 10);
        put_u24_ull(cont, 3, 0x445566);
        put_u24_ull(cont, 6, 0x778899);
        seal_two_fragments(base, cont);
        lcch_handler(opts, state, 0, base);
        rc |= expect_eq_long("lcch handler: the grant's base is collected", state->p25_mac_frag[0].active, 1);
        if (interrupted) {
            DSD_MEMSET(idle, 0, sizeof idle);
            idle[0] = 0x60; // MAC_IDLE
            lcch_handler(opts, state, 0, idle);
            rc |= expect_eq_long("lcch handler: an ignored LCCH ends the assembly", state->p25_mac_frag[0].active, 0);
        }
        lcch_handler(opts, state, 0, cont);
        if (interrupted) {
            rc |= expect_true("lcch handler: the grant is not completed across an ignored LCCH",
                              recent_notice(state, 0U)[0] == '\0');
        } else {
            rc |= expect_contains("lcch handler: the grant completes", recent_notice(state, 0U), "UU-UP-L");
        }
        dsd_state_ext_free_all(state);
    }
    free(state);
    free(opts);
    return rc;
}

static int
run_standard_mac_multifragment_cases(void) {
    static const struct {
        int opcode;
        const char* label;
    } complete_cases[] = {
        {0x71, "AUTH-L"},    {0xF1, "AUTH-L"},  {0xC7, "UU-UP-L"},  {0xCB, "CALL-L"},
        {0xCD, "RUM-L"},     {0xCE, "MSG-L"},   {0xCF, "UU-SVC-L"}, {0xD9, "STATUS-L"},
        {0xDB, "STATUSQ-L"}, {0xDE, "RUM-E-L"}, {0xE0, "ACK-L"},
    };

    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int base[24] = {0};
    unsigned long long int cont[24] = {0};
    unsigned long long int pad[24] = {0};
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);

    DSD_MEMSET(&state, 0, sizeof state);
    init_multifragment_continuation(cont, 10);
    put_u24_ull(cont, 3, 0x010203);
    lcch_vpdu(&opts, &state, 0, cont);
    rc |= expect_true("orphan continuation does not mutate active state", recent_notice(&state, 0U)[0] == '\0');
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    init_status_update_fragments(base, cont);
    lcch_vpdu(&opts, &state, 0, base);
    rc |= expect_true("base fragment does not mutate active state", recent_notice(&state, 0U)[0] == '\0');
    lcch_vpdu(&opts, &state, 0, cont);
    rc |= expect_contains("completed 0xD9 status label", recent_notice(&state, 0U), "STATUS-L");
    rc |= expect_contains("completed 0xD9 target", recent_notice(&state, 0U), "Target: 66051");
    rc |= expect_contains("completed 0xD9 source", recent_notice(&state, 0U), "Source: 4478310");
    rc |= expect_contains("completed 0xD9 user", recent_notice(&state, 0U), "User: 12");
    rc |= expect_contains("completed 0xD9 unit", recent_notice(&state, 0U), "Unit: 34");
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    init_status_update_fragments(base, cont);
    lcch_vpdu(&opts, &state, 0, base);
    init_length_coded_tdma_segment(pad, 0x08U, 6);
    pad[3] = 0x88;
    pad[4] = 0x88;
    lcch_vpdu(&opts, &state, 0, pad);
    rc |= expect_eq_long("null avoid zero bias keeps fragment active", state.p25_mac_frag[0].active, 1);
    rc |= expect_eq_long("null avoid zero bias does not append", state.p25_mac_frag[0].collected, 16);
    lcch_vpdu(&opts, &state, 0, cont);
    rc |= expect_contains("null avoid zero bias allows completion", recent_notice(&state, 0U), "STATUS-L");
    dsd_state_ext_free_all(&state);

    /* The base's PDU ends in null padding after the message; the assembly is logical channel 1's. */
    DSD_MEMSET(&state, 0, sizeof state);
    init_status_update_fragments(base, cont);
    lcch_vpdu(&opts, &state, 1, base);
    rc |= expect_eq_long("LCCH base ignores null padding active", state.p25_mac_frag[1].active, 1);
    rc |= expect_eq_long("LCCH base ignores null padding collected", state.p25_mac_frag[1].collected, 16);
    rc |= expect_eq_long("LCCH base keeps no other channel's", state.p25_mac_frag[0].active, 0);
    lcch_vpdu(&opts, &state, 1, cont);
    rc |= expect_contains("LCCH completed 0xD9 status label", recent_notice(&state, 0U), "STATUS-L");
    rc |= expect_eq_long("LCCH completed 0xD9 clears active", state.p25_mac_frag[1].active, 0);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    init_status_update_fragments(base, cont);
    lcch_vpdu(&opts, &state, 0, base);
    rc |= expect_eq_long("lch0 base active before lch1 continuation", state.p25_mac_frag[0].active, 1);
    rc |= expect_eq_long("lch0 base collected before lch1 continuation", state.p25_mac_frag[0].collected, 16);
    lcch_vpdu(&opts, &state, 1, cont);
    rc |= expect_eq_long("lch1 continuation does not append lch0", state.p25_mac_frag[0].collected, 16);
    rc |= expect_eq_long("lch1 continuation leaves lch0 active", state.p25_mac_frag[0].active, 1);
    rc |= expect_eq_long("lch1 continuation has no lch1 active", state.p25_mac_frag[1].active, 0);
    rc |= expect_true("lch1 continuation does not complete lch0", recent_notice(&state, 0U)[0] == '\0');
    lcch_vpdu(&opts, &state, 0, cont);
    rc |= expect_contains("lch0 continuation completes lch0", recent_notice(&state, 0U), "STATUS-L");
    dsd_state_ext_free_all(&state);

    for (size_t i = 0; i < sizeof(complete_cases) / sizeof(complete_cases[0]); i++) {
        DSD_MEMSET(&state, 0, sizeof state);
        init_multifragment_base(base, complete_cases[i].opcode, 24);
        base[4] = 0x91;
        base[5] = 0x02;
        base[6] = 0x03;
        base[7] = 0x04;
        put_fqid_tail_ull(base, 8, 0xABCDE, 0x123, 0x112233);
        base[15] = 0x10;
        base[16] = 0x0A;
        base[17] = 0x10;
        base[18] = 0x05;

        /* Data Length 24: the continuation's 8 data octets are 16-23, cont[3..10], and the last two (cont[9..10])
           are the Multi-Fragment CRC-16, so the fields fill cont[3..8] only. */
        init_multifragment_continuation(cont, 10);
        put_u24_ull(cont, 3, 0x445566);
        put_u24_ull(cont, 6, 0x778899);
        seal_two_fragments(base, cont);

        lcch_vpdu(&opts, &state, 0, base);
        lcch_vpdu(&opts, &state, 0, cont);
        rc |= expect_contains("completed multi-fragment opcode label", recent_notice(&state, 0U),
                              complete_cases[i].label);
        dsd_state_ext_free_all(&state);
    }

    DSD_MEMSET(&state, 0, sizeof state);
    init_multifragment_base(base, 0xD9, 25);
    lcch_vpdu(&opts, &state, 0, base);
    init_multifragment_continuation(cont, 2); // invalid: no continuation payload after opcode/length bytes
    lcch_vpdu(&opts, &state, 0, cont);
    rc |= expect_true("invalid continuation clears without active state", recent_notice(&state, 0U)[0] == '\0');
    dsd_state_ext_free_all(&state);

    /* The longest message, Data Length 255: the base's 16 octets, 14 continuations of 16 (Length 18, the LCCH's whole
       message span) and one of 15 (Length 17). */
    enum { MAX_FRAGMENTS = 16 };

    static unsigned long long int frag_macs[MAX_FRAGMENTS][24];
    unsigned long long int* frags[MAX_FRAGMENTS];
    DSD_MEMSET(&state, 0, sizeof state);
    init_multifragment_base(frag_macs[0], 0x71, 255);
    frags[0] = frag_macs[0];
    for (int f = 1; f < MAX_FRAGMENTS; f++) {
        init_multifragment_continuation(frag_macs[f], f < MAX_FRAGMENTS - 1 ? 18U : 17U);
        frags[f] = frag_macs[f];
    }
    seal_multifragment(frags, MAX_FRAGMENTS);
    for (int f = 0; f < MAX_FRAGMENTS; f++) {
        lcch_vpdu(&opts, &state, 0, frags[f]);
    }
    rc |= expect_eq_long("max-length multi-fragment clears active", state.p25_mac_frag[0].active, 0);
    rc |= expect_eq_long("max-length multi-fragment clears collected", state.p25_mac_frag[0].collected, 0);
    rc |= expect_contains("max-length multi-fragment completes", recent_notice(&state, 0U), "AUTH-L");
    dsd_state_ext_free_all(&state);

    return rc;
}

enum { VPDU_CORE_CAPTURE_BYTES = 8192 };

static char g_vpdu_out[VPDU_CORE_CAPTURE_BYTES];

/* Decode @p mac as a Phase 1 TSBK in MAC form (@p bridged, the TSBK decoder's call) or a native FACCH PDU, keeping
   what the handlers print in g_vpdu_out. */
static int
decode_capturing(dsd_opts* opts, dsd_state* state, unsigned long long int* mac, int bridged) {
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "p25_p2_vpdu_core_case") != 0) {
        return -1;
    }
    if (bridged) {
        process_MAC_VPDU_bridged_p1(opts, state, mac);
    } else {
        process_MAC_VPDU(opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, mac);
    }
    dsd_test_capture_stderr_end(&cap);
    return dsd_test_capture_stderr_read(&cap, g_vpdu_out, sizeof g_vpdu_out);
}

static int
expect_lacks(const char* tag, const char* haystack, const char* needle) {
    if (haystack && needle && strstr(haystack, needle) != NULL) {
        DSD_FPRINTF(stderr, "%s: unexpected '%s' in '%s'\n", tag, needle, haystack);
        return 1;
    }
    return 0;
}

/* --- Site broadcasts: what a channel that does not resolve prints, and what a failed CRC learns (issue #1136) --- */

static int
count_in_vpdu_out(const char* needle) {
    int n = 0;
    const size_t len = strlen(needle);
    for (const char* p = strstr(g_vpdu_out, needle); p != NULL; p = strstr(p + len, needle)) {
        n++;
    }
    return n;
}

typedef struct {
    const char* name;
    int bridged;           /* a Phase 1 TSBK in MAC form */
    unsigned char mac[16]; /* from MAC[1], the opcode */
    int want_lines;        /* "missing iden" lines over three broadcasts */
} report_once_case;

/* Site 2/3 with identifier 1 defined and identifier 5 not. Each broadcast is sent three times, as a site repeats it:
   the channel it announces (CH-T, or the implicit form's channel) is reported once, when the announcement is parked,
   and the channel named beside it (CH-R) never. On main every broadcast printed for each channel, and the secondary
   control channel forms that look the channel up for the LCN fallback printed twice. */
static int
run_site_broadcast_reports_once_cases(void) {
    static const report_once_case cases[] = {
        {"implicit secondary CC 0x79", 0, {0x79, 0x02, 0x03, 0x50, 0x01, 0x31, 0x50, 0x02, 0x32}, 2},
        {"explicit secondary CC 0xE9", 0, {0xE9, 0x02, 0x03, 0x50, 0x03, 0x50, 0x04, 0x31}, 1},
        {"bridged explicit secondary CC 0x69", 1, {0x69, 0x02, 0x03, 0x50, 0x05, 0x00, 0x50, 0x06, 0x31}, 1},
        {"adjacent status 0x7C", 0, {0x7C, 0x02, 0xA1, 0x23, 0x04, 0x05, 0x50, 0x07, 0x01}, 1},
        {"adjacent status extended 0xFC, CH-R only",
         0,
         {0xFC, 0x02, 0xA1, 0x23, 0x04, 0x06, 0x10, 0x0A, 0x50, 0x08, 0x01},
         0},
        {"adjacent status extended 0xFC", 0, {0xFC, 0x02, 0xA1, 0x23, 0x04, 0x07, 0x50, 0x09, 0x50, 0x0A, 0x01}, 1},
        {"adjacent status extended explicit 0xFE",
         0,
         {0xFE, 0x0F, 0x02, 0xA1, 0x23, 0x04, 0x08, 0x50, 0x0B, 0x50, 0x0C, 0x01, 0xAB, 0xCD, 0xE0},
         1},
    };
    int rc = 0;
    char tag[128];
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    if (!opts) {
        return 1;
    }
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const report_once_case* c = &cases[i];
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (!state) {
            free(opts);
            return 1;
        }
        DSD_MEMSET(opts, 0, sizeof(*opts));
        opts->verbose = 2; /* the decoder's default */
        state->p2_is_lcch = 1;
        state->p2_wacn = 0xABCDE;
        state->p2_sysid = 0x123;
        state->p2_rfssid = 2;
        state->p2_siteid = 3;
        state->p25_iden_fdma[1].chan_type = 1;
        state->p25_iden_fdma[1].chan_spac = 100;
        state->p25_iden_fdma[1].base_freq = 851000000 / 5;
        state->p25_iden_fdma[1].populated = 1;
        state->p25_chan_tdma_explicit[1] = 1;

        int lines = 0;
        for (int repeat = 0; repeat < 3; repeat++) {
            unsigned long long int mac[24] = {0};
            mac[0] = c->bridged ? 0x07 : 0x00;
            for (size_t k = 0; k < sizeof c->mac; k++) {
                mac[1 + k] = c->mac[k];
            }
            DSD_SNPRINTF(tag, sizeof tag, "%s: decoded", c->name);
            rc |= expect_eq_long(tag, decode_capturing(opts, state, mac, c->bridged), 0);
            lines += count_in_vpdu_out("missing iden 5");
        }
        DSD_SNPRINTF(tag, sizeof tag, "%s: lines for a channel that does not resolve, over three broadcasts", c->name);
        rc |= expect_eq_long(tag, lines, c->want_lines);
        dsd_state_ext_free_all(state);
        free(state);
    }
    free(opts);
    return rc;
}

typedef struct {
    const char* name;
    unsigned char mac[16]; /* from MAC[1], the opcode */
    uint16_t channels[2];  /* the channels it names on identifier 1 (0: one only) */
} unlearned_case;

/* A system broadcast names its channels ahead of the "CRC failed; not applied" gate. One that failed its CRC (kept
   under -F) still prints, but the channel map learns no row from it; the same octets with a good CRC learn them. */
static int
run_failed_crc_broadcast_learns_no_row_cases(void) {
    static const unlearned_case cases[] = {
        {"implicit secondary CC 0x79", {0x79, 0x01, 0x01, 0x10, 0x20, 0x31, 0x10, 0x21, 0x32}, {0x1020, 0x1021}},
        {"RFSS status 0x7A", {0x7A, 0x05, 0x01, 0x23, 0x01, 0x01, 0x10, 0x22, 0x70}, {0x1022, 0}},
        {"RFSS status explicit 0xFA",
         {0xFA, 0x05, 0x01, 0x23, 0x01, 0x01, 0x10, 0x23, 0x10, 0x24, 0x70},
         {0x1023, 0x1024}},
        {"explicit secondary CC 0xE9", {0xE9, 0x01, 0x01, 0x10, 0x25, 0x10, 0x26, 0x31}, {0x1025, 0x1026}},
        {"network status 0x7B", {0x7B, 0x05, 0xAB, 0xCD, 0xE1, 0x23, 0x10, 0x27, 0x70, 0x02, 0x93}, {0x1027, 0}},
        {"network status extended 0xFB",
         {0xFB, 0x05, 0xAB, 0xCD, 0xE1, 0x23, 0x10, 0x28, 0x10, 0x29, 0x70, 0x02, 0x93},
         {0x1028, 0x1029}},
        {"adjacent status extended 0xFC",
         {0xFC, 0x02, 0xA1, 0x23, 0x04, 0x05, 0x10, 0x2A, 0x10, 0x2B, 0x01},
         {0x102A, 0x102B}},
        {"adjacent status extended explicit 0xFE",
         {0xFE, 0x0F, 0x02, 0xA1, 0x23, 0x04, 0x05, 0x10, 0x2C, 0x10, 0x2D, 0x01, 0xAB, 0xCD, 0xE0},
         {0x102C, 0x102D}},
    };
    int rc = 0;
    char tag[128];
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    if (!opts) {
        return 1;
    }
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const unlearned_case* c = &cases[i];
        for (int crc_ok = 0; crc_ok < 2; crc_ok++) {
            dsd_state* state = failed_crc_seed_state(opts, 1);
            if (!state) {
                free(opts);
                return 1;
            }
            unsigned char mac[24] = {0};
            DSD_MEMCPY(&mac[1], c->mac, sizeof c->mac);
            failed_crc_process(opts, state, mac, crc_ok);
            for (int k = 0; k < 2 && c->channels[k] != 0; k++) {
                const long row = state->trunk_chan_map[c->channels[k]];
                if (crc_ok) {
                    DSD_SNPRINTF(tag, sizeof tag, "%s: a good CRC learns %04X", c->name, c->channels[k]);
                    rc |= expect_true(tag, row > 0);
                } else {
                    DSD_SNPRINTF(tag, sizeof tag, "%s: a failed CRC learns no row for %04X", c->name, c->channels[k]);
                    rc |= expect_eq_long(tag, row, 0);
                }
            }
            if (!crc_ok) {
                DSD_SNPRINTF(tag, sizeof tag, "%s: a failed CRC leaves the channel map empty", c->name);
                rc |= expect_eq_long(tag, state->trunk_chan_map_used_count, 0);
            }
            failed_crc_free_state(state);
        }
    }
    free(opts);
    return rc;
}

/* The 16-bit Status field is User Status in its first octet, Unit Status in its second (TIA-102.AABC-D §2.3.29), on
   every Status Update form. The extended LCCH (0xD9) form is pinned in run_standard_mac_multifragment_cases(), the
   MBT in P25_MBT_DECODE, the inbound TSBK in P25_P1_TSBK_HANDLERS. */
static int
test_status_user_then_unit(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof opts);

    /* TSBK 0x18: Status octets 2-3, Target 4-6, Source 7-9. */
    DSD_MEMSET(&state, 0, sizeof state);
    MAC[0] = 0x07;
    MAC[1] = 0x58;
    MAC[2] = 0xA1;
    MAC[3] = 0x0B;
    put_u24_ull(MAC, 4, 0x000064);
    put_u24_ull(MAC, 7, 0x0000C8);
    rc |= expect_true("p1 status decoded", decode_capturing(&opts, &state, MAC, 1) == 0);
    rc |= expect_contains("p1 status text", g_vpdu_out, "Target [100] Source [200] User [A1] Unit [0B]");
    rc |= expect_contains("p1 status notice", recent_notice(&state, 0U), "User: A1 Unit: 0B");
    dsd_state_ext_free_all(&state);

    /* Phase 2 0x58 (TIA-102.BBAD-A §3.41 Fig 91): length octet 2, Status 3-4, Target 5-7, Source 8-10. */
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0x58;
    MAC[2] = 0x0A;
    MAC[3] = 0xA2;
    MAC[4] = 0x0C;
    put_u24_ull(MAC, 5, 0x000064);
    put_u24_ull(MAC, 8, 0x0000C8);
    rc |= expect_true("p2 status decoded", decode_capturing(&opts, &state, MAC, 0) == 0);
    rc |= expect_contains("p2 status text", g_vpdu_out, "Target [100] Source [200] User [A2] Unit [0C]");
    rc |= expect_contains("p2 status notice", recent_notice(&state, 0U), "User: A2 Unit: 0C");
    dsd_state_ext_free_all(&state);

    /* Phase 2 0xD8 (Fig 92): Status 3-4, Target 5-7, Source SUID 8-14. */
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xD8;
    MAC[2] = 0x0E;
    MAC[3] = 0xA3;
    MAC[4] = 0x0D;
    put_u24_ull(MAC, 5, 0x000064);
    put_fqid_tail_ull(MAC, 8, 0xBEE00, 0x123, 0x0000C8);
    rc |= expect_true("p2 extended status decoded", decode_capturing(&opts, &state, MAC, 0) == 0);
    rc |= expect_contains("p2 extended status text", g_vpdu_out, "User [A3] Unit [0D]");
    rc |= expect_contains("p2 extended status notice", recent_notice(&state, 0U), "User: A3 Unit: 0D");
    dsd_state_ext_free_all(&state);
    return rc;
}

/* An Extended Function operand with bit 7 set is the acknowledgement of the command in its low bits
   (TIA-102.AABC-D §2.3.15 Table 2.3.15-1): every form that names a class $00 command names its ACK too. */
static int
test_ext_forms_ack_label(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof opts);

    /* TSBK 0x24 Extended Function Command: Class 2, Operand 3, Argument 4-6, Target 7-9. */
    DSD_MEMSET(&state, 0, sizeof state);
    MAC[0] = 0x07;
    MAC[1] = 0x64;
    MAC[2] = 0x00;
    MAC[3] = 0xFF;
    put_u24_ull(MAC, 7, 0x000064);
    rc |= expect_true("0x64 decoded", decode_capturing(&opts, &state, MAC, 1) == 0);
    rc |= expect_contains("0x64 ack", g_vpdu_out, "Radio Inhibit Ack;");
    dsd_state_ext_free_all(&state);

    /* Phase 2 0xE4 Extended VCH and 0xE5 Extended LCCH: length 2, Function (class, operand) 3-4, Argument 5-7,
       Target 8-10, source SUID after it. */
    static const int forms[] = {0xE4, 0xE5};
    for (int i = 0; i < 2; i++) {
        DSD_MEMSET(&state, 0, sizeof state);
        DSD_MEMSET(MAC, 0, sizeof MAC);
        MAC[1] = (unsigned long long int)forms[i];
        MAC[2] = 0x0E;
        MAC[3] = 0x00;
        MAC[4] = 0xFD;
        put_u24_ull(MAC, 8, 0x000064);
        rc |= expect_true("extended form decoded", decode_capturing(&opts, &state, MAC, 0) == 0);
        rc |= expect_contains("extended form ack", g_vpdu_out, "Radio Detach Ack");
        dsd_state_ext_free_all(&state);
    }

    /* The command itself keeps its plain label, and a reserved operand never reads as an ACK. */
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xE4;
    MAC[2] = 0x0E;
    MAC[4] = 0x7E;
    rc |= expect_true("extended command decoded", decode_capturing(&opts, &state, MAC, 0) == 0);
    rc |= expect_contains("extended command label", g_vpdu_out, "Radio Uninhibit");
    rc |= expect_lacks("extended command not ack", g_vpdu_out, "Uninhibit Ack");
    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&state, 0, sizeof state);
    MAC[4] = 0x81;
    rc |= expect_true("reserved operand decoded", decode_capturing(&opts, &state, MAC, 0) == 0);
    rc |= expect_contains("reserved operand label", g_vpdu_out, "Reserved");
    rc |= expect_lacks("reserved operand not ack", g_vpdu_out, "Ack");
    dsd_state_ext_free_all(&state);

    /* Motorola 0x84 (MFID 0x90, length octet 3): the standard fields one octet later. */
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0x84;
    MAC[2] = 0x90;
    MAC[3] = 0x0B;
    MAC[4] = 0x00;
    MAC[5] = 0x80;
    put_u24_ull(MAC, 9, 0x000064);
    rc |= expect_true("motorola form decoded", decode_capturing(&opts, &state, MAC, 0) == 0);
    rc |= expect_contains("motorola form ack", g_vpdu_out, "Radio Check Ack");
    dsd_state_ext_free_all(&state);
    return rc;
}

/* TSBK 0x1D Radio Unit Monitor Command (TIA-102.AABC-D §6.2.24.1): TX Time octet 2, SM bit 7 and TX Multiplier bits
   1-0 of octet 3, Source Address 4-6, Target Address 7-9. It is current in Phase 1; only its Phase 2 opcode 0x5D is
   obsolete. */
static int
test_tsbk_0x1d_rum_fields(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    MAC[0] = 0x07;
    MAC[1] = 0x5D;
    MAC[2] = 0x05;
    MAC[3] = 0x82;
    put_u24_ull(MAC, 4, 0x000064);
    put_u24_ull(MAC, 7, 0x0000C8);
    rc |= expect_true("0x1D decoded", decode_capturing(&opts, &state, MAC, 1) == 0);
    rc |= expect_contains("0x1D fields", g_vpdu_out, "Target [200] Source [100] Time [5] Mult [2] Silent");
    rc |= expect_lacks("0x1D not obsolete", g_vpdu_out, "Obsolete");
    rc |= expect_contains("0x1D notice", recent_notice(&state, 0U), "RUM Target: 200 Source: 100 Time: 5 Mult: 2");
    dsd_state_ext_free_all(&state);

    /* The Phase 2 0x5D stays the obsolete form. */
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0x5D;
    rc |= expect_true("0x5D decoded", decode_capturing(&opts, &state, MAC, 0) == 0);
    rc |= expect_contains("0x5D obsolete", g_vpdu_out, "Radio Unit Monitor Command - Obsolete");
    dsd_state_ext_free_all(&state);
    return rc;
}

/* TSBK 0x2E Authentication Command (TIA-102.AABC-D §6.2.3): octet 2 reserved, target SUID octets 3-9. */
static int
test_tsbk_0x2e_auth_cmd(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    MAC[0] = 0x07;
    MAC[1] = 0x6E;
    put_fqid_tail_ull(MAC, 3, 0xBEE00, 0x123, 0x00ABCD);
    rc |= expect_true("0x2E decoded", decode_capturing(&opts, &state, MAC, 1) == 0);
    rc |= expect_contains("0x2E label", g_vpdu_out, "Authentication Command (obsolete)");
    rc |= expect_contains("0x2E target", g_vpdu_out, "Target [BEE00:123.43981]");
    dsd_state_ext_free_all(&state);
    return rc;
}

/* The SNDCP Data Channel Grant prints its Data Service Options decoded (TIA-102.AABC-D §2.3.12), on the Phase 2 MAC
   (TIA-102.BBAD-A Fig. 50) and the bridged Phase 1 OSP 0x14 alike: DSO octet 2, CHAN-T 3-4, CHAN-R 5-6, Target 7-9. */
static int
test_sndcp_grant_prints_dso(void) {
    int rc = 0;
    for (int bridged = 0; bridged < 2; bridged++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (opts == NULL || state == NULL) {
            free(state);
            free(opts);
            return 1;
        }
        unsigned long long int MAC[24] = {0};
        MAC[0] = bridged ? 0x07 : 0x00;
        MAC[1] = 0x54;
        MAC[2] = 0x52; // protected packet, NSAPI 2
        MAC[3] = 0x10;
        MAC[4] = 0x0A;
        MAC[5] = 0x10;
        MAC[6] = 0x0B;
        put_u24_ull(MAC, 7, 0x000064);
        rc |= expect_true("0x54 decoded", decode_capturing(opts, state, MAC, bridged) == 0);
        rc |= expect_contains(bridged ? "p1 0x14 dso" : "p2 0x54 dso", g_vpdu_out,
                              "DSO: 52; CHAN-T: 100A; CHAN-R: 100B; Target: 100; [Protected Packet NSAPI 2]");
        dsd_state_ext_free_all(state);
        free(state);
        free(opts);
    }
    return rc;
}

static int
run_cases(void) {
    int rc = 0;

    rc |= test_status_user_then_unit();
    rc |= test_sndcp_grant_prints_dso();
    rc |= test_ext_forms_ack_label();
    rc |= test_tsbk_0x1d_rum_fields();
    rc |= test_tsbk_0x2e_auth_cmd();

    // Case 1: SACCH, PTT opcode (0x01) with basic header → JSON emits summary "PTT"
    {
        unsigned char mac[24];
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0x01; // PTT
        mac[2] = 0x00; // standard MFID
        p25_test_process_mac_vpdu_ex(1 /*SACCH*/, mac, 24, 0, 0);
    }

    // Case 2: FACCH, IDLE opcode (0x03)
    {
        unsigned char mac[24];
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[0] = 1;    // header-present hint
        mac[1] = 0x03; // IDLE
        mac[2] = 0x00;
        p25_test_process_mac_vpdu_ex(0 /*FACCH*/, mac, 24, 0, 0);
    }

    // Case 3: Unknown opcode with no header (no MCO) to trigger unknown-length path
    // Use opcode 0x07 (reserved), MFID 0x00; MAC[0]==0 (no header) so table=0, MCO skip → unknown length warning path.
    {
        unsigned char mac[24];
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0x07; // reserved/unknown
        mac[2] = 0x00; // standard MFID
        p25_test_process_mac_vpdu_ex(0 /*FACCH*/, mac, 24, /*is_lcch*/ 0, /*slot*/ 0);
    }

    // Case 4: LCCH label with SIGNAL opcode to exercise LCCH gating inside VPDU
    {
        unsigned char mac[24];
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0x00; // SIGNAL
        mac[2] = 0x00;
        p25_test_process_mac_vpdu_ex(0 /*FACCH*/, mac, 24, /*is_lcch*/ 1, /*slot*/ 1);
    }

    // Case 5: native Phase 2 SCCB explicit (0xE9) exposes one downlink channel.
    {
        unsigned char mac[24];
        long freqs[4] = {0};
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0xE9;
        mac[2] = 0x02; // RFSS
        mac[3] = 0x03; // SITE
        mac[4] = 0x10; // CHAN-T 0x100A
        mac[5] = 0x0A;
        mac[6] = 0x10; // CHAN-R 0x1005 (uplink)
        mac[7] = 0x05;
        mac[8] = 0x01; // service class

        int count = run_sccb_candidate_case(mac, 0, 0, freqs, 4, NULL, NULL, NULL, NULL, 0);
        rc |= expect_eq_long("p2_sccb_explicit_count", count, 1);
        rc |= expect_eq_long("p2_sccb_explicit_downlink", freqs[0], 851000000 + 10 * 100 * 125);
    }

    // Case 6: native Phase 2 SCCB implicit (0x79) exposes both channel slots when B is valid.
    {
        unsigned char mac[24];
        long freqs[4] = {0};
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0x79;
        mac[2] = 0x02; // RFSS
        mac[3] = 0x03; // SITE
        mac[4] = 0x10; // CHAN1 0x100A
        mac[5] = 0x0A;
        mac[6] = 0x01; // service class 1
        mac[7] = 0x10; // CHAN2 0x1005
        mac[8] = 0x05;
        mac[9] = 0x01; // service class 2 marks channel B present

        int count = run_sccb_candidate_case(mac, 0, 0, freqs, 4, NULL, NULL, NULL, NULL, 0);
        rc |= expect_eq_long("p2_sccb_implicit_count", count, 2);
        rc |= expect_eq_long("p2_sccb_implicit_ch1", freqs[0], 851000000 + 10 * 100 * 125);
        rc |= expect_eq_long("p2_sccb_implicit_ch2", freqs[1], 851000000 + 5 * 100 * 125);
    }

    // Case 7: P1-bridged SCCB explicit (0x69) also exposes one downlink channel.
    {
        unsigned char mac[24];
        long freqs[4] = {0};
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[0] = 0x07; // P1 TSBK bridge marker used by this decoder path
        mac[1] = 0x69;
        mac[2] = 0x02; // RFSS
        mac[3] = 0x03; // SITE
        mac[4] = 0x10; // CHAN-T 0x100A
        mac[5] = 0x0A;
        mac[6] = 0x00; // reserved
        mac[7] = 0x10; // CHAN-R 0x1005 (uplink)
        mac[8] = 0x05;
        mac[9] = 0x01; // service class

        int count = run_sccb_tsbk_candidate_case(mac, 0, 0, freqs, 4, NULL, NULL, NULL, NULL, 0);
        rc |= expect_eq_long("p1_bridge_sccb_explicit_count", count, 1);
        rc |= expect_eq_long("p1_bridge_sccb_explicit_downlink", freqs[0], 851000000 + 10 * 100 * 125);
    }

    // Case 8: P1-bridged SCCB implicit: a service class of $00 marks channel B not valid (TIA-102.AABC-D 6.2.16).
    for (int ssc_b = 0; ssc_b <= 1; ssc_b++) {
        unsigned char mac[24];
        long freqs[4] = {0};
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[0] = 0x07;
        mac[1] = 0x79;
        mac[2] = 0x02; // RFSS
        mac[3] = 0x03; // SITE
        mac[4] = 0x10; // CHAN1 0x100A
        mac[5] = 0x0A;
        mac[6] = 0x01; // SSC A
        mac[7] = 0x10; // CHAN2 0x1005
        mac[8] = 0x05;
        mac[9] = (unsigned char)ssc_b; // SSC B

        int count = run_sccb_tsbk_candidate_case(mac, 0, 0, freqs, 4, NULL, NULL, NULL, NULL, 0);
        rc |= expect_eq_long(ssc_b ? "p1_bridge_sccb_implicit_ssc_count" : "p1_bridge_sccb_implicit_zero_ssc_count",
                             count, ssc_b ? 2 : 1);
        rc |= expect_eq_long("p1_bridge_sccb_implicit_ch1", freqs[0], 851000000 + 10 * 100 * 125);
        rc |= expect_eq_long(ssc_b ? "p1_bridge_sccb_implicit_ch2" : "p1_bridge_sccb_implicit_zero_ssc_no_ch2",
                             freqs[1], ssc_b ? 851000000 + 5 * 100 * 125 : 0);
    }

    // Case 8b: the same rule for channel A; channel B 0x0000 with a service class is IDEN 0 channel 0.
    {
        unsigned char mac[24];
        long freqs[4] = {0};
        int lcn_count = 0;
        long lcn_freqs[3] = {0};
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[0] = 0x07;
        mac[1] = 0x79;
        mac[2] = 0x02; // RFSS
        mac[3] = 0x03; // SITE
        mac[4] = 0x10; // CHAN1 0x100A
        mac[5] = 0x0A;
        mac[6] = 0x00; // SSC A $00: not valid
        mac[7] = 0x00; // CHAN2 0x0000
        mac[8] = 0x00;
        mac[9] = 0x01; // SSC B

        g_sccb_seed_iden0 = 1;
        int count = run_sccb_tsbk_candidate_case(mac, 0, 0, freqs, 4, NULL, NULL, &lcn_count, lcn_freqs, 3);
        g_sccb_seed_iden0 = 0;
        rc |= expect_eq_long("p1_bridge_sccb_implicit_zero_ssc_a_count", count, 1);
        rc |= expect_eq_long("p1_bridge_sccb_implicit_channel_zero_b", freqs[0], 851000000);
        rc |= expect_true("p1_bridge_sccb_implicit_zero_ssc_a_not_seeded",
                          lcn_freqs[1] != 851000000 + 10 * 100 * 125 && lcn_freqs[2] != 851000000 + 10 * 100 * 125);
    }

    // Case 8c: neither set valid; the RFSS and site octets still fill in the site.
    {
        unsigned char mac[24];
        long freqs[4] = {0};
        int rfss = -1;
        int site = -1;
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[0] = 0x07;
        mac[1] = 0x79;
        mac[2] = 0x02; // RFSS
        mac[3] = 0x03; // SITE
        mac[4] = 0x10; // CHAN1 0x100A, SSC A $00
        mac[5] = 0x0A;
        mac[7] = 0x10; // CHAN2 0x1005, SSC B $00
        mac[8] = 0x05;
        int count = run_sccb_tsbk_candidate_case(mac, 0, 0, freqs, 4, &rfss, &site, NULL, NULL, 0);
        rc |= expect_eq_long("p1_bridge_sccb_implicit_no_valid_set_count", count, 0);
        rc |= expect_eq_long("p1_bridge_sccb_implicit_no_valid_set_rfss", rfss, 2);
        rc |= expect_eq_long("p1_bridge_sccb_implicit_no_valid_set_site", site, 3);
    }

    rc |= run_bridged_sccb_explicit_layout_case();
    rc |= run_sndcp_announcement_autonomous_access_case();
    rc |= run_bridged_sccb_zero_channel_b_case();
    /* A long imported map survives an SCCB-Explicit broadcast intact; a learned list is only
     * ever extended, never truncated to the two slots this writer knows about. */
    rc |= run_sccb_explicit_scan_list_case(1, 200, "sccb_explicit_imported");
    rc |= run_sccb_explicit_scan_list_case(0, 5, "sccb_explicit_learned");
    rc |= run_native_sccb_zero_channel_b_case();

    // Case 9: SCCB candidates are site-scoped when current RFSS/SITE are known.
    {
        unsigned char mac[24];
        long freqs[4] = {0};
        int rfss_after = 0;
        int site_after = 0;
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0xE9;
        mac[2] = 0x02;
        mac[3] = 0x03;
        mac[4] = 0x10;
        mac[5] = 0x0A;
        mac[6] = 0x10;
        mac[7] = 0x05;
        mac[8] = 0x01;

        int count = run_sccb_candidate_case(mac, 0x63, 0x63, freqs, 4, &rfss_after, &site_after, NULL, NULL, 0);
        rc |= expect_eq_long("p2_sccb_explicit_foreign_site_count", count, 0);
        rc |= expect_eq_long("p2_sccb_explicit_foreign_rfss_preserved", rfss_after, 0x63);
        rc |= expect_eq_long("p2_sccb_explicit_foreign_site_preserved", site_after, 0x63);
    }

    // Case 10: foreign-site bridged SCCB must not seed fallback LCN rotation.
    {
        unsigned char mac[24];
        long freqs[4] = {0};
        int lcn_count = -1;
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[0] = 0x07;
        mac[1] = 0x69;
        mac[2] = 0x02;
        mac[3] = 0x03;
        mac[4] = 0x10;
        mac[5] = 0x0A;
        mac[6] = 0x00;
        mac[7] = 0x10;
        mac[8] = 0x05;
        mac[9] = 0x01;

        int count = run_sccb_tsbk_candidate_case(mac, 0x63, 0x63, freqs, 4, NULL, NULL, &lcn_count, NULL, 0);
        rc |= expect_eq_long("p1_bridge_sccb_foreign_site_count", count, 0);
        rc |= expect_eq_long("p1_bridge_sccb_foreign_lcn_count", lcn_count, 0);
    }

    // Case 11: adjacent-site status remains neighbor/display data only. It
    // must not become a CC hunt candidate, matching OP25's rotation behavior.
    {
        unsigned char mac[24];
        long freqs[4] = {0};
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0x7C; // Adjacent Status Broadcast, abbreviated
        mac[2] = 0x01; // LRA
        mac[3] = 0x21; // CFVA=2 (valid/current), SYSID hi nibble=1
        mac[4] = 0x23; // SYSID low
        mac[5] = 0x04; // RFSS
        mac[6] = 0x05; // SITE
        mac[7] = 0x10; // CHAN-T 0x100A
        mac[8] = 0x0A;
        mac[9] = 0x01; // service class

        int count = run_sccb_candidate_case(mac, 0, 0, freqs, 4, NULL, NULL, NULL, NULL, 0);
        rc |= expect_eq_long("p2_adjacent_not_candidate", count, 0);
    }

    rc |= run_p1_bridged_adjacent_system_id_case();

    // Case 12: native Phase 2 SCCB implicit keeps a resolved second secondary
    // CC in fallback rotation even when the first channel's IDEN is unknown.
    {
        unsigned char mac[24];
        long freqs[4] = {0};
        long lcn_freqs[3] = {0};
        int lcn_count = -1;
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0x79;
        mac[2] = 0x02;
        mac[3] = 0x03;
        mac[4] = 0x20; // CHAN1 0x200A uses unknown IDEN 2
        mac[5] = 0x0A;
        mac[6] = 0x01;
        mac[7] = 0x10; // CHAN2 0x1005 uses known IDEN 1
        mac[8] = 0x05;
        mac[9] = 0x01;

        int count = run_sccb_candidate_case(mac, 0, 0, freqs, 4, NULL, NULL, &lcn_count, lcn_freqs, 3);
        rc |= expect_eq_long("p2_sccb_implicit_partial_iden_count", count, 1);
        rc |= expect_eq_long("p2_sccb_implicit_partial_iden_ch2", freqs[0], 851000000 + 5 * 100 * 125);
        rc |= expect_eq_long("p2_sccb_implicit_partial_iden_lcn_count", lcn_count, 2);
        rc |= expect_eq_long("p2_sccb_implicit_partial_iden_lcn_ch2", lcn_freqs[1], 851000000 + 5 * 100 * 125);
    }

    // Case 13: a full persisted cache loaded during SCCB handling must not
    // evict the freshly validated current-site SCCB candidate.
    rc |= run_deferred_sccb_resolution_case();
    rc |= run_deferred_adjacent_wacn_resolution_case();
    rc |= run_sccb_full_cache_preservation_case();
    rc |= run_failed_crc_system_broadcast_cases();
    rc |= run_nsb_patch_owner_cases();
    rc |= run_failed_crc_sccb_case();
    rc |= run_failed_crc_status_broadcast_cases();
    rc |= run_site_broadcast_reports_once_cases();
    rc |= run_failed_crc_broadcast_learns_no_row_cases();

    rc |= test_lcch_voice_user_does_not_reopen_call();
    rc |= test_hangtime_sourced_voice_user_does_not_reopen_call();
    rc |= test_signal_voice_user_acts_on_the_open_call_only();
    rc |= test_voice_user_protocol_change_opens_call();
    rc |= test_source_less_conventional_voice_user_requires_matching_end();

    // Case 14: extended private voice (0x22) names the talker by its working source address; the SUID after it is the
    // radio's home identity, never the source (issue #800).
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        state.currentslot = 0;

        MAC[1] = 0x22;
        MAC[2] = 0x00; // SVC
        MAC[3] = 0x01;
        MAC[4] = 0x23;
        MAC[5] = 0x45; // target
        MAC[6] = 0x01;
        MAC[7] = 0x02;
        MAC[8] = 0x03; // working source address
        MAC[9] = 0x10;
        MAC[10] = 0x20;
        MAC[11] = 0x30;
        MAC[12] = 0x40;
        MAC[13] = 0xAA;
        MAC[14] = 0xBB;
        MAC[15] = 0xCC; // SUID unit ID: the home identity

        process_MAC_VPDU(&opts, &state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC);
        dsd_call_snapshot call = {0};
        rc |= expect_true("p2_private_ext canonical call", dsd_call_state_get(&state, 0U, &call) > 0);
        rc |= expect_eq_long("p2_private_ext_target", (long)call.ota_target_id, 0x012345);
        rc |= expect_eq_long("p2_private_ext_working_source", (long)call.ota_source_id, 0x010203);
        rc |= expect_eq_long("p2_private_ext_kind", (long)call.kind, DSD_CALL_KIND_PRIVATE_VOICE);
        dsd_state_ext_free_all(&state);

        dsd_state_ext_free_all(&state);
    }

    rc |= run_tdma_paging_and_sndcp_metadata_cases();
    rc |= run_standard_mac_supplemental_display_cases();
    rc |= run_standard_mac_unit_to_unit_extended_cases();
    rc |= run_group_affiliation_response_extended_case();
    rc |= run_standard_mac_multifragment_cases();
    rc |= test_lcch_multifragment_grant_through_the_handler();
    rc |= run_vendor_mac_display_only_cases();

    return rc;
}

/* One extended voice user on FACCH as MAC_ACTIVE, its MAC CRC @p crc_ok: group (0x21, TG 0x1234) or unit to unit
   (0x22, target 0x012345), Source Address @p address, Source SUID WACN 0xABCDE, System ID @p sysid, unit @p unit. */
static void
run_extended_voice_user(dsd_opts* opts, dsd_state* state, int group, uint32_t address, uint32_t sysid, uint32_t unit,
                        int crc_ok) {
    unsigned long long int MAC[24] = {0};
    int pos = 1;
    MAC[pos++] = group ? 0x21 : 0x22;
    MAC[pos++] = 0x00; // SVC: clear
    if (!group) {
        MAC[pos++] = 0x01;
    }
    MAC[pos++] = group ? 0x12 : 0x23;
    MAC[pos++] = group ? 0x34 : 0x45;
    MAC[pos++] = (address >> 16) & 0xFFU;
    MAC[pos++] = (address >> 8) & 0xFFU;
    MAC[pos++] = address & 0xFFU;
    MAC[pos++] = 0xAB;
    MAC[pos++] = 0xCD;
    MAC[pos++] = 0xE0 | ((sysid >> 8) & 0x0FU);
    MAC[pos++] = sysid & 0xFFU;
    MAC[pos++] = (unit >> 16) & 0xFFU;
    MAC[pos++] = (unit >> 8) & 0xFFU;
    MAC[pos++] = unit & 0xFFU;
    process_MAC_VPDU_crc(opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC, crc_ok);
}

/* One abbreviated voice user on FACCH as MAC_ACTIVE with a passing CRC: group (0x01, TG 0x1234) or unit to unit (0x02,
   target 0x012345), Source Address @p address. */
static void
run_abbreviated_voice_user(dsd_opts* opts, dsd_state* state, int group, uint32_t address) {
    unsigned long long int MAC[24] = {0};
    int pos = 1;
    MAC[pos++] = group ? 0x01 : 0x02;
    MAC[pos++] = 0x00; // SVC: clear
    if (!group) {
        MAC[pos++] = 0x01;
    }
    MAC[pos++] = group ? 0x12 : 0x23;
    MAC[pos++] = group ? 0x34 : 0x45;
    MAC[pos++] = (address >> 16) & 0xFFU;
    MAC[pos++] = (address >> 8) & 0xFFU;
    MAC[pos++] = address & 0xFFU;
    process_MAC_VPDU_crc(opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC, 1);
}

/* One Motorola Group Regroup Voice Channel User - Extended (MFID90 0xA0, 16 octets) on FACCH as MAC_ACTIVE, its MAC
   CRC @p crc_ok: supergroup 0x1234, Source Address @p address, Source SUID WACN 0xABCDE, System ID 0x2A7, unit
   @p unit. */
static void
run_motorola_regroup_voice_user_declaring(dsd_opts* opts, dsd_state* state, uint32_t address, uint32_t unit, int crc_ok,
                                          unsigned int declared) {
    unsigned long long int MAC[24] = {0};
    int pos = 1;
    MAC[pos++] = 0xA0;
    MAC[pos++] = 0x90;
    MAC[pos++] = declared; // length octet: the octets the structure declares
    MAC[pos++] = 0x00;     // SVC: clear
    MAC[pos++] = 0x12;
    MAC[pos++] = 0x34;
    MAC[pos++] = (address >> 16) & 0xFFU;
    MAC[pos++] = (address >> 8) & 0xFFU;
    MAC[pos++] = address & 0xFFU;
    MAC[pos++] = 0xAB;
    MAC[pos++] = 0xCD;
    MAC[pos++] = 0xE2;
    MAC[pos++] = 0xA7;
    MAC[pos++] = (unit >> 16) & 0xFFU;
    MAC[pos++] = (unit >> 8) & 0xFFU;
    MAC[pos++] = unit & 0xFFU;
    process_MAC_VPDU_crc(opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC, crc_ok);
}

/* As run_motorola_regroup_voice_user_declaring(), with the length octet declaring all 16 octets. */
static void
run_motorola_extended_regroup_voice_user(dsd_opts* opts, dsd_state* state, uint32_t address, uint32_t unit,
                                         int crc_ok) {
    run_motorola_regroup_voice_user_declaring(opts, state, address, unit, crc_ok, 0x10U);
}

/* A roaming radio named by its home SUID alone, then another radio's abbreviated voice user on the same call with no end
   decoded between: the second fills the absent working address without a new call, and its checked working address
   names the talker now. The first radio's home, and the alias its call showed, go. A repeat of the abbreviated voice
   user, and an extended one from the same working address (or with none, naming the same SUID), keep what the call
   then names. */
static int
test_abbreviated_voice_user_replaces_roaming_home(int group) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    int rc = 0;
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);

    run_extended_voice_user(opts, state, group, 0U, 0x2A7U, 1234567U, 1);
    dsd_call_snapshot call = {0};
    rc |= expect_true("p2_roam_abbr roamer's call", dsd_call_state_get(state, 0U, &call) > 0);
    const uint64_t epoch = call.epoch;
    rc |= expect_true("p2_roam_abbr roamer's home", call.source_home.valid == 1U && call.source_home.unit == 1234567U);
    DSD_SNPRINTF(state->generic_talker_alias[0], sizeof state->generic_talker_alias[0], "%s", "ROAMER");

    run_abbreviated_voice_user(opts, state, group, 3002U);
    rc |= expect_true("p2_roam_abbr other radio", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_true("p2_roam_abbr same call", call.epoch == epoch);
    rc |= expect_eq_long("p2_roam_abbr working address", (long)call.ota_source_id, 3002);
    rc |= expect_true("p2_roam_abbr roamer's home dropped", call.source_home.valid == 0U);
    rc |= expect_true("p2_roam_abbr roamer's alias dropped", state->generic_talker_alias[0][0] == '\0');

    /* The same radio with its working address and its home: bound to that working address, kept by its repeats. */
    run_extended_voice_user(opts, state, group, 3002U, 0x2A7U, 7654321U, 1);
    DSD_SNPRINTF(state->generic_talker_alias[0], sizeof state->generic_talker_alias[0], "%s", "WORKING");
    /* The same SUID again with no working address: it names the same radio, so the binding to 3002 stays. */
    run_extended_voice_user(opts, state, group, 0U, 0x2A7U, 7654321U, 1);
    rc |= expect_true("p2_roam_abbr addressless repeat", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_true("p2_roam_abbr addressless repeat keeps the binding", call.source_home.source == 3002U);
    run_abbreviated_voice_user(opts, state, group, 3002U);
    rc |= expect_true("p2_roam_abbr repeat", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_true("p2_roam_abbr home named with the working address kept", call.source_home.valid == 1U
                                                                                   && call.source_home.unit == 7654321U
                                                                                   && call.source_home.source == 3002U);
    rc |= expect_true("p2_roam_abbr its alias kept", strcmp(state->generic_talker_alias[0], "WORKING") == 0);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* The Motorola extended supergroup voice user (MFID90 0xA0) carries the talker's Source SUID after its working address,
   as the standard extended forms do: the call records it as the talker's home identity, from a MAC whose CRC passed
   only, and another radio's home there drops the earlier radio's alias. */
static int
test_motorola_extended_regroup_voice_user_home(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    int rc = 0;
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);

    run_motorola_extended_regroup_voice_user(opts, state, 3002U, 1234567U, 0);
    dsd_call_snapshot call = {0};
    rc |= expect_true("p2_moto_ext crc-failed call", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_true("p2_moto_ext crc-failed MAC names no home", call.source_home.valid == 0U);
    /* A structure that declares nine octets: the octets after them are another message, never the SUID. */
    run_motorola_regroup_voice_user_declaring(opts, state, 3002U, 1234567U, 1, 0x09U);
    rc |= expect_true("p2_moto_ext short call", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_true("p2_moto_ext short structure names no home", call.source_home.valid == 0U);

    run_motorola_extended_regroup_voice_user(opts, state, 3002U, 1234567U, 1);
    rc |= expect_true("p2_moto_ext call", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_eq_long("p2_moto_ext supergroup", (long)call.ota_target_id, 0x1234);
    rc |= expect_eq_long("p2_moto_ext working address", (long)call.ota_source_id, 3002);
    rc |= expect_true("p2_moto_ext home recorded", call.source_home.valid == 1U && call.source_home.unit == 1234567U
                                                       && call.source_home.wacn == 0xABCDEU
                                                       && call.source_home.sysid == 0x2A7U
                                                       && call.source_home.source == 3002U);

    DSD_SNPRINTF(state->generic_talker_alias[0], sizeof state->generic_talker_alias[0], "%s", "FIRSTRADIO");
    run_motorola_extended_regroup_voice_user(opts, state, 3002U, 7654321U, 1);
    rc |= expect_true("p2_moto_ext other home", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_true("p2_moto_ext other radio's home", call.source_home.unit == 7654321U);
    rc |= expect_true("p2_moto_ext first radio's alias dropped", state->generic_talker_alias[0][0] == '\0');

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A Motorola 0xA0 that declares six octets after an eleven-octet message on FACCH: the segments end it at octet 17,
   the end of the message area, but its working address would sit at octets 18-20 (CRC and padding). A length the
   decoder does not know names no group or source, so no call opens and no affiliation is recorded. */
static int
test_motorola_regroup_of_unknown_length_names_no_call(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    int rc = 0;
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);
    unsigned long long int MAC[24] = {0};
    MAC[1] = 0xBF; /* a Motorola message declaring eleven octets */
    MAC[2] = 0x90;
    MAC[3] = 0x0B;
    MAC[12] = 0xA0;
    MAC[13] = 0x90;
    MAC[14] = 0x06; /* declares six octets */
    MAC[15] = 0x00; /* SVC: clear */
    MAC[16] = 0x12;
    MAC[17] = 0x34; /* supergroup 0x1234 */
    MAC[18] = 0x00;
    MAC[19] = 0x0B;
    MAC[20] = 0xBA; /* past the message area */
    const int ga_before = state->p25_ga_count;
    const int patches_before = state->p25_patch_count;
    process_MAC_VPDU_crc(opts, state, 0 /* FACCH */, P25_MAC_PDU_ACTIVE, MAC, 1);
    dsd_call_snapshot call = {0};
    const int have = dsd_call_state_get(state, 0U, &call) > 0;
    rc |= expect_true("p2_moto_short opens no voice call", !have || call.phase != DSD_CALL_PHASE_ACTIVE);
    rc |= expect_eq_long("p2_moto_short records no affiliation", (long)state->p25_ga_count, (long)ga_before);
    rc |= expect_eq_long("p2_moto_short records no patch", (long)state->p25_patch_count, (long)patches_before);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A roaming radio's extended voice user with Source Address 0 names it by its home SUID alone (an L3Harris site does).
   The call records that home identity for display (`unit@system`) and alias matching only: its source stays the working
   address, 0, so no local list, boundary or identity record takes a home unit ID for a local radio (issue #800). A
   MAC whose CRC failed records none. */
static int
test_roaming_radio_home_identity(int group) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    int rc = 0;
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);

    run_extended_voice_user(opts, state, group, 0U, 0x2A7U, 1234567U, 0);
    dsd_call_snapshot call = {0};
    char text[24];
    rc |= expect_true("p2_roam crc-failed call", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_true("p2_roam crc-failed MAC names no home", call.source_home.valid == 0U);
    dsd_state_ext_free_all(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);

    run_extended_voice_user(opts, state, group, 0U, 0x2A7U, 1234567U, 1);
    rc |= expect_true("p2_roam call", dsd_call_state_get(state, 0U, &call) > 0);
    const uint64_t epoch = call.epoch;
    rc |= expect_eq_long("p2_roam target", (long)call.ota_target_id, group ? 0x1234 : 0x012345);
    rc |= expect_eq_long("p2_roam no working address", (long)call.ota_source_id, 0);
    rc |= expect_true("p2_roam no source text", call.source_text[0] == '\0');
    rc |= expect_true("p2_roam home recorded", call.source_home.valid == 1U && call.source_home.unit == 1234567U
                                                   && call.source_home.wacn == 0xABCDEU
                                                   && call.source_home.sysid == 0x2A7U);
    rc |= expect_true("p2_roam shown as unit@system", dsd_call_state_format_home_source(&call, text, sizeof text) == 1
                                                          && strcmp(text, "1234567@2A7") == 0);
    rc |= expect_eq_long("p2_roam no identity source", (long)p25_sm_get_ctx()->slots[0].published.source, 0);

    run_extended_voice_user(opts, state, group, 3002U, 0x2A7U, 1234567U, 1);
    rc |= expect_true("p2_roam working address", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_eq_long("p2_roam working address keeps the call", (long)(call.epoch == epoch), 1);
    rc |= expect_eq_long("p2_roam working address source", (long)call.ota_source_id, 3002);
    rc |=
        expect_true("p2_roam checked working address is learnable", dsd_call_state_source_learnable(state, &call) == 1);
    rc |= expect_true("p2_roam working address shown, not home",
                      dsd_call_state_format_home_source(&call, text, sizeof text) == 0);

    /* Another roaming radio on the same call (no end decoded): its home replaces the first, whose alias goes. */
    DSD_SNPRINTF(state->generic_talker_alias[0], sizeof state->generic_talker_alias[0], "%s", "FIRSTRADIO");
    run_extended_voice_user(opts, state, group, 0U, 0x2A7U, 7654321U, 1);
    rc |= expect_true("p2_roam other radio", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_true("p2_roam other radio's home", call.source_home.unit == 7654321U);
    rc |= expect_true("p2_roam first radio's alias dropped", state->generic_talker_alias[0][0] == '\0');
    rc |= expect_eq_long("p2_roam call keeps the first working address", (long)call.ota_source_id, 3002);
    rc |= expect_true("p2_roam the kept working address is not learnable for another radio",
                      dsd_call_state_source_learnable(state, &call) == 0);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

int
main(void) {
    // Enable JSON emission to exercise emit paths
    setenv("DSD_NEO_PDU_JSON", "1", 1);
    dsd_neo_config_init();

    // Capture stderr to a temp file to avoid polluting test logs; we don't need to parse it here.
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "p25_p2_vpdu_core") != 0) {
        DSD_FPRINTF(stderr, "Failed to capture stderr: %s\n", strerror(errno));
        return 101;
    }
    int rc = run_cases();
    rc |= test_harris_gps_source_comes_from_the_open_p25_call_only();
    rc |= test_roaming_radio_home_identity(1);
    rc |= test_roaming_radio_home_identity(0);
    rc |= test_abbreviated_voice_user_replaces_roaming_home(1);
    rc |= test_abbreviated_voice_user_replaces_roaming_home(0);
    rc |= test_motorola_extended_regroup_voice_user_home();
    rc |= test_motorola_regroup_of_unknown_length_names_no_call();
    dsd_test_capture_stderr_end(&cap);
    if (rc != 0) {
        FILE* diagnostics = fopen(cap.path, "rb");
        if (diagnostics) {
            char line[512];
            while (fgets(line, sizeof line, diagnostics)) {
                DSD_FPRINTF(stderr, "%s", line);
            }
            fclose(diagnostics);
        }
    }
    rc |= expect_file_contains("tdma 0x11 paging label", cap.path, "TDMA Indirect Group Paging");
    rc |= expect_file_contains("tdma 0x11 paging tg1", cap.path, "TG1 [4660][1234]");
    rc |= expect_file_contains("tdma 0x11 paging tg4", cap.path, "TG4 [52719][CDEF]");
    rc |= expect_file_contains("tdma 0x12 paging label", cap.path, "TDMA Individual Paging with Priority");
    rc |= expect_file_contains("tdma 0x12 paging id1 priority", cap.path, "ID1 [66051] Priority [1]");
    rc |= expect_file_contains("tdma 0x12 paging id2 priority", cap.path, "ID2 [263430] Priority [0]");
    rc |= expect_file_contains("tdma 0x12 paging id3 priority", cap.path, "ID3 [460809] Priority [1]");
    rc |= expect_file_contains("sndcp request label", cap.path, "SNDCP Data Channel Request");
    rc |= expect_file_contains("sndcp request fields", cap.path,
                               "DSO [AA] DAC [1234] Source [74565] [Emergency Duplex Circuit NSAPI 10]");
    rc |= expect_file_contains("sndcp response label", cap.path, "SNDCP Data Page Response");
    rc |= expect_file_contains("sndcp response fields", cap.path,
                               "DSO [BB] Response [55] DAC [4567] Source [6636321] [Emergency Duplex Packet NSAPI 11]");
    rc |= expect_file_contains(
        "sndcp announcement fields", cap.path,
        "AA: 0; RA: 1; DSO: 95; DAC: 0BCD; CHAN-T: 100A; CHAN-R: 1005; [Emergency Packet NSAPI 5]");
    rc |= expect_file_contains(
        "sndcp tsbk announcement fields", cap.path,
        "AA: 1; RA: 0; DSO: 6A; DAC: 1234; CHAN-T: 200B; CHAN-R: 2006; [Protected Duplex Circuit NSAPI 10]");
    rc |= expect_file_contains("network status explicit ssc", cap.path, "CHAN-T [100A] CHAN-R [1005] SSC [7C]");
    rc |= expect_file_contains("sccb explicit tsbk fields", cap.path, "CHAN-T [100A] CHAN-R [1005] SSC [5A]");
    rc |= expect_file_contains("motorola bsi label", cap.path, "MFID90 (Moto) System Broadcast (BSI)");
    rc |= expect_file_contains("motorola bsi text", cap.path, "BSI [SITE1234]");
    rc |= expect_file_contains("motorola bsi callsign", cap.path, "[WPIH50]");
    (void)remove(cap.path);
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
