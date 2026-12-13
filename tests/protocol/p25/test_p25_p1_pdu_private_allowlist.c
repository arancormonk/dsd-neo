// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Verify private-grant allow-list behavior in the P25p1 PDU helper path. */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/protocol/p25/p25_cc_activity.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/protocol/p25/p25p1_pdu_trunking.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../test_support/radio_policy_test.h"
#include "dsd-neo/core/enc_lockout.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/source_alias.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/protocol/p25/p25_cc_candidates.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

static int g_group_grant_count;
static int g_last_group_channel;
static int g_last_group_svc;
static int g_last_group_tg;
static int g_last_group_src;

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "%s: expected true\n", tag);
        return 1;
    }
    return 0;
}

static int
recent_activity(dsd_state* state, dsd_recent_activity_entry* entry) {
    dsd_recent_activity_snapshot recent;
    if (dsd_recent_activity_copy_snapshot(state, &recent) <= 0) {
        DSD_MEMSET(entry, 0, sizeof(*entry));
        return 0;
    }
    *entry = recent.entries[0];
    return entry->notice[0] != '\0';
}

static void
reset_calls(void) {
    g_group_grant_count = 0;
    g_last_group_channel = 0;
    g_last_group_svc = 0;
    g_last_group_tg = 0;
    g_last_group_src = 0;
}

static int
seed_policy_group(dsd_state* st, uint32_t id, const char* mode, const char* name) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(id, mode, name, DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return 1;
    }
    return dsd_tg_policy_append_exact(st, &row);
}

long int
// NOLINTNEXTLINE(misc-use-internal-linkage)
process_channel_to_freq(dsd_opts* opts, dsd_state* state, int channel) {
    (void)opts;
    (void)state;
    if (channel == 0x100A) {
        return 851125000;
    }
    return 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_state_trunk_lcn_user_list_present(const dsd_opts* opts, const dsd_state* state) {
    (void)state;
    return (opts != NULL && opts->chan_in_file[0] != '\0') ? 1 : 0;
}

/* Row 0 is the only row these paths write; the core helper's revision stamps are covered by CORE_STATE_TRUNK_LCN_AVOID. */
int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_state_trunk_lcn_freq_write(dsd_state* state, int row, long int hz) {
    if (state == NULL || row < 0 || row >= DSD_TRUNK_LCN_EMBEDDED) {
        return -1;
    }
    state->trunk_lcn_freq[row] = hz;
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_cc_record_neighbor_frequencies(const dsd_opts* opts, dsd_state* state, const long* freqs, int count) {
    (void)opts;
    (void)state;
    (void)freqs;
    (void)count;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_confirm_idens_for_current_site(dsd_state* state) {
    (void)state;
}

int
p25_cc_add_candidate(dsd_state* state, long freq_hz, int bump_added) {
    (void)state;
    (void)freq_hz;
    (void)bump_added;
    return 0;
}

void
p25_store_site_lra(dsd_state* state, uint8_t lra) {
    (void)state;
    (void)lra;
}

void
p25_store_site_network_active(dsd_state* state, uint8_t network_active) {
    (void)state;
    (void)network_active;
}

void
p25_store_protected_control_channel(dsd_state* state, uint8_t algid) {
    (void)state;
    (void)algid;
}

size_t
p25_format_adjacent_cfva(uint8_t cfva, char* out, size_t out_len) {
    (void)cfva;
    if (out && out_len > 0) {
        out[0] = '\0';
    }
    return 0;
}

int
p25_announce_neighbor_channel(const dsd_opts* opts, dsd_state* state,
                              const p25_neighbor_channel_announcement_t* announcement) {
    (void)opts;
    (void)state;
    (void)announcement;
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_reset_iden_tables(dsd_state* state) {
    (void)state;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_update_system_identity(dsd_state* state, unsigned long long wacn, unsigned long long sysid) {
    if (!state || (wacn == 0 && sysid == 0)) {
        return 0;
    }
    if ((state->p2_wacn != 0 || state->p2_sysid != 0) && (state->p2_wacn != wacn || state->p2_sysid != sysid)) {
        p25_reset_iden_tables(state);
    }
    state->p2_wacn = wacn;
    state->p2_sysid = sysid;
    return 1;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
process_MAC_VPDU(dsd_opts* opts, dsd_state* state, int type, p25_mac_pdu_type pdu_type,
                 unsigned long long int MAC[24]) {
    (void)opts;
    (void)state;
    (void)type;
    (void)pdu_type;
    (void)MAC;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_emit_enc_lockout_once_typed(dsd_opts* opts, dsd_state* state, uint8_t slot, int tg, int svc_bits, int is_group,
                                int algid, int keyid) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)tg;
    (void)svc_bits;
    (void)is_group;
    (void)algid;
    (void)keyid;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_seed_cc_from_current_tuner_if_unknown(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
p25_sm_note_regroup_grant(p25_sm_ctx_t* ctx, int sg) {
    (void)ctx;
    (void)sg;
}

/* The validated-control helper (issue #703) is the SM's; this harness keeps its activity semantics. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_note_validated_cc(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    p25_sm_note_cc_activity(state);
}

/* The learned control-channel type's setter, as the real one writes it (its change log aside). */
void
p25_sm_set_cc_modulation(const dsd_opts* opts, dsd_state* state, int is_tdma, const char* reason, long advertised_hz) {
    (void)opts;
    (void)reason;
    (void)advertised_hz;
    if (state) {
        state->p25_cc_is_tdma = is_tdma ? 1 : 0;
    }
}

static p25_sm_ctx_t g_sm_ctx;

p25_sm_ctx_t*
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_get_ctx(void) {
    return &g_sm_ctx;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_event(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    (void)ctx;
    if (!ev || ev->type != P25_SM_EV_GRANT) {
        return;
    }
    if (!ev->is_group) {
        if (opts && state) {
            state->p25_sm_tune_count++;
            opts->trunk_is_tuned = 1;
        }
        return;
    }
    g_group_grant_count++;
    g_last_group_channel = ev->channel;
    g_last_group_svc = ev->svc_bits;
    g_last_group_tg = ev->tg;
    g_last_group_src = ev->src;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_apply_group_grant_policy(dsd_opts* opts, dsd_state* state, int channel, int svc_bits, int tg, int src) {
    (void)channel;
    (void)src;
    if (opts && state && opts->trunk_enable == 1 && opts->trunk_tune_enc_calls == 0 && (svc_bits & 0x40) && tg > 0) {
        p25_emit_enc_lockout_once_typed(opts, state, 0, tg, svc_bits, 1, DSD_ENC_LOCKOUT_ALGID_UNKNOWN, 0);
    }
}

/* The trunking-off grant frequency kept with the target it named (issue #575). */
static uint32_t g_conventional_grant_target;
static long g_conventional_grant_freq;

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_conventional_grant_note(dsd_state* state, uint32_t target, long int freq) {
    (void)state;
    g_conventional_grant_target = target;
    g_conventional_grant_freq = freq;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_aff_register(dsd_state* state, uint32_t rid) {
    (void)state;
    (void)rid;
}

void
p25_aff_register_assigned(dsd_state* state, uint32_t assigned, const p25_home_id* home, uint32_t serving_wacn,
                          uint16_t serving_sys) {
    (void)state;
    (void)assigned;
    (void)home;
    (void)serving_wacn;
    (void)serving_sys;
}

/* p25_unit_activity.c looks up the address a home SUID holds on the serving system; this harness keeps no table. */
int
p25_aff_assigned_for_home(const dsd_state* state, const p25_home_id* home, uint32_t serving_wacn, uint16_t serving_sys,
                          uint32_t* assigned) {
    (void)state;
    (void)home;
    (void)serving_wacn;
    (void)serving_sys;
    (void)assigned;
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_ga_add(dsd_state* state, uint32_t rid, uint16_t tg) {
    (void)state;
    (void)rid;
    (void)tg;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_format_chan_suffix(const dsd_state* state, uint16_t channel, int slot_hint, char* out, size_t out_sz) {
    (void)state;
    (void)channel;
    (void)slot_hint;
    if (!out || out_sz == 0) {
        return;
    }
    out[0] = '\0';
}

int
main(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state st;
    uint8_t mpdu[64];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&st, 0, sizeof st);
    DSD_MEMSET(mpdu, 0, sizeof mpdu);

    opts.trunk_enable = 1;
    opts.trunk_tune_private_calls = 1;
    opts.trunk_tune_data_calls = 1;
    opts.trunk_tune_enc_calls = 1;
    opts.trunk_use_allow_list = 1;
    st.p25_cc_freq = 851000000;

    // FDMA IDEN for channel 0x100A.
    int id = 1;
    st.p25_chan_iden = id;
    // Populate new dual-array
    st.p25_iden_fdma[id].base_freq = 851000000 / 5;
    st.p25_iden_fdma[id].chan_type = 1;
    st.p25_iden_fdma[id].chan_spac = 100;
    st.p25_iden_fdma[id].trust = 2;
    st.p25_iden_fdma[id].populated = 1;
    st.p25_chan_tdma_explicit[id] = 1; // FDMA known

    // Build ALT MBT Unit-to-Unit Voice Channel Grant - Extended (opcode 0x06).
    mpdu[0] = 0x37; // outbound ALT MBT format
    mpdu[2] = 0x00; // MFID standard
    mpdu[6] = 0x02; // header plus two data blocks
    mpdu[7] = 0x06; // opcode: UU Voice Channel Grant Extended
    mpdu[8] = 0x00; // svc clear
    mpdu[3] = 0x00;
    mpdu[4] = 0x00;
    mpdu[5] = 0x02; // source
    mpdu[19] = 0x00;
    mpdu[20] = 0x00;
    mpdu[21] = 0x01; // target
    mpdu[22] = 0x10;
    mpdu[23] = 0x0A; // channel
    mpdu[24] = 0x10;
    mpdu[25] = 0x0A; // channelr

    unsigned before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    (void)p25_decode_pdu_trunking(&opts, &st, mpdu, sizeof mpdu);
    rc |= expect_true("p1 pdu private unknown blocked in allow-list", st.p25_sm_tune_count == before);

    rc |= expect_true("policy seed private target", seed_policy_group(&st, 1u, "A", "UU-ALLOW") == 0);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    (void)p25_decode_pdu_trunking(&opts, &st, mpdu, sizeof mpdu);
    rc |= expect_true("p1 pdu private known target tunes", st.p25_sm_tune_count == before + 1);

    // The parser's private-call allow-list prefilter must not consume the
    // centralized state machine's encrypted-voice classification probe.
    mpdu[8] = 0x40;
    opts.trunk_tune_enc_calls = 0;
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    (void)p25_decode_pdu_trunking(&opts, &st, mpdu, sizeof mpdu);
    rc |= expect_true("p1 pdu encrypted private grant reaches probe policy", st.p25_sm_tune_count == before + 1);
    mpdu[8] = 0x00;
    opts.trunk_tune_enc_calls = 1;

    /* Issue #1041: a source field holding a special address names no radio. The prefilter judges the grant without a
       source, so a radio row for that number refuses nothing, and the activity row names no source. */
    rc |=
        expect_true("radio row on a special address", dsd_test_install_radio_policy(&st, 0xFFFFFDU, "B", 0, 0, 0) == 0);
    mpdu[3] = 0xFF;
    mpdu[4] = 0xFF;
    mpdu[5] = 0xFD; // source: System Default
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    (void)p25_decode_pdu_trunking(&opts, &st, mpdu, sizeof mpdu);
    rc |= expect_true("p1 pdu private grant from a special address tunes", st.p25_sm_tune_count == before + 1);
    dsd_recent_activity_entry special_entry;
    rc |= expect_true("special-source private grant activity", recent_activity(&st, &special_entry));
    rc |= expect_true("special-source activity has no source", special_entry.observation.ota_source_id == 0U);
    rc |= expect_true("special-source activity text names no source",
                      strstr(special_entry.notice, "SRC") == NULL && strstr(special_entry.notice, "16777213") == NULL);
    /* The individual data grant's prefilter (opcode 0x10) judges the same way. */
    uint8_t data_grant[64];
    DSD_MEMSET(data_grant, 0, sizeof data_grant);
    data_grant[0] = 0x37;
    data_grant[3] = 0xFF;
    data_grant[4] = 0xFF;
    data_grant[5] = 0xFD; // source: System Default
    data_grant[6] = 0x02;
    data_grant[7] = 0x10;  // Individual Data Channel Grant MBT
    data_grant[21] = 0x01; // target 1
    data_grant[22] = 0x10;
    data_grant[23] = 0x0A; // channel
    data_grant[24] = 0x10;
    data_grant[25] = 0x0A;
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    (void)p25_decode_pdu_trunking(&opts, &st, data_grant, sizeof data_grant);
    rc |= expect_true("p1 pdu data grant from a special address tunes", st.p25_sm_tune_count == before + 1);
    dsd_source_alias_install(&st, NULL);
    mpdu[3] = 0x00;
    mpdu[4] = 0x00;
    mpdu[5] = 0x02;

    rc |= expect_true("policy seed group grant", seed_policy_group(&st, 0x1234u, "A", "TG-ALLOW") == 0);
    DSD_MEMSET(mpdu, 0, sizeof mpdu);
    mpdu[0] = 0x37; // outbound ALT MBT
    mpdu[2] = 0x00;
    mpdu[6] = 0x01; // header plus one data block
    mpdu[7] = 0x00; // Group Voice Channel Grant - Explicit
    mpdu[8] = 0x00; // clear voice service
    mpdu[3] = 0x01;
    mpdu[4] = 0x02;
    mpdu[5] = 0x03; // source
    mpdu[14] = 0x10;
    mpdu[15] = 0x0A;
    mpdu[16] = 0x10;
    mpdu[17] = 0x0A;
    mpdu[18] = 0x12;
    mpdu[19] = 0x34; // group
    opts.trunk_enable = 1;
    opts.trunk_use_allow_list = 0;
    opts.trunk_tune_enc_calls = 1;
    opts.payload = 0;
    opts.trunk_is_tuned = 0;
    reset_calls();
    (void)p25_decode_pdu_trunking(&opts, &st, mpdu, sizeof mpdu);
    dsd_recent_activity_entry activity;
    rc |= expect_true("p1 pdu group activity", recent_activity(&st, &activity));
    rc |= expect_true("p1 pdu group activity kind", activity.observation.kind == DSD_CALL_KIND_GROUP_VOICE);
    rc |= expect_true("p1 pdu group emergency state", activity.observation.emergency == 0U);
    rc |= expect_true("p1 pdu group priority state", activity.observation.priority == 0U);
    rc |= expect_true("p1 pdu group activity target", activity.observation.ota_target_id == 0x1234U);
    rc |= expect_true("p1 pdu group activity notice", strstr(activity.notice, "TG: 4660") != NULL);
    rc |= expect_true("p1 pdu group grant reaches the state machine once", g_group_grant_count == 1);
    rc |= expect_true("p1 pdu group grant fields", g_last_group_tg == 0x1234 && g_last_group_src == 0x010203
                                                       && g_last_group_channel == 0x100A && g_last_group_svc == 0);

    DSD_MEMSET(mpdu, 0, sizeof mpdu);
    mpdu[0] = 0x37;
    mpdu[2] = 0x00;
    mpdu[6] = 0x01; // header plus one data block
    mpdu[7] = 0x08; // Telephone Interconnect Voice Channel Grant
    mpdu[3] = 0x01;
    mpdu[4] = 0x02;
    mpdu[5] = 0x03; // target
    mpdu[12] = 0x10;
    mpdu[13] = 0x0A;
    mpdu[16] = 0x00;
    mpdu[17] = 0x20; // timer
    opts.trunk_enable = 0;
    opts.trunk_use_allow_list = 0;
    opts.payload = 0;
    opts.trunk_is_tuned = 0;
    st.synctype = DSD_SYNC_P25P1_POS;
    st.p25_vc_freq[0] = 0;
    st.p25_vc_freq[1] = 0;
    dsd_call_observation telephone_call = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_PRIVATE_VOICE,
        .ota_target_id = 0x010203U,
        .policy_target_id = 0x010203U,
    };
    rc |= expect_true("seed telephone canonical call",
                      dsd_call_state_observe(&st, &telephone_call, DSD_CALL_BOUNDARY_BEGIN) == 1);
    reset_calls();
    (void)p25_decode_pdu_trunking(&opts, &st, mpdu, sizeof mpdu);
    rc |= expect_true("p1 pdu telephone nontrunk p1 vc freq", st.p25_vc_freq[0] == 851125000);
    rc |= expect_true("p1 pdu telephone p1 leaves slot 2 freq", st.p25_vc_freq[1] == 0);
    rc |= expect_true("p1 pdu telephone keeps the frequency with the target the grant named",
                      g_conventional_grant_target == 0x010203U && g_conventional_grant_freq == 851125000);
    rc |= expect_true("p1 pdu telephone no trunk tune hook",
                      g_group_grant_count == 0 && st.p25_sm_tune_count == before + 1);
    rc |= expect_true("p1 pdu telephone activity", recent_activity(&st, &activity));
    rc |= expect_true("p1 pdu telephone activity kind", activity.observation.kind == DSD_CALL_KIND_PRIVATE_VOICE);
    rc |= expect_true("p1 pdu telephone activity notice", strstr(activity.notice, "Active Tele Ch: 100A") != NULL);

    rc |= expect_true("policy seed mfid90 sg", seed_policy_group(&st, 0x2222u, "A", "SG-ALLOW") == 0);
    DSD_MEMSET(mpdu, 0, sizeof mpdu);
    mpdu[0] = 0x37;
    mpdu[2] = 0x90;
    mpdu[6] = 0x01; // header plus one data block
    mpdu[7] = 0x02; // MFID90 Group Regroup Channel Grant - Explicit
    mpdu[3] = 0x04;
    mpdu[4] = 0x05;
    mpdu[5] = 0x06; // source
    mpdu[12] = 0x10;
    mpdu[13] = 0x0A;
    mpdu[14] = 0x10;
    mpdu[15] = 0x0A;
    mpdu[16] = 0x22;
    mpdu[17] = 0x22; // supergroup
    opts.trunk_enable = 1;
    opts.trunk_use_allow_list = 0;
    opts.trunk_tune_enc_calls = 1;
    opts.trunk_is_tuned = 0;
    reset_calls();
    (void)p25_decode_pdu_trunking(&opts, &st, mpdu, sizeof mpdu);
    rc |= expect_true("p1 pdu mfid90 activity", recent_activity(&st, &activity));
    rc |= expect_true("p1 pdu mfid90 activity kind", activity.observation.kind == DSD_CALL_KIND_GROUP_VOICE);
    rc |= expect_true("p1 pdu mfid90 activity notice", strstr(activity.notice, "SG: 8738") != NULL);
    rc |= expect_true("p1 pdu mfid90 grant reaches the state machine once", g_group_grant_count == 1);
    rc |= expect_true("p1 pdu mfid90 grant fields", g_last_group_tg == 0x2222 && g_last_group_src == 0x040506
                                                        && g_last_group_channel == 0x100A && g_last_group_svc == 0);

    DSD_MEMSET(mpdu, 0, sizeof mpdu);
    mpdu[0] = 0x17; // inbound ALT MBT ISP
    mpdu[2] = 0x00;
    mpdu[6] = 0x01; // header plus one data block
    mpdu[7] = 0x04; // inbound UU voice service request, not an outbound grant
    mpdu[8] = 0x00;
    mpdu[14] = 0x10;
    mpdu[15] = 0x0A;
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 0;
    reset_calls();
    before = st.p25_sm_tune_count;
    (void)dsd_recent_activity_clear_all(&st);
    (void)p25_decode_pdu_trunking(&opts, &st, mpdu, sizeof mpdu);
    rc |= expect_true("inbound ambtc uu no tune", st.p25_sm_tune_count == before);
    rc |= expect_true("inbound ambtc uu no recent grant", !recent_activity(&st, &activity));
    rc |= expect_true("inbound ambtc uu no group callback", g_group_grant_count == 0);

    DSD_MEMSET(mpdu, 0, sizeof mpdu);
    mpdu[0] = 0x15; // inbound UMBTC ISP
    mpdu[2] = 0x00;
    mpdu[6] = 0x01;  // header plus one data block
    mpdu[12] = 0x08; // explicit telephone dial request
    opts.trunk_is_tuned = 0;
    reset_calls();
    before = st.p25_sm_tune_count;
    (void)p25_decode_pdu_trunking(&opts, &st, mpdu, sizeof mpdu);
    rc |= expect_true("inbound umbtc dial no tune", st.p25_sm_tune_count == before);
    rc |= expect_true("inbound umbtc dial no group callback", g_group_grant_count == 0);

    DSD_MEMSET(mpdu, 0, sizeof mpdu);
    mpdu[0] = 0x17; // inbound Motorola protected ISP
    mpdu[2] = 0x90;
    mpdu[6] = 0x01; // header plus one data block
    mpdu[7] = 0x00; // group regroup voice request, not MFID90 grant
    mpdu[16] = 0x22;
    mpdu[17] = 0x22;
    opts.trunk_is_tuned = 0;
    reset_calls();
    (void)dsd_recent_activity_clear_all(&st);
    (void)p25_decode_pdu_trunking(&opts, &st, mpdu, sizeof mpdu);
    rc |= expect_true("inbound mfid90 regroup no group callback", g_group_grant_count == 0);
    rc |= expect_true("inbound mfid90 regroup no recent grant", !recent_activity(&st, &activity));

    dsd_state_ext_free_all(&st);

    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
