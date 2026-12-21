// SPDX-License-Identifier: ISC
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-suspicious-include)
/*
 * Focused P25 Phase 2 XCCH tests for MAC PTT/END/IDLE dispatch and slot state.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/protocol/p25/p25_block_phase.h>
#include <dsd-neo/protocol/p25/p25_cc_activity.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_lfsr.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/protocol/p25/p25p2_mac_parse.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../../src/protocol/p25/p25_heard_tg.h"
#include "../../../src/protocol/p25/p25_trunk_sm_internal.h"
#include "../../../src/protocol/p25/phase2/p25p2_frame_internal.h"

static int g_audio_allow;
static int g_crc12_result;
static int g_crc16_result;
static int g_vpdu_count;
static int g_vpdu_crc_ok;
static int g_vpdu_type;
static p25_mac_pdu_type g_vpdu_pdu_type;
static int g_vpdu_entry_lasttg[2];
static int g_vpdu_entry_lastsrc[2];
static int g_vpdu_grant_newer_slot; /* the slot a grant the payload carries assigns */
static int g_vpdu_enc_pending_slot;
/* Set to have process_MAC_VPDU() accept a retune, which moves the retune token (issue #651). */
static int g_vpdu_retunes;
static uint32_t g_retune_epoch;
static unsigned long long int g_vpdu_mac[24];
static int g_ptt_count[2];
static uint8_t g_ptt_signatures[8][P25_SM_PTT_SIGNATURE_BYTES];
static int g_ptt_metadata_count;
static int g_ptt_metadata_slot[8];
static int g_ptt_metadata_facch[8];
static double g_ptt_metadata_observed_m[8];
static int g_active_count[2];
static int g_voice_event_accept;
static int g_active_tg[2];
static int g_active_dst[2];
static int g_active_src[2];
static int g_active_is_group[2];
static int g_active_svc[2];
static int g_active_source_absent[2];
static int g_voice_start_unchecked; /* voice starts the decoder emitted without all three identity verdicts */
static int g_voice_identity_result;
static int g_vpdu_saw_lcch; /* p2_is_lcch as the last VPDU pass found it, which the real pass clears when it ends */
static int g_vpdu_phase;    /* p25_block_phase() the last VPDU pass ran in, -1 for none since the reset */
static int g_note_phase;    /* p25_block_phase() the last validated-control note ran in, -1 for none */
static int g_voice_identity_span; /* the span the last voice identity parse was given */
static struct p25p2_mac_voice_identity g_voice_identity;
static int g_end_count[2];
static int g_end_apply;
static int g_end_tg[2];
static int g_end_src[2];
static double g_end_observed_m[2];
static int g_idle_count[2];
static int g_hangtime_count[2];
static int g_enc_count[2];
static int g_enc_algid[2];
static int g_enc_keyid[2];
static int g_enc_tg[2];
static int g_close_l_count;
static int g_close_r_count;
static int g_flush_count;
static int g_flush_burst_l;
static int g_flush_burst_r;
static int g_flush_gate_l;
static int g_flush_gate_r;
static int g_flush_slot;
static int g_flush_bad_slot_count; // calls with no state or a slot other than 0 and 1
static int g_flush_crypto_state;
static int g_flush_close_l_count;
static int g_flush_close_r_count;

static void
seed_call(dsd_state* state, uint8_t slot, dsd_call_kind kind, uint64_t target, uint64_t source) {
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = slot,
        .kind = kind,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = source,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
}

static int g_lfsr_count[2];
/* The SM's grant sequence (p25_sm_slot_grant_seq()) and active grant per slot, and the sequence an IDLE was emitted
   with. */
static uint32_t g_slot_grant_seq[2];
static int g_slot_grant_active[2];
static uint32_t g_idle_grant_seq[2];
static uint64_t g_now_ns;

uint64_t
dsd_time_monotonic_ns(void) {
    g_now_ns += 1000000000ULL;
    return g_now_ns;
}

/* The decode clock (src/runtime/decode_clock.c) also reads the millisecond and wall clocks. Stubbing them keeps the
   platform timing object, whose monotonic read this file replaces, out of the link. */
uint64_t
dsd_time_monotonic_ms(void) {
    return dsd_time_monotonic_ns() / 1000000U;
}

uint64_t
dsd_time_realtime_ns(void) {
    return 0ULL;
}

int
crc12_xb_bridge(const int* payload, int len) {
    (void)payload;
    (void)len;
    return g_crc12_result;
}

int
crc16_lb_bridge(const int* payload, int len) {
    (void)payload;
    (void)len;
    return g_crc16_result;
}

void process_MAC_VPDU_crc(dsd_opts* opts, dsd_state* state, int type, p25_mac_pdu_type pdu_type,
                          unsigned long long int mac[24], int crc_ok);

void
process_MAC_VPDU(dsd_opts* opts, dsd_state* state, int type, p25_mac_pdu_type pdu_type,
                 unsigned long long int mac[24]) {
    process_MAC_VPDU_crc(opts, state, type, pdu_type, mac, 1);
}

void
process_MAC_VPDU_crc(dsd_opts* opts, dsd_state* state, int type, p25_mac_pdu_type pdu_type,
                     unsigned long long int mac[24], int crc_ok) {
    (void)opts;
    g_vpdu_count++;
    g_vpdu_crc_ok = crc_ok;
    g_vpdu_saw_lcch = state ? state->p2_is_lcch : -1;
    g_vpdu_phase = state ? p25_block_phase() : -1;
    if (state) {
        state->p2_is_lcch = 0; /* as process_MAC_VPDU_crc() leaves it */
    }
    g_vpdu_type = type;
    g_vpdu_pdu_type = pdu_type;
    if (state) {
        for (uint8_t slot = 0U; slot < 2U; slot++) {
            dsd_call_snapshot call;
            if (dsd_call_state_get(state, slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE) {
                g_vpdu_entry_lasttg[slot] = (int)call.ota_target_id;
                g_vpdu_entry_lastsrc[slot] = (int)call.ota_source_id;
            } else {
                g_vpdu_entry_lasttg[slot] = 0;
                g_vpdu_entry_lastsrc[slot] = 0;
            }
        }
    }
    for (int i = 0; i < 24; i++) {
        g_vpdu_mac[i] = mac[i];
    }
    if (g_vpdu_grant_newer_slot >= 0 && g_vpdu_grant_newer_slot <= 1) {
        g_slot_grant_seq[g_vpdu_grant_newer_slot]++;
        g_slot_grant_active[g_vpdu_grant_newer_slot] = 1;
    }
    if (g_vpdu_retunes) {
        g_retune_epoch++;
    }
    if (state && g_vpdu_enc_pending_slot >= 0 && g_vpdu_enc_pending_slot <= 1) {
        const int slot = g_vpdu_enc_pending_slot;
        state->p25_crypto_state[slot] = DSD_P25_CRYPTO_ENCRYPTED_PENDING;
        state->p25_p2_audio_allowed[slot] = 0;
    }
}

/* The transport spans, as p25p2_mac_parse.c gives them (P25_MAC_SEGMENT checks the values). */
int
p25p2_mac_span(int type, int is_lcch) {
    if (type == 1) {
        return is_lcch ? P25P2_MAC_SPAN_LCCH : P25P2_MAC_SPAN_SACCH;
    }
    return P25P2_MAC_SPAN_FACCH;
}

int
p25p2_mac_decode_voice_identity_span(int type, int span, const unsigned long long mac[24],
                                     struct p25p2_mac_voice_identity* out) {
    (void)type;
    (void)mac;
    g_voice_identity_span = span;
    if (g_voice_identity_result == 1 && out) {
        *out = g_voice_identity;
    }
    return g_voice_identity_result;
}

int
dsd_p25p2_decode_audio_allowed(const dsd_opts* opts, const dsd_state* state, int slot, int alg) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)alg;
    return g_audio_allow;
}

void
p25_lfsr128_slot(dsd_state* state, int slot) {
    (void)state;
    if (slot >= 0 && slot <= 1) {
        g_lfsr_count[slot]++;
    }
}

static void
p25_sm_stub_reject_voice_slot(dsd_state* state, int slot) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    if (g_voice_event_accept) {
        state->p25_p2_media_rejected[slot] = 0;
        return;
    }
    state->p25_p2_media_rejected[slot] = 1;
    state->p25_p2_audio_allowed[slot] = 0;
    if (slot == 0) {
        state->dmrburstL = 0;
    } else {
        state->dmrburstR = 0;
    }
}

int
p25_sm_emit_ptt(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    if (slot >= 0 && slot <= 1) {
        g_ptt_count[slot]++;
    }
    p25_sm_stub_reject_voice_slot(state, slot);
    return g_voice_event_accept;
}

int
p25_sm_emit_ptt_call(dsd_opts* opts, dsd_state* state, int slot, int tg, int dst, int src, int is_group, int svc_bits) {
    const int accepted = p25_sm_emit_ptt(opts, state, slot);
    if (accepted) {
        const dsd_call_observation observation = {
            .protocol = DSD_SYNC_P25P2_POS,
            .slot = (uint8_t)slot,
            .kind = is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE,
            .ota_target_id = (uint64_t)(is_group ? tg : dst),
            .policy_target_id = (uint64_t)(is_group ? tg : dst),
            .ota_source_id = (uint64_t)src,
            .service_options = (uint16_t)svc_bits,
            .has_service_metadata = 1U,
        };
        (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    }
    return accepted;
}

int
p25_sm_emit_ptt_call_metadata(dsd_opts* opts, dsd_state* state, int slot, int tg, int dst, int src, int is_group,
                              int svc_bits, const uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES], double observed_m,
                              int facch) {
    if (g_ptt_metadata_count < 8) {
        const int index = g_ptt_metadata_count;
        if (signature) {
            DSD_MEMCPY(g_ptt_signatures[index], signature, sizeof(g_ptt_signatures[index]));
        }
        g_ptt_metadata_slot[index] = slot;
        g_ptt_metadata_facch[index] = facch;
        g_ptt_metadata_observed_m[index] = observed_m;
    }
    g_ptt_metadata_count++;
    return p25_sm_emit_ptt_call(opts, state, slot, tg, dst, src, is_group, svc_bits);
}

/* The decoder's voice-start entry: routed to the stubs above by event type, recording the identity verdicts. */
int
p25_sm_emit_voice_start(dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    if (ev->identity_valid && ev->identity_checked != P25_SM_IDENTITY_CHECKED_ALL) {
        g_voice_start_unchecked++;
    }
    if (ev->type == P25_SM_EV_PTT) {
        return p25_sm_emit_ptt_call_metadata(opts, state, ev->slot, ev->tg, ev->dst, ev->src, ev->is_group,
                                             ev->svc_bits, ev->ptt_signature_valid ? ev->ptt_signature : NULL,
                                             ev->observed_m, ev->facch);
    }
    if (!ev->identity_valid) {
        return p25_sm_emit_active(opts, state, ev->slot);
    }
    if (ev->source_absent) {
        return p25_sm_emit_active_call_source_absent(opts, state, ev->slot, ev->tg, ev->dst, ev->is_group,
                                                     ev->svc_bits);
    }
    return p25_sm_emit_active_call(opts, state, ev->slot, ev->tg, ev->dst, ev->src, ev->is_group, ev->svc_bits);
}

void
p25_sm_note_conventional_activity(const dsd_opts* opts, const dsd_state* state, int slot, uint32_t target) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)target;
}

int
p25_sm_suid_home_is_local(const dsd_state* state, uint32_t wacn, uint32_t sysid) {
    (void)state;
    (void)wacn;
    (void)sysid;
    return 0;
}

int
p25_sm_emit_active(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    if (slot >= 0 && slot <= 1) {
        g_active_count[slot]++;
    }
    p25_sm_stub_reject_voice_slot(state, slot);
    return g_voice_event_accept;
}

int
p25_sm_emit_active_call(dsd_opts* opts, dsd_state* state, int slot, int tg, int dst, int src, int is_group,
                        int svc_bits) {
    const int accepted = p25_sm_emit_active(opts, state, slot);
    if (slot >= 0 && slot <= 1) {
        g_active_tg[slot] = tg;
        g_active_dst[slot] = dst;
        g_active_src[slot] = src;
        g_active_is_group[slot] = is_group;
        g_active_svc[slot] = svc_bits;
    }
    if (accepted) {
        const dsd_call_observation observation = {
            .protocol = DSD_SYNC_P25P2_POS,
            .slot = (uint8_t)slot,
            .kind = is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE,
            .ota_target_id = (uint64_t)(is_group ? tg : dst),
            .policy_target_id = (uint64_t)(is_group ? tg : dst),
            .ota_source_id = (uint64_t)src,
            .service_options = (uint16_t)svc_bits,
            .has_service_metadata = 1U,
        };
        (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE);
    }
    return accepted;
}

int
p25_sm_emit_active_call_source_absent(dsd_opts* opts, dsd_state* state, int slot, int tg, int dst, int is_group,
                                      int svc_bits) {
    if (slot >= 0 && slot <= 1) {
        g_active_source_absent[slot] = 1;
    }
    return p25_sm_emit_active_call(opts, state, slot, tg, dst, 0, is_group, svc_bits);
}

void
p25_sm_emit_end(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    (void)state;
    if (slot >= 0 && slot <= 1) {
        g_end_count[slot]++;
    }
}

int
p25_sm_emit_end_call_at(dsd_opts* opts, dsd_state* state, int slot, int tg, int src, double observed_m) {
    p25_sm_emit_end(opts, state, slot);
    if (slot >= 0 && slot <= 1) {
        g_end_tg[slot] = tg;
        g_end_src[slot] = src;
        g_end_observed_m[slot] = observed_m;
    }
    if (g_end_apply) {
        (void)dsd_call_state_end(state, (uint8_t)slot, observed_m);
    }
    return g_end_apply;
}

int
p25_sm_emit_facch_end_call_at(dsd_opts* opts, dsd_state* state, int slot, int tg, int src, double observed_m) {
    return p25_sm_emit_end_call_at(opts, state, slot, tg, src, observed_m) ? P25_SM_END_APPLIED : P25_SM_END_IGNORED;
}

void
p25_sm_emit_idle(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    (void)state;
    if (slot >= 0 && slot <= 1) {
        g_idle_count[slot]++;
        (void)dsd_call_state_end(state, (uint8_t)slot, 0.0);
    }
}

void
p25_sm_emit_idle_at(dsd_opts* opts, dsd_state* state, int slot, double observed_m, uint32_t grant_seq) {
    (void)observed_m;
    if (slot >= 0 && slot <= 1) {
        g_idle_grant_seq[slot] = grant_seq;
    }
    p25_sm_emit_idle(opts, state, slot);
}

void
p25_sm_emit_hangtime(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    (void)state;
    if (slot >= 0 && slot <= 1) {
        g_hangtime_count[slot]++;
    }
}

uint32_t
p25_sm_slot_grant_seq(int slot) {
    return (slot >= 0 && slot <= 1) ? g_slot_grant_seq[slot] : 0U;
}

int
p25_sm_slot_grant_since(int slot, uint32_t grant_seq) {
    if (slot < 0 || slot > 1) {
        return 0;
    }
    return (g_slot_grant_active[slot] && g_slot_grant_seq[slot] != grant_seq) ? 1 : 0;
}

void
p25_sm_emit_enc(dsd_opts* opts, dsd_state* state, int slot, int algid, int keyid, int tg) {
    (void)opts;
    (void)state;
    if (slot >= 0 && slot <= 1) {
        g_enc_count[slot]++;
        g_enc_algid[slot] = algid;
        g_enc_keyid[slot] = keyid;
        g_enc_tg[slot] = tg;
    }
}

dsd_p25_crypto_state
p25_crypto_resolve(dsd_opts* opts, dsd_state* state, dsd_p25_crypto_phase phase, int slot, int algid, int keyid,
                   uint64_t mi, int talkgroup) {
    (void)phase;
    if (!state || slot < 0 || slot > 1) {
        return DSD_P25_CRYPTO_UNKNOWN;
    }
    if (algid == 0) {
        return state->p25_crypto_state[slot];
    }

    if (slot == 0) {
        state->payload_algid = algid;
        state->payload_keyid = keyid;
        state->payload_miP = mi;
    } else {
        state->payload_algidR = algid;
        state->payload_keyidR = keyid;
        state->payload_miN = mi;
    }

    const unsigned long long scalar_key = (slot == 0) ? state->R : state->RR;
    const int scalar_ready = (algid == 0xAA || algid == 0x81) && scalar_key != 0ULL;
    const int aes_ready = state->aes_key_loaded[slot] == 1
                          && ((algid == 0x89 && state->aes_key_segments[slot] >= 2U)
                              || (algid == 0x84 && state->aes_key_segments[slot] >= 4U));
    const dsd_p25_crypto_state resolved =
        (algid == 0x80) ? DSD_P25_CRYPTO_CLEAR
                        : ((scalar_ready || aes_ready) ? DSD_P25_CRYPTO_DECRYPTABLE : DSD_P25_CRYPTO_BLOCKED);
    state->p25_crypto_state[slot] = resolved;
    if (!p25_crypto_audio_ready(state, slot)) {
        state->p25_p2_audio_allowed[slot] = 0;
    }
    if (algid != 0x80) {
        p25_sm_emit_enc(opts, state, slot, algid, keyid, talkgroup);
    }
    return resolved;
}

void
p25_crypto_reset_slot(dsd_state* state, int slot) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    if (slot == 0) {
        state->payload_algid = 0;
        state->payload_keyid = 0;
        state->payload_miP = 0ULL;
    } else {
        state->payload_algidR = 0;
        state->payload_keyidR = 0;
        state->payload_miN = 0ULL;
    }
    state->p25_crypto_state[slot] = DSD_P25_CRYPTO_UNKNOWN;
    state->p25_p2_audio_allowed[slot] = 0;
    if (state->keyloader == 1) {
        if (slot == 0) {
            state->R = 0ULL;
        } else {
            state->RR = 0ULL;
        }
        state->A1[slot] = 0ULL;
        state->A2[slot] = 0ULL;
        state->A3[slot] = 0ULL;
        state->A4[slot] = 0ULL;
        state->aes_key_loaded[slot] = 0;
        state->aes_key_segments[slot] = 0U;
    }
}

void
closeMbeOutFile(dsd_opts* opts, dsd_state* state) {
    (void)state;
    g_close_l_count++;
    opts->mbe_out_f = NULL;
}

void
closeMbeOutFileR(dsd_opts* opts, dsd_state* state) {
    (void)state;
    g_close_r_count++;
    opts->mbe_out_fR = NULL;
}

/* The XCCH closes P25's slot captures through the protocol-scoped closer (issue #661); the owner filter is tested in
   CORE_MBE_FILE_IO, and this counts the closes as the closers above do. */
void
dsd_mbe_out_close_protocol(dsd_opts* opts, dsd_state* state, int slot_mask, int synctype) {
    if (!DSD_SYNC_IS_P25(synctype)) {
        return;
    }
    if ((slot_mask & DSD_MBE_OUT_SLOT1) != 0 && opts->mbe_out_f != NULL) {
        closeMbeOutFile(opts, state);
    }
    if ((slot_mask & DSD_MBE_OUT_SLOT2) != 0 && opts->mbe_out_fR != NULL) {
        closeMbeOutFileR(opts, state);
    }
}

void
dsd_p25p2_flush_partial_audio(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    g_flush_count++;

    if (!state) {
        return;
    }

    g_flush_burst_l = (int)state->dmrburstL;
    g_flush_burst_r = (int)state->dmrburstR;
    g_flush_gate_l = state->p25_p2_audio_allowed[0];
    g_flush_gate_r = state->p25_p2_audio_allowed[1];
    g_flush_close_l_count = g_close_l_count;
    g_flush_close_r_count = g_close_r_count;

    state->p25_p2_audio_allowed[0] = 0;
    state->p25_p2_audio_allowed[1] = 0;
    // The real flush plays what both slots queued and empties the playout.
    DSD_MEMSET(&state->p25p2_playout, 0, sizeof(state->p25p2_playout));
}

void
dsd_p25p2_flush_partial_audio_slot(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    g_flush_count++;
    g_flush_slot = slot;

    // Only a slot 0 or 1 is read or written. A slot out of range is recorded, and the caller's code after the call
    // runs as it would on any other return: an early return here would hand GCC a path on which the caller indexes a
    // two-slot array with that slot, which it then reports (-Warray-bounds) once this stub is inlined into it.
    if (!state || (slot != 0 && slot != 1)) {
        g_flush_bad_slot_count++;
    } else {
        g_flush_burst_l = (int)state->dmrburstL;
        g_flush_burst_r = (int)state->dmrburstR;
        g_flush_gate_l = state->p25_p2_audio_allowed[0];
        g_flush_gate_r = state->p25_p2_audio_allowed[1];
        g_flush_crypto_state = state->p25_crypto_state[slot];
        g_flush_close_l_count = g_close_l_count;
        g_flush_close_r_count = g_close_r_count;

        // The real slot flush closes the slot's playout stream and keeps its queued frames for their pair (#651).
        state->p25p2_playout.slot[slot].open = 0U;
    }
}

// A playout stream open on @p slot with @p frames queued.
static void
seed_playout(dsd_state* state, int slot, int frames) {
    state->p25p2_playout.slot[slot].open = 1U;
    state->p25p2_playout.slot[slot].count = (uint8_t)frames;
}

/* The validated-control helper (issue #703) is the SM's; this harness keeps its activity semantics. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_note_validated_cc(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    g_note_phase = state ? p25_block_phase() : -1;
    p25_sm_note_cc_activity(state);
}

/* The verified talkgroup proof of a MAC_PTT (issue #903) has its own test (P25_HEARD_TALKGROUP). */
void
p25p2_heard_tg_ptt(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint32_t group) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)group;
}

#include "../../../src/protocol/p25/phase2/p25p2_xcch.c"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

p25p2_retune_token
p25p2_retune_token_now(void) {
    p25p2_retune_token token = {0};
    token.frame_reset_generation = g_retune_epoch;
    return token;
}

int
p25p2_retune_token_changed(const p25p2_retune_token* since) {
    return since && since->frame_reset_generation != g_retune_epoch;
}

/* As p25p2_retune.c does: the slot's ESS-B collection is empty (a carrier change's stale mark stays) and its count
   starts over. */
void
p25p2_ess_b_forget_slot(dsd_state* state, int slot) {
    if (state && slot >= 0 && slot <= 1) {
        if (state->p25_p2_ess_b_stale[slot] != DSD_P25P2_ESS_B_STALE) {
            state->p25_p2_ess_b_stale[slot] = DSD_P25P2_ESS_B_EMPTY;
        }
        state->fourv_counter[slot] = 0;
    }
}

static void
reset_stubs(void) {
    g_vpdu_phase = -1;
    g_note_phase = -1;
    g_audio_allow = 1;
    g_vpdu_retunes = 0;
    g_retune_epoch = 0U;
    g_crc12_result = 0;
    g_crc16_result = 0;
    g_vpdu_count = 0;
    g_vpdu_crc_ok = -1;
    g_vpdu_type = -1;
    // Sentinel: MAC_PTT carries no MAC message opcode, so process_MAC_VPDU()
    // is never called with it and any observed value came from a real call.
    g_vpdu_pdu_type = P25_MAC_PDU_PTT;
    g_vpdu_entry_lasttg[0] = -1;
    g_vpdu_entry_lasttg[1] = -1;
    g_vpdu_entry_lastsrc[0] = -1;
    g_vpdu_entry_lastsrc[1] = -1;
    g_vpdu_grant_newer_slot = -1;
    g_vpdu_enc_pending_slot = -1;
    DSD_MEMSET(g_vpdu_mac, 0, sizeof(g_vpdu_mac));
    DSD_MEMSET(g_ptt_count, 0, sizeof(g_ptt_count));
    DSD_MEMSET(g_ptt_signatures, 0, sizeof(g_ptt_signatures));
    g_ptt_metadata_count = 0;
    DSD_MEMSET(g_ptt_metadata_slot, 0, sizeof(g_ptt_metadata_slot));
    DSD_MEMSET(g_ptt_metadata_facch, 0, sizeof(g_ptt_metadata_facch));
    DSD_MEMSET(g_ptt_metadata_observed_m, 0, sizeof(g_ptt_metadata_observed_m));
    DSD_MEMSET(g_active_count, 0, sizeof(g_active_count));
    g_voice_event_accept = 1;
    DSD_MEMSET(g_active_tg, 0, sizeof(g_active_tg));
    DSD_MEMSET(g_active_dst, 0, sizeof(g_active_dst));
    DSD_MEMSET(g_active_src, 0, sizeof(g_active_src));
    DSD_MEMSET(g_active_is_group, 0, sizeof(g_active_is_group));
    DSD_MEMSET(g_active_svc, 0, sizeof(g_active_svc));
    DSD_MEMSET(g_active_source_absent, 0, sizeof(g_active_source_absent));
    g_voice_identity_result = 0;
    DSD_MEMSET(&g_voice_identity, 0, sizeof(g_voice_identity));
    DSD_MEMSET(g_end_count, 0, sizeof(g_end_count));
    g_end_apply = 1;
    DSD_MEMSET(g_end_tg, 0, sizeof(g_end_tg));
    DSD_MEMSET(g_end_src, 0, sizeof(g_end_src));
    DSD_MEMSET(g_end_observed_m, 0, sizeof(g_end_observed_m));
    DSD_MEMSET(g_idle_count, 0, sizeof(g_idle_count));
    DSD_MEMSET(g_hangtime_count, 0, sizeof(g_hangtime_count));
    DSD_MEMSET(g_enc_count, 0, sizeof(g_enc_count));
    DSD_MEMSET(g_enc_algid, 0, sizeof(g_enc_algid));
    DSD_MEMSET(g_enc_keyid, 0, sizeof(g_enc_keyid));
    DSD_MEMSET(g_enc_tg, 0, sizeof(g_enc_tg));
    g_close_l_count = 0;
    g_close_r_count = 0;
    g_flush_count = 0;
    g_flush_bad_slot_count = 0;
    g_flush_burst_l = -1;
    g_flush_burst_r = -1;
    g_flush_gate_l = -1;
    g_flush_gate_r = -1;
    g_flush_slot = -1;
    g_flush_crypto_state = -1;
    g_flush_close_l_count = -1;
    g_flush_close_r_count = -1;
    DSD_MEMSET(g_lfsr_count, 0, sizeof(g_lfsr_count));
    DSD_MEMSET(g_slot_grant_seq, 0, sizeof(g_slot_grant_seq));
    DSD_MEMSET(g_slot_grant_active, 0, sizeof(g_slot_grant_active));
    DSD_MEMSET(g_idle_grant_seq, 0, sizeof(g_idle_grant_seq));
    g_now_ns = 0;
}

static int
expect_int(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s got %d want %d\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u64(const char* label, unsigned long long int got, unsigned long long int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s got 0x%016llX want 0x%016llX\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_signature(const char* label, const uint8_t got[P25_SM_PTT_SIGNATURE_BYTES],
                 const unsigned long long int mac[24]) {
    for (int i = 0; i < P25_SM_PTT_SIGNATURE_BYTES; i++) {
        const uint8_t want = (uint8_t)(mac[i + 1] & 0xFFULL);
        if (got[i] != want) {
            DSD_FPRINTF(stderr, "FAIL: %s byte %d got 0x%02X want 0x%02X\n", label, i, got[i], want);
            return 1;
        }
    }
    return 0;
}

static void
fill_mac(unsigned long long int mac[24], int algid, int keyid, int src, int tg) {
    DSD_MEMSET(mac, 0, sizeof(unsigned long long int) * 24U);
    mac[1] = 0x11;
    mac[2] = 0x22;
    mac[3] = 0x33;
    mac[4] = 0x44;
    mac[5] = 0x55;
    mac[6] = 0x66;
    mac[7] = 0x77;
    mac[8] = 0x88;
    mac[10] = (unsigned long long int)algid;
    mac[11] = (unsigned long long int)((keyid >> 8) & 0xFF);
    mac[12] = (unsigned long long int)(keyid & 0xFF);
    mac[13] = (unsigned long long int)((src >> 16) & 0xFF);
    mac[14] = (unsigned long long int)((src >> 8) & 0xFF);
    mac[15] = (unsigned long long int)(src & 0xFF);
    mac[16] = (unsigned long long int)((tg >> 8) & 0xFF);
    mac[17] = (unsigned long long int)(tg & 0xFF);
}

static void
pack_payload_from_mac(int* payload, int bit_count, const unsigned long long int mac[24], int opcode, int mac_offset,
                      int res) {
    int k = 0;
    int bytes = bit_count / 8;

    for (int i = 0; i < bit_count; i++) {
        payload[i] = 0;
    }

    for (int j = 0; j < bytes; j++) {
        unsigned long long int byte = mac[j] & 0xFFULL;
        for (int i = 7; i >= 0; i--) {
            payload[k++] = (int)((byte >> i) & 1ULL);
        }
    }

    payload[0] = (opcode >> 2) & 1;
    payload[1] = (opcode >> 1) & 1;
    payload[2] = opcode & 1;
    payload[3] = (mac_offset >> 2) & 1;
    payload[4] = (mac_offset >> 1) & 1;
    payload[5] = mac_offset & 1;
    payload[6] = (res >> 1) & 1;
    payload[7] = res & 1;
}

static int
test_slot_ptt_and_end_helpers(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int mac[24];
    dsd_call_snapshot call;
    int rc = 0;

    reset_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.floating_point = 1;
    opts.audio_gain = 3;
    state.aout_gain = 0.5F;
    state.aout_gainR = 0.25F;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_BLOCKED;
    state.fourv_counter[0] = 9;
    seed_playout(&state, 0, 7);
    state.A1[0] = 1;
    state.A2[0] = 2;
    state.A3[0] = 3;
    state.A4[0] = 4;
    state.aes_key_loaded[0] = 1;
    state.aes_key_segments[0] = 4U;
    seed_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 0x1234U, 0x010203U);
    fill_mac(mac, 0x84, 0x2468, 0x010203, 0x1234);

    p25p2_xcch_handle_ptt_slot(&opts, &state, mac, 0);
    rc |= expect_int("slot0 canonical call", dsd_call_state_get(&state, 0U, &call) > 0, 1);
    rc |= expect_int("slot0 source", (int)call.ota_source_id, 0x010203);
    rc |= expect_int("slot0 target", (int)call.ota_target_id, 0x1234);
    rc |= expect_int("slot0 algid", state.payload_algid, 0x84);
    rc |= expect_int("slot0 keyid", state.payload_keyid, 0x2468);
    rc |= expect_u64("slot0 mi", state.payload_miP, 0x1122334455667788ULL);
    rc |= expect_int("slot0 drop", state.dropL, 256);
    rc |= expect_int("slot0 burst", (int)state.dmrburstL, 20);
    rc |= expect_int("slot0 audio gate", state.p25_p2_audio_allowed[0], 1);
    rc |= expect_int("slot0 crypto state", state.p25_crypto_state[0], DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("slot0 fourv reset", state.fourv_counter[0], 0);
    // A PTT repeat within the call changes nothing in the playout: its stream and frames stay (issue #651).
    rc |= expect_int("slot0 PTT keeps the playout stream", state.p25p2_playout.slot[0].open, 1);
    rc |= expect_int("slot0 PTT keeps the queued frames", state.p25p2_playout.slot[0].count, 7);
    // The voice chain's gain level carries across calls in both output formats (issue #653).
    rc |= expect_int("slot0 gain kept", fabsf(state.aout_gain - 0.5F) < 1e-6F, 1);
    rc |= expect_int("slot0 enc emitted", g_enc_count[0], 1);
    rc |= expect_int("slot0 enc algid", g_enc_algid[0], 0x84);
    rc |= expect_int("slot0 lfsr", g_lfsr_count[0], 1);

    reset_stubs();
    g_audio_allow = 0;
    DSD_MEMSET(&state, 0, sizeof(state));
    seed_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 0x4567U, 0xAAAAAAU);
    fill_mac(mac, 0x80, 0x1111, 0, 0x4567);

    p25p2_xcch_handle_ptt_slot(&opts, &state, mac, 1);
    rc |= expect_int("slot1 canonical call", dsd_call_state_get(&state, 1U, &call) > 0, 1);
    rc |= expect_int("slot1 zero source preserves source", (int)call.ota_source_id, 0xAAAAAA);
    rc |= expect_int("slot1 target", (int)call.ota_target_id, 0x4567);
    rc |= expect_int("slot1 algid", state.payload_algidR, 0x80);
    rc |= expect_int("slot1 keyid", state.payload_keyidR, 0x1111);
    rc |= expect_int("slot1 burst forced", (int)state.dmrburstR, 20);
    rc |= expect_int("slot1 audio closed", state.p25_p2_audio_allowed[1], 0);
    rc |= expect_int("slot1 clear alg skips enc", g_enc_count[1], 0);

    reset_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    seed_call(&state, 0U, DSD_CALL_KIND_PRIVATE_VOICE, 0xABCDEFU, 0x010203U);
    fill_mac(mac, 0x80, 0, 0x010203, 0x4567);

    p25p2_xcch_handle_ptt_slot(&opts, &state, mac, 0);
    rc |= expect_int("private PTT canonical call", dsd_call_state_get(&state, 0U, &call) > 0, 1);
    rc |= expect_int("private PTT destination preserved", (int)call.ota_target_id, 0xABCDEF);
    rc |= expect_int("private PTT source updated", (int)call.ota_source_id, 0x010203);

    reset_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.floating_point = 0;
    opts.pulse_digi_rate_out = 8000;
    opts.audio_gain = 4;
    opts.mbe_out_f = (FILE*)0x1;
    state.keyloader = 1;
    seed_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 0x2222U, 0x112233U);
    state.payload_algid = 0x81;
    state.payload_keyid = 0x9999;
    state.payload_miP = 0x0102030405060708ULL;
    state.R = 0x1234567890ULL;
    state.A1[0] = 1;
    state.A2[0] = 2;
    state.A3[0] = 3;
    state.A4[0] = 4;
    state.aes_key_loaded[0] = 1;
    state.aes_key_segments[0] = 4;
    state.p25_p2_audio_allowed[0] = 1;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
    state.fourv_counter[0] = 8;
    seed_playout(&state, 0, 6);
    DSD_SNPRINTF(state.dmr_embedded_gps[0], sizeof(state.dmr_embedded_gps[0]), "%s", "gps");
    DSD_SNPRINTF(state.dmr_lrrp_gps[0], sizeof(state.dmr_lrrp_gps[0]), "%s", "lrrp");

    p25p2_xcch_handle_end_slot(&opts, &state, 0, 1);
    rc |= expect_int("end slot0 canonical call", dsd_call_state_get(&state, 0U, &call) > 0, 1);
    rc |= expect_int("end slot0 lifecycle unchanged by media cleanup", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_int("end slot0 source retained", (int)call.ota_source_id, 0x112233);
    rc |= expect_int("end slot0 target retained", (int)call.ota_target_id, 0x2222);
    rc |= expect_int("end slot0 alg clear", state.payload_algid, 0);
    rc |= expect_int("end slot0 key clear", state.payload_keyid, 0);
    rc |= expect_int("end slot0 drop", state.dropL, 256);
    rc |= expect_int("end slot0 burst", (int)state.dmrburstL, 23);
    rc |= expect_int("end slot0 audio clear", state.p25_p2_audio_allowed[0], 0);
    rc |= expect_int("end slot0 tail flush", g_flush_count, 1);
    rc |= expect_int("end slot0 tail flush slot", g_flush_slot, 0);
    rc |= expect_int("end slot0 flushes only a real slot", g_flush_bad_slot_count, 0);
    rc |= expect_int("end slot0 tail flush before crypto reset", g_flush_crypto_state, DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("end slot0 tail flush before close", g_flush_close_l_count, 0);
    rc |= expect_int("end slot0 tail flush sees gate", g_flush_gate_l, 1);
    rc |= expect_int("end slot0 closes the playout stream", state.p25p2_playout.slot[0].open, 0);
    rc |= expect_int("end slot0 keeps the tail for its pair", state.p25p2_playout.slot[0].count, 6);
    rc |= expect_int("end slot0 close", g_close_l_count, 1);
    rc |= expect_int("end slot0 key clear", (int)state.R, 0);
    rc |= expect_int("end slot0 aes clear", state.aes_key_loaded[0], 0);
    rc |= expect_int("end slot0 gps clear", state.dmr_embedded_gps[0][0], '\0');
    rc |= expect_int("end slot0 lrrp clear", state.dmr_lrrp_gps[0][0], '\0');

    rc |= expect_int("end canonical call", dsd_call_state_end(&state, 0U, 1.0), 1);
    rc |= expect_int("ended slot target retained for diagnostics", p25p2_xcch_get_slot_tg(&state, 0), 0x2222);
    rc |= expect_int("ended slot source retained for diagnostics", p25p2_xcch_get_slot_src(&state, 0), 0x112233);

    return rc;
}

static int
test_slot_gps_clear_bounds(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_state* expected = calloc(1, sizeof(*expected));
    if (!state || !expected) {
        free(state);
        free(expected);
        return 1;
    }
    DSD_MEMSET(state->dmr_embedded_gps, 'g', sizeof(state->dmr_embedded_gps));
    DSD_MEMSET(state->dmr_lrrp_gps, 'l', sizeof(state->dmr_lrrp_gps));
    DSD_MEMCPY(expected, state, sizeof(*expected));

    p25p2_xcch_clear_slot_gps(NULL, 0);
    const int invalid_slots[] = {INT_MIN, -1, 2, INT_MAX};
    for (size_t i = 0; i < sizeof(invalid_slots) / sizeof(invalid_slots[0]); i++) {
        p25p2_xcch_clear_slot_gps(state, invalid_slots[i]);
    }
    int rc =
        expect_int("invalid GPS slot leaves embedded GPS unchanged",
                   memcmp(state->dmr_embedded_gps, expected->dmr_embedded_gps, sizeof(state->dmr_embedded_gps)), 0);
    rc |= expect_int("invalid GPS slot leaves LRRP GPS unchanged",
                     memcmp(state->dmr_lrrp_gps, expected->dmr_lrrp_gps, sizeof(state->dmr_lrrp_gps)), 0);
    for (int slot = 0; slot < 2; slot++) {
        expected->dmr_embedded_gps[slot][0] = '\0';
        expected->dmr_lrrp_gps[slot][0] = '\0';
        p25p2_xcch_clear_slot_gps(state, slot);
        rc |=
            expect_int("GPS clear touches only the requested embedded slot",
                       memcmp(state->dmr_embedded_gps, expected->dmr_embedded_gps, sizeof(state->dmr_embedded_gps)), 0);
        rc |= expect_int("GPS clear touches only the requested LRRP slot",
                         memcmp(state->dmr_lrrp_gps, expected->dmr_lrrp_gps, sizeof(state->dmr_lrrp_gps)), 0);
    }
    free(state);
    free(expected);
    return rc;
}

static int
test_facch_public_dispatch_and_crc_gates(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int mac[24];
    int payload[156];
    dsd_call_snapshot call;
    int rc = 0;

    reset_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    fill_mac(mac, 0x80, 0x1357, 0x010204, 0x2468);
    pack_payload_from_mac(payload, 156, mac, 0x1, 0x5, 0x2);
    state.currentslot = 1;

    process_FACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("facch ptt count", g_ptt_count[1], 1);
    rc |= expect_int("facch slot1 canonical call", dsd_call_state_get(&state, 1U, &call) > 0, 1);
    rc |= expect_int("facch slot1 tg", (int)call.ota_target_id, 0x2468);
    rc |= expect_int("facch slot1 src", (int)call.ota_source_id, 0x010204);
    rc |= expect_int("facch slot1 key", state.payload_keyidR, 0x1357);
    rc |= expect_int("facch slot1 gate", state.p25_p2_audio_allowed[1], 1);
    rc |= expect_int("facch slot1 burst", (int)state.dmrburstR, 20);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 1;
    seed_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 77U, 0x010203U);
    state.p25_p2_audio_allowed[1] = 1;
    state.dmr_soR = 0x52;
    pack_payload_from_mac(payload, 156, mac, 0x3, 0, 0);

    process_FACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("facch idle emitted", g_idle_count[1], 1);
    rc |= expect_int("facch idle vpdu", g_vpdu_count, 1);
    rc |= expect_int("facch idle vpdu type", g_vpdu_type, 0);
    rc |= expect_int("facch idle pdu type", g_vpdu_pdu_type, P25_MAC_PDU_IDLE);
    rc |= expect_int("facch idle vpdu entry src", g_vpdu_entry_lastsrc[1], 0x010203);
    rc |= expect_int("facch idle vpdu entry tg", g_vpdu_entry_lasttg[1], 77);
    rc |= expect_int("facch idle canonical snapshot", dsd_call_state_get(&state, 1U, &call) > 0, 1);
    rc |= expect_int("facch idle canonical ended", call.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_int("facch idle gate clear", state.p25_p2_audio_allowed[1], 0);
    rc |= expect_int("facch idle closes the slot's stream", g_flush_slot, 1);
    rc |= expect_int("facch idle service clear", state.dmr_soR, 0);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state.currentslot = 1;
    seed_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 0x2468U, 0x010204U);
    state.p25_p2_audio_allowed[1] = 1;
    state.dmr_soR = 0x93;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_BLOCKED;
    g_vpdu_grant_newer_slot = 1;
    pack_payload_from_mac(payload, 156, mac, 0x3, 0, 0);

    process_FACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("facch idle grant emitted", g_idle_count[1], 1);
    rc |= expect_int("facch idle observed before the grant it carries", (int)g_idle_grant_seq[1], 0);
    rc |= expect_int("facch idle grant vpdu entry src", g_vpdu_entry_lastsrc[1], 0x010204);
    rc |= expect_int("facch idle grant vpdu entry tg", g_vpdu_entry_lasttg[1], 0x2468);
    rc |= expect_int("facch idle grant gate clear", state.p25_p2_audio_allowed[1], 0);
    rc |= expect_int("facch idle grant closes the slot's stream", g_flush_slot, 1);
    rc |= expect_int("facch idle grant service preserved", state.dmr_soR, 0x93);
    rc |= expect_int("facch idle grant crypto clear", state.p25_crypto_state[1], DSD_P25_CRYPTO_UNKNOWN);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 1;
    g_crc12_result = 1;
    mac[1] = 0x44;
    pack_payload_from_mac(payload, 156, mac, 0x1, 0, 0);

    process_FACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("facch crc abort no vpdu", g_vpdu_count, 0);
    rc |= expect_int("facch crc abort no gate", state.p25_p2_audio_allowed[1], 0);
    rc |= expect_int("facch crc abort no ptt marker", g_ptt_metadata_count, 0);

    return rc;
}

static int
test_ptt_signature_transport_equivalence_and_repeat_processing(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int mac[24];
    int sacch_payload[180];
    int facch_payload[156];
    int rc = 0;

    reset_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    fill_mac(mac, 0x84, 0x2468, 0x010203, 0x1234);
    pack_payload_from_mac(sacch_payload, 180, mac, 0x1, 0, 0);
    pack_payload_from_mac(facch_payload, 156, mac, 0x1, 0, 0);
    state.A1[1] = 1;
    state.A2[1] = 2;
    state.A3[1] = 3;
    state.A4[1] = 4;
    state.aes_key_loaded[1] = 1;
    state.aes_key_segments[1] = 4U;

    state.currentslot = 0;
    process_SACCH_MAC_PDU(&opts, &state, sacch_payload);
    process_SACCH_MAC_PDU(&opts, &state, sacch_payload);
    state.currentslot = 1;
    process_FACCH_MAC_PDU(&opts, &state, facch_payload);
    process_FACCH_MAC_PDU(&opts, &state, facch_payload);

    rc |= expect_int("all PTT copies emitted", g_ptt_metadata_count, 4);
    rc |= expect_int("PTT copies emitted as checked identities", g_voice_start_unchecked, 0);
    for (int i = 0; i < 4; i++) {
        char label[64];
        DSD_SNPRINTF(label, sizeof(label), "PTT signature copy %d", i);
        rc |= expect_signature(label, g_ptt_signatures[i], mac);
        rc |= expect_int("PTT metadata slot isolation", g_ptt_metadata_slot[i], 1);
        if (g_ptt_metadata_observed_m[i] <= 0.0) {
            DSD_FPRINTF(stderr, "FAIL: PTT metadata copy %d has no monotonic observation\n", i);
            rc = 1;
        }
    }
    rc |= expect_int("SACCH provenance first", g_ptt_metadata_facch[0], 0);
    rc |= expect_int("SACCH provenance repeat", g_ptt_metadata_facch[1], 0);
    rc |= expect_int("FACCH provenance first", g_ptt_metadata_facch[2], 1);
    rc |= expect_int("FACCH provenance repeat", g_ptt_metadata_facch[3], 1);
    rc |= expect_int("every PTT copy reaches crypto handling", g_enc_count[1], 4);
    rc |= expect_int("every PTT copy reaches audio setup", g_lfsr_count[1], 4);
    rc |= expect_int("repeated PTT leaves audio permitted", state.p25_p2_audio_allowed[1], 1);

    return rc;
}

static int
test_sacch_dispatch_and_lcch_crc_abort(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int mac[24];
    int payload[180];
    dsd_call_snapshot call;
    int rc = 0;

    reset_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    fill_mac(mac, 0x80, 0x2222, 0x030405, 0x3456);
    pack_payload_from_mac(payload, 180, mac, 0x1, 0x1, 0x3);
    state.currentslot = 0;

    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("sacch opposite slot canonical", dsd_call_state_get(&state, 1U, &call) > 0, 1);
    rc |= expect_int("sacch opposite slot src", (int)call.ota_source_id, 0x030405);
    rc |= expect_int("sacch opposite slot tg", (int)call.ota_target_id, 0x3456);
    rc |= expect_int("sacch ptt emitted", g_ptt_count[1], 1);
    rc |= expect_int("sacch last active stamped", state.p25_p2_last_mac_active_m[1] > 0.0 ? 1 : 0, 1);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    g_crc12_result = 1;
    pack_payload_from_mac(payload, 180, mac, 0x1, 0, 0);
    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("sacch crc abort no ptt marker", g_ptt_metadata_count, 0);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.p2_is_lcch = 1;
    opts.aggressive_framesync = 1;
    state.p25_p2_audio_allowed[1] = 1;
    g_crc16_result = 1;
    dsd_trunk_recovery_note_protocol(&state, DSD_TRUNK_RECOVERY_DMR);
    mac[1] = 0x55;
    pack_payload_from_mac(payload, 180, mac, 0x0, 0, 0);

    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("lcch crc abort clears lcch", state.p2_is_lcch, 0);
    rc |= expect_int("lcch crc abort clears gate", state.p25_p2_audio_allowed[1], 0);
    rc |= expect_int("lcch crc abort closes the slot's stream", g_flush_count == 1 && g_flush_slot == 1, 1);
    rc |= expect_int("lcch crc abort no vpdu", g_vpdu_count, 0);
    rc |= expect_int("invalid lcch preserves recovery owner", state.trunk_recovery_protocol, DSD_TRUNK_RECOVERY_DMR);

    reset_stubs();
    state.p2_is_lcch = 1;
    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("validated lcch claims P25 recovery", state.trunk_recovery_protocol, DSD_TRUNK_RECOVERY_P25);
    rc |= expect_int("validated lcch signal reaches the vpdu", g_vpdu_count, 1);
    rc |= expect_int("validated lcch signal passes its crc", g_vpdu_crc_ok, 1);
    /* An LCCH whose RS and CRC-16 passed is Phase 2 control: noted and dispatched in the TDMA phase, which the burst
       leaves as it found it. */
    rc |= expect_int("validated lcch is noted in the tdma phase", g_note_phase, DSD_P25_CC_PHASE_TDMA);
    rc |= expect_int("validated lcch dispatches in the tdma phase", g_vpdu_phase, DSD_P25_CC_PHASE_TDMA);
    rc |= expect_int("validated lcch leaves no phase", p25_block_phase(), DSD_P25_CC_PHASE_NONE);

    /* Issue #575: under -F a MAC_SIGNAL whose CRC failed still reaches the VPDU decoder, with that verdict, so the
       system broadcasts in it change no system tables and prove no NAC (process_MAC_VPDU_crc()). */
    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.p2_is_lcch = 1;
    opts.aggressive_framesync = 0;
    g_crc16_result = 1;
    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("-F lcch signal with a failed crc reaches the vpdu", g_vpdu_count, 1);
    rc |= expect_int("-F lcch signal carries its failed crc", g_vpdu_crc_ok, 0);
    rc |= expect_int("-F lcch signal names no phase", g_vpdu_phase, DSD_P25_CC_PHASE_NONE);
    rc |= expect_int("-F lcch signal is not noted", g_note_phase, -1);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    g_crc12_result = 1;
    mac[1] = 0x00;
    pack_payload_from_mac(payload, 180, mac, 0x0, 0, 0);
    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("empty sacch signal with a failed crc reaches the vpdu", g_vpdu_count, 1);
    rc |= expect_int("empty sacch signal carries its failed crc", g_vpdu_crc_ok, 0);
    rc |= expect_int("a sacch names no phase", g_vpdu_phase, DSD_P25_CC_PHASE_NONE);
    opts.aggressive_framesync = 1;

    return rc;
}

/* The patch table's listening clock counts the control channel only: an LCCH whose CRC-16 passed advances it (its
   reading is stored), a voice channel's SACCH never does, CRC-good or not, and neither does an LCCH whose CRC failed
   that -F let through. */
static int
test_only_validated_lcch_listens(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int mac[24];
    int payload[180];
    int rc = 0;

    reset_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.aggressive_framesync = 1;
    fill_mac(mac, 0x80, 0x2222, 0x030405, 0x3456);
    pack_payload_from_mac(payload, 180, mac, 0x1, 0x1, 0x3);
    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("crc-good sacch is no control-channel listening", state.p25_patch_listen_last_m > 0.0 ? 1 : 0, 0);

    reset_stubs();
    state.p2_is_lcch = 1;
    opts.aggressive_framesync = 0;
    g_crc16_result = 1;
    mac[1] = 0x55;
    pack_payload_from_mac(payload, 180, mac, 0x0, 0, 0);
    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("-F lcch with a failed crc is no listening", state.p25_patch_listen_last_m > 0.0 ? 1 : 0, 0);

    reset_stubs();
    state.p2_is_lcch = 1;
    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("validated lcch is control-channel listening", state.p25_patch_listen_last_m > 0.0 ? 1 : 0, 1);
    opts.aggressive_framesync = 1;
    return rc;
}

static int
test_rejected_voice_events_keep_media_closed(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int mac[24];
    int rc = 0;

    reset_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_is_tuned = 1;
    state.p25_p2_audio_allowed[0] = 1;
    state.p25_p2_audio_allowed[1] = 1;
    state.dmrburstL = 21;
    g_voice_event_accept = 0;
    fill_mac(mac, 0x84, 0x2468, 303, 1001);

    p25p2_xcch_handle_sacch_mac_ptt(&opts, &state, 0, 0, 0, mac);
    rc |= expect_int("rejected sacch ptt emitted", g_ptt_count[0], 1);
    rc |= expect_int("rejected sacch ptt keeps carrier", opts.trunk_is_tuned, 1);
    rc |= expect_int("rejected sacch ptt gate closed", state.p25_p2_audio_allowed[0], 0);
    rc |= expect_int("rejected sacch ptt companion gate preserved", state.p25_p2_audio_allowed[1], 1);
    rc |= expect_int("rejected sacch ptt burst cleared", (int)state.dmrburstL, 0);
    rc |= expect_int("rejected sacch ptt no crypto", g_enc_count[0], 0);
    rc |= expect_int("rejected sacch ptt no lfsr", g_lfsr_count[0], 0);
    rc |= expect_int("rejected sacch ptt no algid", state.payload_algid, 0);
    rc |= expect_int("rejected sacch ptt no keyid", state.payload_keyid, 0);
    rc |= expect_u64("rejected sacch ptt no mi", state.payload_miP, 0U);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_is_tuned = 1;
    state.p25_p2_audio_allowed[0] = 1;
    state.p25_p2_audio_allowed[1] = 1;
    state.dmrburstR = 21;
    g_voice_event_accept = 0;
    fill_mac(mac, 0x84, 0x1357, 404, 2001);

    p25p2_xcch_handle_facch_mac_ptt(&opts, &state, 1, 0, 0, mac);
    rc |= expect_int("rejected facch ptt emitted", g_ptt_count[1], 1);
    rc |= expect_int("rejected facch ptt keeps carrier", opts.trunk_is_tuned, 1);
    rc |= expect_int("rejected facch ptt companion gate preserved", state.p25_p2_audio_allowed[0], 1);
    rc |= expect_int("rejected facch ptt gate closed", state.p25_p2_audio_allowed[1], 0);
    rc |= expect_int("rejected facch ptt burst cleared", (int)state.dmrburstR, 0);
    rc |= expect_int("rejected facch ptt no crypto", g_enc_count[1], 0);
    rc |= expect_int("rejected facch ptt no lfsr", g_lfsr_count[1], 0);
    rc |= expect_int("rejected facch ptt no algid", state.payload_algidR, 0);
    rc |= expect_int("rejected facch ptt no keyid", state.payload_keyidR, 0);
    rc |= expect_u64("rejected facch ptt no mi", state.payload_miN, 0U);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    g_voice_event_accept = 0;
    fill_mac(mac, 0x80, 0, 303, 0x4567);

    p25p2_xcch_handle_sacch_mac_ptt(&opts, &state, 0, 0, 0, mac);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_is_tuned = 1;
    state.p25_p2_audio_allowed[0] = 1;
    state.p25_p2_audio_allowed[1] = 1;
    state.dmrburstL = 21;
    g_voice_event_accept = 0;
    g_voice_identity_result = 1;
    g_voice_identity.tg = 1001;
    g_voice_identity.src = 303;
    g_voice_identity.is_group = 1;

    p25p2_xcch_handle_sacch_mac_active(&opts, &state, 0, mac);
    rc |= expect_int("rejected sacch active emitted", g_active_count[0], 1);
    rc |= expect_int("rejected sacch active records denied tg", g_active_tg[0], 1001);
    rc |= expect_int("rejected sacch active records denied src", g_active_src[0], 303);
    rc |= expect_int("rejected sacch active records group type", g_active_is_group[0], 1);
    rc |= expect_int("rejected sacch active latches media rejection", state.p25_p2_media_rejected[0], 1);
    rc |= expect_int("rejected sacch active gate closed", state.p25_p2_audio_allowed[0], 0);
    rc |= expect_int("rejected sacch active companion gate preserved", state.p25_p2_audio_allowed[1], 1);
    rc |= expect_int("rejected sacch active burst cleared", (int)state.dmrburstL, 0);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_is_tuned = 1;
    state.p25_p2_audio_allowed[0] = 1;
    state.p25_p2_audio_allowed[1] = 1;
    state.dmrburstR = 21;
    g_voice_event_accept = 0;
    g_voice_identity_result = 1;
    g_voice_identity.dst = 2001;
    g_voice_identity.src = 0;
    g_voice_identity.is_group = 0;
    g_voice_identity.source_optional = 1;

    p25p2_xcch_handle_facch_mac_active(&opts, &state, 1, mac);
    rc |= expect_int("rejected facch telephone active emitted", g_active_count[1], 1);
    rc |= expect_int("rejected facch telephone active records denied target", g_active_dst[1], 2001);
    rc |= expect_int("rejected facch telephone active clears absent source", g_active_src[1], 0);
    rc |= expect_int("rejected facch telephone active routes source-absent", g_active_source_absent[1], 1);
    rc |= expect_int("rejected facch telephone active records private type", g_active_is_group[1], 0);
    rc |= expect_int("rejected facch telephone active latches media rejection", state.p25_p2_media_rejected[1], 1);
    rc |= expect_int("rejected facch telephone active companion gate preserved", state.p25_p2_audio_allowed[0], 1);
    rc |= expect_int("rejected facch telephone active gate closed", state.p25_p2_audio_allowed[1], 0);
    rc |= expect_int("rejected facch telephone active burst cleared", (int)state.dmrburstR, 0);

    return rc;
}

static int
test_sacch_end_idle_active_hangtime_dispatch(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int mac[24];
    int payload[180];
    dsd_call_snapshot call;
    int rc = 0;

    reset_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.keyloader = 1;
    seed_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 0x3344U, 0x445566U);
    state.payload_algidR = 0x84;
    state.payload_keyidR = 0x2468;
    state.RR = 0x123456789ABCULL;
    state.A1[1] = 1;
    state.A2[1] = 2;
    state.A3[1] = 3;
    state.A4[1] = 4;
    state.aes_key_loaded[1] = 1;
    state.aes_key_segments[1] = 4;
    state.p25_p2_audio_allowed[1] = 1;
    opts.mbe_out_fR = (FILE*)0x1;
    DSD_SNPRINTF(state.dmr_embedded_gps[1], sizeof(state.dmr_embedded_gps[1]), "%s", "gps");
    DSD_SNPRINTF(state.dmr_lrrp_gps[1], sizeof(state.dmr_lrrp_gps[1]), "%s", "lrrp");
    fill_mac(mac, 0x80, 0, 0x445566, 0x3344);
    pack_payload_from_mac(payload, 180, mac, 0x2, 0, 0);

    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("sacch end emitted", g_end_count[1], 1);
    rc |= expect_int("sacch end identity tg", g_end_tg[1], 0x3344);
    rc |= expect_int("sacch end identity src", g_end_src[1], 0x445566);
    rc |= expect_int("sacch end observed timestamp", g_end_observed_m[1] > 0.0 ? 1 : 0, 1);
    rc |= expect_int("sacch end canonical", dsd_call_state_get(&state, 1U, &call) > 0, 1);
    rc |= expect_int("sacch end canonical phase", call.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_int("sacch end alg clear", state.payload_algidR, 0);
    rc |= expect_int("sacch end keyid clear", state.payload_keyidR, 0);
    rc |= expect_int("sacch end gate clear", state.p25_p2_audio_allowed[1], 0);
    rc |= expect_int("sacch end burst", (int)state.dmrburstR, 23);
    rc |= expect_int("sacch end close right", g_close_r_count, 1);
    rc |= expect_int("sacch end key clear", (int)state.RR, 0);
    rc |= expect_int("sacch end aes clear", state.aes_key_loaded[1], 0);
    rc |= expect_int("sacch end gps clear", state.dmr_embedded_gps[1][0], '\0');
    rc |= expect_int("sacch end lrrp clear", state.dmr_lrrp_gps[1][0], '\0');

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.dmrburstR = 21;
    state.p25_p2_audio_allowed[1] = 1;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_DECRYPTABLE;
    seed_playout(&state, 1, 3);
    state.dmr_soR = 0x52;
    pack_payload_from_mac(payload, 180, mac, 0x3, 0, 0);

    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("sacch idle emitted", g_idle_count[1], 1);
    rc |= expect_int("sacch idle vpdu", g_vpdu_count, 1);
    rc |= expect_int("sacch idle vpdu type", g_vpdu_type, 1);
    rc |= expect_int("sacch idle pdu type", g_vpdu_pdu_type, P25_MAC_PDU_IDLE);
    rc |= expect_int("sacch idle burst", (int)state.dmrburstR, 24);
    rc |= expect_int("sacch idle gate clear", state.p25_p2_audio_allowed[1], 0);
    rc |= expect_int("sacch idle service clear", state.dmr_soR, 0);
    rc |= expect_int("sacch idle crypto clear", state.p25_crypto_state[1], DSD_P25_CRYPTO_UNKNOWN);
    rc |= expect_int("sacch idle tail flush", g_flush_count, 1);
    rc |= expect_int("sacch idle tail flush slot", g_flush_slot, 1);
    rc |= expect_int("sacch idle tail flush before burst reset", g_flush_burst_r, 21);
    rc |= expect_int("sacch idle tail flush before crypto reset", g_flush_crypto_state, DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("sacch idle tail flush sees gate", g_flush_gate_r, 1);
    rc |= expect_int("sacch idle closes the playout stream", state.p25p2_playout.slot[1].open, 0);
    rc |= expect_int("sacch idle keeps the tail for its pair", state.p25p2_playout.slot[1].count, 3);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.p25_p2_audio_allowed[1] = 1;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_ENCRYPTED_PENDING;
    state.dmr_soR = 0x93;
    g_slot_grant_seq[1] = 7U;
    g_slot_grant_active[1] = 1;
    g_vpdu_grant_newer_slot = 1;
    pack_payload_from_mac(payload, 180, mac, 0x3, 0, 0);

    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("sacch idle grant emitted", g_idle_count[1], 1);
    rc |= expect_int("sacch idle observed before the grant it carries", (int)g_idle_grant_seq[1], 7);
    rc |= expect_int("sacch idle grant gate clear", state.p25_p2_audio_allowed[1], 0);
    rc |= expect_int("sacch idle grant service preserved", state.dmr_soR, 0x93);
    rc |= expect_int("sacch idle grant crypto preserved", state.p25_crypto_state[1], DSD_P25_CRYPTO_ENCRYPTED_PENDING);

    /* A grant taken before the IDLE, whatever its clock reading, is older than the IDLE (issue #747). */
    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.p25_p2_audio_allowed[1] = 1;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_ENCRYPTED_PENDING;
    state.dmr_soR = 0x93;
    g_slot_grant_seq[1] = 7U;
    g_slot_grant_active[1] = 1;
    pack_payload_from_mac(payload, 180, mac, 0x3, 0, 0);

    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("sacch idle after a grant emitted", g_idle_count[1], 1);
    rc |= expect_int("sacch idle after a grant service clear", state.dmr_soR, 0);
    rc |= expect_int("sacch idle after a grant crypto clear", state.p25_crypto_state[1], DSD_P25_CRYPTO_UNKNOWN);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.payload_algidR = 0x81;
    state.payload_keyidR = 0x2222;
    seed_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 0x3456U, 0U);
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_DECRYPTABLE;
    g_voice_identity_result = 1;
    g_voice_identity.tg = 0x4567;
    g_voice_identity.src = 0x123456;
    g_voice_identity.is_group = 1;
    g_voice_identity.svc_bits = 0x81;
    pack_payload_from_mac(payload, 180, mac, 0x4, 0, 0);

    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("sacch active vpdu", g_vpdu_count, 1);
    rc |= expect_int("sacch active vpdu type", g_vpdu_type, 1);
    rc |= expect_int("sacch active pdu type", g_vpdu_pdu_type, P25_MAC_PDU_ACTIVE);
    rc |= expect_int("sacch active gate", state.p25_p2_audio_allowed[1], 1);
    rc |= expect_int("sacch active burst", (int)state.dmrburstR, 21);
    rc |= expect_int("sacch active does not re-emit enc", g_enc_count[1], 0);
    rc |= expect_int("sacch active timestamp", state.p25_p2_last_mac_active_m[1] > 0.0 ? 1 : 0, 1);
    rc |= expect_int("sacch active identity tg", g_active_tg[1], 0x4567);
    rc |= expect_int("sacch active identity dst", g_active_dst[1], 0);
    rc |= expect_int("sacch active identity src", g_active_src[1], 0x123456);
    rc |= expect_int("sacch active identity group", g_active_is_group[1], 1);
    rc |= expect_int("sacch active identity svc", g_active_svc[1], 0x81);

    // An accepted MAC_ACTIVE whose audio is still denied -- crypto has not
    // classified, or policy withholds the slot -- must still record the burst
    // hint. The hint states which MAC PDU was last decoded for the slot, and
    // consumers (the ESS gate that re-opens audio once classification resolves,
    // the SS18 tie-break, the UI) read a stale or cleared hint as "not in a
    // call". Setting it only when audio was already allowed stranded a slot
    // mid-classification with the gate shut and no way to reopen.
    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    g_audio_allow = 0;
    state.currentslot = 0;
    seed_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 0x3456U, 0U);
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_ENCRYPTED_PENDING;
    g_voice_identity_result = 1;
    g_voice_identity.tg = 0x4567;
    g_voice_identity.src = 0x123456;
    g_voice_identity.is_group = 1;
    pack_payload_from_mac(payload, 180, mac, 0x4, 0, 0);

    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("sacch active denied audio still records burst", (int)state.dmrburstR, 21);
    rc |= expect_int("sacch active denied audio keeps gate closed", state.p25_p2_audio_allowed[1], 0);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state.currentslot = 0;
    state.dmrburstL = 21;
    state.dmrburstR = 21;
    state.p25_p2_audio_allowed[0] = 1;
    state.p25_p2_audio_allowed[1] = 1;
    seed_playout(&state, 0, 5);
    seed_playout(&state, 1, 1);
    opts.pulse_digi_rate_out = 8000;
    opts.mbe_out_fR = (FILE*)0x1;
    pack_payload_from_mac(payload, 180, mac, 0x6, 0, 0);

    process_SACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("sacch hangtime vpdu", g_vpdu_count, 1);
    rc |= expect_int("sacch hangtime vpdu type", g_vpdu_type, 1);
    rc |= expect_int("sacch hangtime pdu type", g_vpdu_pdu_type, P25_MAC_PDU_HANGTIME);
    rc |= expect_int("sacch hangtime flush", g_flush_count, 1);
    rc |= expect_int("sacch hangtime flush slot", g_flush_slot, 1);
    rc |= expect_int("sacch hangtime flush before burst", g_flush_burst_r, 21);
    rc |= expect_int("sacch hangtime flush before close", g_flush_close_r_count, 0);
    rc |= expect_int("sacch hangtime flush sees gate", g_flush_gate_r, 1);
    rc |= expect_int("sacch hangtime burst right", (int)state.dmrburstR, 22);
    rc |= expect_int("sacch hangtime close right", g_close_r_count, 1);
    rc |= expect_int("sacch hangtime gate preserved", state.p25_p2_audio_allowed[1], 1);
    rc |= expect_int("sacch hangtime other gate preserved", state.p25_p2_audio_allowed[0], 1);
    rc |= expect_int("sacch hangtime other stream preserved", state.p25p2_playout.slot[0].open, 1);
    rc |= expect_int("sacch hangtime other frames preserved", state.p25p2_playout.slot[0].count, 5);
    rc |= expect_int("sacch hangtime closes the stream", state.p25p2_playout.slot[1].open, 0);
    rc |= expect_int("sacch hangtime keeps the tail for its pair", state.p25p2_playout.slot[1].count, 1);

    return rc;
}

static int
test_facch_active_end_hangtime_and_invalid_slot_guards(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int mac[24];
    int payload[156];
    dsd_call_snapshot call;
    int rc = 0;

    reset_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    fill_mac(mac, 0x80, 0, 0, 0);

    p25p2_xcch_handle_facch_mac_end(&opts, &state, 2, mac);
    p25p2_xcch_handle_facch_mac_idle(&opts, &state, 2, mac);
    p25p2_xcch_handle_facch_mac_active(&opts, &state, 2, mac);
    p25p2_xcch_clear_idle_metadata_if_stale(&state, 2, p25_sm_slot_grant_seq(2), 1);
    rc |= expect_int("facch invalid no end", g_end_count[0] + g_end_count[1], 0);
    rc |= expect_int("facch invalid no idle", g_idle_count[0] + g_idle_count[1], 0);
    rc |= expect_int("facch invalid no active", g_active_count[0] + g_active_count[1], 0);
    rc |= expect_int("facch invalid no vpdu", g_vpdu_count, 0);
    rc |= expect_int("facch invalid no burst left", (int)state.dmrburstL, 0);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state.currentslot = 0;
    state.keyloader = 1;
    seed_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 0x4567U, 0x123456U);
    state.payload_algid = 0x81;
    state.payload_keyid = 0x5555;
    state.R = 0x12345678ULL;
    state.A1[0] = 5;
    state.aes_key_loaded[0] = 1;
    state.aes_key_segments[0] = 2;
    state.p25_p2_audio_allowed[0] = 1;
    seed_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 0x7654U, 0x654321U);
    state.payload_algidR = 0x80;
    state.payload_keyidR = 0x1357;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_CLEAR;
    state.p25_p2_audio_allowed[1] = 1;
    seed_playout(&state, 1, 7);
    state.dmrburstR = 21;
    opts.mbe_out_fR = (FILE*)0x2;
    opts.mbe_out_f = (FILE*)0x1;
    fill_mac(mac, 0x80, 0, 0x123456, 0x4567);
    pack_payload_from_mac(payload, 156, mac, 0x2, 0, 0);

    process_FACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("facch end emitted", g_end_count[0], 1);
    rc |= expect_int("facch end identity tg", g_end_tg[0], 0x4567);
    rc |= expect_int("facch end identity src", g_end_src[0], 0x123456);
    rc |= expect_int("facch end observed timestamp", g_end_observed_m[0] > 0.0 ? 1 : 0, 1);
    rc |= expect_int("facch end canonical", dsd_call_state_get(&state, 0U, &call) > 0, 1);
    rc |= expect_int("facch end canonical phase", call.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_int("facch end gate clear", state.p25_p2_audio_allowed[0], 0);
    rc |= expect_int("facch end burst", (int)state.dmrburstL, 23);
    rc |= expect_int("facch end close left", g_close_l_count, 1);
    rc |= expect_int("facch end key clear", (int)state.R, 0);
    rc |= expect_int("facch end companion canonical", dsd_call_state_get(&state, 1U, &call) > 0, 1);
    rc |= expect_int("facch end companion active", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_int("facch end companion src preserved", (int)call.ota_source_id, 0x654321);
    rc |= expect_int("facch end companion tg preserved", (int)call.ota_target_id, 0x7654);
    rc |= expect_int("facch end companion gate preserved", state.p25_p2_audio_allowed[1], 1);
    rc |= expect_int("facch end companion crypto preserved", state.p25_crypto_state[1], DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("facch end companion stream preserved", state.p25p2_playout.slot[1].open, 1);
    rc |= expect_int("facch end companion frames preserved", state.p25p2_playout.slot[1].count, 7);
    rc |= expect_int("facch end companion burst preserved", (int)state.dmrburstR, 21);
    rc |= expect_int("facch end companion file preserved", opts.mbe_out_fR == (FILE*)0x2 ? 1 : 0, 1);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state.currentslot = 0;
    seed_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 0x2468U, 0xABCDEFU);
    state.payload_algid = 0x80;
    state.payload_keyid = 0x4321;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state.p25_p2_audio_allowed[0] = 1;
    seed_playout(&state, 0, 6);
    state.dmrburstL = 21;
    opts.mbe_out_f = (FILE*)0x1;
    fill_mac(mac, 0x80, 0, 0x010203, 0x1357);
    pack_payload_from_mac(payload, 156, mac, 0x2, 0, 0);
    g_end_apply = 0;

    process_FACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("facch stale end emitted", g_end_count[0], 1);
    rc |= expect_int("facch stale end identity tg", g_end_tg[0], 0x1357);
    rc |= expect_int("facch stale end identity src", g_end_src[0], 0x010203);
    rc |= expect_int("facch stale end no flush", g_flush_count, 0);
    rc |= expect_int("facch stale end canonical", dsd_call_state_get(&state, 0U, &call) > 0, 1);
    rc |= expect_int("facch stale end active", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_int("facch stale end src preserved", (int)call.ota_source_id, 0xABCDEF);
    rc |= expect_int("facch stale end tg preserved", (int)call.ota_target_id, 0x2468);
    rc |= expect_int("facch stale end gate preserved", state.p25_p2_audio_allowed[0], 1);
    rc |= expect_int("facch stale end crypto preserved", state.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("facch stale end stream preserved", state.p25p2_playout.slot[0].open, 1);
    rc |= expect_int("facch stale end frames preserved", state.p25p2_playout.slot[0].count, 6);
    rc |= expect_int("facch stale end burst preserved", (int)state.dmrburstL, 21);
    rc |= expect_int("facch stale end file preserved", opts.mbe_out_f == (FILE*)0x1 ? 1 : 0, 1);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state.currentslot = 0;
    state.dmrburstL = 21;
    state.payload_algid = 0x80;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state.p25_p2_audio_allowed[0] = 1;
    seed_playout(&state, 0, 4);
    pack_payload_from_mac(payload, 156, mac, 0x3, 0, 0);

    process_FACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("facch idle emitted", g_idle_count[0], 1);
    rc |= expect_int("facch idle tail flush", g_flush_count, 1);
    rc |= expect_int("facch idle tail flush slot", g_flush_slot, 0);
    rc |= expect_int("facch idle tail flush before burst reset", g_flush_burst_l, 21);
    rc |= expect_int("facch idle tail flush before crypto reset", g_flush_crypto_state, DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("facch idle tail flush sees gate", g_flush_gate_l, 1);
    rc |= expect_int("facch idle crypto reset", state.p25_crypto_state[0], DSD_P25_CRYPTO_UNKNOWN);
    rc |= expect_int("facch idle closes the playout stream", state.p25p2_playout.slot[0].open, 0);
    rc |= expect_int("facch idle keeps the tail for its pair", state.p25p2_playout.slot[0].count, 4);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state.currentslot = 1;
    state.payload_algidR = 0x84;
    state.payload_keyidR = 0x7777;
    seed_call(&state, 1U, DSD_CALL_KIND_PRIVATE_VOICE, 0x7654U, 0U);
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_DECRYPTABLE;
    g_voice_identity_result = 1;
    g_voice_identity.dst = 0xABCDEF;
    g_voice_identity.src = 0x654321;
    g_voice_identity.is_group = 0;
    g_voice_identity.svc_bits = 0x42;
    pack_payload_from_mac(payload, 156, mac, 0x4, 0, 0);

    process_FACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("facch active emitted", g_active_count[1], 1);
    rc |= expect_int("facch active vpdu", g_vpdu_count, 1);
    rc |= expect_int("facch active vpdu type", g_vpdu_type, 0);
    rc |= expect_int("facch active pdu type", g_vpdu_pdu_type, P25_MAC_PDU_ACTIVE);
    rc |= expect_int("facch active gate", state.p25_p2_audio_allowed[1], 1);
    rc |= expect_int("facch active burst", (int)state.dmrburstR, 21);
    rc |= expect_int("facch active does not re-emit enc", g_enc_count[1], 0);
    rc |= expect_int("facch active identity tg", g_active_tg[1], 0);
    rc |= expect_int("facch active identity dst", g_active_dst[1], 0xABCDEF);
    rc |= expect_int("facch active identity src", g_active_src[1], 0x654321);
    rc |= expect_int("facch active identity group", g_active_is_group[1], 0);
    rc |= expect_int("facch active identity svc", g_active_svc[1], 0x42);

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state.currentslot = 1;
    state.dmrburstL = 21;
    state.dmrburstR = 21;
    state.p25_p2_audio_allowed[0] = 1;
    state.p25_p2_audio_allowed[1] = 1;
    seed_playout(&state, 0, 4);
    seed_playout(&state, 1, 1);
    opts.pulse_digi_rate_out = 8000;
    opts.mbe_out_fR = (FILE*)0x1;
    pack_payload_from_mac(payload, 156, mac, 0x6, 0, 0);

    process_FACCH_MAC_PDU(&opts, &state, payload);
    rc |= expect_int("facch hangtime vpdu", g_vpdu_count, 1);
    rc |= expect_int("facch hangtime vpdu type", g_vpdu_type, 0);
    rc |= expect_int("facch hangtime pdu type", g_vpdu_pdu_type, P25_MAC_PDU_HANGTIME);
    rc |= expect_int("facch hangtime flush", g_flush_count, 1);
    rc |= expect_int("facch hangtime flush slot", g_flush_slot, 1);
    rc |= expect_int("facch hangtime flush before burst", g_flush_burst_r, 21);
    rc |= expect_int("facch hangtime flush before close", g_flush_close_r_count, 0);
    rc |= expect_int("facch hangtime flush sees gate", g_flush_gate_r, 1);
    rc |= expect_int("facch hangtime burst right", (int)state.dmrburstR, 22);
    rc |= expect_int("facch hangtime close right", g_close_r_count, 1);
    rc |= expect_int("facch hangtime gate preserved", state.p25_p2_audio_allowed[1], 1);
    rc |= expect_int("facch hangtime other gate preserved", state.p25_p2_audio_allowed[0], 1);
    rc |= expect_int("facch hangtime other stream preserved", state.p25p2_playout.slot[0].open, 1);
    rc |= expect_int("facch hangtime other frames preserved", state.p25p2_playout.slot[0].count, 4);
    rc |= expect_int("facch hangtime closes the stream", state.p25p2_playout.slot[1].open, 0);
    rc |= expect_int("facch hangtime keeps the tail for its pair", state.p25p2_playout.slot[1].count, 1);

    return rc;
}

static int
test_encrypted_voice_user_stays_locked_through_mac_active(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int mac[24];
    int facch_payload[156];
    int sacch_payload[180];
    int rc = 0;

    fill_mac(mac, 0, 0, 0, 0);
    pack_payload_from_mac(facch_payload, 156, mac, 0x4, 0, 0);
    pack_payload_from_mac(sacch_payload, 180, mac, 0x4, 0, 0);

    for (int slot = 0; slot < 2; slot++) {
        reset_stubs();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        state.currentslot = slot;
        state.p25_crypto_state[slot] = DSD_P25_CRYPTO_CLEAR;
        state.p25_crypto_state[slot ^ 1] = DSD_P25_CRYPTO_CLEAR;
        state.p25_p2_audio_allowed[slot] = 1;
        state.p25_p2_audio_allowed[slot ^ 1] = 1;
        if (slot == 0) {
            state.payload_algid = 0x81;
            state.payload_keyid = 0x2468;
            state.payload_miP = 0x1122334455667788ULL;
        } else {
            state.payload_algidR = 0x81;
            state.payload_keyidR = 0x2468;
            state.payload_miN = 0x1122334455667788ULL;
        }
        g_vpdu_enc_pending_slot = slot;

        process_FACCH_MAC_PDU(&opts, &state, facch_payload);
        rc |= expect_int("facch encrypted user state pending", state.p25_crypto_state[slot],
                         DSD_P25_CRYPTO_ENCRYPTED_PENDING);
        rc |= expect_int("facch encrypted user gate stays closed", state.p25_p2_audio_allowed[slot], 0);
        rc |= expect_int("facch encrypted user still emits activity", g_active_count[slot], 1);
        rc |= expect_int("facch companion gate preserved", state.p25_p2_audio_allowed[slot ^ 1], 1);
        rc |= expect_u64("facch encrypted user MI preserved", slot == 0 ? state.payload_miP : state.payload_miN,
                         0x1122334455667788ULL);

        reset_stubs();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        state.currentslot = slot ^ 1;
        state.p25_crypto_state[slot] = DSD_P25_CRYPTO_CLEAR;
        state.p25_crypto_state[slot ^ 1] = DSD_P25_CRYPTO_CLEAR;
        state.p25_p2_audio_allowed[slot] = 1;
        state.p25_p2_audio_allowed[slot ^ 1] = 1;
        if (slot == 0) {
            state.payload_algid = 0x81;
            state.payload_keyid = 0x2468;
            state.payload_miP = 0x8877665544332211ULL;
        } else {
            state.payload_algidR = 0x81;
            state.payload_keyidR = 0x2468;
            state.payload_miN = 0x8877665544332211ULL;
        }
        g_vpdu_enc_pending_slot = slot;

        process_SACCH_MAC_PDU(&opts, &state, sacch_payload);
        rc |= expect_int("sacch encrypted user state pending", state.p25_crypto_state[slot],
                         DSD_P25_CRYPTO_ENCRYPTED_PENDING);
        rc |= expect_int("sacch encrypted user gate stays closed", state.p25_p2_audio_allowed[slot], 0);
        rc |= expect_int("sacch companion gate preserved", state.p25_p2_audio_allowed[slot ^ 1], 1);
        rc |= expect_u64("sacch encrypted user MI preserved", slot == 0 ? state.payload_miP : state.payload_miN,
                         0x8877665544332211ULL);
    }

    return rc;
}

static int
test_voice_counter_reset_helpers(void) {
    static dsd_state state;
    int rc = 0;

    reset_stubs();
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.payload_algid = 0x81;
    state.payload_algidR = 0x80;
    state.DMRvcL = 11;
    state.DMRvcR = 12;
    p25p2_xcch_reset_ptt_voice_counter_sacch(&state);
    rc |= expect_int("sacch encrypted opposite resets right", state.DMRvcR, 0);
    rc |= expect_int("sacch preserves left", state.DMRvcL, 11);

    state.currentslot = 1;
    state.payload_algid = 0x80;
    state.payload_algidR = 0x84;
    state.DMRvcL = 13;
    state.DMRvcR = 14;
    p25p2_xcch_reset_ptt_voice_counter_sacch(&state);
    rc |= expect_int("sacch encrypted opposite resets left", state.DMRvcL, 0);
    rc |= expect_int("sacch preserves right", state.DMRvcR, 14);

    state.currentslot = 0;
    state.payload_algid = 0x89;
    state.payload_algidR = 0x80;
    state.DMRvcL = 21;
    state.DMRvcR = 22;
    p25p2_xcch_reset_ptt_voice_counter_facch(&state);
    rc |= expect_int("facch encrypted current resets left", state.DMRvcL, 0);
    rc |= expect_int("facch preserves right", state.DMRvcR, 22);

    state.currentslot = 1;
    state.payload_algid = 0x80;
    state.payload_algidR = 0x81;
    state.DMRvcL = 23;
    state.DMRvcR = 24;
    p25p2_xcch_reset_ptt_voice_counter_facch(&state);
    rc |= expect_int("facch encrypted current resets right", state.DMRvcR, 0);
    rc |= expect_int("facch preserves left", state.DMRvcL, 23);

    state.currentslot = 0;
    state.payload_algid = 0x80;
    state.DMRvcL = 31;
    state.DMRvcR = 32;
    p25p2_xcch_reset_ptt_voice_counter_facch(&state);
    rc |= expect_int("facch clear alg preserves left", state.DMRvcL, 31);
    rc |= expect_int("facch clear alg preserves right", state.DMRvcR, 32);

    return rc;
}

// A MAC PDU that accepted a retune (a grant, a return to the control channel) left the channel the burst was collected
// on: the MAC_ACTIVE and MAC_IDLE handlers then stop, publishing no activity, MAC timestamps, idle or gate change for
// the assignment the receiver moved to (issue #651).
static int
test_mac_handlers_stop_after_vpdu_retune(void) {
    static dsd_opts opts;
    static dsd_state state;
    unsigned long long int mac[24];
    int rc = 0;

    reset_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    seed_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 0x2468U, 0xABCDEFU);
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state.p25_p2_audio_allowed[0] = 1;
    fill_mac(mac, 0x80, 0, 0xABCDEF, 0x2468);
    g_vpdu_retunes = 1;
    p25p2_xcch_handle_facch_mac_active(&opts, &state, 0, mac);
    rc |= expect_int("facch active retune vpdu ran", g_vpdu_count, 1);
    rc |= expect_int("facch active retune no activity", g_active_count[0], 0);
    rc |= expect_int("facch active retune gate kept", state.p25_p2_audio_allowed[0], 1);

    reset_stubs();
    g_vpdu_retunes = 1;
    state.p25_p2_last_mac_active_m[1] = 0.0;
    state.p25_p2_last_mac_active[1] = 0;
    p25p2_xcch_handle_sacch_mac_active(&opts, &state, 1, mac);
    rc |= expect_int("sacch active retune vpdu ran", g_vpdu_count, 1);
    rc |= expect_int("sacch active retune no activity", g_active_count[1], 0);
    rc |= expect_int("sacch active retune no mac stamp", state.p25_p2_last_mac_active_m[1] > 0.0 ? 1 : 0, 0);

    reset_stubs();
    g_vpdu_retunes = 1;
    state.p25_p2_audio_allowed[0] = 1;
    // The FACCH idle closes its slot before the PDU runs (old-channel effects); only what follows the PDU stops.
    p25p2_xcch_handle_facch_mac_idle(&opts, &state, 0, mac);
    rc |= expect_int("facch idle retune no idle", g_idle_count[0], 0);

    reset_stubs();
    g_vpdu_retunes = 1;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state.p25_p2_audio_allowed[0] = 1;
    p25p2_xcch_handle_sacch_mac_idle(&opts, &state, 0, mac);
    rc |= expect_int("sacch idle retune no idle", g_idle_count[0], 0);
    rc |= expect_int("sacch idle retune crypto kept", state.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("sacch idle retune gate kept", state.p25_p2_audio_allowed[0], 1);

    // Without a retune the same handlers run to the end.
    reset_stubs();
    p25p2_xcch_handle_facch_mac_active(&opts, &state, 0, mac);
    rc |= expect_int("facch active no retune activity", g_active_count[0], 1);
    return rc;
}

/* The decoded MAC_ACTIVE voice user of an extended group form (0x21): TG 0x1234, Source Address 0, home SUID WACN
   0xABCDE, System ID 0x2A7, unit @p unit (p25p2_mac_decode_voice_identity() is stubbed here; P25_MAC_SEGMENT tests
   the parse). */
static void
set_roaming_voice_identity(uint32_t unit) {
    DSD_MEMSET(&g_voice_identity, 0, sizeof(g_voice_identity));
    g_voice_identity.tg = 0x1234;
    g_voice_identity.is_group = 1;
    g_voice_identity.svc_bits = 0;
    g_voice_identity.home_valid = 1;
    g_voice_identity.home_wacn = 0xABCDEU;
    g_voice_identity.home_sysid = 0x2A7U;
    g_voice_identity.home_unit = unit;
    g_voice_identity_result = 1;
}

/* A MAC_ACTIVE on an LCCH carries fewer message octets than one on a SACCH: its voice identity is parsed within the
   LCCH's span, which the VPDU pass, clearing p2_is_lcch as it ends, would otherwise leave to the SACCH's. */
static int
test_lcch_mac_active_identity_parses_within_the_lcch(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    unsigned long long int mac[24] = {0};
    reset_stubs();
    g_voice_identity_span = 0;
    state->p2_is_lcch = 1;
    p25p2_xcch_handle_sacch_mac_active(opts, state, 0, mac);
    int rc = expect_int("lcch MAC_ACTIVE reached the VPDU pass on the lcch", g_vpdu_saw_lcch, 1);
    rc |=
        expect_int("lcch MAC_ACTIVE identity parsed within the lcch span", g_voice_identity_span, P25P2_MAC_SPAN_LCCH);
    reset_stubs();
    g_voice_identity_span = 0;
    p25p2_xcch_handle_sacch_mac_active(opts, state, 0, mac);
    rc |= expect_int("sacch MAC_ACTIVE identity parsed within the sacch span", g_voice_identity_span,
                     P25P2_MAC_SPAN_SACCH);
    reset_stubs();
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* The MAC_ACTIVE voice start can open the call after the voice-user pass named the talker's home: the call it opened
   carries the home too. Another radio's home on the same call drops the alias the earlier radio's call showed. */
static int
test_mac_active_voice_start_carries_roaming_home(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(dsd_state));
    int rc = 0;
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    reset_stubs();
    g_voice_event_accept = 1;
    unsigned long long int mac[24] = {0};
    set_roaming_voice_identity(1234567U);
    rc |=
        expect_int("roam MAC_ACTIVE accepted", p25p2_xcch_emit_active(opts, state, 0, P25P2_MAC_SPAN_FACCH, 0, mac), 1);
    dsd_call_snapshot call;
    rc |= expect_int("roam call open", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("roam no working address", (int)call.ota_source_id, 0);
    rc |= expect_int("roam home on the call",
                     call.source_home.valid == 1U && call.source_home.unit == 1234567U
                         && call.source_home.wacn == 0xABCDEU && call.source_home.sysid == 0x2A7U,
                     1);

    DSD_SNPRINTF(state->generic_talker_alias[0], sizeof state->generic_talker_alias[0], "%s", "FIRSTRADIO");
    set_roaming_voice_identity(7654321U);
    rc |= expect_int("second roamer accepted", p25p2_xcch_emit_active(opts, state, 0, P25P2_MAC_SPAN_FACCH, 0, mac), 1);
    rc |= expect_int("second roamer's home",
                     dsd_call_state_get(state, 0U, &call) == 1 && call.source_home.unit == 7654321U, 1);
    rc |= expect_int("first roamer's alias dropped", state->generic_talker_alias[0][0], '\0');

    /* A voice user naming no target publishes no call: its home is not the open call's. */
    set_roaming_voice_identity(5555555U);
    g_voice_identity.tg = 0;
    (void)p25p2_xcch_emit_active(opts, state, 0, P25P2_MAC_SPAN_FACCH, 0, mac);
    rc |= expect_int("target-less voice user leaves the open call's home",
                     dsd_call_state_get(state, 0U, &call) == 1 && call.source_home.unit == 7654321U, 1);

    /* Another radio's abbreviated voice user on the call (no end decoded): its working address names the talker now,
       so the roamer's home and alias go with it. */
    DSD_SNPRINTF(state->generic_talker_alias[0], sizeof state->generic_talker_alias[0], "%s", "SECONDRADIO");
    DSD_MEMSET(&g_voice_identity, 0, sizeof(g_voice_identity));
    g_voice_identity.tg = 0x1234;
    g_voice_identity.src = 3002;
    g_voice_identity.is_group = 1;
    rc |= expect_int("abbreviated voice user accepted",
                     p25p2_xcch_emit_active(opts, state, 0, P25P2_MAC_SPAN_FACCH, 0, mac), 1);
    rc |= expect_int("abbreviated voice user names its working address",
                     dsd_call_state_get(state, 0U, &call) == 1 && call.ota_source_id == 3002U, 1);
    rc |= expect_int("abbreviated voice user drops the roamer's home", call.source_home.valid, 0);
    rc |= expect_int("abbreviated voice user drops the roamer's alias", state->generic_talker_alias[0][0], '\0');

    g_voice_identity_result = 0;
    reset_stubs();
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

int
main(void) {
    int rc = 0;

    rc |= test_slot_ptt_and_end_helpers();
    rc |= test_slot_gps_clear_bounds();
    rc |= test_facch_public_dispatch_and_crc_gates();
    rc |= test_ptt_signature_transport_equivalence_and_repeat_processing();
    rc |= test_sacch_dispatch_and_lcch_crc_abort();
    rc |= test_rejected_voice_events_keep_media_closed();
    rc |= test_only_validated_lcch_listens();
    rc |= test_sacch_end_idle_active_hangtime_dispatch();
    rc |= test_facch_active_end_hangtime_and_invalid_slot_guards();
    rc |= test_encrypted_voice_user_stays_locked_through_mac_active();
    rc |= test_voice_counter_reset_helpers();
    rc |= test_mac_handlers_stop_after_vpdu_retune();
    rc |= test_mac_active_voice_start_carries_roaming_home();
    rc |= test_lcch_mac_active_identity_parses_within_the_lcch();

    if (rc != 0) {
        return 1;
    }

    printf("P25_P2_XCCH_HELPERS: OK\n");
    return 0;
}

// NOLINTEND(bugprone-suspicious-include)
