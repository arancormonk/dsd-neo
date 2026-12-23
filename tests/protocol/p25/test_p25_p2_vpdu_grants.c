// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * P25p2 MAC VPDU grant tests: MFID 0x90 regroup grants (A3/A4) and UU grants (0x44).
 * Asserts trunking tune side-effects via test shim capture.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../test_support/radio_policy_test.h"
#include "dsd-neo/core/enc_lockout.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

#include "p25_test_shim.h"

static dsd_trunk_tune_result
test_tune_request(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)ted_sps;
    (void)request_id;
    return freq > 0 ? DSD_TRUNK_TUNE_RESULT_OK : DSD_TRUNK_TUNE_RESULT_FAILED;
}

static dsd_trunk_tune_result
test_return_request(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)request_id;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static void
install_trunk_tuning_hooks(void) {
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .tune_to_freq_request = test_tune_request,
        .tune_to_cc_request = test_tune_request,
        .return_to_cc_request = test_return_request,
    });
}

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
    (void)body;
    (void)ctx;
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
        DSD_FPRINTF(stderr, "%s: expected true\n", tag);
        return 1;
    }
    return 0;
}

static int
expect_contains(const char* tag, const char* text, const char* needle) {
    if (text == NULL || needle == NULL || strstr(text, needle) == NULL) {
        DSD_FPRINTF(stderr, "%s: '%s' did not contain '%s'\n", tag, text ? text : "(null)", needle ? needle : "(null)");
        return 1;
    }
    return 0;
}

static int
expect_not_contains(const char* tag, const char* text, const char* needle) {
    if (text != NULL && needle != NULL && strstr(text, needle) != NULL) {
        DSD_FPRINTF(stderr, "%s: '%s' unexpectedly contained '%s'\n", tag, text, needle);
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
copy_call(const dsd_state* state, uint8_t slot, dsd_call_snapshot* call) {
    DSD_MEMSET(call, 0, sizeof *call);
    return dsd_call_state_get(state, slot, call) > 0;
}

static int
seed_voice_call(dsd_state* state, uint8_t slot, dsd_call_kind kind, uint64_t target, uint64_t policy_target,
                uint64_t source, uint16_t service_options) {
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = slot,
        .kind = kind,
        .ota_target_id = target,
        .policy_target_id = policy_target,
        .ota_source_id = source,
        .service_options = service_options,
        .emergency = (uint8_t)((service_options & 0x80U) != 0U),
        .priority = (uint8_t)(service_options & 0x07U),
        .has_service_metadata = 1U,
    };
    return dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0;
}

static int
seed_policy_group(dsd_state* st, uint32_t tg, const char* mode, const char* name) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(tg, mode, name, DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return -1;
    }
    return dsd_tg_policy_append_exact(st, &row);
}

static int
find_patch_idx(const dsd_state* st, uint16_t sgid) {
    for (int i = 0; i < st->p25_patch_count && i < 8; i++) {
        if (st->p25_patch_sgid[i] == sgid) {
            return i;
        }
    }
    return -1;
}

static int
patch_has_wgid(const dsd_state* st, int idx, uint16_t wgid) {
    if (!st || idx < 0 || idx >= 8) {
        return 0;
    }
    for (int i = 0; i < st->p25_patch_wgid_count[idx] && i < 8; i++) {
        if (st->p25_patch_wgid[idx][i] == wgid) {
            return 1;
        }
    }
    return 0;
}

static int
patch_has_wuid(const dsd_state* st, int idx, uint32_t wuid) {
    if (!st || idx < 0 || idx >= 8) {
        return 0;
    }
    for (int i = 0; i < st->p25_patch_wuid_count[idx] && i < 8; i++) {
        if (st->p25_patch_wuid[idx][i] == wuid) {
            return 1;
        }
    }
    return 0;
}

static int
read_capture_file(const char* path, char* out, size_t out_sz) {
    if (!path || !out || out_sz == 0) {
        return -1;
    }
    FILE* f = fopen(path, "rb");
    if (!f) {
        return -1;
    }
    /* Zeroed first, so whatever fread() leaves is terminated without indexing the buffer by its count. */
    DSD_MEMSET(out, 0, out_sz);
    const int failed = fread(out, 1, out_sz - 1, f) == 0 && ferror(f) != 0;
    fclose(f);
    return failed ? -1 : 0;
}

static void
seed_fdma_iden(dsd_state* state, int iden, int type, long base, int spac) {
    state->p25_iden_fdma[iden].base_freq = base;
    state->p25_iden_fdma[iden].chan_type = type;
    state->p25_iden_fdma[iden].chan_spac = spac;
    state->p25_iden_fdma[iden].trust = 2;
    state->p25_iden_fdma[iden].populated = 1;
    state->p25_chan_tdma_explicit[iden] = 1;
}

static void
seed_tdma_iden(dsd_state* state, int iden, int type, long base, int spac) {
    state->p25_iden_tdma[iden].base_freq = base;
    state->p25_iden_tdma[iden].chan_type = type;
    state->p25_iden_tdma[iden].chan_spac = spac;
    state->p25_iden_tdma[iden].trust = 2;
    state->p25_iden_tdma[iden].populated = 1;
    state->p25_chan_tdma_explicit[iden] = 2;
    // The SM defers TDMA grants until the descrambler seed (WACN/SYSID/NAC)
    // has been decoded from the control channel.
    state->p2_wacn = 0xBEE00;
    state->p2_sysid = 0x1A2;
    state->p2_cc = 0x293;
}

static int
run_standard_regroup_voice_user_case(int mfid, int slot, const char* tag) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    char label[128];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    opts.trunk_tune_enc_calls = 0;
    state.currentslot = slot;
    DSD_SNPRINTF(state.generic_talker_alias[slot], sizeof state.generic_talker_alias[slot], "%s", "STALE");
    rc |= expect_true("regroup voice user seed call",
                      seed_voice_call(&state, (uint8_t)slot, DSD_CALL_KIND_PRIVATE_VOICE, slot == 0 ? 0x1111U : 0x2222U,
                                      slot == 0 ? 0x1111U : 0x2222U, slot == 0 ? 0x010101U : 0x020202U,
                                      slot == 0 ? 0x5AU : 0x6BU));

    MAC[1] = 0x90;
    MAC[2] = (unsigned long long int)(mfid & 0xFF);
    MAC[3] = 0x34;
    MAC[4] = 0x56;
    MAC[5] = 0x01;
    MAC[6] = 0x02;
    MAC[7] = 0x03;

    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    p25_sm_init_ctx(sm, &opts, &state);
    sm->state = P25_SM_TUNED;
    sm->vc_is_tdma = 1;
    sm->slots[slot].grant_active = 1;
    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

    DSD_SNPRINTF(label, sizeof label, "%s no grant dispatch", tag);
    rc |= expect_eq_long(label, sm->grant_count, 0);
    DSD_SNPRINTF(label, sizeof label, "%s no retune", tag);
    rc |= expect_eq_long(label, opts.trunk_is_tuned, 1);
    dsd_call_snapshot call = {0};
    DSD_SNPRINTF(label, sizeof label, "%s canonical call", tag);
    rc |= expect_true(label, copy_call(&state, (uint8_t)slot, &call));
    DSD_SNPRINTF(label, sizeof label, "%s group call", tag);
    rc |= expect_eq_long(label, (long)call.kind, DSD_CALL_KIND_GROUP_VOICE);
    DSD_SNPRINTF(label, sizeof label, "%s mac wall timestamp", tag);
    rc |= expect_true(label, state.p25_p2_last_mac_active[slot] != 0);
    DSD_SNPRINTF(label, sizeof label, "%s mac mono timestamp", tag);
    rc |= expect_true(label, state.p25_p2_last_mac_active_m[slot] > 0.0);
    DSD_SNPRINTF(label, sizeof label, "%s patch count", tag);
    rc |= expect_eq_long(label, state.p25_patch_count, 1);
    DSD_SNPRINTF(label, sizeof label, "%s patch sg", tag);
    rc |= expect_eq_long(label, state.p25_patch_sgid[0], 0x3456);
    DSD_SNPRINTF(label, sizeof label, "%s patch active", tag);
    rc |= expect_eq_long(label, state.p25_patch_active[0], 1);
    DSD_SNPRINTF(label, sizeof label, "%s patch kind", tag);
    rc |= expect_eq_long(label, state.p25_patch_is_patch[0], 1);
    DSD_SNPRINTF(label, sizeof label, "%s alias cleared", tag);
    rc |= expect_true(label, state.generic_talker_alias[slot][0] == '\0');
    DSD_SNPRINTF(label, sizeof label, "%s service options unknown", tag);
    rc |= expect_eq_long(label, call.service_options, 0);
    DSD_SNPRINTF(label, sizeof label, "%s emergency clear", tag);
    rc |= expect_eq_long(label, call.emergency, 0);
    DSD_SNPRINTF(label, sizeof label, "%s priority clear", tag);
    rc |= expect_eq_long(label, call.priority, 0);
    DSD_SNPRINTF(label, sizeof label, "%s crypto state unchanged", tag);
    rc |= expect_eq_long(label, state.p25_crypto_state[slot], DSD_P25_CRYPTO_UNKNOWN);

    DSD_SNPRINTF(label, sizeof label, "%s target", tag);
    rc |= expect_eq_long(label, (long)call.ota_target_id, 0x3456);
    DSD_SNPRINTF(label, sizeof label, "%s source", tag);
    rc |= expect_eq_long(label, (long)call.ota_source_id, 0x010203);

    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_rejected_tdma_slot_voice_user_does_not_reopen_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    opts.trunk_tune_enc_calls = 1;
    state.currentslot = 0;
    state.synctype = DSD_SYNC_P25P2_POS;
    state.dmr_so = 0x12U;
    rc |= expect_true("rejected-slot voice user seed slot0",
                      seed_voice_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 20601U, 20601U, 618620U, 0x12U));
    rc |= expect_true("rejected-slot voice user end slot0", dsd_call_state_end(&state, 0U, 0.0) > 0);
    rc |= expect_true("rejected-slot voice user seed companion",
                      seed_voice_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 20700U, 20700U, 618621U, 0x20U));

    dsd_call_snapshot slot0_before = {0};
    dsd_call_snapshot slot1_before = {0};
    rc |= expect_true("rejected-slot voice user snapshot slot0", copy_call(&state, 0U, &slot0_before));
    rc |= expect_true("rejected-slot voice user snapshot slot1", copy_call(&state, 1U, &slot1_before));

    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    p25_sm_init_ctx(sm, &opts, &state);
    sm->state = P25_SM_TUNED;
    sm->vc_is_tdma = 1;
    sm->vc_freq_hz = 851500000;
    sm->slots[0].grant_active = 0;
    sm->slots[1].grant_active = 1;
    sm->slots[1].freq_hz = sm->vc_freq_hz;
    sm->slots[1].target_id = 20700;
    sm->slots[1].ota_tg = 20700;
    sm->slots[1].is_group = 1;

    MAC[1] = 0x01; // Group Voice Channel User, abbreviated
    MAC[2] = 0x44; // Encrypted, priority 4
    MAC[3] = 0x50;
    MAC[4] = 0x79; // TG 20601
    MAC[5] = 0x09;
    MAC[6] = 0x70;
    MAC[7] = 0x7C; // SRC 618620
    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

    dsd_call_snapshot slot0_after = {0};
    dsd_call_snapshot slot1_after = {0};
    rc |= expect_true("rejected-slot voice user preserved slot0", copy_call(&state, 0U, &slot0_after));
    rc |= expect_true("rejected-slot voice user preserved companion", copy_call(&state, 1U, &slot1_after));
    rc |= expect_eq_long("rejected-slot voice user slot0 phase", slot0_after.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_eq_long("rejected-slot voice user slot0 revision", (long)slot0_after.revision,
                         (long)slot0_before.revision);
    rc |= expect_eq_long("rejected-slot voice user slot0 epoch", (long)slot0_after.epoch, (long)slot0_before.epoch);
    rc |= expect_eq_long("rejected-slot voice user slot0 service", slot0_after.service_options,
                         slot0_before.service_options);
    rc |= expect_eq_long("rejected-slot voice user companion revision", (long)slot1_after.revision,
                         (long)slot1_before.revision);
    rc |= expect_eq_long("rejected-slot voice user carrier stays tuned", sm->state, P25_SM_TUNED);
    rc |= expect_eq_long("rejected-slot voice user rejected grant stays clear", sm->slots[0].grant_active, 0);
    rc |= expect_eq_long("rejected-slot voice user companion grant remains", sm->slots[1].grant_active, 1);
    rc |= expect_eq_long("rejected-slot voice user service state preserved", state.dmr_so, 0x12);
    rc |= expect_eq_long("rejected-slot voice user crypto state preserved", state.p25_crypto_state[0],
                         DSD_P25_CRYPTO_UNKNOWN);
    rc |= expect_eq_long("rejected-slot voice user timestamp preserved", state.p25_p2_last_mac_active[0], 0);

    dsd_state_ext_free_all(&state);
    return rc;
}

static int
run_standard_regroup_voice_user_nonstandard_guard_case(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    state.currentslot = 0;
    rc |= expect_true("0x90/mfid90 guard seed call",
                      seed_voice_call(&state, 0U, DSD_CALL_KIND_PRIVATE_VOICE, 0x1111U, 0x1111U, 0x010101U, 0x5AU));
    state.p25_patch_count = 1;
    state.p25_patch_sgid[0] = 0x2222;
    state.p25_patch_active[0] = 1;
    DSD_SNPRINTF(state.generic_talker_alias[0], sizeof state.generic_talker_alias[0], "%s", "KEEP");

    MAC[1] = 0x90;
    MAC[2] = 0x90;
    MAC[3] = 0x34;
    MAC[4] = 0x56;
    MAC[5] = 0x01;
    MAC[6] = 0x02;
    MAC[7] = 0x03;

    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

    rc |= expect_eq_long("0x90/mfid90 guard no grant dispatch", p25_sm_get_ctx()->grant_count, 0);
    dsd_call_snapshot call = {0};
    rc |= expect_true("0x90/mfid90 guard canonical call", copy_call(&state, 0U, &call));
    rc |= expect_eq_long("0x90/mfid90 guard target", (long)call.ota_target_id, 0x1111);
    rc |= expect_eq_long("0x90/mfid90 guard source", (long)call.ota_source_id, 0x010101);
    rc |= expect_eq_long("0x90/mfid90 guard kind", (long)call.kind, DSD_CALL_KIND_PRIVATE_VOICE);
    rc |= expect_eq_long("0x90/mfid90 guard service options", call.service_options, 0x5A);
    rc |= expect_eq_long("0x90/mfid90 guard patch count", state.p25_patch_count, 1);
    rc |= expect_eq_long("0x90/mfid90 guard patch sg", state.p25_patch_sgid[0], 0x2222);
    rc |= expect_eq_long("0x90/mfid90 guard mac timestamp", state.p25_p2_last_mac_active[0], 0);
    rc |= expect_contains("0x90/mfid90 guard alias", state.generic_talker_alias[0], "KEEP");

    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_harris_a4_grg_state_management(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    state.currentslot = 0;

    MAC[1] = 0xB0;
    MAC[2] = 0xA4;
    MAC[3] = 0x11;
    MAC[4] = (unsigned long long)((0x3 << 5) | 0x09); // active WGID patch, SSN 9
    MAC[5] = 0x12;
    MAC[6] = 0x34;
    MAC[7] = 0xBE;
    MAC[8] = 0xEF;
    MAC[9] = 0x84;
    MAC[10] = 0x11;
    MAC[11] = 0x11;
    MAC[12] = 0x00;
    MAC[13] = 0x00;
    MAC[14] = 0x22;
    MAC[15] = 0x22;
    MAC[16] = 0x33;
    MAC[17] = 0x33;
    process_MAC_VPDU(&opts, &state, 1, P25_MAC_PDU_ACTIVE, MAC);

    int idx = find_patch_idx(&state, 0x1234);
    rc |= expect_true("harris a4 wgid sg exists", idx >= 0);
    if (idx >= 0) {
        rc |= expect_eq_long("harris a4 wgid active", state.p25_patch_active[idx], 1);
        rc |= expect_eq_long("harris a4 wgid patch", state.p25_patch_is_patch[idx], 1);
        rc |= expect_eq_long("harris a4 wgid count", state.p25_patch_wgid_count[idx], 3);
        rc |= expect_true("harris a4 wgid 1111", patch_has_wgid(&state, idx, 0x1111));
        rc |= expect_true("harris a4 wgid 2222", patch_has_wgid(&state, idx, 0x2222));
        rc |= expect_true("harris a4 wgid 3333", patch_has_wgid(&state, idx, 0x3333));
        rc |= expect_eq_long("harris a4 key", state.p25_patch_key[idx], 0xBEEF);
        rc |= expect_eq_long("harris a4 alg", state.p25_patch_alg[idx], 0x84);
        rc |= expect_eq_long("harris a4 ssn", state.p25_patch_ssn[idx], 9);
    }

    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xB0;
    MAC[2] = 0xA4;
    MAC[3] = 0x0B;
    MAC[4] = (unsigned long long)((0x3 << 5) | 0x0A); // SSN replacement
    MAC[5] = 0x12;
    MAC[6] = 0x34;
    MAC[7] = 0xBE;
    MAC[8] = 0xEF;
    MAC[9] = 0x89;
    MAC[10] = 0x44;
    MAC[11] = 0x44;
    process_MAC_VPDU(&opts, &state, 1, P25_MAC_PDU_ACTIVE, MAC);
    idx = find_patch_idx(&state, 0x1234);
    rc |= expect_true("harris a4 replacement sg exists", idx >= 0);
    if (idx >= 0) {
        rc |= expect_eq_long("harris a4 replacement count", state.p25_patch_wgid_count[idx], 1);
        rc |= expect_true("harris a4 replacement new member", patch_has_wgid(&state, idx, 0x4444));
        rc |= expect_true("harris a4 replacement stale member cleared", !patch_has_wgid(&state, idx, 0x1111));
        rc |= expect_eq_long("harris a4 replacement alg", state.p25_patch_alg[idx], 0x89);
        rc |= expect_eq_long("harris a4 replacement ssn", state.p25_patch_ssn[idx], 10);
    }

    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xB0;
    MAC[2] = 0xA4;
    MAC[3] = 0x0B;
    MAC[4] = (unsigned long long)((0x2 << 5) | 0x0A); // inactive WGID command
    MAC[5] = 0x12;
    MAC[6] = 0x34;
    MAC[7] = 0xBE;
    MAC[8] = 0xEF;
    MAC[9] = 0x89;
    MAC[10] = 0x55;
    MAC[11] = 0x55;
    process_MAC_VPDU(&opts, &state, 1, P25_MAC_PDU_ACTIVE, MAC);
    idx = find_patch_idx(&state, 0x1234);
    rc |= expect_true("harris a4 inactive sg exists", idx >= 0);
    if (idx >= 0) {
        rc |= expect_eq_long("harris a4 inactive clears active", state.p25_patch_active[idx], 0);
        rc |= expect_eq_long("harris a4 inactive clears members", state.p25_patch_wgid_count[idx], 0);
        rc |= expect_eq_long("harris a4 inactive clears key", state.p25_patch_key_valid[idx], 0);
    }

    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xB0;
    MAC[2] = 0xA4;
    MAC[3] = 0x0E;
    MAC[4] = (unsigned long long)((0x1 << 5) | 0x03); // active WUID patch, SSN 3
    MAC[5] = 0x22;
    MAC[6] = 0x22;
    MAC[7] = 0x12;
    MAC[8] = 0x34;
    MAC[9] = 0x01;
    MAC[10] = 0x02;
    MAC[11] = 0x03;
    MAC[12] = 0x00;
    MAC[13] = 0x00;
    MAC[14] = 0x00;
    process_MAC_VPDU(&opts, &state, 1, P25_MAC_PDU_ACTIVE, MAC);
    idx = find_patch_idx(&state, 0x2222);
    rc |= expect_true("harris a4 wuid sg exists", idx >= 0);
    if (idx >= 0) {
        rc |= expect_eq_long("harris a4 wuid count ignores zero", state.p25_patch_wuid_count[idx], 1);
        rc |= expect_true("harris a4 wuid member", patch_has_wuid(&state, idx, 0x010203));
        rc |= expect_eq_long("harris a4 wuid key", state.p25_patch_key[idx], 0x1234);
        rc |= expect_eq_long("harris a4 wuid ssn", state.p25_patch_ssn[idx], 3);
    }

    return rc;
}

static int
test_motorola_extended_function_supergroup_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    MAC[1] = 0x84;
    MAC[2] = 0x90;
    MAC[4] = 0x02;
    MAC[5] = 0x00;
    MAC[6] = 0x00;
    MAC[7] = 0x12;
    MAC[8] = 0x34;
    MAC[9] = 0x01;
    MAC[10] = 0x02;
    MAC[11] = 0x03;
    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

    int idx = find_patch_idx(&state, 0x1234);
    rc |= expect_true("moto ext create sg exists", idx >= 0);
    if (idx >= 0) {
        rc |= expect_eq_long("moto ext create active", state.p25_patch_active[idx], 1);
        rc |= expect_eq_long("moto ext create wuid count", state.p25_patch_wuid_count[idx], 1);
        rc |= expect_true("moto ext create wuid", patch_has_wuid(&state, idx, 0x010203));
    }

    MAC[5] = 0x01;
    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
    idx = find_patch_idx(&state, 0x1234);
    rc |= expect_true("moto ext cancel sg exists", idx >= 0);
    if (idx >= 0) {
        rc |= expect_eq_long("moto ext cancel inactive", state.p25_patch_active[idx], 0);
        rc |= expect_eq_long("moto ext cancel clears wuid", state.p25_patch_wuid_count[idx], 0);
    }

    DSD_MEMSET(&state, 0, sizeof state);
    MAC[4] = 0x00;
    MAC[5] = 0x7F;
    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_eq_long("moto ext class0 metadata only", state.p25_patch_count, 0);
    return rc;
}

static int
test_inband_encrypted_voice_starts_classification_deadline(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    opts.trunk_tune_enc_calls = 0;
    state.currentslot = 0;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state.p25_p2_audio_allowed[0] = 1;

    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    ctx->state = P25_SM_TUNED;
    ctx->vc_is_tdma = 1;
    ctx->vc_freq_hz = 851000000;
    ctx->vc_tg = 0x3456;
    ctx->slots[0].grant_active = 1;
    ctx->slots[0].voice_active = 1;
    ctx->slots[0].last_active_m = 2.0;
    ctx->slots[0].crypto_attempt_m = 1.0;

    MAC[1] = 0x80;
    MAC[2] = 0x90;
    MAC[3] = 0x40;
    MAC[4] = 0x34;
    MAC[5] = 0x56;
    MAC[6] = 0x01;
    MAC[7] = 0x02;
    MAC[8] = 0x03;

    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
    rc |=
        expect_eq_long("in-band encrypted voice pending", state.p25_crypto_state[0], DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_eq_long("in-band encrypted voice gate closed", state.p25_p2_audio_allowed[0], 0);
    rc |= expect_eq_long("in-band encrypted voice activity cleared", ctx->slots[0].voice_active, 0);
    rc |= expect_true("in-band encrypted voice deadline refreshed", ctx->slots[0].crypto_attempt_m > 1.0);

    const double started_m = ctx->slots[0].crypto_attempt_m;
    ctx->slots[0].voice_active = 1;
    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_eq_long("repeated in-band encrypted voice activity cleared", ctx->slots[0].voice_active, 0);
    rc |= expect_true("repeated in-band encrypted voice keeps deadline",
                      fabs(ctx->slots[0].crypto_attempt_m - started_m) <= 1.0e-9);
    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
    return rc;
}

static int
test_private_voice_ignores_regroup_clear_key_collision(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24] = {0};
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    opts.trunk_tune_enc_calls = 0;
    state.currentslot = 0;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state.p25_p2_audio_allowed[0] = 1;

    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    ctx->state = P25_SM_TUNED;
    ctx->vc_is_tdma = 1;
    ctx->vc_freq_hz = 851000000;
    ctx->vc_tg = 0x123456;
    ctx->slots[0].grant_active = 1;
    ctx->slots[0].voice_active = 1;

    p25_patch_add_wgid(&state, 0x2222, 0x3456);
    p25_patch_set_kas(&state, 0x2222, /*key*/ 0, /*alg*/ 0x84, /*ssn*/ 1);

    MAC[1] = 0x02;
    MAC[2] = 0x40;
    MAC[3] = 0x12;
    MAC[4] = 0x34;
    MAC[5] = 0x56;
    MAC[6] = 0x01;
    MAC[7] = 0x02;
    MAC[8] = 0x03;

    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
    dsd_call_snapshot call = {0};
    rc |= expect_true("private patch collision canonical call", copy_call(&state, 0U, &call));
    rc |= expect_eq_long("private patch collision call type", (long)call.kind, DSD_CALL_KIND_PRIVATE_VOICE);
    rc |= expect_eq_long("private patch collision target", (long)call.ota_target_id, 0x123456);
    rc |=
        expect_eq_long("private patch collision pending", state.p25_crypto_state[0], DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_eq_long("private patch collision gate closed", state.p25_p2_audio_allowed[0], 0);
    rc |= expect_eq_long("private patch collision activity cleared", ctx->slots[0].voice_active, 0);
    rc |= expect_true("private patch collision deadline started", ctx->slots[0].crypto_attempt_m > 0.0);

    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
    return rc;
}

/* Issue #575: with trunking off, a grant writes p25_vc_freq[] only when it names the target of a call active on this
 * carrier, so that frequency is the call's own and the conventional call takes it. The MFID90 Group Regroup Channel
 * Grant used to write it for any group, which named another call's channel. */
static int
test_trunking_off_conventional_call_takes_only_its_own_grant_frequency(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24];
    dsd_call_snapshot call = {0};
    int rc = 0;

    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.trunk_enable = 0;
    opts.trunk_tune_group_calls = 1;
    state.synctype = state.lastsynctype = DSD_SYNC_P25P2_POS;
    seed_fdma_iden(&state, 1, 1, 170200000L, 100);
    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);

    rc |= expect_true("own-grant: conventional call opens",
                      p25_sm_emit_active_call(&opts, &state, 0, 0x4567, 0, 0x010203, 1, 0) == 1
                          && copy_call(&state, 0U, &call) && call.phase == DSD_CALL_PHASE_ACTIVE);
    rc |= expect_eq_long("own-grant: no frequency yet", (long)call.frequency_hz, 0);

    /* An MFID90 regroup grant for another group: not this call's channel. */
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xA3;
    MAC[2] = 0x90;
    MAC[5] = 0x10;
    MAC[6] = 0x0A; /* channel 0x100A -> 851.125 MHz */
    MAC[7] = 0x12;
    MAC[8] = 0x34;
    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_eq_long("own-grant: untargeted MFID90 leaves p25_vc_freq", state.p25_vc_freq[0], 0);
    (void)p25_sm_emit_active_call(&opts, &state, 0, 0x4567, 0, 0x010203, 1, 0);
    rc |= expect_true("own-grant: call still active", copy_call(&state, 0U, &call));
    rc |= expect_eq_long("own-grant: untargeted MFID90 gives the call no frequency", (long)call.frequency_hz, 0);

    /* The same grant naming this call's group is its channel. */
    MAC[7] = 0x45;
    MAC[8] = 0x67;
    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
    rc |= expect_eq_long("own-grant: targeted MFID90 writes p25_vc_freq", state.p25_vc_freq[0], 851125000);
    (void)p25_sm_emit_active_call(&opts, &state, 0, 0x4567, 0, 0x010203, 1, 0);
    rc |= expect_true("own-grant: call still active after the update", copy_call(&state, 0U, &call));
    rc |= expect_eq_long("own-grant: the call carries its own grant frequency", (long)call.frequency_hz, 851125000);

    /* A DMR grant decoded with trunking off leaves trunk_vc_freq behind; it is never the call's. */
    state.p25_vc_freq[0] = state.p25_vc_freq[1] = 0;
    state.trunk_vc_freq[0] = state.trunk_vc_freq[1] = 852012500L;
    (void)p25_sm_emit_active_call(&opts, &state, 1, 0x7777, 0, 0x020304, 1, 0);
    rc |= expect_true("own-grant: second call opens", copy_call(&state, 1U, &call));
    rc |= expect_eq_long("own-grant: a DMR leftover gives the call no frequency", (long)call.frequency_hz, 0);

    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* Issue #575: with trunking off, the frequency a grant update names belongs to the call whose target it named, and to
 * no other. Two calls on one carrier, nothing cleared between them: TG 0x4567's grant names 851.125 MHz, and TG
 * 0x7777, opening on the other slot and later on the first, receives no grant of its own, so it takes none (its row
 * falls back to the tuned frequency on a radio input). The Phase 2 writer fills both slots' p25_vc_freq[], which the
 * second call used to read. */
static int
test_trunking_off_second_call_takes_no_grant_frequency_of_the_first(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int MAC[24];
    dsd_call_snapshot call = {0};
    int rc = 0;

    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.trunk_enable = 0;
    opts.trunk_tune_group_calls = 1;
    state.synctype = state.lastsynctype = DSD_SYNC_P25P2_POS;
    seed_fdma_iden(&state, 1, 1, 170200000L, 100);
    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);

    rc |= expect_true("two calls: the first call opens",
                      p25_sm_emit_active_call(&opts, &state, 0, 0x4567, 0, 0x010203, 1, 0) == 1);
    DSD_MEMSET(MAC, 0, sizeof MAC);
    MAC[1] = 0xA3;
    MAC[2] = 0x90;
    MAC[5] = 0x10;
    MAC[6] = 0x0A; /* channel 0x100A -> 851.125 MHz */
    MAC[7] = 0x45;
    MAC[8] = 0x67;
    process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
    (void)p25_sm_emit_active_call(&opts, &state, 0, 0x4567, 0, 0x010203, 1, 0);
    rc |= expect_true("two calls: the first call is still active", copy_call(&state, 0U, &call));
    rc |=
        expect_eq_long("two calls: the first call carries its own grant frequency", (long)call.frequency_hz, 851125000);

    (void)p25_sm_emit_active_call(&opts, &state, 1, 0x7777, 0, 0x020304, 1, 0);
    rc |= expect_true("two calls: the second call opens on the other slot", copy_call(&state, 1U, &call));
    rc |= expect_eq_long("two calls: the second call takes no frequency the first one's grant named",
                         (long)call.frequency_hz, 0);

    (void)dsd_call_state_end_ex(&state, 0U, 0.0, DSD_CALL_END_EXPLICIT);
    (void)p25_sm_emit_active_call(&opts, &state, 0, 0x7777, 0, 0x020304, 1, 0);
    rc |= expect_true("two calls: the second talkgroup opens on the first slot", copy_call(&state, 0U, &call));
    rc |= expect_eq_long("two calls: there it takes none of the first one's grant either", (long)call.frequency_hz, 0);

    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
    dsd_state_ext_free_all(&state);
    return rc;
}

// A MAC PDU carries a grant then a MAC Release (9 + 7 octets in one FACCH). Once the grant retunes, the PDU's later
// segments describe the channel left: the Release must not close audio or reset crypto against the new assignment
// (issue #651). Without the grant, the same Release runs.
static int
test_grant_retune_stops_later_segments(void) {
    int rc = 0;
    for (int with_grant = 0; with_grant < 2; with_grant++) {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        state.p25_cc_freq = 851000000;
        state.trunk_cc_freq = 851000000;
        seed_fdma_iden(&state, 1, 1, 170200000, 100);
        state.currentslot = 1;
        state.p25_crypto_state[1] = DSD_P25_CRYPTO_CLEAR;
        state.p25_p2_audio_allowed[1] = 1;
        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        const uint64_t generation_before = dsd_trunk_tuning_generation();

        int at = 1;
        if (with_grant) {
            MAC[at++] = 0x40; // group voice channel grant (abbreviated)
            MAC[at++] = 0x00; // clear, priority 0
            MAC[at++] = 0x10; // iden 1
            MAC[at++] = 0x0A; // channel 0x00A
            MAC[at++] = 0x12; // group 0x1234
            MAC[at++] = 0x34;
            MAC[at++] = 0x00; // source 0x000042
            MAC[at++] = 0x00;
            MAC[at++] = 0x42;
        }
        MAC[at++] = 0x31; // MAC Release
        MAC[at++] = 0x80; // forced
        MAC[at++] = 0x00;
        MAC[at++] = 0x12;
        MAC[at++] = 0x34;
        MAC[at++] = 0x02;
        MAC[at++] = 0x93;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

        if (with_grant) {
            rc |= expect_true("grant+release grant tuned", dsd_trunk_tuning_generation() != generation_before);
            rc |=
                expect_eq_long("grant+release release skipped crypto", state.p25_crypto_state[1], DSD_P25_CRYPTO_CLEAR);
            rc |= expect_eq_long("grant+release release skipped gate", state.p25_p2_audio_allowed[1], 1);
        } else {
            rc |= expect_eq_long("release alone resets crypto", state.p25_crypto_state[1], DSD_P25_CRYPTO_UNKNOWN);
            rc |= expect_eq_long("release alone closes gate", state.p25_p2_audio_allowed[1], 0);
        }
        dsd_state_ext_free_all(&state);
    }
    return rc;
}

/* A Network Status Broadcast names the control channel, not how it is accessed. Heard on a Phase 2 voice channel's
   SACCH or FACCH it may name an FDMA control channel (a mixed FDMA control / TDMA voice site): the control channel
   this session knows as FDMA stays FDMA, while the system is noted as carrying TDMA. Only an LCCH makes it TDMA. */
static int
test_nsb_on_voice_channel_keeps_fdma_cc(void) {
    int rc = 0;
    for (int form = 0; form < 2; form++) {
        for (int type = 0; type < 2; type++) {
            static dsd_opts opts;
            static dsd_state state;
            unsigned long long int MAC[24] = {0};
            DSD_MEMSET(&opts, 0, sizeof opts);
            DSD_MEMSET(&state, 0, sizeof state);
            p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");
            seed_fdma_iden(&state, 1, 1, 170200000, 100);
            /* Voice-tuned on a Phase 2 voice channel; the control channel at 851.125 MHz was learned from Phase 1. */
            opts.trunk_enable = 1;
            opts.trunk_is_tuned = 1;
            state.p25_cc_freq = 851125000;
            state.trunk_cc_freq = 851125000;
            state.p25_cc_is_tdma = 0;
            state.synctype = DSD_SYNC_P25P2_POS;

            if (form == 0) {
                MAC[1] = 0x7B; // Network Status Broadcast - Abbreviated
                MAC[2] = 0x01; // LRA
                MAC[3] = 0xBE;
                MAC[4] = 0xE0;
                MAC[5] = 0x01; // WACN 0xBEE00, SYSID high nibble 0x1
                MAC[6] = 0x23; // SYSID low byte
                MAC[7] = 0x10;
                MAC[8] = 0x0A; // channel 0x100A -> 851.125 MHz, the known control channel
                MAC[11] = 0x55;
            } else {
                MAC[1] = 0xFB; // Network Status Broadcast - Extended
                MAC[2] = 0x01;
                MAC[3] = 0xBE;
                MAC[4] = 0xE0;
                MAC[5] = 0x01;
                MAC[6] = 0x23;
                MAC[7] = 0x10;
                MAC[8] = 0x0A; // CHAN-T
                MAC[9] = 0x10;
                MAC[10] = 0x0B; // CHAN-R
                MAC[13] = 0x55;
            }
            process_MAC_VPDU(&opts, &state, type, P25_MAC_PDU_SIGNAL, MAC);
            rc |= expect_true("voice channel nsb keeps the fdma cc", state.p25_cc_is_tdma == 0);
            rc |= expect_true("voice channel nsb notes a tdma system", state.p25_sys_is_tdma == 1);
            rc |= expect_eq_long("voice channel nsb keeps the cc", state.p25_cc_freq, 851125000);
            rc |= expect_eq_long("voice channel nsb system", (long)state.p2_wacn, 0xBEE00);
            dsd_state_ext_free_all(&state);
        }
    }
    return rc;
}

/* One SNDCP Data Channel Grant (TIA-102.BBAD-A Fig. 50; the Phase 1 OSP 0x14 has the same layout, TIA-102.AABC-D
   §5.2.5): DSO octet 2, CHAN-T 3-4, CHAN-R 5-6, Target 7-9. @p via 0 native Phase 2 (CRC @p crc_ok), 1 the bridged
   Phase 1 TSBK. Leaves the SM's verdict in p25_sm_get_ctx() and the activity row in @p state. */
static void
run_sndcp_data_grant(dsd_opts* opts, dsd_state* state, int dso, int via, int crc_ok) {
    unsigned long long int MAC[24] = {0};
    DSD_MEMSET(state, 0, sizeof *state);
    p25_sm_release(p25_sm_get_ctx(), opts, state, "explicit-release");
    state->p25_cc_freq = 851000000;
    seed_fdma_iden(state, 1, 1, 170200000, 100);
    if (via == 1) {
        MAC[0] = 0x07;
    }
    MAC[1] = 0x54;
    MAC[2] = (unsigned long long int)dso;
    MAC[3] = 0x10;
    MAC[4] = 0x0A; // CHAN-T 0x100A -> 851.125 MHz
    MAC[5] = 0x10;
    MAC[6] = 0x0B; // CHAN-R
    MAC[7] = 0x03;
    MAC[8] = 0x04;
    MAC[9] = 0x05; // Target 197637
    p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);
    if (via == 1) {
        process_MAC_VPDU_bridged_p1(opts, state, MAC);
    } else {
        process_MAC_VPDU_crc(opts, state, 0, P25_MAC_PDU_ACTIVE, MAC, crc_ok);
    }
}

/* The DSO's Protected bit (TIA-102.AABC-D §2.3.12) decides whether a data grant counts as encrypted for the tuning
   policy: with encrypted tuning off, a clear data grant is followed and a protected one is refused; with it on, both
   are followed. The SM still gets no service options (P25_SM_SVC_UNKNOWN), on both the Phase 2 MAC and the bridged
   Phase 1 TSBK. */
static int
test_sndcp_data_grant_protected_bit_policy(void) {
    static const struct {
        int enc_calls;
        int dso;
        int followed;
    } cases[] = {
        {0, 0x01, 1},                             // clear data, encrypted tuning off
        {0, 0x12, 1},                             // packet, NSAPI 2: still clear
        {0, 0x41, 0},                             // protected, encrypted tuning off
        {0, 0xD2, 0},                             // emergency protected packet
        {1, 0x01, 1}, {1, 0x41, 1}, {1, 0xC1, 1}, // emergency protected: the row carries both
    };

    int rc = 0;
    for (int via = 0; via < 2; via++) {
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
            dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
            if (opts == NULL || state == NULL) {
                free(state);
                free(opts);
                return 1;
            }
            char tag[96];
            opts->trunk_enable = 1;
            opts->trunk_tune_group_calls = 1;
            opts->trunk_tune_private_calls = 1;
            opts->trunk_tune_data_calls = 1;
            opts->trunk_tune_enc_calls = cases[i].enc_calls;
            run_sndcp_data_grant(opts, state, cases[i].dso, via, 1);
            const p25_sm_ctx_t* sm = p25_sm_get_ctx();
            DSD_SNPRINTF(tag, sizeof tag, "%s 0x54 enc_calls=%d dso=%02X followed", via ? "p1 0x14" : "p2",
                         cases[i].enc_calls, cases[i].dso);
            rc |= expect_eq_long(tag, sm->grant_count, cases[i].followed);
            if (cases[i].followed) {
                DSD_SNPRINTF(tag, sizeof tag, "%s 0x54 enc_calls=%d dso=%02X svc/channel/target",
                             via ? "p1 0x14" : "p2", cases[i].enc_calls, cases[i].dso);
                rc |= expect_eq_long(tag, sm->slots[0].svc_bits, P25_SM_SVC_UNKNOWN);
                rc |= expect_eq_long(tag, sm->vc_channel, 0x100A);
                rc |= expect_eq_long(tag, sm->slots[0].dst, 0x030405);
            }
            /* The activity row carries the DSO's E/P/D/M bits as its service options, never its NSAPI. */
            const dsd_recent_activity_entry* recent = recent_activity(state, 0U);
            DSD_SNPRINTF(tag, sizeof tag, "%s 0x54 dso=%02X activity", via ? "p1 0x14" : "p2", cases[i].dso);
            rc |= expect_contains(tag, recent ? recent->notice : "", "Active Data Ch: 100A");
            rc |= expect_eq_long(tag, recent ? recent->observation.service_options : -1, cases[i].dso & 0xF0);
            rc |= expect_eq_long(tag, recent ? recent->observation.emergency : -1, (cases[i].dso & 0x80) ? 1 : 0);
            dsd_state_ext_free_all(state);
            free(state);
            free(opts);
        }
    }
    return rc;
}

/* A grant from a MAC whose CRC failed (-F) still drives the follow, as -F documents, with its identity unchecked, but
   publishes no activity row for the UI. */
static int
test_sndcp_data_grant_failed_crc_publishes_no_activity(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (opts == NULL || state == NULL) {
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    opts->trunk_enable = 1;
    opts->trunk_tune_private_calls = 1;
    opts->trunk_tune_data_calls = 1;
    opts->trunk_tune_enc_calls = 1;
    run_sndcp_data_grant(opts, state, 0x11, 0, 0);
    rc |= expect_eq_long("failed-crc 0x54 still followed", p25_sm_get_ctx()->grant_count, 1);
    rc |= expect_eq_long("failed-crc 0x54 identity unchecked", p25_sm_get_ctx()->slots[0].identity_checked, 0);
    rc |= expect_eq_long("failed-crc 0x54 learns no channel row", state->trunk_chan_map[0x100A], 0);
    const dsd_recent_activity_entry* recent = recent_activity(state, 0U);
    rc |= expect_true("failed-crc 0x54 no activity row", recent == NULL || recent->notice[0] == '\0');
    dsd_state_ext_free_all(state);

    run_sndcp_data_grant(opts, state, 0x11, 0, 1);
    rc |= expect_true("checked 0x54 identity checked", p25_sm_get_ctx()->slots[0].identity_checked != 0);
    rc |= expect_contains("checked 0x54 activity row", recent_notice(state, 0U), "Active Data Ch: 100A");
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A data grant with NSAPI 0 names no packet data context: it gives access to set one up (TIA-102.AABC-D §2.3.12), and
   the receiver does not follow it, whatever its other DSO bits, its transport or its CRC verdict. NSAPI 1 to 15 are
   followed. The grant still publishes its activity row and teaches its channel, from a checked MAC. */
static int
test_sndcp_data_grant_nsapi_zero_not_followed(void) {
    static const int flags[] = {0x00, 0x10, 0x20, 0x40, 0xF0};
    int rc = 0;
    for (int run = 0; run < 3 * 16 * 5; run++) {
        const int nsapi = run % 16;
        const int dso = flags[(run / 16) % 5] | nsapi;
        const int path = run / 80; /* native Phase 2 CRC good, native CRC failed (-F), bridged Phase 1 TSBK */
        const int via = path == 2;
        const int crc_ok = path != 1;
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (opts == NULL || state == NULL) {
            free(state);
            free(opts);
            return 1;
        }
        opts->trunk_enable = 1;
        opts->trunk_tune_private_calls = 1;
        opts->trunk_tune_data_calls = 1;
        opts->trunk_tune_enc_calls = 1;
        run_sndcp_data_grant(opts, state, dso, via, crc_ok);
        char tag[96];
        DSD_SNPRINTF(tag, sizeof tag, "%s 0x54 crc=%d dso=%02X", via ? "p1 0x14" : "p2", crc_ok, dso);
        rc |= expect_eq_long(tag, p25_sm_get_ctx()->grant_count, nsapi != 0);
        rc |= expect_eq_long(tag, opts->trunk_is_tuned, nsapi != 0);
        rc |= expect_eq_long(tag, state->trunk_chan_map[0x100A], crc_ok ? 851125000 : 0);
        const dsd_recent_activity_entry* recent = recent_activity(state, 0U);
        const char* notice = recent != NULL ? recent->notice : "";
        if (crc_ok) {
            rc |= expect_contains(tag, notice, "Active Data Ch: 100A");
            rc |= expect_contains(tag, notice, "TGT: 197637");
        } else {
            rc |= expect_eq_long(tag, (long)strlen(notice), 0);
        }
        dsd_state_ext_free_all(state);
        free(state);
        free(opts);
    }
    return rc;
}

/* With trunking off nothing is followed, and a checked NSAPI 0 grant naming the active call's target updates the
   displayed frequency as any data grant does: slot 0's for a Phase 1 carrier, both slots' for a Phase 2 one. A failed
   CRC (-F) changes nothing. */
static int
test_sndcp_data_grant_nsapi_zero_trunking_off_display(void) {
    int rc = 0;
    for (int run = 0; run < 3; run++) {
        const int via = run == 2; /* native Phase 2 with its CRC good and failed, then a bridged Phase 1 TSBK */
        const int crc_ok = run != 1;
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (opts == NULL || state == NULL) {
            free(state);
            free(opts);
            return 1;
        }
        char tag[96];
        DSD_SNPRINTF(tag, sizeof tag, "trunking off 0x54 dso=10 via=%d crc=%d", via, crc_ok);
        p25_sm_release(p25_sm_get_ctx(), opts, state, "explicit-release");
        state->synctype = via ? DSD_SYNC_P25P1_POS : DSD_SYNC_P25P2_POS;
        seed_fdma_iden(state, 1, 1, 170200000, 100);
        rc |= expect_true(tag,
                          seed_voice_call(state, 0U, DSD_CALL_KIND_PRIVATE_VOICE, 0x030405U, 0x030405U, 0x010203U, 0U));
        state->p25_vc_freq[0] = state->p25_vc_freq[1] = 852000000;
        unsigned long long int MAC[24] = {via ? 0x07U : 0U, 0x54, 0x10, 0x10, 0x0A, 0x10, 0x0B, 0x03, 0x04, 0x05};
        if (via) {
            process_MAC_VPDU_bridged_p1(opts, state, MAC);
        } else {
            process_MAC_VPDU_crc(opts, state, 0, P25_MAC_PDU_ACTIVE, MAC, crc_ok);
        }
        rc |= expect_eq_long(tag, state->p25_vc_freq[0], crc_ok ? 851125000 : 852000000);
        rc |= expect_eq_long(tag, state->p25_vc_freq[1], crc_ok && !via ? 851125000 : 852000000);
        rc |= expect_eq_long(tag, opts->trunk_is_tuned, 0);
        dsd_state_ext_free_all(state);
        free(state);
        free(opts);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    install_trunk_tuning_hooks();
    rc |= test_sndcp_data_grant_protected_bit_policy();
    rc |= test_sndcp_data_grant_failed_crc_publishes_no_activity();
    rc |= test_sndcp_data_grant_nsapi_zero_not_followed();
    rc |= test_sndcp_data_grant_nsapi_zero_trunking_off_display();
    rc |= test_nsb_on_voice_channel_keeps_fdma_cc();

    // Common IDEN: iden=1, type=1 (FDMA), spac=12.5k, base=851.000 MHz
    // Note: base/spacing units match process_channel_to_freq expectations:
    // base is in 5 Hz units; spacing is in 125 Hz units.
    const int iden = 1, type = 1, tdma = 0, spac = 100; // 100*125 = 12.5 kHz
    const long base = 170200000;                        // 170200000*5 = 851,000,000 Hz
    const long cc = 851000000;                          // non-zero CC freq enables tuning

    rc |= test_harris_a4_grg_state_management();
    rc |= test_grant_retune_stops_later_segments();
    rc |= test_motorola_extended_function_supergroup_state();
    rc |= test_inband_encrypted_voice_starts_classification_deadline();
    rc |= test_private_voice_ignores_regroup_clear_key_collision();
    rc |= test_trunking_off_conventional_call_takes_only_its_own_grant_frequency();
    rc |= test_trunking_off_second_call_takes_no_grant_frequency_of_the_first();

    // Case A: MFID 0x90, opcode A3 (Group Regroup Channel Grant - Implicit)
    {
        unsigned char mac[24];
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0xA3;
        mac[2] = 0x90;
        mac[4] = 0xA5; // service options
        mac[5] = 0x10;
        mac[6] = 0x0A; // channel 0x100A -> 851.125 MHz
        mac[7] = 0x45;
        mac[8] = 0x67; // group id (arbitrary)
        mac[9] = 0x01;
        mac[10] = 0x02;
        mac[11] = 0x03; // source
        long vc = 0;
        int tuned = 0;
        p25_test_iden_config cfg = {
            .iden = iden,
            .type = type,
            .tdma = tdma,
            .base = base,
            .spac = spac,
        };
        p25_test_invoke_mac_vpdu_capture(mac, 24, 1, cc, &cfg, &vc, &tuned);
        rc |= expect_true("A3 tuned", tuned == 1);
        rc |= expect_eq_long("A3 vc", vc, 851125000);
    }

    // Case B: UU Voice Service Channel Grant (opcode 0x44)
    {
        unsigned char mac[24];
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0x44;
        mac[2] = 0x00; // std MFID
        mac[2] = 0x10;
        mac[3] = 0x0A; // channel 0x100A
        mac[4] = 0x00;
        mac[5] = 0x00;
        mac[6] = 0x01; // target
        mac[7] = 0x00;
        mac[8] = 0x00;
        mac[9] = 0x02; // source
        long vc = 0;
        int tuned = 0;
        p25_test_iden_config cfg = {
            .iden = iden,
            .type = type,
            .tdma = tdma,
            .base = base,
            .spac = spac,
        };
        p25_test_invoke_mac_vpdu_capture(mac, 24, 1, cc, &cfg, &vc, &tuned);
        rc |= expect_true("UU tuned", tuned == 1);
        rc |= expect_eq_long("UU vc", vc, 851125000);
    }

    // Case B2: Service-option-unknown private grants must reach the centralized
    // silent probe policy when encrypted-call lockout is enabled.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_private_calls = 1;
        opts.trunk_tune_enc_calls = 0;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x44;
        MAC[2] = 0x10;
        MAC[3] = 0x0A;
        MAC[6] = 0x01;
        MAC[9] = 0x02;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("UU unknown-service probe tunes", opts.trunk_is_tuned == 1);
        rc |= expect_eq_long("UU unknown-service probe vc", state.p25_vc_freq[0], 851125000);
        rc |= expect_eq_long("UU unknown-service probe pending", state.p25_crypto_state[0],
                             DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    }

    // Case B3 (issue #1041): a private grant whose source field holds a special address names no radio. The prefilter
    // and the state machine judge it without a source, so a radio row for that number refuses nothing, and its
    // activity row names no source.
    {
        dsd_opts* const o = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* const st = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!o || !st) {
            free(o);
            free(st);
            return 1;
        }
        unsigned long long int MAC[24] = {0};
        p25_sm_release(p25_sm_get_ctx(), o, st, "explicit-release");

        o->trunk_enable = 1;
        o->trunk_tune_private_calls = 1;
        o->trunk_tune_enc_calls = 1;
        st->p25_cc_freq = cc;
        st->p25_iden_fdma[iden].base_freq = base;
        st->p25_iden_fdma[iden].chan_type = type;
        st->p25_iden_fdma[iden].chan_spac = spac;
        st->p25_iden_fdma[iden].trust = 2;
        st->p25_iden_fdma[iden].populated = 1;
        st->p25_chan_tdma_explicit[iden] = 1;
        rc |=
            expect_true("UU special source radio row", dsd_test_install_radio_policy(st, 0xFFFFFDU, "B", 0, 0, 0) == 0);

        MAC[1] = 0x44;
        MAC[2] = 0x10;
        MAC[3] = 0x0A;
        MAC[6] = 0x01;
        MAC[7] = 0xFF;
        MAC[8] = 0xFF;
        MAC[9] = 0xFD; // source: System Default

        process_MAC_VPDU(o, st, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("UU special source tunes", o->trunk_is_tuned == 1);
        const dsd_recent_activity_entry* entry = recent_activity(st, 0U);
        rc |= expect_true("UU special source activity", entry != NULL);
        if (entry) {
            rc |= expect_eq_long("UU special source activity has no source", (long)entry->observation.ota_source_id, 0);
            rc |= expect_true("UU special source activity text names no source",
                              strstr(entry->notice, "SRC") == NULL && strstr(entry->notice, "16777213") == NULL);
        }
        rc |= expect_eq_long("UU special source slot keeps no source", p25_sm_get_ctx()->slots[0].src, 0);
        dsd_state_ext_free_all(st);
        free(st);
        free(o);
    }

    // Case C: Group Voice Channel Grant Update Multiple - Explicit (opcode 0x25)
    {
        unsigned char mac[24];
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0x25;
        mac[2] = 0x00; // svc1
        mac[3] = 0x10;
        mac[4] = 0x0A; // channel T1 0x100A
        mac[5] = 0x00;
        mac[6] = 0x00; // channel R1 unused
        mac[7] = 0x12;
        mac[8] = 0x34; // group1
        mac[9] = 0x00; // svc2
        mac[10] = 0x10;
        mac[11] = 0x0B; // channel T2 0x100B
        mac[12] = 0x00;
        mac[13] = 0x00; // channel R2 unused
        mac[14] = 0x56;
        mac[15] = 0x78; // group2
        long vc = 0;
        int tuned = 0;
        p25_test_iden_config cfg = {
            .iden = iden,
            .type = type,
            .tdma = tdma,
            .base = base,
            .spac = spac,
        };
        p25_test_invoke_mac_vpdu_capture(mac, 24, 1, cc, &cfg, &vc, &tuned);
        rc |= expect_true("0x25 tuned", tuned == 1);
        rc |= expect_eq_long("0x25 vc", vc, 851125000);
    }

    // Case D: SNDCP Data Channel Announcement resolves both T and R channels (opcode 0xD6); they are valid with AA set
    {
        unsigned char mac[24];
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0xD6;
        mac[3] = 0x80; // AA
        mac[4] = 0x10;
        mac[5] = 0x0A; // CHAN-T 0x100A
        mac[6] = 0x10;
        mac[7] = 0x0B; // CHAN-R 0x100B
        long freq_t = 0;
        long freq_r = 0;
        p25_test_iden_config cfg = {
            .iden = iden,
            .type = type,
            .tdma = tdma,
            .base = base,
            .spac = spac,
        };
        p25_test_invoke_mac_vpdu_channel_cache(mac, 24, &cfg, 0x100A, 0x100B, &freq_t, &freq_r);
        rc |= expect_eq_long("0xD6 CHAN-T cache", freq_t, 851125000);
        rc |= expect_eq_long("0xD6 CHAN-R cache", freq_r, 851137500);
    }

    // Case D2: Bridged P1 TSBK 0x03 uses synthetic opcode 0x43 and skips the reserved octet.
    {
        unsigned char mac[24];
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0x43;
        mac[2] = 0x85; // service options
        mac[3] = 0xAA; // reserved octet; must not become CHAN-T high byte
        mac[4] = 0x10;
        mac[5] = 0x0A; // CHAN-T 0x100A
        mac[6] = 0x10;
        mac[7] = 0x0B; // CHAN-R 0x100B
        mac[8] = 0x34;
        mac[9] = 0x56; // group
        long vc = 0;
        int tuned = 0;
        p25_test_iden_config cfg = {
            .iden = iden,
            .type = type,
            .tdma = tdma,
            .base = base,
            .spac = spac,
        };
        p25_test_invoke_mac_vpdu_capture(mac, 24, 1, cc, &cfg, &vc, &tuned);
        rc |= expect_true("0x43 tuned after reserved skip", tuned == 1);
        rc |= expect_eq_long("0x43 vc", vc, 851125000);
    }

    // Case D3: 0x43 propagates SVC, CHAN-T, TG, source=0, and resolves CHAN-R.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        opts.trunk_tune_data_calls = 1;
        state.p25_cc_freq = cc;
        seed_fdma_iden(&state, iden, type, base, spac);

        MAC[1] = 0x43;
        MAC[2] = 0x85;
        MAC[3] = 0xAA;
        MAC[4] = 0x10;
        MAC[5] = 0x0A;
        MAC[6] = 0x10;
        MAC[7] = 0x0B;
        MAC[8] = 0x34;
        MAC[9] = 0x56;

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        rc |= expect_eq_long("0x43 capture called", ctx->grant_count, 1);
        rc |= expect_eq_long("0x43 capture channel", ctx->vc_channel, 0x100A);
        rc |= expect_eq_long("0x43 capture svc", ctx->slots[0].svc_bits, 0x85);
        rc |= expect_eq_long("0x43 capture tg", ctx->slots[0].ota_tg, 0x3456);
        rc |= expect_eq_long("0x43 capture src", ctx->vc_src, 0);
        rc |= expect_eq_long("0x43 CHAN-R cache", state.trunk_chan_map[0x100B], 851137500);
        rc |= expect_contains("0x43 active channel", recent_notice(&state, 0U), "TG: 13398");
    }

    // Case D4: True MAC 0xC0 Group Voice Channel Grant Explicit propagates source and both channels.
    {
        unsigned char mac[24];
        DSD_MEMSET(mac, 0, sizeof mac);
        mac[1] = 0xC0;
        mac[2] = 0x23; // service options
        mac[3] = 0x10;
        mac[4] = 0x0C; // CHAN-T 0x100C
        mac[5] = 0x10;
        mac[6] = 0x0D; // CHAN-R 0x100D
        mac[7] = 0x22;
        mac[8] = 0x22; // group
        mac[9] = 0x01;
        mac[10] = 0x02;
        mac[11] = 0x03; // source
        long vc = 0;
        int tuned = 0;
        p25_test_iden_config cfg = {
            .iden = iden,
            .type = type,
            .tdma = tdma,
            .base = base,
            .spac = spac,
        };
        p25_test_invoke_mac_vpdu_capture(mac, 24, 1, cc, &cfg, &vc, &tuned);
        rc |= expect_true("0xC0 tuned", tuned == 1);
        rc |= expect_eq_long("0xC0 vc", vc, 851150000);
    }

    // Case D5: 0xC0 captures SVC, CHAN-T, TG, source address, service-option state, and CHAN-R cache.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        state.p25_cc_freq = cc;
        seed_fdma_iden(&state, iden, type, base, spac);

        MAC[1] = 0xC0;
        MAC[2] = 0x23;
        MAC[3] = 0x10;
        MAC[4] = 0x0C;
        MAC[5] = 0x10;
        MAC[6] = 0x0D;
        MAC[7] = 0x22;
        MAC[8] = 0x22;
        MAC[9] = 0x01;
        MAC[10] = 0x02;
        MAC[11] = 0x03;

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        rc |= expect_eq_long("0xC0 capture called", ctx->grant_count, 1);
        rc |= expect_eq_long("0xC0 capture channel", ctx->vc_channel, 0x100C);
        rc |= expect_eq_long("0xC0 capture svc", ctx->slots[0].svc_bits, 0x23);
        rc |= expect_eq_long("0xC0 capture tg", ctx->slots[0].ota_tg, 0x2222);
        rc |= expect_eq_long("0xC0 capture src", ctx->vc_src, 0x010203);
        rc |= expect_eq_long("0xC0 CHAN-R cache", state.trunk_chan_map[0x100D], 851162500);
        const dsd_recent_activity_entry* recent = recent_activity(&state, 0U);
        rc |= expect_true("0xC0 recent activity", recent != NULL);
        rc |= expect_eq_long("0xC0 stored service options", recent ? recent->observation.service_options : -1, 0x23);
    }

    // Case D5a: patched-supergroup grants dispatch to the SM even when TG hold matches only a member WGID.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        state.p25_cc_freq = cc;
        state.tg_hold = 0x3333;
        seed_fdma_iden(&state, iden, type, base, spac);
        p25_patch_add_wgid(&state, 0x2222, 0x3333);

        MAC[1] = 0xC0;
        MAC[2] = 0x23;
        MAC[3] = 0x10;
        MAC[4] = 0x0C;
        MAC[5] = 0x10;
        MAC[6] = 0x0D;
        MAC[7] = 0x22;
        MAC[8] = 0x22;
        MAC[9] = 0x01;
        MAC[10] = 0x02;
        MAC[11] = 0x03;

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        rc |= expect_eq_long("0xC0 patch member hold dispatch", ctx->grant_count, 1);
        rc |= expect_eq_long("0xC0 patch member hold tg", ctx->slots[0].ota_tg, 0x2222);
        rc |= expect_eq_long("0xC0 patch member hold src", ctx->vc_src, 0x010203);
    }

    // Case D5b: MFID90 0xA3 propagates service options and source.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        opts.trunk_tune_data_calls = 1;
        state.p25_cc_freq = cc;
        seed_fdma_iden(&state, iden, type, base, spac);

        MAC[1] = 0xA3;
        MAC[2] = 0x90;
        MAC[4] = 0xA5;
        MAC[5] = 0x10;
        MAC[6] = 0x0A;
        MAC[7] = 0x34;
        MAC[8] = 0x56;
        MAC[9] = 0x01;
        MAC[10] = 0x02;
        MAC[11] = 0x03;

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        rc |= expect_eq_long("0xA3 capture called", ctx->grant_count, 1);
        rc |= expect_eq_long("0xA3 capture channel", ctx->vc_channel, 0x100A);
        rc |= expect_eq_long("0xA3 capture svc", ctx->slots[0].svc_bits, 0xA5);
        rc |= expect_eq_long("0xA3 capture tg", ctx->slots[0].ota_tg, 0x3456);
        rc |= expect_eq_long("0xA3 capture src", ctx->vc_src, 0x010203);
        const dsd_recent_activity_entry* recent = recent_activity(&state, 0U);
        rc |= expect_true("0xA3 recent activity", recent != NULL);
        rc |= expect_eq_long("0xA3 stored service options", recent ? recent->observation.service_options : -1, 0xA5);
        rc |= expect_eq_long("0xA3 emergency state", recent ? recent->observation.emergency : 0, 1);
    }

    // Case D5c: MFID90 0xA4 propagates service options, source, and CHAN-R cache.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        state.p25_cc_freq = cc;
        seed_fdma_iden(&state, iden, type, base, spac);

        MAC[1] = 0xA4;
        MAC[2] = 0x90;
        MAC[4] = 0x23;
        MAC[5] = 0x10;
        MAC[6] = 0x0A;
        MAC[7] = 0x10;
        MAC[8] = 0x0B;
        MAC[9] = 0x45;
        MAC[10] = 0x67;
        MAC[11] = 0x0A;
        MAC[12] = 0x0B;
        MAC[13] = 0x0C;

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        rc |= expect_eq_long("0xA4 capture called", ctx->grant_count, 1);
        rc |= expect_eq_long("0xA4 capture channel", ctx->vc_channel, 0x100A);
        rc |= expect_eq_long("0xA4 capture svc", ctx->slots[0].svc_bits, 0x23);
        rc |= expect_eq_long("0xA4 capture tg", ctx->slots[0].ota_tg, 0x4567);
        rc |= expect_eq_long("0xA4 capture src", ctx->vc_src, 0x0A0B0C);
        rc |= expect_eq_long("0xA4 CHAN-R cache", state.trunk_chan_map[0x100B], 851137500);
        // Dispatched: the accepted assignment commits its service options to
        // the granted slot through the SM identity path. Undispatchable
        // announcements must leave per-slot service options alone (covered by
        // P25_P2_VPDU_FOREIGN_GRANT_SVC).
        rc |= expect_eq_long("0xA4 stored service options", state.dmr_so, 0x23);
    }

    // Case D5c: MFID90 0x83 propagates service options without a source.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        state.p25_cc_freq = cc;
        seed_fdma_iden(&state, iden, type, base, spac);

        MAC[1] = 0x83;
        MAC[2] = 0x90;
        MAC[3] = 0x81;
        MAC[4] = 0x55;
        MAC[5] = 0x66;
        MAC[6] = 0x10;
        MAC[7] = 0x0A;

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        rc |= expect_eq_long("0x83 capture called", ctx->grant_count, 1);
        rc |= expect_eq_long("0x83 capture channel", ctx->vc_channel, 0x100A);
        rc |= expect_eq_long("0x83 capture svc", ctx->slots[0].svc_bits, 0x81);
        rc |= expect_eq_long("0x83 capture tg", ctx->slots[0].ota_tg, 0x5566);
        rc |= expect_eq_long("0x83 capture src", ctx->vc_src, 0);
        // Dispatched, same as 0xA4: the SM identity commit stores the granted
        // slot's service options.
        rc |= expect_eq_long("0x83 stored service options", state.dmr_so, 0x81);
    }

    // Case D5c1: MFID90 0x83 heard while tuned to a different carrier must not
    // dispatch a grant (regression: Moto hangtime-era VCH updates restarting
    // release timers); the same update on the matching carrier still dispatches.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        opts.trunk_is_tuned = 1;
        state.p25_cc_freq = cc;
        seed_fdma_iden(&state, iden, type, base, spac);

        MAC[1] = 0x83;
        MAC[2] = 0x90;
        MAC[3] = 0x81;
        MAC[4] = 0x55;
        MAC[5] = 0x66;
        MAC[6] = 0x10;
        MAC[7] = 0x0A; // channel 0x100A -> 851.125 MHz

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        ctx->state = P25_SM_TUNED;
        ctx->vc_freq_hz = 851500000; // camped on a different VC
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_eq_long("0x83 off-carrier no dispatch", ctx->grant_count, 0);

        ctx->vc_freq_hz = 851125000; // now matches the update's channel
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_eq_long("0x83 on-carrier dispatch", ctx->grant_count, 1);
    }

    // Case D5c2: SACCH grants apply service-option state to the decoded slot, not currentslot.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        state.currentslot = 0;
        rc |= expect_true("0x40 SACCH seed slot0",
                          seed_voice_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 0x1111U, 0x1111U, 0x010101U, 0x11U));
        rc |= expect_true("0x40 SACCH seed slot1",
                          seed_voice_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 0x2222U, 0x2222U, 0x020202U, 0x22U));
        dsd_call_snapshot before0 = {0};
        dsd_call_snapshot before1 = {0};
        (void)copy_call(&state, 0U, &before0);
        (void)copy_call(&state, 1U, &before1);

        MAC[1] = 0x40;
        MAC[2] = 0x93; // emergency, packet, priority 3
        MAC[3] = 0x10;
        MAC[4] = 0x0A;
        MAC[5] = 0x12;
        MAC[6] = 0x34;
        MAC[7] = 0x01;
        MAC[8] = 0x02;
        MAC[9] = 0x03;

        process_MAC_VPDU(&opts, &state, 1, P25_MAC_PDU_ACTIVE, MAC);
        dsd_call_snapshot after0 = {0};
        dsd_call_snapshot after1 = {0};
        (void)copy_call(&state, 0U, &after0);
        (void)copy_call(&state, 1U, &after1);
        rc |= expect_eq_long("0x40 SACCH slot0 epoch unchanged", (long)after0.epoch, (long)before0.epoch);
        rc |= expect_eq_long("0x40 SACCH slot1 epoch unchanged", (long)after1.epoch, (long)before1.epoch);
        rc |= expect_eq_long("0x40 SACCH slot0 svc unchanged", after0.service_options, 0x11);
        rc |= expect_eq_long("0x40 SACCH slot1 svc unchanged", after1.service_options, 0x22);
        const dsd_recent_activity_entry* recent = recent_activity(&state, 0U);
        rc |= expect_true("0x40 SACCH recent activity", recent != NULL);
        rc |= expect_eq_long("0x40 SACCH recent service", recent ? recent->observation.service_options : -1, 0x93);
        rc |= expect_eq_long("0x40 SACCH recent emergency", recent ? recent->observation.emergency : 0, 1);
    }

    // Case D5c3: shared explicit-grant helper also stores SACCH service bits on the decoded slot.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        state.currentslot = 1;
        rc |= expect_true("0xC0 SACCH seed slot0",
                          seed_voice_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 0x1111U, 0x1111U, 0x010101U, 0x11U));
        rc |= expect_true("0xC0 SACCH seed slot1",
                          seed_voice_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 0x2222U, 0x2222U, 0x020202U, 0x22U));
        dsd_call_snapshot before0 = {0};
        dsd_call_snapshot before1 = {0};
        (void)copy_call(&state, 0U, &before0);
        (void)copy_call(&state, 1U, &before1);

        MAC[1] = 0xC0;
        MAC[2] = 0x50; // encrypted packet
        MAC[3] = 0x10;
        MAC[4] = 0x0C;
        MAC[5] = 0x10;
        MAC[6] = 0x0D;
        MAC[7] = 0x22;
        MAC[8] = 0x22;
        MAC[9] = 0x01;
        MAC[10] = 0x02;
        MAC[11] = 0x03;

        process_MAC_VPDU(&opts, &state, 1, P25_MAC_PDU_ACTIVE, MAC);
        dsd_call_snapshot after0 = {0};
        dsd_call_snapshot after1 = {0};
        (void)copy_call(&state, 0U, &after0);
        (void)copy_call(&state, 1U, &after1);
        rc |= expect_eq_long("0xC0 SACCH slot0 epoch unchanged", (long)after0.epoch, (long)before0.epoch);
        rc |= expect_eq_long("0xC0 SACCH slot1 epoch unchanged", (long)after1.epoch, (long)before1.epoch);
        rc |= expect_eq_long("0xC0 SACCH slot0 svc unchanged", after0.service_options, 0x11);
        rc |= expect_eq_long("0xC0 SACCH slot1 svc unchanged", after1.service_options, 0x22);
        const dsd_recent_activity_entry* recent = recent_activity(&state, 0U);
        rc |= expect_true("0xC0 SACCH recent activity", recent != NULL);
        rc |= expect_eq_long("0xC0 SACCH recent service", recent ? recent->observation.service_options : -1, 0x50);
    }

    // Case D5c4: MFID90 grant helpers use the decoded SACCH slot for call state.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        state.currentslot = 1;
        rc |= expect_true("0xA3 SACCH seed slot0",
                          seed_voice_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 0x1111U, 0x1111U, 0x010101U, 0x11U));
        rc |= expect_true("0xA3 SACCH seed slot1",
                          seed_voice_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 0x2222U, 0x2222U, 0x020202U, 0x22U));
        dsd_call_snapshot before0 = {0};
        dsd_call_snapshot before1 = {0};
        (void)copy_call(&state, 0U, &before0);
        (void)copy_call(&state, 1U, &before1);

        MAC[1] = 0xA3;
        MAC[2] = 0x90;
        MAC[4] = 0x81; // emergency, priority 1
        MAC[5] = 0x10;
        MAC[6] = 0x0A;
        MAC[7] = 0x34;
        MAC[8] = 0x56;
        MAC[9] = 0x01;
        MAC[10] = 0x02;
        MAC[11] = 0x03;

        process_MAC_VPDU(&opts, &state, 1, P25_MAC_PDU_ACTIVE, MAC);
        dsd_call_snapshot after0 = {0};
        dsd_call_snapshot after1 = {0};
        (void)copy_call(&state, 0U, &after0);
        (void)copy_call(&state, 1U, &after1);
        rc |= expect_eq_long("0xA3 SACCH slot0 epoch unchanged", (long)after0.epoch, (long)before0.epoch);
        rc |= expect_eq_long("0xA3 SACCH slot1 epoch unchanged", (long)after1.epoch, (long)before1.epoch);
        const dsd_recent_activity_entry* recent = recent_activity(&state, 0U);
        rc |= expect_true("0xA3 SACCH recent activity", recent != NULL);
        rc |= expect_eq_long("0xA3 SACCH recent service", recent ? recent->observation.service_options : -1, 0x81);
        rc |= expect_eq_long("0xA3 SACCH recent emergency", recent ? recent->observation.emergency : 0, 1);
    }

    // Case D5d: encrypted MFID90 0xA3 grants become silent classification probes
    // when encrypted following is disabled.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");
        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 0;
        state.p25_cc_freq = cc;
        seed_fdma_iden(&state, iden, type, base, spac);

        MAC[1] = 0xA3;
        MAC[2] = 0x90;
        MAC[4] = 0x40;
        MAC[5] = 0x10;
        MAC[6] = 0x0A;
        MAC[7] = 0x22;
        MAC[8] = 0x22;
        MAC[9] = 0x01;
        MAC[10] = 0x02;
        MAC[11] = 0x03;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

        rc |= expect_true("0xA3 encrypted probe tunes", opts.trunk_is_tuned == 1);
        rc |= expect_eq_long("0xA3 encrypted probe gate closed", state.p25_p2_audio_allowed[0], 0);
        rc |=
            expect_eq_long("0xA3 encrypted probe pending", state.p25_crypto_state[0], DSD_P25_CRYPTO_ENCRYPTED_PENDING);
        rc |= expect_contains("0xA3 encrypted active", recent_notice(&state, 0U), "MFID90 Active Ch: 100A");
    }

    // Case D5e: MFID90 0x80 voice-user messages store service options.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.trunk_tune_enc_calls = 1;
        state.currentslot = 0;

        MAC[1] = 0x80;
        MAC[2] = 0x90;
        MAC[3] = 0xA5;
        MAC[4] = 0x34;
        MAC[5] = 0x56;
        MAC[6] = 0x01;
        MAC[7] = 0x02;
        MAC[8] = 0x03;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        dsd_call_snapshot call = {0};
        rc |= expect_true("0x80 canonical call", copy_call(&state, 0U, &call));
        rc |= expect_eq_long("0x80 target", (long)call.ota_target_id, 0x3456);
        rc |= expect_eq_long("0x80 source", (long)call.ota_source_id, 0x010203);
        rc |= expect_eq_long("0x80 kind", (long)call.kind, DSD_CALL_KIND_GROUP_VOICE);
        rc |= expect_eq_long("0x80 stored service options", call.service_options, 0xA5);
        rc |= expect_eq_long("0x80 emergency state", call.emergency, 1);
        rc |= expect_eq_long("0x80 priority state", call.priority, 5);
    }

    // Case D5e2: first regroup voice-user metadata preserves the patch-member policy target from the grant.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.trunk_use_allow_list = 1;
        state.synctype = DSD_SYNC_P25P2_POS;
        state.currentslot = 0;

        rc |= expect_eq_long("0x80 policy seed member", seed_policy_group(&state, 0x1234, "A", "PATCH-MEMBER"), 0);
        p25_patch_add_wgid(&state, 0x3456, 0x1234);
        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        ctx->slots[0].is_group = 1;
        ctx->slots[0].ota_tg = 0x3456;
        ctx->slots[0].target_id = 0x1234;

        MAC[1] = 0x80;
        MAC[2] = 0x90;
        MAC[3] = 0x00;
        MAC[4] = 0x34;
        MAC[5] = 0x56;
        MAC[6] = 0x01;
        MAC[7] = 0x02;
        MAC[8] = 0x03;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        dsd_call_snapshot call = {0};
        rc |= expect_true("0x80 policy member canonical call", copy_call(&state, 0U, &call));
        rc |= expect_eq_long("0x80 policy member ota target", (long)call.ota_target_id, 0x3456);
        rc |= expect_eq_long("0x80 policy member preserved", (long)call.policy_target_id, 0x1234);
        state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
        rc |= expect_eq_long("0x80 policy member audio", dsd_p25p2_decode_audio_allowed(&opts, &state, 0, 0), 1);

        ctx->slots[0].ota_tg = 0x3456;
        ctx->slots[0].target_id = 0x7777;
        MAC[4] = 0x45;
        MAC[5] = 0x67;
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x80 replacement canonical call", copy_call(&state, 0U, &call));
        rc |= expect_eq_long("0x80 stale policy replaced by ota", (long)call.policy_target_id, 0x4567);

        dsd_state_ext_free_all(&state);
    }

    // Case D5f: MFID90 0xA0 extended voice-user messages store service options.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.trunk_tune_enc_calls = 1;
        state.currentslot = 1;

        MAC[1] = 0xA0;
        MAC[2] = 0x90;
        MAC[4] = 0x40;
        MAC[5] = 0x45;
        MAC[6] = 0x67;
        MAC[7] = 0x0A;
        MAC[8] = 0x0B;
        MAC[9] = 0x0C;
        MAC[10] = 0x12;
        MAC[11] = 0x34;
        MAC[12] = 0x50;
        MAC[13] = 0x67;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        dsd_call_snapshot call = {0};
        rc |= expect_true("0xA0 canonical call", copy_call(&state, 1U, &call));
        rc |= expect_eq_long("0xA0 target", (long)call.ota_target_id, 0x4567);
        rc |= expect_eq_long("0xA0 source", (long)call.ota_source_id, 0x0A0B0C);
        rc |= expect_eq_long("0xA0 stored service options", call.service_options, 0x40);
        rc |= expect_eq_long("0xA0 encrypted classification", call.crypto, DSD_CALL_CRYPTO_ENCRYPTED_PENDING);
    }

    rc |= run_standard_regroup_voice_user_case(0x00, 0, "0x90/mfid00");
    rc |= run_standard_regroup_voice_user_case(0x01, 1, "0x90/mfid01");
    rc |= test_rejected_tdma_slot_voice_user_does_not_reopen_call();
    rc |= run_standard_regroup_voice_user_nonstandard_guard_case();

    // Case D6: Group Affiliation Response 0x68 accepts on low GAV bits, not status bits 5-6.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);

        MAC[1] = 0x68;
        MAC[3] = 0x20; // old parser saw GAV=1 from bits 5-6; correct low bits are accepted (0)
        MAC[4] = 0x12;
        MAC[5] = 0x34; // AGA
        MAC[6] = 0x45;
        MAC[7] = 0x67; // GA
        MAC[8] = 0x01;
        MAC[9] = 0x02;
        MAC[10] = 0x03; // TA

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_eq_long("0x68 accepted aff count", state.p25_aff_count, 1);
        rc |= expect_eq_long("0x68 accepted ga count", state.p25_ga_count, 1);
        rc |= expect_eq_long("0x68 accepted TA", state.p25_aff_rid[0], 0x010203);
        rc |= expect_eq_long("0x68 accepted GA rid", state.p25_ga_rid[0], 0x010203);
        rc |= expect_eq_long("0x68 accepted GA tg", state.p25_ga_tg[0], 0x4567);
    }

    // Case D7: Group Affiliation Response 0x68 rejects when low GAV bits are non-zero.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);

        MAC[1] = 0x68;
        MAC[3] = 0x82; // LG set, low GAV=2 rejected; old parser saw bits 5-6 as accepted (0)
        MAC[4] = 0x12;
        MAC[5] = 0x34;
        MAC[6] = 0x45;
        MAC[7] = 0x67;
        MAC[8] = 0x01;
        MAC[9] = 0x02;
        MAC[10] = 0x03;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_eq_long("0x68 rejected aff count", state.p25_aff_count, 0);
        rc |= expect_eq_long("0x68 rejected ga count", state.p25_ga_count, 0);
    }

    // Case D8: Location Registration Response 0x6B accepts and tracks TA -> group.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);

        MAC[0] = 0x07; // bridged P1 TSBK layout
        MAC[1] = 0x6B;
        MAC[2] = 0x00; // RV=0 accepted
        MAC[3] = 0x45;
        MAC[4] = 0x67; // group
        MAC[5] = 0x02; // RFSS
        MAC[6] = 0x03; // site
        MAC[7] = 0x0A;
        MAC[8] = 0x0B;
        MAC[9] = 0x0C; // target address

        process_MAC_VPDU_bridged_p1(&opts, &state, MAC);
        rc |= expect_eq_long("0x6B accepted aff count", state.p25_aff_count, 1);
        rc |= expect_eq_long("0x6B accepted ga count", state.p25_ga_count, 1);
        rc |= expect_eq_long("0x6B accepted TA", state.p25_aff_rid[0], 0x0A0B0C);
        rc |= expect_eq_long("0x6B accepted GA rid", state.p25_ga_rid[0], 0x0A0B0C);
        rc |= expect_eq_long("0x6B accepted GA tg", state.p25_ga_tg[0], 0x4567);
    }

    // Case D9: Location Registration Response 0x6B rejects do not track affiliation.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);

        MAC[0] = 0x07;
        MAC[1] = 0x6B;
        MAC[2] = 0x02; // RV=2 rejected
        MAC[3] = 0x45;
        MAC[4] = 0x67;
        MAC[7] = 0x0A;
        MAC[8] = 0x0B;
        MAC[9] = 0x0C;

        process_MAC_VPDU_bridged_p1(&opts, &state, MAC);
        rc |= expect_eq_long("0x6B rejected aff count", state.p25_aff_count, 0);
        rc |= expect_eq_long("0x6B rejected ga count", state.p25_ga_count, 0);
    }

    // Case E: a grant decoded through MAC VPDU remains eligible immediately
    // after an explicit release.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x40; // Group Voice Channel Grant
        MAC[2] = 0x00; // svc
        MAC[3] = 0x10;
        MAC[4] = 0x0A; // channel 0x100A -> 851.125 MHz
        MAC[5] = 0x12;
        MAC[6] = 0x34; // group
        MAC[7] = 0x00;
        MAC[8] = 0x00;
        MAC[9] = 0x02; // source

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x40 accepted after release", opts.trunk_is_tuned == 1);
        rc |= expect_eq_long("0x40 reassigned vc", state.p25_vc_freq[0], 851125000);
    }

    // Case E2: same-carrier TDMA grants decoded on a VC MAC still reach the state machine.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        const int tdma_iden = 2;
        const int ch_slot1 = (tdma_iden << 12) | 0x0003;
        const long vc_freq = 851012500;
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        opts.trunk_is_tuned = 1;
        state.p25_cc_freq = cc;
        state.p25_vc_freq[0] = vc_freq;
        state.p25_vc_freq[1] = vc_freq;
        state.trunk_vc_freq[0] = vc_freq;
        state.trunk_vc_freq[1] = vc_freq;
        seed_tdma_iden(&state, tdma_iden, /*type*/ 3, base, spac);

        MAC[1] = 0x40; // Group Voice Channel Grant
        MAC[2] = 0x00; // svc
        MAC[3] = (unsigned long long int)((ch_slot1 >> 8) & 0xFF);
        MAC[4] = (unsigned long long int)(ch_slot1 & 0xFF);
        MAC[5] = 0x23;
        MAC[6] = 0x45; // group
        MAC[7] = 0x00;
        MAC[8] = 0x00;
        MAC[9] = 0x07; // source

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        rc |= expect_eq_long("0x40 tuned same-carrier dispatch", ctx->grant_count, 1);
        rc |= expect_eq_long("0x40 tuned same-carrier channel", ctx->vc_channel, ch_slot1);
        rc |= expect_eq_long("0x40 tuned same-carrier tg", ctx->slots[1].ota_tg, 0x2345);
        rc |= expect_eq_long("0x40 tuned same-carrier src", ctx->vc_src, 7);
        rc |= expect_true("0x40 tuned same-carrier remains tuned", opts.trunk_is_tuned == 1);
    }

    // Case F: an LCCH VPDU grant seeds the current tuner as a recoverable CC before retuning.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.audio_in_type = AUDIO_IN_RTL;
        opts.rtlsdr_center_freq = (uint32_t)cc;
        state.synctype = DSD_SYNC_P25P2_POS;
        state.p2_is_lcch = 1;
        state.p25_cc_is_tdma = 2;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x40; // Group Voice Channel Grant
        MAC[2] = 0x00; // svc
        MAC[3] = 0x10;
        MAC[4] = 0x0A; // channel 0x100A -> 851.125 MHz
        MAC[5] = 0x12;
        MAC[6] = 0x34; // group
        MAC[7] = 0x00;
        MAC[8] = 0x00;
        MAC[9] = 0x02; // source

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x40 LCCH grant tuned", opts.trunk_is_tuned == 1);
        rc |= expect_eq_long("0x40 LCCH grant seeded CC", state.p25_cc_freq, cc);
        rc |= expect_eq_long("0x40 LCCH grant seeded trunk CC", state.trunk_cc_freq, cc);
        rc |= expect_eq_long("0x40 LCCH grant seeded LCN0", state.trunk_lcn_freq[0], cc);
        rc |= expect_true("0x40 LCCH grant marks TDMA CC", state.p25_cc_is_tdma == 1);
        rc |= expect_eq_long("0x40 LCCH grant vc", state.p25_vc_freq[0], 851125000);
    }

    // Case F2: an LCCH grant without a known or discoverable CC return target must not dispatch.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        state.synctype = DSD_SYNC_P25P2_POS;
        state.p2_is_lcch = 1;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x40; // Group Voice Channel Grant
        MAC[2] = 0x00; // svc
        MAC[3] = 0x10;
        MAC[4] = 0x0A; // channel 0x100A -> 851.125 MHz
        MAC[5] = 0x12;
        MAC[6] = 0x34; // group
        MAC[7] = 0x00;
        MAC[8] = 0x00;
        MAC[9] = 0x02; // source

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);

        rc |= expect_eq_long("0x40 unseeded LCCH grant not dispatched", p25_sm_get_ctx()->grant_count, 0);
        rc |= expect_true("0x40 unseeded LCCH grant not tuned", opts.trunk_is_tuned == 0);
        rc |= expect_eq_long("0x40 unseeded LCCH no p25 CC", state.p25_cc_freq, 0);
        rc |= expect_eq_long("0x40 unseeded LCCH no trunk CC", state.trunk_cc_freq, 0);
        rc |= expect_eq_long("0x40 unseeded LCCH no vc", state.p25_vc_freq[0], 0);
    }

    // Case G: traffic-channel MACs must not learn the current VC tuner frequency as the CC.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.audio_in_type = AUDIO_IN_RTL;
        opts.rtlsdr_center_freq = 852000000U;
        state.synctype = DSD_SYNC_P25P2_POS;
        state.p2_is_lcch = 0;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x40; // Group Voice Channel Grant carried on FACCH/SACCH traffic MAC
        MAC[2] = 0x00; // svc
        MAC[3] = 0x10;
        MAC[4] = 0x0A; // channel 0x100A -> 851.125 MHz
        MAC[5] = 0x12;
        MAC[6] = 0x34; // group
        MAC[7] = 0x00;
        MAC[8] = 0x00;
        MAC[9] = 0x02; // source

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x40 traffic MAC not tuned", opts.trunk_is_tuned == 0);
        rc |= expect_eq_long("0x40 traffic MAC no p25 CC seed", state.p25_cc_freq, 0);
        rc |= expect_eq_long("0x40 traffic MAC no trunk CC seed", state.trunk_cc_freq, 0);
        rc |= expect_eq_long("0x40 traffic MAC no vc", state.p25_vc_freq[0], 0);
    }

    // Case H: first live VPDU grant can use the generic trunk CC alias when the P25 alias is still unknown.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        state.trunk_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x40; // Group Voice Channel Grant
        MAC[2] = 0x00; // svc
        MAC[3] = 0x10;
        MAC[4] = 0x0A; // channel 0x100A -> 851.125 MHz
        MAC[5] = 0x12;
        MAC[6] = 0x34; // group
        MAC[7] = 0x00;
        MAC[8] = 0x00;
        MAC[9] = 0x02; // source

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x40 trunk alias CC tuned", opts.trunk_is_tuned == 1);
        rc |= expect_eq_long("0x40 trunk alias p25 CC", state.p25_cc_freq, cc);
        rc |= expect_eq_long("0x40 trunk alias trunk CC", state.trunk_cc_freq, cc);
        rc |= expect_eq_long("0x40 trunk alias vc", state.p25_vc_freq[0], 851125000);
    }

    // Case I: compact grant-update paths remain eligible after an explicit release.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x42; // Group Voice Channel Grant Update - Implicit
        MAC[2] = 0x10;
        MAC[3] = 0x0A; // channel1 0x100A -> 851.125 MHz
        MAC[4] = 0x12;
        MAC[5] = 0x34; // group1
        MAC[6] = 0x10;
        MAC[7] = 0x0A; // channel2 same as channel1, so only one candidate is tried
        MAC[8] = 0x12;
        MAC[9] = 0x35; // group2

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x42 accepted after release", opts.trunk_is_tuned == 1);
        rc |= expect_eq_long("0x42 reassigned vc", state.p25_vc_freq[0], 851125000);
    }

    // Case J: no-SVC 0x42 grants are suppressed after a proven encrypted call.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 0;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;
        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        p25_emit_enc_lockout_once_typed(&opts, &state, 0, 0x1234, /*svc_bits*/ 0, 1, DSD_ENC_LOCKOUT_ALGID_UNKNOWN, 0);

        MAC[1] = 0x42; // Group Voice Channel Grant Update - Implicit
        MAC[2] = 0x10;
        MAC[3] = 0x0A; // channel1 0x100A -> 851.125 MHz
        MAC[4] = 0x12;
        MAC[5] = 0x34; // group1
        MAC[6] = 0x10;
        MAC[7] = 0x0A; // channel2 same as channel1, so only one candidate is tried
        MAC[8] = 0x12;
        MAC[9] = 0x35; // group2

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x42 suppressed by transient enc cache", opts.trunk_is_tuned == 0);
        rc |= expect_eq_long("0x42 transient enc cache no vc", state.p25_vc_freq[0], 0);
    }

    // Case K: rejected P2 NSBs still prove the system carries TDMA voice without changing return CC metadata.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_is_tuned = 1;
        state.p25_cc_freq = cc;
        state.trunk_cc_freq = cc;
        state.p25_cc_is_tdma = 0;
        state.p2_wacn = 0x11111;
        state.p2_sysid = 0x222;
        state.p2_cc = 0x333;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;

        MAC[1] = 0x7B; // Network Status Broadcast - Abbreviated
        MAC[2] = 0x01; // LRA
        MAC[3] = 0xAB;
        MAC[4] = 0xCD;
        MAC[5] = 0xE1; // WACN 0xABCDE, SYSID high nibble 0x1
        MAC[6] = 0x23; // SYSID low byte
        MAC[7] = 0x10;
        MAC[8] = 0x0A; // channel 0x100A -> 851.125 MHz, rejected while selected CC is 851 MHz
        MAC[9] = 0x00; // sysclass
        MAC[10] = 0x00;
        MAC[11] = 0x55; // NAC

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("p2 rejected nsb sets system tdma hint", state.p25_sys_is_tdma == 1);
        rc |= expect_true("p2 rejected nsb preserves cc modulation", state.p25_cc_is_tdma == 0);
        rc |= expect_eq_long("p2 rejected nsb preserves p25 cc", state.p25_cc_freq, cc);
        rc |= expect_eq_long("p2 rejected nsb preserves trunk cc", state.trunk_cc_freq, cc);
        rc |= expect_eq_long("p2 rejected nsb preserves wacn", (long)state.p2_wacn, 0x11111);
        rc |= expect_eq_long("p2 rejected nsb preserves sysid", (long)state.p2_sysid, 0x222);
        rc |= expect_eq_long("p2 rejected nsb preserves nac", (long)state.p2_cc, 0x333);
        rc |= expect_eq_long("p2 rejected nsb proves no nac", state.p2_cc_verified, 0);
    }

    // Case K: P2 abbreviated NSB with unknown IDEN keeps identity metadata but
    // does not promote the unresolved channel to current CC or LCN0.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        state.p2_wacn = 0x11111;
        state.p2_sysid = 0x222;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;
        state.p25_pending_announcement_count = 1;
        state.p25_pending_announcements[0].populated = 1;
        state.p25_pending_announcements[0].channel = 0x1001;

        MAC[1] = 0x7B;
        MAC[2] = 0x05; // LRA
        MAC[3] = 0xAB;
        MAC[4] = 0xCD;
        MAC[5] = 0xE1;
        MAC[6] = 0x23;
        MAC[7] = 0x80;
        MAC[8] = 0x0A; // unknown IDEN 8
        MAC[9] = 0x00;
        MAC[10] = 0x00;
        MAC[11] = 0x55;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("p2 unknown-iden nsb marks system tdma", state.p25_sys_is_tdma == 1);
        rc |= expect_true("p2 unknown-iden nsb does not mark cc tdma", state.p25_cc_is_tdma == 0);
        rc |= expect_eq_long("p2 unknown-iden nsb p25 cc empty", state.p25_cc_freq, 0);
        rc |= expect_eq_long("p2 unknown-iden nsb trunk cc empty", state.trunk_cc_freq, 0);
        rc |= expect_eq_long("p2 unknown-iden nsb lcn0 empty", state.trunk_lcn_freq[0], 0);
        rc |= expect_eq_long("p2 unknown-iden nsb wacn", (long)state.p2_wacn, 0xABCDE);
        rc |= expect_eq_long("p2 unknown-iden nsb sysid", (long)state.p2_sysid, 0x123);
        rc |= expect_eq_long("p2 unknown-iden nsb nac", (long)state.p2_cc, 0x055);
        // Issue #575: the checked broadcast names the NAC on this carrier, so the seed is proven.
        rc |= expect_eq_long("p2 nsb proves the nac", state.p2_cc_verified, 1);
        rc |= expect_eq_long("p2 unknown-iden nsb lra", state.p25_site_lra, 0x05);
        rc |= expect_eq_long("p2 unknown-iden nsb lra valid", state.p25_site_lra_valid, 1);
        rc |= expect_eq_long("p2 unknown-iden nsb clears stale iden", state.p25_iden_fdma[iden].populated, 0);
        rc |= expect_eq_long("p2 unknown-iden nsb clears explicit iden", state.p25_chan_tdma_explicit[iden], 0);
        rc |= expect_eq_long("p2 unknown-iden nsb clears pending", state.p25_pending_announcement_count, 0);
    }

    // Issue #575: under -F an LCCH MAC_SIGNAL that failed its CRC still reaches the VPDU decoder. A network status
    // broadcast in it proves nothing: the seed it names stays unproven until a broadcast that passed its CRC names it,
    // abbreviated or extended.
    for (int extended = 0; extended < 2; extended++) {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        state.p2_wacn = 0xABCDE;
        state.p2_sysid = 0x123;
        state.p2_cc = 0x055;
        state.p2_cc_verified = 0U;
        MAC[1] = extended ? 0xFB : 0x7B;
        MAC[2] = 0x05; // LRA
        MAC[3] = 0xAB;
        MAC[4] = 0xCD;
        MAC[5] = 0xE1;
        MAC[6] = 0x23;
        MAC[7] = 0x80;
        MAC[8] = 0x0A; // unknown IDEN 8
        if (extended) {
            MAC[9] = 0x80;
            MAC[10] = 0x0A;
            MAC[12] = 0x00;
            MAC[13] = 0x55; // NAC
        } else {
            MAC[11] = 0x55; // NAC
        }

        process_MAC_VPDU_crc(&opts, &state, 1, P25_MAC_PDU_SIGNAL, MAC, 0);
        rc |= expect_eq_long(extended ? "p2 failed-crc nsb-ext proves no nac" : "p2 failed-crc nsb proves no nac",
                             state.p2_cc_verified, 0);
        process_MAC_VPDU_crc(&opts, &state, 1, P25_MAC_PDU_SIGNAL, MAC, 1);
        rc |= expect_eq_long(extended ? "p2 checked nsb-ext proves the nac" : "p2 checked nsb proves the nac",
                             state.p2_cc_verified, 1);
        rc |= expect_eq_long("p2 nsb keeps the seed", (long)state.p2_cc, 0x055);
    }

    // Issue #804: a checked network status naming another WACN/SYSID on the same NAC replaces the seed, which drops
    // the old one's proof, and proves the new seed itself.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        state.p2_wacn = 0x11111;
        state.p2_sysid = 0x222;
        state.p2_cc = 0x055;
        state.p2_cc_verified = 1U;
        MAC[1] = 0x7B;
        MAC[2] = 0x05; // LRA
        MAC[3] = 0xAB;
        MAC[4] = 0xCD;
        MAC[5] = 0xE1;
        MAC[6] = 0x23;
        MAC[7] = 0x80;
        MAC[8] = 0x0A;  // unknown IDEN 8
        MAC[11] = 0x55; // NAC

        process_MAC_VPDU_crc(&opts, &state, 1, P25_MAC_PDU_SIGNAL, MAC, 1);
        rc |= expect_true("p2 checked nsb replaces the seed's system",
                          state.p2_wacn == 0xABCDE && state.p2_sysid == 0x123 && state.p2_cc == 0x055);
        rc |= expect_eq_long("p2 checked nsb proves the replaced seed", state.p2_cc_verified, 1);
    }

    // Case L: P2 extended NSB with unknown IDEN keeps identity metadata but
    // does not promote the unresolved channel to current CC.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        state.p2_wacn = 0x11111;
        state.p2_sysid = 0x222;
        state.p25_iden_tdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 2;
        state.p25_pending_announcement_count = 1;
        state.p25_pending_announcements[0].populated = 1;
        state.p25_pending_announcements[0].channel = 0x1002;

        MAC[1] = 0xFB;
        MAC[2] = 0x06; // LRA
        MAC[3] = 0xAB;
        MAC[4] = 0xCD;
        MAC[5] = 0xE1;
        MAC[6] = 0x23;
        MAC[7] = 0x80;
        MAC[8] = 0x0A; // CHAN-T unknown IDEN 8
        MAC[9] = 0x80;
        MAC[10] = 0x0B; // CHAN-R unknown IDEN 8
        MAC[12] = 0x00;
        MAC[13] = 0x56;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("p2 unknown-iden nsb-ext marks system tdma", state.p25_sys_is_tdma == 1);
        rc |= expect_true("p2 unknown-iden nsb-ext does not mark cc tdma", state.p25_cc_is_tdma == 0);
        rc |= expect_eq_long("p2 unknown-iden nsb-ext p25 cc empty", state.p25_cc_freq, 0);
        rc |= expect_eq_long("p2 unknown-iden nsb-ext trunk cc empty", state.trunk_cc_freq, 0);
        rc |= expect_eq_long("p2 unknown-iden nsb-ext lcn0 empty", state.trunk_lcn_freq[0], 0);
        rc |= expect_eq_long("p2 unknown-iden nsb-ext wacn", (long)state.p2_wacn, 0xABCDE);
        rc |= expect_eq_long("p2 unknown-iden nsb-ext sysid", (long)state.p2_sysid, 0x123);
        rc |= expect_eq_long("p2 unknown-iden nsb-ext nac", (long)state.p2_cc, 0x056);
        rc |= expect_eq_long("p2 unknown-iden nsb-ext lra", state.p25_site_lra, 0x06);
        rc |= expect_eq_long("p2 unknown-iden nsb-ext lra valid", state.p25_site_lra_valid, 1);
        rc |= expect_eq_long("p2 unknown-iden nsb-ext clears stale iden", state.p25_iden_tdma[iden].populated, 0);
        rc |= expect_eq_long("p2 unknown-iden nsb-ext clears explicit iden", state.p25_chan_tdma_explicit[iden], 0);
        rc |= expect_eq_long("p2 unknown-iden nsb-ext clears pending", state.p25_pending_announcement_count, 0);
    }

    // Case M: accepted P2 abbreviated NSB on an LCCH (a TDMA control channel)
    // promotes the current CC to TDMA, stores system identity, seeds LCN0,
    // and confirms matching IDEN provenance.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 1;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_iden_fdma[iden].wacn = 0xABCDE;
        state.p25_iden_fdma[iden].sysid = 0x123;

        MAC[1] = 0x7B; // Network Status Broadcast - Abbreviated
        MAC[2] = 0x01; // LRA
        MAC[3] = 0xAB;
        MAC[4] = 0xCD;
        MAC[5] = 0xE1; // WACN 0xABCDE, SYSID high nibble 0x1
        MAC[6] = 0x23; // SYSID low byte
        MAC[7] = 0x10;
        MAC[8] = 0x0A; // channel 0x100A -> 851.125 MHz
        MAC[9] = 0x00; // sysclass
        MAC[10] = 0x00;
        MAC[11] = 0x55; // NAC

        state.p2_is_lcch = 1;
        process_MAC_VPDU(&opts, &state, 1 /* SACCH: LCCH */, P25_MAC_PDU_SIGNAL, MAC);
        rc |= expect_true("p2 accepted nsb marks system tdma", state.p25_sys_is_tdma == 1);
        rc |= expect_true("p2 accepted nsb marks cc tdma", state.p25_cc_is_tdma == 1);
        rc |= expect_eq_long("p2 accepted nsb p25 cc", state.p25_cc_freq, 851125000);
        rc |= expect_eq_long("p2 accepted nsb trunk cc", state.trunk_cc_freq, 851125000);
        rc |= expect_eq_long("p2 accepted nsb lcn0", state.trunk_lcn_freq[0], 851125000);
        rc |= expect_eq_long("p2 accepted nsb wacn", (long)state.p2_wacn, 0xABCDE);
        rc |= expect_eq_long("p2 accepted nsb sysid", (long)state.p2_sysid, 0x123);
        rc |= expect_eq_long("p2 accepted nsb nac", (long)state.p2_cc, 0x055);
        rc |= expect_eq_long("p2 accepted nsb confirms iden", state.p25_iden_fdma[iden].trust, 2);
    }

    // Case M2: rejected voice-followed abbreviated NSB must not overwrite
    // current-site LRA metadata from a different control channel.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_is_tuned = 1;
        state.p25_cc_freq = 851000000;
        state.trunk_cc_freq = 851000000;
        state.p25_site_lra = 0x44;
        state.p25_site_lra_valid = 1;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].populated = 1;

        MAC[1] = 0x7B;
        MAC[2] = 0x01;
        MAC[3] = 0xAB;
        MAC[4] = 0xCD;
        MAC[5] = 0xE1;
        MAC[6] = 0x23;
        MAC[7] = 0x10;
        MAC[8] = 0x0A;
        MAC[10] = 0x00;
        MAC[11] = 0x55;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_eq_long("p2 rejected voice nsb preserves p25 cc", state.p25_cc_freq, 851000000);
        rc |= expect_eq_long("p2 rejected voice nsb preserves lra", state.p25_site_lra, 0x44);
        rc |= expect_eq_long("p2 rejected voice nsb preserves lra valid", state.p25_site_lra_valid, 1);
    }

    // Case N: accepted P2 extended NSB on an LCCH resolves both T/R channels and
    // updates TDMA CC identity through the same state-machine notification path.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].populated = 1;

        MAC[1] = 0xFB; // Network Status Broadcast - Extended
        MAC[2] = 0x02; // LRA
        MAC[3] = 0xAB;
        MAC[4] = 0xCD;
        MAC[5] = 0xE1; // WACN 0xABCDE, SYSID high nibble 0x1
        MAC[6] = 0x23; // SYSID low byte
        MAC[7] = 0x10;
        MAC[8] = 0x0A; // CHAN-T 0x100A
        MAC[9] = 0x10;
        MAC[10] = 0x0B; // CHAN-R 0x100B
        MAC[12] = 0x00;
        MAC[13] = 0x56; // NAC

        state.p2_is_lcch = 1;
        process_MAC_VPDU(&opts, &state, 1 /* SACCH: LCCH */, P25_MAC_PDU_SIGNAL, MAC);
        rc |= expect_true("p2 accepted nsb-ext marks system tdma", state.p25_sys_is_tdma == 1);
        rc |= expect_true("p2 accepted nsb-ext marks cc tdma", state.p25_cc_is_tdma == 1);
        rc |= expect_eq_long("p2 accepted nsb-ext p25 cc", state.p25_cc_freq, 851125000);
        rc |= expect_eq_long("p2 accepted nsb-ext trunk cc", state.trunk_cc_freq, 851125000);
        rc |= expect_eq_long("p2 accepted nsb-ext chan-t cache", state.trunk_chan_map[0x100A], 851125000);
        rc |= expect_eq_long("p2 accepted nsb-ext chan-r cache", state.trunk_chan_map[0x100B], 851137500);
        rc |= expect_eq_long("p2 accepted nsb-ext wacn", (long)state.p2_wacn, 0xABCDE);
        rc |= expect_eq_long("p2 accepted nsb-ext sysid", (long)state.p2_sysid, 0x123);
        rc |= expect_eq_long("p2 accepted nsb-ext nac", (long)state.p2_cc, 0x056);
    }

    // Case N2: rejected voice-followed extended NSB must not overwrite
    // current-site LRA metadata from a different control channel.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_is_tuned = 1;
        state.p25_cc_freq = 851000000;
        state.trunk_cc_freq = 851000000;
        state.p25_site_lra = 0x45;
        state.p25_site_lra_valid = 1;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].populated = 1;

        MAC[1] = 0xFB;
        MAC[2] = 0x02;
        MAC[3] = 0xAB;
        MAC[4] = 0xCD;
        MAC[5] = 0xE1;
        MAC[6] = 0x23;
        MAC[7] = 0x10;
        MAC[8] = 0x0A;
        MAC[9] = 0x10;
        MAC[10] = 0x0B;
        MAC[12] = 0x00;
        MAC[13] = 0x56;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_eq_long("p2 rejected voice nsb-ext preserves p25 cc", state.p25_cc_freq, 851000000);
        rc |= expect_eq_long("p2 rejected voice nsb-ext preserves lra", state.p25_site_lra, 0x45);
        rc |= expect_eq_long("p2 rejected voice nsb-ext preserves lra valid", state.p25_site_lra_valid, 1);
    }

    // Case O: encrypted explicit multi-grants publish channel state and tune the
    // selected candidate as a silent classification probe.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 0;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x25; // Group Voice Channel Grant Update Multiple - Explicit
        MAC[2] = 0x40; // encrypted svc1
        MAC[3] = 0x10;
        MAC[4] = 0x0A;
        MAC[5] = 0x00;
        MAC[6] = 0x00;
        MAC[7] = 0x12;
        MAC[8] = 0x34;
        MAC[9] = 0x40; // encrypted svc2
        MAC[10] = 0x10;
        MAC[11] = 0x0B;
        MAC[12] = 0x00;
        MAC[13] = 0x00;
        MAC[14] = 0x56;
        MAC[15] = 0x78;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x25 encrypted multi probe tunes", opts.trunk_is_tuned == 1);
        rc |= expect_eq_long("0x25 encrypted multi probe vc", state.p25_vc_freq[0], 851125000);
        rc |= expect_eq_long("0x25 encrypted multi probe pending", state.p25_crypto_state[0],
                             DSD_P25_CRYPTO_ENCRYPTED_PENDING);
        rc |= expect_contains("0x25 encrypted multi active ch1", recent_notice(&state, 0U), "Active Ch: 100A");
        rc |= expect_contains("0x25 encrypted multi active ch2", recent_notice(&state, 0U), "Ch: 100B");
        rc |= expect_contains("0x25 encrypted multi active ch group1", recent_notice(&state, 0U), "TG: 4660");
        rc |= expect_contains("0x25 encrypted multi active ch group2", recent_notice(&state, 0U), "TG: 22136");
    }

    // Case P: MAC words are specified as octets. If high bits leak into a
    // word, the VPDU decoder must mask them before rendering active channels.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x25; // Group Voice Channel Grant Update Multiple - Explicit
        MAC[2] = 0x00;
        MAC[3] = 0x10;
        MAC[4] = 0x0A;
        MAC[5] = 0x00;
        MAC[6] = 0x00;
        MAC[7] = 0xCE6387; // group high octet should become 0x87
        MAC[8] = 0x00;
        MAC[9] = 0x00;
        MAC[10] = 0xBF776F; // channel high octet should become 0x6F
        MAC[11] = 0x10;
        MAC[12] = 0x00;
        MAC[13] = 0x00;
        MAC[14] = 0x00;
        MAC[15] = 0x3E;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_contains("0x25 octet clamp active ch1", recent_notice(&state, 0U), "Active Ch: 100A");
        rc |= expect_contains("0x25 octet clamp active ch2", recent_notice(&state, 0U), "Ch: 6F10");
        rc |= expect_contains("0x25 octet clamp group1", recent_notice(&state, 0U), "TG: 34560");
        rc |= expect_contains("0x25 octet clamp group2", recent_notice(&state, 0U), "TG: 62");
    }

    // Case O2: a clear explicit grant must be selected before an earlier
    // encrypted grant can tune a different carrier as a silent probe.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 0;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x25;
        MAC[2] = 0x40; // encrypted probe listed first
        MAC[3] = 0x10;
        MAC[4] = 0x0A;
        MAC[7] = 0x12;
        MAC[8] = 0x34;
        MAC[9] = 0x00; // eligible clear call on another carrier
        MAC[10] = 0x10;
        MAC[11] = 0x0B;
        MAC[14] = 0x56;
        MAC[15] = 0x78;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x25 mixed update tunes", opts.trunk_is_tuned == 1);
        rc |= expect_eq_long("0x25 mixed update prefers clear vc", state.p25_vc_freq[0], 851137500);
        rc |= expect_eq_long("0x25 mixed update clear classification", state.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
    }

    // Case O3: rejecting a cached encrypted candidate must not stop the
    // multi-grant decoder from selecting a later uncached probe.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 0;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;
        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        p25_emit_enc_lockout_once_typed(&opts, &state, 0, 0x1234, /*svc_bits*/ 0x40, 1, DSD_ENC_LOCKOUT_ALGID_UNKNOWN,
                                        0);

        MAC[1] = 0x25;
        MAC[2] = 0x40; // cached encrypted group
        MAC[3] = 0x10;
        MAC[4] = 0x0A;
        MAC[7] = 0x12;
        MAC[8] = 0x34;
        MAC[9] = 0x40; // uncached encrypted group
        MAC[10] = 0x10;
        MAC[11] = 0x0B;
        MAC[14] = 0x56;
        MAC[15] = 0x78;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x25 cached first candidate falls through", opts.trunk_is_tuned == 1);
        rc |= expect_eq_long("0x25 later uncached probe selected", state.p25_vc_freq[0], 851137500);
        rc |= expect_eq_long("0x25 later uncached probe pending", state.p25_crypto_state[0],
                             DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    }

    // Case Q: encrypted implicit triple updates also tune one silent probe while
    // refreshing all active-channel state.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 0;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x05; // Group Voice Channel Grant Update Multiple - Implicit
        MAC[2] = 0x40;
        MAC[3] = 0x10;
        MAC[4] = 0x0A;
        MAC[5] = 0x12;
        MAC[6] = 0x34;
        MAC[7] = 0x40;
        MAC[8] = 0x10;
        MAC[9] = 0x0B;
        MAC[10] = 0x56;
        MAC[11] = 0x78;
        MAC[12] = 0x40;
        MAC[13] = 0x10;
        MAC[14] = 0x0C;
        MAC[15] = 0x9A;
        MAC[16] = 0xBC;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x05 encrypted triple probe tunes", opts.trunk_is_tuned == 1);
        rc |= expect_eq_long("0x05 encrypted triple probe vc", state.p25_vc_freq[0], 851125000);
        rc |= expect_eq_long("0x05 encrypted triple probe pending", state.p25_crypto_state[0],
                             DSD_P25_CRYPTO_ENCRYPTED_PENDING);
        rc |= expect_contains("0x05 encrypted triple active group1", recent_notice(&state, 0U), "TG: 4660");
        rc |= expect_contains("0x05 encrypted triple active group2", recent_notice(&state, 0U), "TG: 22136");
        rc |= expect_contains("0x05 encrypted triple active group3", recent_notice(&state, 0U), "TG: 39612");
    }

    // Case Q2: standard TDMA 0x05 with service option 0x90 is still a grant update, not MFID90 BSI.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x05;
        MAC[2] = 0x90; // service options, not a vendor MFID
        MAC[3] = 0x10;
        MAC[4] = 0x0A;
        MAC[5] = 0x12;
        MAC[6] = 0x34;
        MAC[7] = 0x00;
        MAC[8] = 0x10;
        MAC[9] = 0x0B;
        MAC[10] = 0x56;
        MAC[11] = 0x78;
        MAC[12] = 0x00;
        MAC[13] = 0x10;
        MAC[14] = 0x0C;
        MAC[15] = 0x9A;
        MAC[16] = 0xBC;

        dsd_test_capture_stderr cap;
        if (dsd_test_capture_stderr_begin(&cap, "p25_p2_0x05_not_bsi") != 0) {
            return 100;
        }
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        if (dsd_test_capture_stderr_end(&cap) != 0) {
            return 101;
        }

        char out[4096];
        if (read_capture_file(cap.path, out, sizeof out) != 0) {
            return 102;
        }
        (void)remove(cap.path);

        rc |=
            expect_contains("0x05 output is grant update", out, "Group Voice Channel Grant Update Multiple - Implicit");
        rc |= expect_not_contains("0x05 output is not BSI", out, "System Broadcast (BSI)");
        rc |= expect_contains("0x05 svc 0x90 active group1", recent_notice(&state, 0U), "TG: 4660");
    }

    // Case Q3: implicit multi-grants likewise select a later clear call before
    // considering an encrypted silent probe on another carrier.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 0;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x05;
        MAC[2] = 0x40; // encrypted probe listed first
        MAC[3] = 0x10;
        MAC[4] = 0x0A;
        MAC[5] = 0x12;
        MAC[6] = 0x34;
        MAC[7] = 0x00; // eligible clear call on another carrier
        MAC[8] = 0x10;
        MAC[9] = 0x0B;
        MAC[10] = 0x56;
        MAC[11] = 0x78;
        MAC[12] = 0x40;
        MAC[13] = 0x10;
        MAC[14] = 0x0C;
        MAC[15] = 0x9A;
        MAC[16] = 0xBC;

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_true("0x05 mixed update tunes", opts.trunk_is_tuned == 1);
        rc |= expect_eq_long("0x05 mixed update prefers clear vc", state.p25_vc_freq[0], 851137500);
        rc |= expect_eq_long("0x05 mixed update clear classification", state.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
    }

    // Case R: telephone interconnect grants carry service state and tune like
    // private calls when private-call following is enabled.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_private_calls = 1;
        state.p25_cc_freq = cc;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[0] = 0x07; // implicit telephone grant uses the unshifted VPDU layout
        MAC[1] = 0x48; // Telephone Interconnect Voice Channel Grant - implicit
        MAC[2] = 0x93; // emergency, packet, priority 3
        MAC[3] = 0x10;
        MAC[4] = 0x0A;
        MAC[5] = 0x00;
        MAC[6] = 0x2A; // timer
        MAC[7] = 0x03;
        MAC[8] = 0x04;
        MAC[9] = 0x05; // target

        process_MAC_VPDU_bridged_p1(&opts, &state, MAC);
        rc |= expect_true("0x48 telephone no unsupported tune", opts.trunk_is_tuned == 0);
        rc |= expect_eq_long("0x48 telephone no vc", state.p25_vc_freq[0], 0);
        rc |= expect_contains("0x48 telephone active", recent_notice(&state, 0U), "Active Tele Ch: 100A");
        rc |= expect_contains("0x48 telephone target", recent_notice(&state, 0U), "TGT: 197637");
        const dsd_recent_activity_entry* recent = recent_activity(&state, 0U);
        rc |= expect_eq_long("0x48 telephone svc", recent ? recent->observation.service_options : -1, 0x93);
        rc |= expect_eq_long("0x48 telephone emergency", recent ? recent->observation.emergency : 0, 1);
        dsd_call_snapshot no_call = {0};
        rc |= expect_eq_long("0x48 telephone grant is not voice epoch", copy_call(&state, 0U, &no_call), 0);
    }

    // Case S0: explicit SNDCP data grants use the data-grant SM surface and respect data tuning policy.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_private_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        opts.trunk_tune_data_calls = 0;
        state.p25_cc_freq = 851000000;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x54;
        MAC[2] = 0x22;
        MAC[3] = 0x10;
        MAC[4] = 0x0A;
        MAC[5] = 0x10;
        MAC[6] = 0x0B;
        MAC[7] = 0x03;
        MAC[8] = 0x04;
        MAC[9] = 0x05;

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_eq_long("0x54 data disabled no callback", p25_sm_get_ctx()->grant_count, 0);

        opts.trunk_tune_data_calls = 1;
        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        rc |= expect_eq_long("0x54 data callback", ctx->grant_count, 1);
        rc |= expect_eq_long("0x54 data callback channel", ctx->vc_channel, 0x100A);
        rc |= expect_eq_long("0x54 data callback svc", ctx->slots[0].svc_bits, P25_SM_SVC_UNKNOWN);
        rc |= expect_eq_long("0x54 data callback dst", ctx->slots[0].dst, 0x030405);
        rc |= expect_eq_long("0x54 data callback src", ctx->vc_src, 0);
    }

    // Case S1: L3Harris data grants also use the data-grant SM surface.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);

        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_private_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        opts.trunk_tune_data_calls = 1;
        state.p25_cc_freq = 851000000;
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0xA0;
        MAC[2] = 0xA4;
        MAC[3] = 0x09;
        MAC[4] = 0x00;
        MAC[5] = 0x10;
        MAC[6] = 0x0A;
        MAC[7] = 0x03;
        MAC[8] = 0x04;
        MAC[9] = 0x05;

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        rc |= expect_eq_long("Harris A0 data callback", ctx->grant_count, 1);
        rc |= expect_eq_long("Harris A0 data channel", ctx->vc_channel, 0x100A);
        rc |= expect_eq_long("Harris A0 data dst", ctx->slots[0].dst, 0x030405);
        rc |= expect_eq_long("Harris A0 data src", ctx->vc_src, 0);

        DSD_MEMSET(MAC, 0, sizeof MAC);
        MAC[1] = 0xAC;
        MAC[2] = 0xA4;
        MAC[3] = 0x0C;
        MAC[4] = 0x00;
        MAC[5] = 0x10;
        MAC[6] = 0x0A;
        MAC[7] = 0x03;
        MAC[8] = 0x04;
        MAC[9] = 0x05;
        MAC[10] = 0x98;
        MAC[11] = 0x04;
        MAC[12] = 0x18;

        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        ctx = p25_sm_get_ctx();
        rc |= expect_eq_long("Harris AC data callback", ctx->grant_count, 1);
        rc |= expect_eq_long("Harris AC data channel", ctx->vc_channel, 0x100A);
        rc |= expect_eq_long("Harris AC data dst", ctx->slots[0].dst, 0x030405);
        rc |= expect_eq_long("Harris AC data src", ctx->vc_src, 0x980418);
    }

    // Case S: explicit SNDCP data grants update data-channel state in playback
    // mode, with P25p2 playback mirroring both TDMA slots.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 0;
        state.synctype = DSD_SYNC_P25P2_POS;
        rc |= expect_true("0x54 data seed active voice", seed_voice_call(&state, 0U, DSD_CALL_KIND_PRIVATE_VOICE,
                                                                         0x030405U, 0x030405U, 0x010203U, 0U));
        dsd_call_snapshot voice_before = {0};
        (void)copy_call(&state, 0U, &voice_before);
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0x54; // SNDCP Data Channel Grant - explicit
        MAC[2] = 0x22; // DSO
        MAC[3] = 0x10;
        MAC[4] = 0x0A; // CHAN-T
        MAC[5] = 0x10;
        MAC[6] = 0x0B; // CHAN-R
        MAC[7] = 0x03;
        MAC[8] = 0x04;
        MAC[9] = 0x05; // target

        /* A MAC whose CRC failed (-F) leaves the playback frequency, the channel map and the activity as they were. */
        state.p25_vc_freq[0] = state.p25_vc_freq[1] = 852000000;
        process_MAC_VPDU_crc(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC, 0);
        rc |= expect_eq_long("0x54 failed-crc keeps vc0", state.p25_vc_freq[0], 852000000);
        rc |= expect_eq_long("0x54 failed-crc keeps vc1", state.p25_vc_freq[1], 852000000);
        rc |= expect_eq_long("0x54 failed-crc learns no channel row", state.trunk_chan_map[0x100A], 0);
        rc |= expect_not_contains("0x54 failed-crc no activity", recent_notice(&state, 0U), "Active Data Ch");

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_eq_long("0x54 checked learns the channel row", state.trunk_chan_map[0x100A], 851125000);
        rc |= expect_contains("0x54 data active", recent_notice(&state, 0U), "Active Data Ch: 100A");
        rc |= expect_contains("0x54 data target", recent_notice(&state, 0U), "TGT: 197637");
        rc |= expect_eq_long("0x54 data vc0", state.p25_vc_freq[0], 851125000);
        rc |= expect_eq_long("0x54 data vc1", state.p25_vc_freq[1], 851125000);
        dsd_call_snapshot voice_after = {0};
        (void)copy_call(&state, 0U, &voice_after);
        rc |= expect_eq_long("0x54 data preserves voice epoch", (long)voice_after.epoch, (long)voice_before.epoch);
        /* A data grant's channel is for display: it is not kept as the frequency of the voice call that has the same
           target (p25_conventional_grant_note()). */
        rc |= expect_eq_long("0x54 data keeps no voice-call frequency",
                             (long)p25_conventional_grant_frequency(&state, 0, 0x030405U), 0);
    }

    // Case T: L3Harris private data grants use vendor MFID 0xA4 offsets.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 0;
        state.synctype = DSD_SYNC_P25P2_POS;
        rc |= expect_true("Harris A0 seed active voice", seed_voice_call(&state, 0U, DSD_CALL_KIND_PRIVATE_VOICE,
                                                                         0x030405U, 0x030405U, 0x010203U, 0U));
        dsd_call_snapshot voice_before = {0};
        (void)copy_call(&state, 0U, &voice_before);
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0xA0;
        MAC[2] = 0xA4;
        MAC[3] = 0x09;
        MAC[4] = 0x00;
        MAC[5] = 0x10;
        MAC[6] = 0x0A; // channel
        MAC[7] = 0x03;
        MAC[8] = 0x04;
        MAC[9] = 0x05; // target

        /* As the SNDCP grant: a failed CRC (-F) changes no playback frequency, channel row or activity. */
        process_MAC_VPDU_crc(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC, 0);
        rc |= expect_eq_long("Harris A0 failed-crc no vc0", state.p25_vc_freq[0], 0);
        rc |= expect_eq_long("Harris A0 failed-crc learns no channel row", state.trunk_chan_map[0x100A], 0);
        rc |= expect_not_contains("Harris A0 failed-crc no activity", recent_notice(&state, 0U), "Harris Data Ch");

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_contains("Harris A0 active", recent_notice(&state, 0U), "Harris Data Ch: 100A");
        rc |= expect_contains("Harris A0 target", recent_notice(&state, 0U), "TGT: 197637");
        rc |= expect_eq_long("Harris A0 vc0", state.p25_vc_freq[0], 851125000);
        rc |= expect_eq_long("Harris A0 vc1", state.p25_vc_freq[1], 851125000);
        dsd_call_snapshot voice_after = {0};
        (void)copy_call(&state, 0U, &voice_after);
        rc |= expect_eq_long("Harris A0 preserves voice epoch", (long)voice_after.epoch, (long)voice_before.epoch);
        /* A data grant's channel is for display: it is not kept as the frequency of the voice call that has the same
           target (p25_conventional_grant_note()). */
        rc |= expect_eq_long("Harris A0 keeps no voice-call frequency",
                             (long)p25_conventional_grant_frequency(&state, 0, 0x030405U), 0);
    }

    // Case U: L3Harris unit-to-unit data grants include both target and source radios.
    {
        static dsd_opts opts;
        static dsd_state state;
        unsigned long long int MAC[24] = {0};
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        p25_sm_release(p25_sm_get_ctx(), &opts, &state, "explicit-release");

        opts.trunk_enable = 0;
        state.synctype = DSD_SYNC_P25P2_POS;
        rc |= expect_true("Harris AC seed active voice", seed_voice_call(&state, 0U, DSD_CALL_KIND_PRIVATE_VOICE,
                                                                         0x030405U, 0x030405U, 0x010203U, 0U));
        dsd_call_snapshot voice_before = {0};
        (void)copy_call(&state, 0U, &voice_before);
        state.p25_iden_fdma[iden].base_freq = base;
        state.p25_iden_fdma[iden].chan_type = type;
        state.p25_iden_fdma[iden].chan_spac = spac;
        state.p25_iden_fdma[iden].trust = 2;
        state.p25_iden_fdma[iden].populated = 1;
        state.p25_chan_tdma_explicit[iden] = 1;

        MAC[1] = 0xAC;
        MAC[2] = 0xA4;
        MAC[3] = 0x0C;
        MAC[4] = 0x00;
        MAC[5] = 0x10;
        MAC[6] = 0x0A; // channel
        MAC[7] = 0x03;
        MAC[8] = 0x04;
        MAC[9] = 0x05; // target
        MAC[10] = 0x98;
        MAC[11] = 0x04;
        MAC[12] = 0x18; // source

        /* A failed CRC (-F) publishes no row, the one naming both radios included, and changes no playback frequency
           or channel row. */
        const char* const notice_before = recent_notice(&state, 0U);
        char row_before[DSD_RECENT_ACTIVITY_TEXT_SIZE];
        DSD_SNPRINTF(row_before, sizeof row_before, "%s", notice_before);
        process_MAC_VPDU_crc(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC, 0);
        rc |= expect_true("Harris AC failed-crc leaves the activity row",
                          strcmp(recent_notice(&state, 0U), row_before) == 0);
        rc |= expect_not_contains("Harris AC failed-crc no activity", recent_notice(&state, 0U), "Harris Data Ch");
        rc |= expect_eq_long("Harris AC failed-crc no vc0", state.p25_vc_freq[0], 0);
        rc |= expect_eq_long("Harris AC failed-crc learns no channel row", state.trunk_chan_map[0x100A], 0);

        process_MAC_VPDU(&opts, &state, 0, P25_MAC_PDU_ACTIVE, MAC);
        rc |= expect_contains("Harris AC active", recent_notice(&state, 0U), "Harris Data Ch: 100A");
        rc |= expect_contains("Harris AC target", recent_notice(&state, 0U), "TGT: 197637");
        rc |= expect_contains("Harris AC source", recent_notice(&state, 0U), "SRC: 9962520");
        rc |= expect_eq_long("Harris AC vc0", state.p25_vc_freq[0], 851125000);
        rc |= expect_eq_long("Harris AC vc1", state.p25_vc_freq[1], 851125000);
        dsd_call_snapshot voice_after = {0};
        (void)copy_call(&state, 0U, &voice_after);
        rc |= expect_eq_long("Harris AC preserves voice epoch", (long)voice_after.epoch, (long)voice_before.epoch);
        /* A data grant's channel is for display: it is not kept as the frequency of the voice call that has the same
           target (p25_conventional_grant_note()). */
        rc |= expect_eq_long("Harris AC keeps no voice-call frequency",
                             (long)p25_conventional_grant_frequency(&state, 0, 0x030405U), 0);
    }

    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
