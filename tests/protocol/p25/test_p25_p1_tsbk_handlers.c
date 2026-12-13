// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-suspicious-include)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * P25 P1 TSBK handler tests: verify deterministic vendor handler side effects
 * without depending on live TSBK dibit capture or terminal text formatting.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/unit_activity.h>
#include <dsd-neo/core/unit_activity_reason.h>
#include <dsd-neo/protocol/p25/p25_12.h>
#include <dsd-neo/protocol/p25/p25_callsign.h>
#include <dsd-neo/protocol/p25/p25_cc_activity.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/protocol/p25/p25_status_symbol.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "p25_mfid90_utils.h"
#include "test_support.h"
#include "unit_activity_capture.h"

static int g_add_wgid_count;
static int g_add_wuid_count;
static int g_remove_wgid_count;
static int g_update_count;
static int g_kas_count;
static int g_clear_count;
static int g_seed_count;
static int g_grant_count;
static int g_group_data_grant_count;
static int g_indiv_data_grant_count;
static uint32_t g_last_private_policy_src; /* the source the last private-call evaluation judged */
static int g_mac_count;
static unsigned long long g_mac_form[24];
static int g_last_sg;
static int g_last_wgid;
static uint32_t g_last_wuid;
static int g_last_update_patch;
static int g_last_update_active;
static int g_last_key;
static int g_last_alg;
static int g_last_ssn;
static int g_last_grant_channel;
static int g_last_grant_svc;
static int g_last_grant_tg;
static int g_last_grant_src;
static p25_sm_grant_provenance_e g_last_grant_provenance;
static int g_last_group_data_grant_channel;
static int g_last_group_data_grant_svc;
static int g_last_group_data_grant_tg;
static int g_last_group_data_grant_src;
static int g_last_indiv_data_grant_channel;
static int g_last_indiv_data_grant_svc;
static int g_last_indiv_data_grant_dst;
static int g_last_indiv_data_grant_src;
static int g_neighbor_update_count;
static int g_neighbor_update_last_count;
static long g_neighbor_update_last_freq;
static int g_confirm_idens_count;
static int g_process_channel_count;
static int g_last_process_channel;
static long int g_channel_freq;
static int g_soft_llr_count;
static int g_soft_llr_list_count;
static int g_crc_call_count;
static int g_crc_accept_call;
static int g_candidate_count;
static int g_release_count;

enum { TEST_TSBK_BYTES_PER_BLOCK = 12 };

static uint8_t g_candidate_bytes[P25_12_MAX_CANDIDATES][TEST_TSBK_BYTES_PER_BLOCK];
static uint8_t g_soft_llr_bytes[TEST_TSBK_BYTES_PER_BLOCK];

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

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_patch_update(dsd_state* state, int sgid, int is_patch, int active) {
    (void)state;
    g_update_count++;
    g_last_sg = sgid;
    g_last_update_patch = is_patch;
    g_last_update_active = active;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_patch_add_wgid(dsd_state* state, int sgid, int wgid) {
    (void)state;
    g_add_wgid_count++;
    g_last_sg = sgid;
    g_last_wgid = wgid;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_patch_add_wuid(dsd_state* state, int sgid, uint32_t wuid) {
    (void)state;
    g_add_wuid_count++;
    g_last_sg = sgid;
    g_last_wuid = wuid;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_patch_remove_wgid(dsd_state* state, int sgid, int wgid) {
    (void)state;
    g_remove_wgid_count++;
    g_last_sg = sgid;
    g_last_wgid = wgid;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_patch_clear_sg(dsd_state* state, int sgid) {
    (void)state;
    g_clear_count++;
    g_last_sg = sgid;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_patch_prepare_grg_update(dsd_state* state, int sgid, int is_patch, int active, int ssn) {
    (void)state;
    (void)ssn;
    g_update_count++;
    g_last_sg = sgid;
    g_last_update_patch = is_patch;
    g_last_update_active = active;
    if (!active) {
        g_clear_count++;
        return 0;
    }
    return 1;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_patch_set_kas(dsd_state* state, int sgid, int key, int alg, int ssn) {
    (void)state;
    g_kas_count++;
    g_last_sg = sgid;
    g_last_key = key;
    g_last_alg = alg;
    g_last_ssn = ssn;
}

long int
// NOLINTNEXTLINE(misc-use-internal-linkage)
process_channel_to_freq(const dsd_opts* opts, dsd_state* state, int channel) {
    (void)opts;
    (void)state;
    g_process_channel_count++;
    g_last_process_channel = channel;
    return g_channel_freq;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_format_chan_suffix(const dsd_state* state, uint16_t chan, int slot_hint, char* out, size_t outsz) {
    (void)state;
    (void)slot_hint;
    DSD_SNPRINTF(out, outsz, "/%04X", chan);
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_seed_cc_from_current_tuner_if_unknown(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_seed_count++;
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
    (void)opts;
    (void)state;
    if (!ev || ev->type != P25_SM_EV_GRANT) {
        return;
    }
    if (ev->is_group && ev->data_call_override > 0) {
        g_group_data_grant_count++;
        g_last_group_data_grant_channel = ev->channel;
        g_last_group_data_grant_svc = ev->svc_bits;
        g_last_group_data_grant_tg = ev->tg;
        g_last_group_data_grant_src = ev->src;
    } else if (ev->is_group) {
        g_grant_count++;
        g_last_grant_channel = ev->channel;
        g_last_grant_svc = ev->svc_bits;
        g_last_grant_tg = ev->tg;
        g_last_grant_src = ev->src;
        g_last_grant_provenance = ev->grant_provenance;
    } else if (ev->data_call_override > 0) {
        g_indiv_data_grant_count++;
        g_last_indiv_data_grant_channel = ev->channel;
        g_last_indiv_data_grant_svc = ev->svc_bits;
        g_last_indiv_data_grant_dst = ev->dst;
        g_last_indiv_data_grant_src = ev->src;
    }
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_release(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason) {
    (void)ctx;
    (void)opts;
    (void)state;
    (void)reason;
    g_release_count++;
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
    g_neighbor_update_count++;
    g_neighbor_update_last_count = count;
    g_neighbor_update_last_freq = (freqs != NULL && count > 0) ? freqs[0] : 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_confirm_idens_for_current_site(dsd_state* state) {
    (void)state;
    g_confirm_idens_count++;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_update_system_identity(dsd_state* state, unsigned long long wacn, unsigned long long sysid) {
    if (!state || (wacn == 0 && sysid == 0)) {
        return 0;
    }
    if ((state->p2_wacn != 0 || state->p2_sysid != 0) && (state->p2_wacn != wacn || state->p2_sysid != sysid)) {
        DSD_MEMSET(state->p25_iden_fdma, 0, sizeof(state->p25_iden_fdma));
        DSD_MEMSET(state->p25_iden_tdma, 0, sizeof(state->p25_iden_tdma));
        DSD_MEMSET(state->p25_chan_tdma_explicit, 0, sizeof(state->p25_chan_tdma_explicit));
        DSD_MEMSET(state->p25_pending_announcements, 0, sizeof(state->p25_pending_announcements));
        state->p25_pending_announcement_count = 0;
    }
    state->p2_wacn = wacn;
    state->p2_sysid = sysid;
    return 1;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_store_site_lra(dsd_state* state, uint8_t lra) {
    if (!state) {
        return;
    }
    state->p25_site_lra = lra;
    state->p25_site_lra_valid = 1;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
process_MAC_VPDU_bridged_p1(dsd_opts* opts, dsd_state* state, unsigned long long int mac[24]) {
    (void)opts;
    (void)state;
    for (int i = 0; i < 24; i++) {
        g_mac_form[i] = mac[i];
    }
    g_mac_count++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_wacn_sysid_to_callsign(uint32_t wacn, uint16_t sysid, char callsign[7]) {
    (void)wacn;
    (void)sysid;
    DSD_SNPRINTF(callsign, 7, "TST123");
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_mfid90_base_station_id_decode(const uint8_t tsbk_byte[12], char* cwid, size_t cwid_size, uint16_t* channel) {
    (void)tsbk_byte;
    DSD_SNPRINTF(cwid, cwid_size, "%s", "CWID");
    *channel = 0x1234;
    return 4;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    (void)state;
    if (out_soft != NULL) {
        out_soft->llr[0] = 100;
        out_soft->llr[1] = -100;
    }
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_status_accum_ensure_started(dsd_state* state) {
    (void)state;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_status_accum_add(dsd_state* state, int dibit_value) {
    (void)state;
    (void)dibit_value;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_status_accum_classify(dsd_state* state) {
    (void)state;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_12_soft_llr(const uint8_t* input, const int16_t* bit_llr196, uint8_t treturn[12]) {
    (void)input;
    (void)bit_llr196;
    g_soft_llr_count++;
    DSD_MEMCPY(treturn, g_soft_llr_bytes, TEST_TSBK_BYTES_PER_BLOCK);
    return 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_12_soft_llr_list(const uint8_t* input, const int16_t* bit_llr196, p25_12_candidate_t* candidates,
                     int max_candidates) {
    (void)input;
    (void)bit_llr196;
    g_soft_llr_list_count++;
    int count = g_candidate_count;
    if (count > max_candidates) {
        count = max_candidates;
    }
    for (int i = 0; i < count; i++) {
        DSD_MEMCPY(candidates[i].bytes, g_candidate_bytes[i], TEST_TSBK_BYTES_PER_BLOCK);
    }
    return count;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
crc16_lb_bridge(const int* payload, int len) {
    (void)payload;
    (void)len;
    g_crc_call_count++;
    if (g_crc_accept_call > 0) {
        return (g_crc_call_count == g_crc_accept_call) ? 0 : 1;
    }
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
rotate_symbol_out_file(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_tg_policy_evaluate_private_call(const dsd_opts* opts, const dsd_state* state, uint32_t src, uint32_t dst,
                                    int encrypted, int data_call, dsd_tg_policy_decision* out) {
    (void)state;
    g_last_private_policy_src = src;
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    out->target_id = dst;
    out->source_id = src;
    out->encrypted = encrypted;
    out->data_call = data_call;
    out->tune_allowed = 1;
    out->audio_allowed = 1;
    out->record_allowed = 1;
    out->stream_allowed = 1;
    out->match = DSD_TG_POLICY_MATCH_NONE;
    if (opts && opts->trunk_tune_private_calls == 0) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_PRIVATE_DISABLED;
    }
    if (opts && data_call && opts->trunk_tune_data_calls == 0) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_DATA_DISABLED;
    }
    if (opts && encrypted && opts->trunk_tune_enc_calls == 0) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED;
    }
    if (opts && opts->trunk_use_allow_list == 1) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_ALLOWLIST;
    }
    return 0;
}

#include "../../../src/protocol/p25/phase1/p25p1_tsbk.c"

static void
reset_calls(void) {
    g_add_wgid_count = 0;
    g_add_wuid_count = 0;
    g_remove_wgid_count = 0;
    g_update_count = 0;
    g_kas_count = 0;
    g_clear_count = 0;
    g_seed_count = 0;
    g_grant_count = 0;
    g_group_data_grant_count = 0;
    g_indiv_data_grant_count = 0;
    g_mac_count = 0;
    g_last_sg = 0;
    g_last_wgid = 0;
    g_last_wuid = 0;
    g_last_update_patch = 0;
    g_last_update_active = 0;
    g_last_key = 0;
    g_last_alg = 0;
    g_last_ssn = 0;
    g_last_grant_channel = 0;
    g_last_grant_svc = 0;
    g_last_grant_tg = 0;
    g_last_grant_src = 0;
    g_last_grant_provenance = P25_SM_GRANT_PROVENANCE_UNKNOWN;
    g_last_group_data_grant_channel = 0;
    g_last_group_data_grant_svc = 0;
    g_last_group_data_grant_tg = 0;
    g_last_group_data_grant_src = 0;
    g_last_indiv_data_grant_channel = 0;
    g_last_indiv_data_grant_svc = 0;
    g_last_indiv_data_grant_dst = 0;
    g_last_indiv_data_grant_src = 0;
    g_neighbor_update_count = 0;
    g_neighbor_update_last_count = 0;
    g_neighbor_update_last_freq = 0;
    g_confirm_idens_count = 0;
    g_process_channel_count = 0;
    g_last_process_channel = 0;
    g_channel_freq = 0;
    g_soft_llr_count = 0;
    g_soft_llr_list_count = 0;
    g_crc_call_count = 0;
    g_crc_accept_call = 0;
    g_candidate_count = 0;
    DSD_MEMSET(g_candidate_bytes, 0, sizeof(g_candidate_bytes));
    DSD_MEMSET(g_soft_llr_bytes, 0, sizeof(g_soft_llr_bytes));
}

static int
expect_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_long(const char* tag, long got, long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %ld want %ld\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_bytes(const char* tag, const uint8_t* got, const uint8_t* want, size_t len) {
    if (memcmp(got, want, len) != 0) {
        DSD_FPRINTF(stderr, "%s: byte mismatch\n", tag);
        return 1;
    }
    return 0;
}

static int
expect_contains(const char* tag, const char* text, const char* needle) {
    if (!text || !needle || strstr(text, needle) == NULL) {
        DSD_FPRINTF(stderr, "%s: missing '%s' in '%s'\n", tag, needle ? needle : "(null)", text ? text : "(null)");
        return 1;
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
        (void)remove(path);
        return -1;
    }
    const size_t max_read = out_sz - 1;
    size_t n = fread(out, 1, max_read, f);
    if (n > max_read) {
        n = max_read;
    }
    if (n < max_read && ferror(f) != 0) {
        (void)fclose(f);
        (void)remove(path);
        return -1;
    }
    out[n] = '\0';
    (void)fclose(f);
    (void)remove(path);
    return 0;
}

static void
build_isp_two_party(uint8_t tsbk[TSBK_BYTES_PER_BLOCK], uint8_t opcode, uint8_t byte2, uint8_t byte3) {
    DSD_MEMSET(tsbk, 0, TSBK_BYTES_PER_BLOCK);
    tsbk[0] = opcode & 0x3F;
    tsbk[2] = byte2;
    tsbk[3] = byte3;
    tsbk[4] = 0x0A;
    tsbk[5] = 0xBC;
    tsbk[6] = 0xDE;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
}

static void
build_isp_group(uint8_t tsbk[TSBK_BYTES_PER_BLOCK], uint8_t opcode, uint8_t svc) {
    DSD_MEMSET(tsbk, 0, TSBK_BYTES_PER_BLOCK);
    tsbk[0] = opcode & 0x3F;
    tsbk[2] = svc;
    tsbk[5] = 0x12;
    tsbk[6] = 0x34;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
}

static void
build_isp_wacn_sys(uint8_t tsbk[TSBK_BYTES_PER_BLOCK], uint8_t opcode) {
    DSD_MEMSET(tsbk, 0, TSBK_BYTES_PER_BLOCK);
    tsbk[0] = opcode & 0x3F;
    tsbk[3] = 0xAB;
    tsbk[4] = 0xCD;
    tsbk[5] = 0xE1;
    tsbk[6] = 0x23;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
}

static int
capture_isp_output(const uint8_t tsbk[TSBK_BYTES_PER_BLOCK], char* out, size_t out_sz) {
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "p25_isp_tsbk") != 0) {
        return -1;
    }
    tsbk_handle_isp_messages(tsbk);
    if (dsd_test_capture_stderr_end(&cap) != 0) {
        return -1;
    }
    return read_capture_file(cap.path, out, out_sz);
}

static int
capture_mfid90_isp_output(const uint8_t tsbk[TSBK_BYTES_PER_BLOCK], char* out, size_t out_sz) {
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "p25_mfid90_isp_tsbk") != 0) {
        return -1;
    }
    tsbk_handle_mfid90_isp_messages(tsbk);
    if (dsd_test_capture_stderr_end(&cap) != 0) {
        return -1;
    }
    return read_capture_file(cap.path, out, out_sz);
}

static int
capture_standard_osp_data_output(dsd_opts* opts, dsd_state* state, const uint8_t tsbk[TSBK_BYTES_PER_BLOCK], char* out,
                                 size_t out_sz) {
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "p25_standard_osp_data_tsbk") != 0) {
        return -1;
    }
    int handled = tsbk_handle_standard_osp_data_channel(opts, state, tsbk);
    if (dsd_test_capture_stderr_end(&cap) != 0 || handled == 0) {
        return -1;
    }
    return read_capture_file(cap.path, out, out_sz);
}

static int
test_crc_candidate_selection_and_fallback(void) {
    uint8_t dibits[TSBK_DIBITS_PER_REP] = {0};
    int16_t llr[TSBK_SOFT_BITS_PER_REP] = {0};
    uint8_t out[TSBK_BYTES_PER_BLOCK] = {0};
    uint8_t want[TSBK_BYTES_PER_BLOCK] = {0};

    reset_calls();
    g_candidate_count = 3;
    g_crc_accept_call = 2;
    for (int c = 0; c < g_candidate_count; c++) {
        for (int i = 0; i < TSBK_BYTES_PER_BLOCK; i++) {
            g_candidate_bytes[c][i] = (uint8_t)((c + 1) * 0x10 + i);
        }
    }
    DSD_MEMCPY(want, g_candidate_bytes[1], sizeof(want));
    tsbk_decode_repetition_bytes(dibits, llr, out);

    int rc = 0;
    rc |= expect_int("candidate list decoder used", g_soft_llr_list_count, 1);
    rc |= expect_int("candidate crc attempts", g_crc_call_count, 2);
    rc |= expect_int("fallback decoder skipped", g_soft_llr_count, 0);
    rc |= expect_bytes("selected crc-clean candidate", out, want, sizeof(out));

    reset_calls();
    g_candidate_count = 2;
    g_crc_accept_call = 9;
    for (int c = 0; c < g_candidate_count; c++) {
        for (int i = 0; i < TSBK_BYTES_PER_BLOCK; i++) {
            g_candidate_bytes[c][i] = (uint8_t)(0x80 + (c * 0x10) + i);
        }
    }
    DSD_MEMCPY(want, g_candidate_bytes[0], sizeof(want));
    tsbk_decode_repetition_bytes(dibits, llr, out);
    rc |= expect_int("all candidates tried before default", g_crc_call_count, 2);
    rc |= expect_bytes("default candidate retained", out, want, sizeof(out));

    reset_calls();
    for (int i = 0; i < TSBK_BYTES_PER_BLOCK; i++) {
        g_soft_llr_bytes[i] = (uint8_t)(0xA0 + i);
        want[i] = g_soft_llr_bytes[i];
    }
    tsbk_decode_repetition_bytes(dibits, llr, out);
    rc |= expect_int("fallback list called", g_soft_llr_list_count, 1);
    rc |= expect_int("fallback decoder called", g_soft_llr_count, 1);
    rc |= expect_bytes("fallback bytes copied", out, want, sizeof(out));
    return rc;
}

static int
test_standard_isp_metadata_logging_and_no_retune(void) {
    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    char out[4096];
    int rc = 0;

    reset_calls();

    build_isp_group(tsbk, 0x00, 0x90);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp group voice label", out, "Group Voice Service Request");
    rc |= expect_contains("isp group voice group", out, "Group [4660][1234]");
    rc |= expect_contains("isp group voice service", out, "SVC [90]");

    build_isp_two_party(tsbk, 0x04, 0x81, 0x00);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp unit voice label", out, "Unit-to-Unit Voice Service Request");
    rc |= expect_contains("isp unit voice radios", out, "FM [74565] TO [703710]");
    rc |= expect_contains("isp unit voice service", out, "SVC [81]");

    build_isp_two_party(tsbk, 0x05, 0x82, 0x03);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp answer label", out, "Unit-to-Unit Answer Response");
    rc |= expect_contains("isp answer response", out, "RESPONSE [03]");

    build_isp_two_party(tsbk, 0x08, 0x84, 0x00);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp explicit dial label", out, "Telephone Interconnect Explicit Dial Request");

    build_isp_two_party(tsbk, 0x09, 0x85, 0x00);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp pstn label", out, "Telephone Interconnect PSTN Request");

    build_isp_two_party(tsbk, 0x0A, 0x86, 0x02);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp telephone answer label", out, "Telephone Interconnect Answer Response");
    rc |= expect_contains("isp telephone answer response", out, "RESPONSE [02]");

    build_isp_two_party(tsbk, 0x10, 0x04, 0x00);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp individual data label", out, "Individual Data Service Request");

    build_isp_group(tsbk, 0x11, 0x04);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp group data label", out, "Group Data Service Request");

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x12;
    tsbk[2] = 0xAA;
    tsbk[3] = 0x12;
    tsbk[4] = 0x34;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp sndcp channel label", out, "SNDCP Data Channel Request");
    rc |= expect_contains("isp sndcp channel fields", out, "DSO [AA] DAC [1234]");

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x13;
    tsbk[2] = 0xAA;
    tsbk[3] = 0x55;
    tsbk[4] = 0x12;
    tsbk[5] = 0x34;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp sndcp page label", out, "SNDCP Data Page Response");
    rc |= expect_contains("isp sndcp page fields", out, "DSO [AA] RESPONSE [55] DAC [1234]");

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x14;
    tsbk[2] = 0xAA;
    tsbk[3] = 0x12;
    tsbk[4] = 0x34;
    tsbk[5] = 0x80;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp sndcp reconnect label", out, "SNDCP Reconnect Request");
    rc |= expect_contains("isp sndcp reconnect fields", out, "DSO [AA] DAC [1234] DATA_TO_SEND [1]");

    build_isp_two_party(tsbk, 0x18, 0x21, 0x43);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp status update label", out, "Status Update Request");
    /* User Status first, then Unit Status (TIA-102.AABC-D §2.3.29). */
    rc |= expect_contains("isp status update fields", out, "USER STATUS [21] UNIT STATUS [43]");

    build_isp_two_party(tsbk, 0x19, 0x21, 0x43);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp status response label", out, "Status Query Response");
    rc |= expect_contains("isp status response fields", out, "USER STATUS [21] UNIT STATUS [43]");

    build_isp_two_party(tsbk, 0x1A, 0x00, 0x00);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp status query label", out, "Status Query Request");

    build_isp_two_party(tsbk, 0x1C, 0xBE, 0xEF);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp message update label", out, "Message Update Request");
    rc |= expect_contains("isp message update data", out, "SHORT DATA [BEEF]");

    build_isp_two_party(tsbk, 0x1F, 0x00, 0x00);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp call alert label", out, "Call Alert Request");

    build_isp_two_party(tsbk, 0x20, 0x3B, 0x00);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp ack label", out, "Unit Acknowledge Response");
    rc |= expect_contains("isp ack service", out, "ACK SVC [3B]");

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x23;
    tsbk[2] = 0x80 | 0x04;
    tsbk[3] = 0x60;
    tsbk[4] = 0x12;
    tsbk[5] = 0x34;
    tsbk[6] = 0x56;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp cancel label", out, "Cancel Service Request");
    rc |= expect_contains("isp cancel fields", out, "VALID [1] SVC [04] REASON [60] INFO [123456]");

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x24;
    tsbk[2] = 0x12;
    tsbk[3] = 0x34;
    tsbk[4] = 0x56;
    tsbk[5] = 0x78;
    tsbk[6] = 0x9A;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp extended function label", out, "Extended Function Response");
    rc |= expect_contains("isp extended function fields", out, "FUNC [1234] ARG [56789A]");

    build_isp_group(tsbk, 0x27, 0x00);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp emergency label", out, "Emergency Alarm Request");
    rc |= expect_contains("isp emergency source", out, "Source [74565]");
    rc |= expect_contains("isp emergency group", out, "Group [4660][1234]");
    rc |= expect_contains("isp emergency marker", out, "** EMERGENCY **");

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x28;
    tsbk[3] = 0x01;
    tsbk[4] = 0x23;
    tsbk[5] = 0x12;
    tsbk[6] = 0x34;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp affiliation label", out, "Group Affiliation Request");
    rc |= expect_contains("isp affiliation sysid", out, "SYSID [123]");
    rc |= expect_contains("isp affiliation group", out, "Group [4660][1234]");

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x29;
    tsbk[3] = 0x22;
    tsbk[4] = 0x22;
    tsbk[5] = 0x12;
    tsbk[6] = 0x34;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp affiliation query label", out, "Group Affiliation Query Response");
    rc |= expect_contains("isp affiliation query ann", out, "Announcement Group [8738][2222]");

    build_isp_wacn_sys(tsbk, 0x2B);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp dereg label", out, "Unit De-Registration Request");
    rc |= expect_contains("isp dereg wacn", out, "WACN [ABCDE] SYSID [123]");

    build_isp_wacn_sys(tsbk, 0x2C);
    tsbk[2] = 0x80 | 0x55;
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp registration label", out, "Unit Registration Request");
    rc |= expect_contains("isp registration fields", out, "EMERGENCY [1] CAPABILITY [55]");

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x2D;
    tsbk[2] = 0x80 | 0x55;
    tsbk[4] = 0x77;
    tsbk[5] = 0x12;
    tsbk[6] = 0x34;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp location label", out, "Location Registration Request");
    rc |= expect_contains("isp location lra", out, "LRA [77]");

    build_isp_two_party(tsbk, 0x2E, 0x00, 0x00);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp auth query label", out, "Authentication Query (obsolete)");

    build_isp_two_party(tsbk, 0x2F, 0x00, 0x00);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp auth response label", out, "Authentication Response (obsolete)");

    build_isp_wacn_sys(tsbk, 0x30);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp protection label", out, "Protection Parameter Request");

    build_isp_wacn_sys(tsbk, 0x32);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp iden request label", out, "Identifier/Frequency Band Update Request");

    build_isp_two_party(tsbk, 0x36, 0x00, 0x00);
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp roaming request label", out, "Roaming Address Request");

    build_isp_wacn_sys(tsbk, 0x37);
    tsbk[2] = 0x80 | 0x05;
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp roaming response label", out, "Roaming Address Response");
    rc |= expect_contains("isp roaming response fields", out, "MSN [5] FINAL [1]");

    for (uint8_t op = 0x38; op <= 0x3B; op++) {
        DSD_MEMSET(tsbk, 0, sizeof(tsbk));
        tsbk[0] = op;
        tsbk[2] = 0x10;
        tsbk[3] = 0x20;
        tsbk[4] = 0x30;
        tsbk[5] = 0x40;
        tsbk[6] = 0x50;
        tsbk[7] = 0x01;
        tsbk[8] = 0x23;
        tsbk[9] = 0x45;
        if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
            return 1;
        }
        rc |= expect_contains("isp auth message label", out, "Authentication Message");
    }

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x21;
    tsbk[2] = 0xDE;
    tsbk[3] = 0xAD;
    tsbk[4] = 0xBE;
    tsbk[5] = 0xEF;
    if (capture_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("isp unsupported label", out, "Unsupported ISP opcode");

    rc |= expect_int("isp no grant callbacks", g_grant_count, 0);
    rc |= expect_int("isp no mac callbacks", g_mac_count, 0);
    rc |= expect_int("isp no frequency lookup", g_process_channel_count, 0);

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x00;
    tsbk[2] = 0x80;
    tsbk[5] = 0x12;
    tsbk[6] = 0x34;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    if (capture_mfid90_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("mfid90 isp regroup label", out, "Group Regroup Voice Request");
    rc |= expect_contains("mfid90 isp regroup source", out, "FM [74565]");

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x01;
    tsbk[2] = 0x12;
    tsbk[3] = 0x34;
    tsbk[4] = 0x56;
    tsbk[5] = 0x78;
    tsbk[6] = 0x9A;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    if (capture_mfid90_isp_output(tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("mfid90 isp extended function label", out, "Extended Function Response");
    rc |= expect_contains("mfid90 isp extended function fields", out, "FUNC [1234] ARG [56789A]");

    return rc;
}

static int
test_standard_osp_data_channel_metadata_and_dispatch(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    char out[2048];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_calls();
    g_channel_freq = 851012500;
    opts.trunk_enable = 1;
    opts.trunk_tune_private_calls = 1;
    opts.trunk_tune_data_calls = 1;
    opts.trunk_tune_enc_calls = 1;
    state.p25_cc_freq = 851000000;

    tsbk[0] = 0x10;
    tsbk[2] = 0x10;
    tsbk[3] = 0x01;
    tsbk[4] = 0x01;
    tsbk[5] = 0x02;
    tsbk[6] = 0x03;
    tsbk[7] = 0x04;
    tsbk[8] = 0x05;
    tsbk[9] = 0x06;
    if (capture_standard_osp_data_output(&opts, &state, tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("osp individual data label", out, "Individual Data Channel Grant - Obsolete");
    rc |= expect_contains("osp individual data channel", out, "CHAN [1001]");
    rc |= expect_contains("osp individual data target", out, "Target [66051]");
    rc |= expect_contains("osp individual data source", out, "Source [263430]");
    rc |= expect_int("osp individual data grant count", g_indiv_data_grant_count, 1);
    rc |= expect_int("osp individual data grant channel", g_last_indiv_data_grant_channel, 0x1001);
    rc |= expect_int("osp individual data grant svc unknown", g_last_indiv_data_grant_svc, P25_SM_SVC_UNKNOWN);
    rc |= expect_int("osp individual data grant dst", g_last_indiv_data_grant_dst, 66051);
    rc |= expect_int("osp individual data grant src", g_last_indiv_data_grant_src, 263430);

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x11;
    tsbk[2] = 0x90;
    tsbk[3] = 0x10;
    tsbk[4] = 0x02;
    tsbk[5] = 0x12;
    tsbk[6] = 0x34;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    if (capture_standard_osp_data_output(&opts, &state, tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("osp group data label", out, "Group Data Channel Grant - Obsolete");
    rc |= expect_contains("osp group data service", out, "SVC [90]");
    rc |= expect_contains("osp group data group", out, "Group [4660][1234]");
    rc |= expect_int("osp group data grant count", g_group_data_grant_count, 1);
    rc |= expect_int("osp group data grant channel", g_last_group_data_grant_channel, 0x1002);
    rc |= expect_int("osp group data grant svc raw", g_last_group_data_grant_svc, 0x90);
    rc |= expect_int("osp group data grant tg", g_last_group_data_grant_tg, 0x1234);
    rc |= expect_int("osp group data grant src", g_last_group_data_grant_src, 0x012345);

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x12;
    tsbk[2] = 0x10;
    tsbk[3] = 0x03;
    tsbk[4] = 0x22;
    tsbk[5] = 0x22;
    tsbk[6] = 0x10;
    tsbk[7] = 0x04;
    tsbk[8] = 0x33;
    tsbk[9] = 0x33;
    if (capture_standard_osp_data_output(&opts, &state, tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("osp group announcement label", out, "Group Data Channel Announcement - Obsolete");
    rc |= expect_contains("osp group announcement channel a", out, "CHAN-A [1003]");
    rc |= expect_contains("osp group announcement channel b", out, "CHAN-B [1004]");

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x13;
    tsbk[2] = 0x40;
    tsbk[3] = 0xAA;
    tsbk[4] = 0x10;
    tsbk[5] = 0x05;
    tsbk[6] = 0x10;
    tsbk[7] = 0x06;
    tsbk[8] = 0x44;
    tsbk[9] = 0x44;
    if (capture_standard_osp_data_output(&opts, &state, tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("osp group explicit label", out, "Group Data Channel Announcement Explicit - Obsolete");
    rc |= expect_contains("osp group explicit channels", out, "CHAN-T [1005] CHAN-R [1006]");
    rc |= expect_int("osp data channel frequency lookups", g_process_channel_count, 6);
    rc |= expect_int("osp data channel no voice grant callbacks", g_grant_count, 0);
    rc |= expect_int("osp data channel no extra group data callbacks", g_group_data_grant_count, 1);
    rc |= expect_int("osp data channel no extra indiv data callbacks", g_indiv_data_grant_count, 1);
    rc |= expect_int("osp data channel no mac callbacks", g_mac_count, 0);
    dsd_recent_activity_entry activity;
    rc |= expect_int("osp data channel no recent voice activity", recent_activity(&state, &activity), 0);

    tsbk_decode_ctx_t ctx;
    unsigned long long pdu[24] = {0};
    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x12;
    tsbk[2] = 0x10;
    tsbk[3] = 0x07;
    tsbk[4] = 0x55;
    tsbk[5] = 0x55;
    tsbk[6] = 0x10;
    tsbk[7] = 0x08;
    tsbk[8] = 0x66;
    tsbk[9] = 0x66;
    DSD_MEMCPY(ctx.tsbk_byte, tsbk, sizeof(tsbk));
    pdu[1] = 0x52;
    reset_calls();
    tsbk_dispatch_message(&opts, &state, &ctx, 0, 0, 0, pdu);
    rc |= expect_int("osp data dispatch suppresses mac bridge", g_mac_count, 0);
    rc |= expect_int("osp data dispatch resolves channels", g_process_channel_count, 2);

    return rc;
}

static int
test_standard_osp_data_grants_require_control_channel(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    char out[2048];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 1;
    opts.trunk_tune_private_calls = 1;
    opts.trunk_tune_data_calls = 1;
    opts.trunk_tune_enc_calls = 1;

    tsbk[0] = 0x10;
    tsbk[2] = 0x10;
    tsbk[3] = 0x01;
    tsbk[4] = 0x01;
    tsbk[5] = 0x02;
    tsbk[6] = 0x03;
    tsbk[7] = 0x04;
    tsbk[8] = 0x05;
    tsbk[9] = 0x06;
    reset_calls();
    g_channel_freq = 851012500;
    if (capture_standard_osp_data_output(&opts, &state, tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("osp individual data unknown cc label", out, "Individual Data Channel Grant - Obsolete");
    rc |= expect_int("osp individual data unknown cc seeds", g_seed_count, 1);
    rc |= expect_int("osp individual data unknown cc no callback", g_indiv_data_grant_count, 0);
    rc |= expect_int("osp individual data unknown cc resolves channel", g_process_channel_count, 1);

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x11;
    tsbk[2] = 0x90;
    tsbk[3] = 0x10;
    tsbk[4] = 0x02;
    tsbk[5] = 0x12;
    tsbk[6] = 0x34;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    reset_calls();
    g_channel_freq = 851012500;
    if (capture_standard_osp_data_output(&opts, &state, tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("osp group data unknown cc label", out, "Group Data Channel Grant - Obsolete");
    rc |= expect_int("osp group data unknown cc seeds", g_seed_count, 1);
    rc |= expect_int("osp group data unknown cc no callback", g_group_data_grant_count, 0);
    rc |= expect_int("osp group data unknown cc resolves channel", g_process_channel_count, 1);

    return rc;
}

static int
test_standard_osp_data_grants_allow_channel_zero(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    char out[2048];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 1;
    opts.trunk_tune_private_calls = 1;
    opts.trunk_tune_data_calls = 1;
    opts.trunk_tune_enc_calls = 1;
    state.p25_cc_freq = 851000000;

    tsbk[0] = 0x10;
    tsbk[4] = 0x01;
    tsbk[5] = 0x02;
    tsbk[6] = 0x03;
    tsbk[7] = 0x04;
    tsbk[8] = 0x05;
    tsbk[9] = 0x06;
    reset_calls();
    g_channel_freq = 851012500;
    if (capture_standard_osp_data_output(&opts, &state, tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("osp individual data channel zero label", out, "Individual Data Channel Grant - Obsolete");
    rc |= expect_contains("osp individual data channel zero field", out, "CHAN [0000]");
    rc |= expect_int("osp individual data channel zero resolves channel", g_process_channel_count, 1);
    rc |= expect_int("osp individual data channel zero lookup value", g_last_process_channel, 0);
    rc |= expect_int("osp individual data channel zero callback", g_indiv_data_grant_count, 1);
    rc |= expect_int("osp individual data channel zero callback channel", g_last_indiv_data_grant_channel, 0);
    rc |= expect_int("osp individual data channel zero dst", g_last_indiv_data_grant_dst, 0x010203);
    rc |= expect_int("osp individual data channel zero src", g_last_indiv_data_grant_src, 0x040506);

    DSD_MEMSET(tsbk, 0, sizeof(tsbk));
    tsbk[0] = 0x11;
    tsbk[2] = 0x90;
    tsbk[5] = 0x12;
    tsbk[6] = 0x34;
    tsbk[7] = 0x01;
    tsbk[8] = 0x23;
    tsbk[9] = 0x45;
    reset_calls();
    g_channel_freq = 851012500;
    if (capture_standard_osp_data_output(&opts, &state, tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("osp group data channel zero label", out, "Group Data Channel Grant - Obsolete");
    rc |= expect_contains("osp group data channel zero field", out, "CHAN [0000]");
    rc |= expect_int("osp group data channel zero resolves channel", g_process_channel_count, 1);
    rc |= expect_int("osp group data channel zero lookup value", g_last_process_channel, 0);
    rc |= expect_int("osp group data channel zero callback", g_group_data_grant_count, 1);
    rc |= expect_int("osp group data channel zero callback channel", g_last_group_data_grant_channel, 0);
    rc |= expect_int("osp group data channel zero svc", g_last_group_data_grant_svc, 0x90);
    rc |= expect_int("osp group data channel zero tg", g_last_group_data_grant_tg, 0x1234);
    rc |= expect_int("osp group data channel zero src", g_last_group_data_grant_src, 0x012345);

    return rc;
}

/* Issue #1041: an individual data grant whose source field holds a special address names no radio: its prefilter judges
   it without a source, and the grant reaches the state machine. */
static int
test_standard_osp_individual_data_special_source(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    char out[2048];
    int rc = 0;
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    reset_calls();
    g_channel_freq = 851012500;
    opts->trunk_enable = 1;
    opts->trunk_tune_private_calls = 1;
    opts->trunk_tune_data_calls = 1;
    opts->trunk_tune_enc_calls = 1;
    state->p25_cc_freq = 851000000;
    g_last_private_policy_src = 0xFFFFFFFFU;
    tsbk[0] = 0x10;
    tsbk[2] = 0x10;
    tsbk[3] = 0x01;
    tsbk[4] = 0x01;
    tsbk[5] = 0x02;
    tsbk[6] = 0x03;
    tsbk[7] = 0xFF;
    tsbk[8] = 0xFF;
    tsbk[9] = 0xFD;
    if (capture_standard_osp_data_output(opts, state, tsbk, out, sizeof(out)) != 0) {
        rc = 1;
    }
    rc |= expect_int("osp individual data special source judged without a source", (int)g_last_private_policy_src, 0);
    rc |= expect_int("osp individual data special source callback", g_indiv_data_grant_count, 1);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_standard_osp_individual_data_allowlist_blocks_unknown(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    char out[2048];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_calls();
    g_channel_freq = 851012500;
    opts.trunk_enable = 1;
    opts.trunk_tune_private_calls = 1;
    opts.trunk_tune_data_calls = 1;
    opts.trunk_tune_enc_calls = 1;
    opts.trunk_use_allow_list = 1;

    tsbk[0] = 0x10;
    tsbk[2] = 0x10;
    tsbk[3] = 0x01;
    tsbk[4] = 0x01;
    tsbk[5] = 0x02;
    tsbk[6] = 0x03;
    tsbk[7] = 0x04;
    tsbk[8] = 0x05;
    tsbk[9] = 0x06;
    if (capture_standard_osp_data_output(&opts, &state, tsbk, out, sizeof(out)) != 0) {
        return 1;
    }
    rc |= expect_contains("osp individual data allowlist label", out, "Individual Data Channel Grant - Obsolete");
    rc |= expect_int("osp individual data allowlist no seed", g_seed_count, 0);
    rc |= expect_int("osp individual data allowlist no callback", g_indiv_data_grant_count, 0);
    rc |= expect_int("osp individual data allowlist still resolves channel", g_process_channel_count, 1);

    return rc;
}

static int
test_mfid90_regroup_add_delete(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    uint8_t add_tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    add_tsbk[2] = 0x12;
    add_tsbk[3] = 0x34;
    add_tsbk[4] = 0x01;
    add_tsbk[5] = 0x02;
    add_tsbk[8] = 0x03;
    add_tsbk[9] = 0x04;

    reset_calls();
    tsbk_handle_mfid90_regroup_add_del(&state, add_tsbk, 1);
    int rc = 0;
    rc |= expect_int("add wgid count", g_add_wgid_count, 2);
    rc |= expect_int("add last sg", g_last_sg, 0x1234);
    rc |= expect_int("add last wgid", g_last_wgid, 0x0304);
    rc |= expect_int("add update count", g_update_count, 1);
    rc |= expect_int("add update patch", g_last_update_patch, 1);
    rc |= expect_int("add update active", g_last_update_active, 1);

    reset_calls();
    tsbk_handle_mfid90_regroup_add_del(&state, add_tsbk, 0);
    rc |= expect_int("delete wgid count", g_remove_wgid_count, 2);
    rc |= expect_int("delete update count", g_update_count, 0);
    rc |= expect_int("delete last wgid", g_last_wgid, 0x0304);
    return rc;
}

static int
test_mfid_a4_patch_and_simulselect_paths(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    tsbk[0] = 0x30;
    tsbk[2] = (uint8_t)((0x3 << 5) | 0x07);
    tsbk[3] = 0x12;
    tsbk[4] = 0x34;
    tsbk[5] = 0xBE;
    tsbk[6] = 0xEF;
    tsbk[7] = 0x01;
    tsbk[8] = 0x02;
    tsbk[9] = 0x03;

    reset_calls();
    tsbk_handle_mfid_a4(&state, tsbk);
    int rc = 0;
    rc |= expect_int("a4 patch adds wgid", g_add_wgid_count, 1);
    rc |= expect_int("a4 patch sg", g_last_sg, 0x1234);
    rc |= expect_int("a4 patch wgid", g_last_wgid, 0x0203);
    rc |= expect_int("a4 patch update count", g_update_count, 1);
    rc |= expect_int("a4 patch is_patch", g_last_update_patch, 1);
    rc |= expect_int("a4 patch active", g_last_update_active, 1);
    rc |= expect_int("a4 patch kas key", g_last_key, 0xBEEF);
    rc |= expect_int("a4 patch kas alg", g_last_alg, 0x01);
    rc |= expect_int("a4 patch kas ssn", g_last_ssn, 7);

    tsbk[2] = (uint8_t)((0x4 << 5) | 0x05);
    reset_calls();
    tsbk_handle_mfid_a4(&state, tsbk);
    rc |= expect_int("a4 inactive clears", g_clear_count, 1);
    rc |= expect_int("a4 inactive does not add wuid", g_add_wuid_count, 0);
    rc |= expect_int("a4 simulselect is_patch", g_last_update_patch, 0);
    rc |= expect_int("a4 simulselect inactive", g_last_update_active, 0);
    rc |= expect_int("a4 inactive no kas", g_kas_count, 0);

    tsbk[2] = (uint8_t)((0x1 << 5) | 0x06);
    reset_calls();
    tsbk_handle_mfid_a4(&state, tsbk);
    rc |= expect_int("a4 active wuid adds", g_add_wuid_count, 1);
    rc |= expect_int("a4 active wuid", (int)g_last_wuid, 0x010203);
    rc |= expect_int("a4 active wuid ssn", g_last_ssn, 6);

    tsbk[0] = 0x31;
    reset_calls();
    tsbk_handle_mfid_a4(&state, tsbk);
    rc |= expect_int("a4 non-op ignored", g_add_wgid_count + g_add_wuid_count + g_update_count + g_kas_count, 0);
    return rc;
}

static int
test_mfid90_extended_function_supergroup_state(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    int rc = 0;

    tsbk[2] = 0x02;
    tsbk[3] = 0x00;
    tsbk[4] = 0x00;
    tsbk[5] = 0x12;
    tsbk[6] = 0x34;
    tsbk[7] = 0x01;
    tsbk[8] = 0x02;
    tsbk[9] = 0x03;
    reset_calls();
    tsbk_handle_mfid90_extended_function(&state, tsbk);
    rc |= expect_int("mfid90 ext create update", g_update_count, 1);
    rc |= expect_int("mfid90 ext create sg", g_last_sg, 0x1234);
    rc |= expect_int("mfid90 ext create wuid count", g_add_wuid_count, 1);
    rc |= expect_int("mfid90 ext create wuid", (int)g_last_wuid, 0x010203);

    tsbk[3] = 0x01;
    reset_calls();
    tsbk_handle_mfid90_extended_function(&state, tsbk);
    rc |= expect_int("mfid90 ext cancel clear", g_clear_count, 1);
    rc |= expect_int("mfid90 ext cancel no add", g_add_wuid_count, 0);
    rc |= expect_int("mfid90 ext cancel sg", g_last_sg, 0x1234);

    tsbk[2] = 0x00;
    tsbk[3] = 0x7F;
    reset_calls();
    tsbk_handle_mfid90_extended_function(&state, tsbk);
    rc |= expect_int("mfid90 ext class0 metadata only", g_update_count + g_clear_count + g_add_wuid_count, 0);
    return rc;
}

static int
test_mfid90_grant_seeds_trunk_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 1;

    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    tsbk[2] = 0xA5;
    tsbk[3] = 0x12;
    tsbk[4] = 0x34;
    tsbk[5] = 0x45;
    tsbk[6] = 0x67;
    tsbk[7] = 0x01;
    tsbk[8] = 0x02;
    tsbk[9] = 0x03;

    reset_calls();
    g_channel_freq = 851012500;
    tsbk_handle_mfid90_grant(&opts, &state, tsbk);
    int rc = 0;
    rc |= expect_int("grant seed count", g_seed_count, 1);
    rc |= expect_int("grant count", g_grant_count, 1);
    rc |= expect_int("grant channel", g_last_grant_channel, 0x1234);
    rc |= expect_int("grant svc", g_last_grant_svc, 0xA5);
    rc |= expect_int("grant tg", g_last_grant_tg, 0x4567);
    rc |= expect_int("grant src", g_last_grant_src, 0x010203);
    rc |= expect_int("grant provenance", g_last_grant_provenance, P25_SM_GRANT_PROVENANCE_ASSIGNMENT);
    dsd_recent_activity_entry activity;
    rc |= expect_int("grant activity set", recent_activity(&state, &activity), 1);
    rc |= expect_int("grant activity kind", activity.observation.kind, DSD_CALL_KIND_GROUP_VOICE);
    rc |= expect_int("grant activity channel", (int)activity.observation.channel, 0x1234);
    rc |= expect_int("grant activity target", (int)activity.observation.ota_target_id, 0x4567);
    rc |= expect_int("grant activity source", (int)activity.observation.ota_source_id, 0x010203);
    rc |= expect_int("grant activity notice", strstr(activity.notice, "MFID90 GRG Grant: 1234") != NULL, 1);

    reset_calls();
    g_channel_freq = 0;
    tsbk_handle_mfid90_grant(&opts, &state, tsbk);
    rc |= expect_int("zero freq skips grant", g_grant_count, 0);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_mfid90_grant_update_trunk_dispatch(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 1;

    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    tsbk[2] = 0x11;
    tsbk[3] = 0x22;
    tsbk[4] = 0x33;
    tsbk[5] = 0x44;
    tsbk[6] = 0x55;
    tsbk[7] = 0x66;
    tsbk[8] = 0x77;
    tsbk[9] = 0x88;

    reset_calls();
    g_channel_freq = 851012500;
    tsbk_handle_mfid90_grant_update(&opts, &state, tsbk);
    int rc = 0;
    rc |= expect_int("grant update seeds twice", g_seed_count, 2);
    rc |= expect_int("grant update count", g_grant_count, 2);
    rc |= expect_int("grant update last channel", g_last_grant_channel, 0x5566);
    rc |= expect_int("grant update last tg", g_last_grant_tg, 0x7788);
    rc |= expect_int("grant update source is zero", g_last_grant_src, 0);
    rc |= expect_int("grant update provenance", g_last_grant_provenance, P25_SM_GRANT_PROVENANCE_UPDATE);
    dsd_recent_activity_entry activity;
    rc |= expect_int("grant update activity set", recent_activity(&state, &activity), 1);
    rc |= expect_int("grant update activity kind", activity.observation.kind, DSD_CALL_KIND_GROUP_VOICE);
    rc |= expect_int("grant update activity channel", (int)activity.observation.channel, 0x1122);
    rc |= expect_int("grant update activity target", (int)activity.observation.ota_target_id, 0x3344);
    rc |= expect_int("grant update activity notice", strstr(activity.notice, "MFID90 GRG Upd: 1122") != NULL, 1);

    tsbk[2] = 0x00;
    tsbk[3] = 0x00;
    reset_calls();
    g_channel_freq = 851012500;
    tsbk_handle_mfid90_grant_update(&opts, &state, tsbk);
    rc |= expect_int("zero first channel skips first grant", g_grant_count, 1);
    rc |= expect_int("zero first channel still grants second", g_last_grant_channel, 0x5566);

    reset_calls();
    g_channel_freq = 0;
    tsbk_handle_mfid90_grant_update(&opts, &state, tsbk);
    rc |= expect_int("zero translated freq skips update grants", g_grant_count, 0);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* A Motorola Deny / Queued TSBK (MFID 0x90 opcode 0x07 / 0x06) that passed its CRC is one unit activity row, in the
   P25 reason table as its print reads it; a block that failed its CRC reaches no handler and makes none. */
static int
test_mfid90_deny_queued_activity_rows(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    tsbk_decode_ctx_t ctx;
    unsigned long long pdu[24] = {0};
    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    ctx.tsbk_byte[0] = 0x07;
    ctx.tsbk_byte[1] = 0x90;
    ctx.tsbk_byte[2] = 0x80 | 0x02;
    ctx.tsbk_byte[3] = 0x60;
    ctx.tsbk_byte[4] = 0x00;
    ctx.tsbk_byte[5] = 0x01;
    ctx.tsbk_byte[6] = 0x01;
    ctx.tsbk_byte[7] = 0x00;
    ctx.tsbk_byte[8] = 0x01;
    ctx.tsbk_byte[9] = 0x23;

    int rc = 0;
    reset_calls();
    dsd_test_ua_capture_reset();
    tsbk_dispatch_message(&opts, &state, &ctx, 1, 0x90, 0, pdu);
    rc |= expect_int("failed-CRC MFID90 deny no row", dsd_test_ua_capture_count(), 0);

    tsbk_dispatch_message(&opts, &state, &ctx, 0, 0x90, 0, pdu);
    const dsd_unit_activity* r = dsd_test_ua_capture_last();
    rc |= expect_int("MFID90 deny one row", dsd_test_ua_capture_count(), 1);
    rc |= expect_int("MFID90 deny protocol", r->protocol, DSD_UA_PROTO_P25P1);
    rc |= expect_int("MFID90 deny kind", r->kind, DSD_UA_DENY);
    rc |= expect_int("MFID90 deny result", r->result, DSD_UA_RESULT_DENIED);
    rc |= expect_int("MFID90 deny subject", (int)r->subject.id, 0x000123);
    rc |= expect_int("MFID90 deny subject radio", r->subject.subtype, DSD_UA_ID_RADIO);
    rc |= expect_int("MFID90 deny service", (int)r->value, 0x02);
    rc |= expect_int("MFID90 deny reason set", r->reason_set, DSD_UA_REASON_P25_DENY);
    rc |= expect_int("MFID90 deny reason", r->reason_code, 0x60);
    rc |= expect_int("MFID90 deny info", r->value2_valid && r->value2 == 0x000101U, 1);

    ctx.tsbk_byte[0] = 0x06;
    ctx.tsbk_byte[2] = 0x02;
    ctx.tsbk_byte[3] = 0x40;
    tsbk_dispatch_message(&opts, &state, &ctx, 0, 0x90, 0, pdu);
    r = dsd_test_ua_capture_last();
    rc |= expect_int("MFID90 queued row", dsd_test_ua_capture_count(), 2);
    rc |= expect_int("MFID90 queued kind", r->kind, DSD_UA_QUEUED);
    rc |= expect_int("MFID90 queued reason set", r->reason_set, DSD_UA_REASON_P25_QUEUED);
    rc |= expect_int("MFID90 queued no info", r->value2_valid, 0);
    return rc;
}

static int
test_mfid90_queued_and_deny_callbacks(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    uint8_t queued[TSBK_BYTES_PER_BLOCK] = {0};
    queued[0] = 0x06;
    queued[2] = 0x80 | 0x15;
    queued[3] = 0x42;
    queued[4] = 0x12;
    queued[5] = 0x34;
    queued[6] = 0x56;
    queued[7] = 0xAB;
    queued[8] = 0xCD;
    queued[9] = 0xEF;

    reset_calls();
    state.p25_sm_queued_count = 0;
    state.p25_sm_deny_count = 0;
    tsbk_handle_mfid90(&opts, &state, queued);
    int rc = 0;
    rc |= expect_int("queued callback count", (int)state.p25_sm_queued_count, 1);
    rc |= expect_int("queued deny count", (int)state.p25_sm_deny_count, 0);
    dsd_recent_activity_entry activity;
    rc |= expect_int("queued activity set", recent_activity(&state, &activity), 1);
    rc |= expect_int("queued activity kind", activity.observation.kind, DSD_CALL_KIND_DATA);
    rc |= expect_int("queued active label", strstr(activity.notice, "MOT QUEUED") != NULL, 1);
    rc |= expect_int("queued info label", strstr(activity.notice, "Info: 123456") != NULL, 1);

    uint8_t deny[TSBK_BYTES_PER_BLOCK] = {0};
    deny[0] = 0x07;
    deny[2] = 0x02;
    deny[3] = 0x60;
    deny[7] = 0x00;
    deny[8] = 0x01;
    deny[9] = 0x23;

    reset_calls();
    state.p25_sm_queued_count = 0;
    state.p25_sm_deny_count = 0;
    tsbk_handle_mfid90(&opts, &state, deny);
    rc |= expect_int("deny callback count", (int)state.p25_sm_deny_count, 1);
    rc |= expect_int("deny queued count", (int)state.p25_sm_queued_count, 0);
    rc |= expect_int("deny activity set", recent_activity(&state, &activity), 1);
    rc |= expect_int("deny active label", strstr(activity.notice, "MOT DENY") != NULL, 1);
    rc |= expect_int("deny reason label", strstr(activity.notice, "Site Access Denial") != NULL, 1);
    rc |= expect_int("deny no info without flag", strstr(activity.notice, "Info:") == NULL, 1);

    uint8_t deny_aii[TSBK_BYTES_PER_BLOCK] = {0};
    deny_aii[0] = 0x07;
    deny_aii[2] = 0x80 | 0x02;
    deny_aii[3] = 0x60;
    deny_aii[4] = 0x12;
    deny_aii[5] = 0x34;
    deny_aii[6] = 0x56;
    deny_aii[7] = 0x00;
    deny_aii[8] = 0x01;
    deny_aii[9] = 0x23;

    reset_calls();
    state.p25_sm_queued_count = 0;
    state.p25_sm_deny_count = 0;
    tsbk_handle_mfid90(&opts, &state, deny_aii);
    rc |= expect_int("deny aii callback count", (int)state.p25_sm_deny_count, 1);
    rc |= expect_int("deny aii activity set", recent_activity(&state, &activity), 1);
    rc |= expect_int("deny aii info label", strstr(activity.notice, "Info: 123456") != NULL, 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* A Motorola Deny / Queued Response TSBK (MFID 0x90) heard on the followed voice channel, through the TSBK dispatcher:
   it answers some unit's request and names no assignment, so nothing is released, whether the carrier is busy or idle
   and whatever unit it names. */
static int
test_deny_never_releases_mfid90_p1(void) {
    static dsd_opts opts;
    static dsd_state state;
    tsbk_decode_ctx_t ctx;
    unsigned long long pdu[24];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(pdu, 0, sizeof(pdu));
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;

    int rc = 0;
    static const uint8_t opcodes[] = {0x06 /* queued */, 0x07 /* deny */};
    static const uint32_t targets[] = {100U, 4321U, 0x123456U};
    for (int o = 0; o < 2; o++) {
        for (int t = 0; t < 3; t++) {
            DSD_MEMSET(&ctx, 0, sizeof(ctx));
            ctx.tsbk_byte[0] = opcodes[o];
            ctx.tsbk_byte[1] = 0x90;
            ctx.tsbk_byte[2] = 0x80;
            ctx.tsbk_byte[3] = 0x30;
            ctx.tsbk_byte[6] = 0x64;
            ctx.tsbk_byte[7] = (uint8_t)(targets[t] >> 16);
            ctx.tsbk_byte[8] = (uint8_t)(targets[t] >> 8);
            ctx.tsbk_byte[9] = (uint8_t)targets[t];
            reset_calls();
            g_release_count = 0;
            tsbk_dispatch_message(&opts, &state, &ctx, 0, 0x90, 0, pdu);
            rc |= expect_int("mfid90 response releases nothing", g_release_count, 0);
        }
    }
    rc |= expect_int("mfid90 denies counted", (int)state.p25_sm_deny_count, 3);
    rc |= expect_int("mfid90 queued counted", (int)state.p25_sm_queued_count, 3);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_mfid90_ack_display_only(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    tsbk[0] = 0x08;
    tsbk[2] = 0x04;
    tsbk[4] = 0x01;
    tsbk[5] = 0x02;
    tsbk[6] = 0x03;
    tsbk[7] = 0x04;
    tsbk[8] = 0x05;
    tsbk[9] = 0x06;

    reset_calls();
    tsbk_handle_mfid90(&opts, &state, tsbk);
    int rc = 0;
    rc |= expect_int("ack no queued callback", (int)state.p25_sm_queued_count, 0);
    rc |= expect_int("ack no deny callback", (int)state.p25_sm_deny_count, 0);
    rc |= expect_int("ack no grant", g_grant_count, 0);
    dsd_recent_activity_entry activity;
    rc |= expect_int("ack activity set", recent_activity(&state, &activity), 1);
    rc |= expect_int("ack activity kind", activity.observation.kind, DSD_CALL_KIND_DATA);
    rc |= expect_int("ack active label", strstr(activity.notice, "MOT ACK") != NULL, 1);
    rc |= expect_int("ack service label", strstr(activity.notice, "Service: 04") != NULL, 1);
    rc |= expect_int("ack source label", strstr(activity.notice, "Source: 66051") != NULL, 1);
    rc |= expect_int("ack target label", strstr(activity.notice, "Target: 263430") != NULL, 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_mfid90_tdma_data_channel_display_only(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 1;

    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    tsbk[0] = 0x16;
    tsbk[4] = 0x30;
    tsbk[5] = 0x60;
    tsbk[6] = 0x80;
    tsbk[7] = 0x3E;

    reset_calls();
    g_channel_freq = 420612500;
    tsbk_handle_mfid90(&opts, &state, tsbk);
    int rc = 0;
    rc |= expect_int("tdma data resolves channels", g_process_channel_count, 2);
    rc |= expect_int("tdma data last channel", g_last_process_channel, 0x803E);
    rc |= expect_int("tdma data no grant", g_grant_count, 0);
    rc |= expect_int("tdma data no seed", g_seed_count, 0);
    dsd_recent_activity_entry activity;
    rc |= expect_int("tdma data activity set", recent_activity(&state, &activity), 1);
    rc |= expect_int("tdma data activity kind", activity.observation.kind, DSD_CALL_KIND_DATA);
    rc |= expect_int("tdma data active label", strstr(activity.notice, "MOT TDMA Data") != NULL, 1);
    rc |= expect_int("tdma data downlink label", strstr(activity.notice, "3060") != NULL, 1);
    rc |= expect_int("tdma data uplink label", strstr(activity.notice, "803E") != NULL, 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_network_status_state_policy(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0};
    tsbk[3] = 0xAB;
    tsbk[4] = 0xCD;
    tsbk[5] = 0xE1;
    tsbk[6] = 0x23;
    tsbk[7] = 0x45;
    tsbk[8] = 0x67;

    reset_calls();
    state.p25_cc_is_tdma = 1;
    g_channel_freq = 851012500;
    tsbk_handle_network_status(&opts, &state, tsbk);
    int rc = 0;
    rc |= expect_long("accepted p25 cc", state.p25_cc_freq, 851012500);
    rc |= expect_long("accepted trunk cc", state.trunk_cc_freq, 851012500);
    rc |= expect_int("accepted cc is fdma", state.p25_cc_is_tdma, 0);
    rc |= expect_long("accepted wacn", state.p2_wacn, 0xABCDE);
    rc |= expect_int("accepted sysid", state.p2_sysid, 0x123);
    rc |= expect_int("neighbor update count", g_neighbor_update_count, 1);
    rc |= expect_int("neighbor update length", g_neighbor_update_last_count, 1);
    rc |= expect_long("neighbor update freq", g_neighbor_update_last_freq, 851012500);
    rc |= expect_long("lcn zero learned", state.trunk_lcn_freq[0], 851012500);
    rc |= expect_int("iden confirmation", g_confirm_idens_count, 1);

    // An imported channel list keeps its first row; the learned control channel is still recorded.
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_SNPRINTF(opts.chan_in_file, sizeof(opts.chan_in_file), "%s", "channels.csv");
    state.trunk_lcn_freq[0] = 460125000;
    state.trunk_lcn_freq[1] = 460350000;
    state.lcn_freq_count = 2;
    reset_calls();
    g_channel_freq = 851012500;
    tsbk_handle_network_status(&opts, &state, tsbk);
    rc |= expect_long("listed p25 cc learned", state.p25_cc_freq, 851012500);
    rc |= expect_long("listed row 0 kept", state.trunk_lcn_freq[0], 460125000);
    rc |= expect_long("listed row 1 kept", state.trunk_lcn_freq[1], 460350000);
    rc |= expect_int("listed count kept", state.lcn_freq_count, 2);
    rc |= expect_int("listed neighbor recorded", g_neighbor_update_count, 1);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_is_tuned = 1;
    state.p25_cc_freq = 860012500;
    state.trunk_cc_freq = 860012500;
    state.p25_cc_is_tdma = 1;
    state.p2_wacn = 0x11111;
    state.p2_sysid = 0x222;
    state.p25_site_lra = 0x77;
    state.p25_site_lra_valid = 1;
    reset_calls();
    g_channel_freq = 851012500;
    tsbk_handle_network_status(&opts, &state, tsbk);
    rc |= expect_long("voice tuned preserves p25 cc", state.p25_cc_freq, 860012500);
    rc |= expect_long("voice tuned preserves trunk cc", state.trunk_cc_freq, 860012500);
    rc |= expect_int("voice tuned preserves tdma marker", state.p25_cc_is_tdma, 1);
    rc |= expect_long("voice tuned preserves wacn", state.p2_wacn, 0x11111);
    rc |= expect_int("voice tuned preserves sysid", state.p2_sysid, 0x222);
    rc |= expect_int("voice tuned preserves lra", state.p25_site_lra, 0x77);
    rc |= expect_int("voice tuned preserves lra valid", state.p25_site_lra_valid, 1);
    rc |= expect_int("voice tuned skips neighbor", g_neighbor_update_count, 0);
    rc |= expect_int("voice tuned skips iden confirmation", g_confirm_idens_count, 0);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.p25_cc_is_tdma = 1;
    state.p2_wacn = 0x11111;
    state.p2_sysid = 0x222;
    state.p25_iden_fdma[1].populated = 1;
    state.p25_chan_tdma_explicit[1] = 1;
    state.p25_pending_announcement_count = 1;
    state.p25_pending_announcements[0].populated = 1;
    state.p25_pending_announcements[0].channel = 0x1001;
    reset_calls();
    g_channel_freq = 0;
    tsbk_handle_network_status(&opts, &state, tsbk);
    rc |= expect_long("invalid channel leaves p25 cc", state.p25_cc_freq, 0);
    rc |= expect_int("invalid channel still records fdma", state.p25_cc_is_tdma, 0);
    rc |= expect_long("invalid channel records wacn", state.p2_wacn, 0xABCDE);
    rc |= expect_int("invalid channel records sysid", state.p2_sysid, 0x123);
    rc |= expect_int("invalid channel clears stale iden", state.p25_iden_fdma[1].populated, 0);
    rc |= expect_int("invalid channel clears explicit iden", state.p25_chan_tdma_explicit[1], 0);
    rc |= expect_int("invalid channel clears pending", state.p25_pending_announcement_count, 0);
    rc |= expect_int("invalid channel skips neighbor", g_neighbor_update_count, 0);
    rc |= expect_int("invalid channel skips iden confirmation", g_confirm_idens_count, 0);
    return rc;
}

static int
test_dispatch_gates_mac_and_vendor_handlers(void) {
    static dsd_opts opts;
    static dsd_state state;
    tsbk_decode_ctx_t ctx;
    unsigned long long pdu[24] = {0};
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&ctx, 0, sizeof(ctx));

    int rc = 0;
    reset_calls();
    tsbk_dispatch_message(&opts, &state, &ctx, 1, 0, 0, pdu);
    rc |= expect_int("err skips dispatch", g_mac_count + g_add_wgid_count, 0);

    reset_calls();
    pdu[1] = 0x40;
    tsbk_dispatch_message(&opts, &state, &ctx, 0, 0, 0, pdu);
    rc |= expect_int("standard dispatch mac", g_mac_count, 1);

    reset_calls();
    pdu[1] = 0x7B;
    tsbk_dispatch_message(&opts, &state, &ctx, 0, 0, 0, pdu);
    rc |= expect_int("0x7b pdu suppressed", g_mac_count, 0);

    reset_calls();
    ctx.tsbk_byte[0] = 0x40;
    ctx.tsbk_byte[5] = 0x12;
    ctx.tsbk_byte[6] = 0x34;
    ctx.tsbk_byte[7] = 0x56;
    ctx.tsbk_byte[8] = 0x78;
    ctx.tsbk_byte[9] = 0x90;
    tsbk_dispatch_message(&opts, &state, &ctx, 0, 0, 1, pdu);
    rc |= expect_int("protected isp skips mac", g_mac_count, 0);
    rc |= expect_int("protected isp skips grants", g_grant_count, 0);
    rc |= expect_int("protected isp skips channel lookup", g_process_channel_count, 0);

    reset_calls();
    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    ctx.tsbk_byte[0] = 0x00;
    ctx.tsbk_byte[2] = 0x00;
    ctx.tsbk_byte[3] = 0x55;
    ctx.tsbk_byte[4] = 0x00;
    ctx.tsbk_byte[5] = 0x66;
    tsbk_dispatch_message(&opts, &state, &ctx, 0, 0x90, 0, pdu);
    rc |= expect_int("mfid90 dispatch", g_add_wgid_count, 1);
    return rc;
}

/* What a standard TSBK hands to the MAC handlers, built and dispatched as processTSBK() does: the abbreviated Phase 2
   opcode at MAC[1], TSBK octet n at MAC[n] for n = 2..9, and nothing after it (test_p25_tsbk_bridge_boundary.c feeds
   this form to process_MAC_VPDU_bridged_p1()). */
static int
test_dispatch_hands_mac_form_to_bridged_entry(void) {
    static dsd_opts opts;
    static dsd_state state;
    tsbk_decode_ctx_t ctx;
    unsigned long long pdu[24];
    static const uint8_t tsbk[TSBK_BYTES_PER_BLOCK] = {0x1F, 0x00, 0x11, 0x22, 0x33, 0x44,
                                                       0x55, 0x66, 0x77, 0x88, 0xAB, 0xCD};
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    DSD_MEMSET(pdu, 0, sizeof(pdu));
    DSD_MEMSET(g_mac_form, 0xFF, sizeof(g_mac_form));
    DSD_MEMCPY(ctx.tsbk_byte, tsbk, sizeof(tsbk));

    int rc = 0;
    reset_calls();
    tsbk_build_mac_like_pdu(ctx.tsbk_byte, pdu);
    tsbk_dispatch_message(&opts, &state, &ctx, 0, ctx.tsbk_byte[1], 0, pdu);
    rc |= expect_int("mac form handed once", g_mac_count, 1);
    rc |= expect_int("mac form opcode", (int)g_mac_form[1], 0x40 | 0x1F);
    for (int n = 2; n <= 9; n++) {
        rc |= expect_int("mac form tsbk octet", (int)g_mac_form[n], tsbk[n]);
    }
    for (int n = 10; n < 24; n++) {
        rc |= expect_int("mac form nothing past octet 9", (int)g_mac_form[n], 0);
    }
    return rc;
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

int
main(void) {
    int rc = 0;
    dsd_decode_clock_use_test(41000000000ULL);
    rc |= test_crc_candidate_selection_and_fallback();
    rc |= test_standard_isp_metadata_logging_and_no_retune();
    rc |= test_standard_osp_data_channel_metadata_and_dispatch();
    rc |= test_standard_osp_data_grants_require_control_channel();
    rc |= test_standard_osp_data_grants_allow_channel_zero();
    rc |= test_standard_osp_individual_data_allowlist_blocks_unknown();
    rc |= test_standard_osp_individual_data_special_source();
    rc |= test_mfid90_regroup_add_delete();
    rc |= test_mfid_a4_patch_and_simulselect_paths();
    rc |= test_mfid90_extended_function_supergroup_state();
    rc |= test_mfid90_grant_seeds_trunk_state();
    rc |= test_mfid90_grant_update_trunk_dispatch();
    rc |= test_mfid90_queued_and_deny_callbacks();
    rc |= test_mfid90_deny_queued_activity_rows();
    rc |= test_deny_never_releases_mfid90_p1();
    rc |= test_mfid90_ack_display_only();
    rc |= test_mfid90_tdma_data_channel_display_only();
    rc |= test_network_status_state_policy();
    rc |= test_dispatch_gates_mac_and_vendor_handlers();
    rc |= test_dispatch_hands_mac_form_to_bridged_entry();
    dsd_decode_clock_use_system();
    return rc;
}

// NOLINTEND(bugprone-suspicious-include)
