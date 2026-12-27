// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 *
 * Unified P25 trunking state machine.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_live_position.h>
#include <dsd-neo/core/p25_patch_policy.h>
#include <dsd-neo/core/p25p2_playout.h>
#include <dsd-neo/core/position_attribution.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/protocol/p25/p25_block_phase.h>
#include <dsd-neo/protocol/p25/p25_cc_activity.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/protocol/p25/p25_sm_ui.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25p1_nid_verdict.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/p25_optional_hooks.h>
#include <dsd-neo/runtime/rigctl_query_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/trunk_cc_candidates.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/platform.h"
#include "p25_trunk_sm_internal.h"
#include "phase2/p25p2_voice_home.h"

static int do_release(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason, int recover_stale_ctx);
static int do_release_for_slot(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason,
                               int recover_stale_ctx, int diag_slot);
static void p25_sm_diagf(dsd_opts* opts, const dsd_state* state, const p25_sm_ctx_t* ctx, const char* event,
                         const char* format, ...) DSD_ATTR_FORMAT(printf, 5, 6);
static void p25_voice_clear_slot_grant(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot);
static int p25_voice_other_slot_active(const p25_sm_ctx_t* ctx, const dsd_state* state, int other);
static int p25_slot_classification_holds_carrier(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot);
static void p25_voice_clear_slot_burst(dsd_state* state, int slot);
static int p25_voice_slot_epoch_active(const p25_sm_slot_ctx_t* slot_ctx);
static void p25_voice_release_or_preserve_companion(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot,
                                                    const char* release_reason, const char* slot_diag,
                                                    const char* slot_log);
static void handle_enc(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev);
static void p25_emit_enc_lockout_with_ctx(const p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, uint8_t slot,
                                          int target, int svc_bits, int is_group, int algid, int keyid);
static void handle_crypto_pending(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev);
static int p25_sm_crypto_classification_in_flight(const p25_sm_ctx_t* ctx, const dsd_state* state, double now_m,
                                                  double grant_timeout);

typedef enum {
    // Positive per-transmission evidence: MAC_PTT / MAC_ACTIVE or an
    // identity-bearing voice start seen on the traffic channel.
    P25_CALL_OBS_VOICE_EVIDENCE = 0,
    // A control-channel grant repeat. It re-states an assignment and keeps
    // repeating through hangtime, so it must not resurrect an ended call.
    P25_CALL_OBS_ASSIGNMENT_REPEAT,
} p25_call_obs_provenance;

static void p25_call_publish_observation(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int slot,
                                         int new_epoch, int allow_coalesce, int continuous_activity,
                                         p25_call_obs_provenance provenance, double observed_m);
static void p25_call_end_slot(dsd_opts* opts, dsd_state* state, int slot, double observed_m);
static void p25_call_end_slot_p25(dsd_opts* opts, dsd_state* state, int slot, double observed_m);
static void p25_sm_cold_start_clear(p25_sm_ctx_t* ctx);
#ifdef USE_RADIO
static int p25_sm_hold_release_for_vc_cqpsk_reacquire(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state,
                                                      const char* reason, double now_m);
#endif

// Serialize release-to-CC operations to avoid duplicate retunes when multiple
// threads (watchdog tick + decoder) request release concurrently.
static atomic_int g_p25_sm_release_lock = 0;

#define P25_STALE_REGRANT_QUIET_S              2.0
#define P25_STALE_REGRANT_PROBE_DELAY_S        2.0
#define P25_STALE_REGRANT_MAX_AGE_S            10.0
#define P25_CC_HUNT_ACQUIRE_GRACE_S            2.0
#define P25_CC_RETURN_REACQUIRE_NO_SYNC_PASSES 1U
#define P25_VC_CQPSK_MODE_RETRY_DELAY_S        0.8
#define P25_VC_CQPSK_REACQUIRE_MIN_DELAY_S     1.25
#define P25_VC_CQPSK_REACQUIRE_MIN_REMAINING_S 1.0
#define P25_VC_CQPSK_REACQUIRE_HOLD_S          0.75
#define P25_VC_CQPSK_REACQUIRE_NO_SYNC_PASSES  3U
#define P25_PTT_RETRANSMIT_WINDOW_S            1.0
#define P25_POST_END_VOICE_USER_REPEAT_S       1.0
#define P25_PTT_SIGNATURE_ALGID_INDEX          9
#define P25_PTT_SIGNATURE_IDENTITY_INDEX       12
#define P25_CANONICAL_EPOCH_COALESCE_S         1.0

static void
p25_ptt_marker_invalidate(p25_sm_ctx_t* ctx, int slot) {
    if (!ctx || slot < 0 || slot > 1) {
        return;
    }
    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    DSD_MEMSET(slot_ctx->ptt_signature, 0, sizeof(slot_ctx->ptt_signature));
    slot_ctx->ptt_last_seen_m = 0.0;
    slot_ctx->ptt_signature_valid = 0;
}

static const char*
p25_tune_result_name(dsd_trunk_tune_result result) {
    switch (result) {
        case DSD_TRUNK_TUNE_RESULT_OK: return "ok";
        case DSD_TRUNK_TUNE_RESULT_DEFERRED: return "deferred";
        case DSD_TRUNK_TUNE_RESULT_PENDING: return "pending";
        case DSD_TRUNK_TUNE_RESULT_FAILED: return "failed";
        case DSD_TRUNK_TUNE_RESULT_TIMEOUT: return "timeout";
        default: return "unknown";
    }
}

static const char*
p25_grant_provenance_name(p25_sm_grant_provenance_e provenance) {
    switch (provenance) {
        case P25_SM_GRANT_PROVENANCE_ASSIGNMENT: return "assignment";
        case P25_SM_GRANT_PROVENANCE_UPDATE: return "update";
        default: return "unknown";
    }
}

static const char*
p25_sm_cc_acquisition_origin_name(p25_sm_cc_acquisition_origin_e origin) {
    switch (origin) {
        case P25_SM_CC_ACQUISITION_NONE: return "none";
        case P25_SM_CC_ACQUISITION_RETURN: return "return";
        case P25_SM_CC_ACQUISITION_HUNT_PROBE: return "hunt-probe";
        default: return "unknown";
    }
}

static double
p25_sm_cc_acquire_grace_s(const p25_sm_ctx_t* ctx, double cc_grace) {
    if (cc_grace <= 0.0) {
        return 0.0;
    }
    if (ctx && ctx->cc_acquisition_origin == P25_SM_CC_ACQUISITION_HUNT_PROBE
        && cc_grace > P25_CC_HUNT_ACQUIRE_GRACE_S) {
        return P25_CC_HUNT_ACQUIRE_GRACE_S;
    }
    return cc_grace;
}

static long
p25_diag_state_vc_freq(const dsd_state* state) {
    if (!state) {
        return 0;
    }
    if (state->p25_vc_freq[0] != 0) {
        return state->p25_vc_freq[0];
    }
    if (state->p25_vc_freq[1] != 0) {
        return state->p25_vc_freq[1];
    }
    if (state->trunk_vc_freq[0] != 0) {
        return state->trunk_vc_freq[0];
    }
    return state->trunk_vc_freq[1];
}

static void
p25_sm_diagf(dsd_opts* opts, const dsd_state* state, const p25_sm_ctx_t* ctx, const char* event, const char* format,
             ...) {
    if (!dsd_p25_sm_log_enabled(opts) || !event) {
        return;
    }

    char extra[2048] = {0};
    if (format && format[0] != '\0') {
        va_list args;
        va_start(args, format);
        DSD_VSNPRINTF(extra, sizeof extra, format, args);
        va_end(args);
        extra[sizeof extra - 1] = '\0';
    }

    const char* sm_state = ctx ? p25_sm_state_name(ctx->state) : "unknown";
    const long cc = state ? state->p25_cc_freq : 0;
    const long trunk_cc = state ? state->trunk_cc_freq : 0;
    const long vc = p25_diag_state_vc_freq(state);
    const long ctx_vc = ctx ? ctx->vc_freq_hz : 0;
    const unsigned int tune_count = state ? state->p25_sm_tune_count : (ctx ? ctx->tune_count : 0);
    const unsigned int release_count = state ? state->p25_sm_release_count : (ctx ? ctx->release_count : 0);
    const unsigned int cc_return_count = ctx ? ctx->cc_return_count : (state ? state->p25_sm_cc_return_count : 0);

    dsd_p25_sm_logf(opts,
                    "event=%s state=%s cc=%ld trunk_cc=%ld vc=%ld ctx_vc=%ld tunes=%u releases=%u "
                    "cc_returns=%u %s",
                    event, sm_state, cc, trunk_cc, vc, ctx_vc, tune_count, release_count, cc_return_count, extra);
}

static int
p25_diag_freq_in_lcn_list(const dsd_state* state, long freq) {
    if (!state || freq <= 0) {
        return 0;
    }
    int count = state->lcn_freq_count;
    if (count < 0) {
        count = 0;
    }
    for (int i = 0; i < count; i++) {
        if (*dsd_state_trunk_lcn_slot_const(state, i) == freq) {
            return 1;
        }
    }
    return 0;
}

static int
p25_diag_freq_in_neighbors(const dsd_state* state, long freq) {
    if (!state || freq <= 0) {
        return 0;
    }
    for (int i = 0; i < state->p25_nb_count && i < P25_NB_MAX; i++) {
        if (state->p25_nb_entries[i].freq == freq) {
            return 1;
        }
    }
    return 0;
}

static int
p25_diag_freq_in_current_site_candidates(const dsd_state* state, long freq) {
    if (!state || freq <= 0) {
        return 0;
    }
    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(state);
    if (!cc || cc->count <= 0 || cc->count > DSD_TRUNK_CC_CANDIDATES_MAX) {
        return 0;
    }
    for (int i = 0; i < cc->count; i++) {
        if (cc->candidates[i] == freq && (cc->flags[i] & DSD_TRUNK_CC_CANDIDATE_CURRENT_SITE) != 0) {
            return 1;
        }
    }
    return 0;
}

static int
p25_sm_valid_nac_int(int nac) {
    return nac > 0 && nac != 0xFFF && nac <= 0xFFF;
}

static int
p25_sm_valid_nac_ull(unsigned long long nac) {
    return nac > 0 && nac != 0xFFFULL && nac <= 0xFFFULL;
}

/* The RTL receiver's carrier. During an I/Q replay, the centre the batch being decoded was captured on
   (iq_replay_center_freq): the controller may already have applied the capture's next recorded retune while cached
   symbols of the previous centre are still decoded. Live, the centre the controller applied, not the one asked for (a
   manual retune that timed out with the receiver still on the old carrier leaves its request in rtlsdr_center_freq).
   Without a radio backend to ask (headless and test builds), the requested centre stands. 0 off RTL input, or with
   nothing applied yet. */
static long
p25_sm_rtl_carrier_hz(const dsd_opts* opts) {
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return 0;
    }
    if (opts->iq_replay_center_freq != 0U) {
        return (long)opts->iq_replay_center_freq;
    }
    if (opts->rtlsdr_center_freq == 0U) {
        return 0;
    }
    uint32_t applied_hz = 0U;
    if (dsd_rtl_stream_metrics_hook_applied_center_freq(&applied_hz) != 0) {
        return (long)opts->rtlsdr_center_freq;
    }
    return (long)applied_hz;
}

/* The frequency the tuner options name, the rigctl peer asked for it: what a startup settle tune makes the radio agree
   with. A blocking round trip on rigctl, so never read per control block. */
static long
p25_sm_current_tuner_freq_hz(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    if (opts->use_rigctl == 1) {
        long freq = dsd_rigctl_query_hook_get_current_freq_hz(opts);
        return (freq > 0) ? freq : 0;
    }
    if (opts->audio_in_type == AUDIO_IN_RTL && opts->rtlsdr_center_freq > 0) {
        return (long)opts->rtlsdr_center_freq;
    }
    return 0;
}

/* Where a tunable receiver is observed to be, never by a peer query (this runs for checked control blocks, which
   repeat, and a rigctl readback is a blocking round trip on the decoder thread): on a rigctl connection the frequency
   the session last sent, which an ambiguous reply clears to 0 (only ever used to retire a landing that no longer
   matches it, never to attribute a block: p25_sm_receiving_carrier_hz()); on RTL input p25_sm_rtl_carrier_hz().
   Returns 0 with *out_observable 0 on an input with no tuner to observe. */
static long
p25_sm_observed_carrier_hz(const dsd_opts* opts, int* out_observable) {
    *out_observable = 0;
    if (!opts) {
        return 0;
    }
    /* A fixed-tuning input's samples come from its capture or its sender, not from a rigctl peer connected beside it
       (-U): an I/Q replay's carrier is the decoded batch's centre, an I/Q stream's the receiver frequency its spec
       declares (put in rtlsdr_center_freq when it starts), 0 (unknown) when it declares none. */
    if (dsd_opts_input_has_fixed_tuning(opts)) {
        *out_observable = 1;
        return dsd_opts_input_is_iq_replay(opts) ? p25_sm_rtl_carrier_hz(opts) : (long)opts->rtlsdr_center_freq;
    }
    if (opts->use_rigctl == 1) {
        *out_observable = 1;
        /* Not where the receiver is once the client no longer confirms it (a readback contradicted it), nor while the
           client cannot say (busy: attribute nothing). */
        return dsd_rigctl_query_hook_sent_freq_unconfirmed(opts) != 0 ? 0 : (long)opts->rigctl_sent_freq_hz;
    }
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        *out_observable = 1;
        return p25_sm_rtl_carrier_hz(opts);
    }
    return 0;
}

/* The carrier the receiver is on, for attributing a control block heard there: where a tunable receiver is observed
   (p25_sm_observed_carrier_hz()), else the frequency the current control channel acquisition's rate-bearing tune
   landed on. 0 when none says. */
long
p25_sm_receiving_carrier_hz(const dsd_opts* opts) {
    /* A tunable receiver's observation decides at once: a current landing is observed there anyway, so the tune
       history (a lock and a scan) is left to charging and to receivers nothing observes. */
    /* On rigctl the frequency last sent is no measurement (the rig may have been moved with its own controls), and a
       readback is never taken per block: only the state machine's landing bound to a confirmed tune attributes a
       block there, and with none the block is attributed to no carrier. */
    if (opts && opts->use_rigctl == 1 && !dsd_opts_input_has_fixed_tuning(opts)) {
        return p25_sm_cc_rate_landed_hz(p25_sm_get_ctx(), opts);
    }
    int observable = 0;
    const long observed_hz = p25_sm_observed_carrier_hz(opts, &observable);
    if (observable) {
        return observed_hz;
    }
    return p25_sm_cc_rate_landed_hz(p25_sm_get_ctx(), opts);
}

/* Write the control channel's type (0 FDMA, 1 TDMA, 2 unknown), logging a change: rx_hz is the carrier the block is
   attributed to (0 for none), advertised_hz a frequency the broadcast names, and seed_hz, when set, the frequency a seed
   put the control channel on (named apart: a seed is no attribution). */
static void
p25_sm_write_cc_type(const dsd_opts* opts, dsd_state* state, int value, const char* reason, long advertised_hz,
                     long seed_hz) {
    const int old_value = state->p25_cc_is_tdma;
    state->p25_cc_is_tdma = value;
    if (old_value == value || !dsd_p25_sm_log_enabled(opts)) {
        return;
    }
    const long rx_hz = p25_sm_receiving_carrier_hz(opts);
    if (seed_hz > 0) {
        p25_sm_diag_event(opts, state, "cc_modulation",
                          "old=%d new=%d reason=%s rx_hz=%ld advertised_hz=%ld seed_hz=%ld", old_value, value,
                          reason ? reason : "unknown", rx_hz, advertised_hz, seed_hz);
        return;
    }
    p25_sm_diag_event(opts, state, "cc_modulation", "old=%d new=%d reason=%s rx_hz=%ld advertised_hz=%ld", old_value,
                      value, reason ? reason : "unknown", rx_hz, advertised_hz);
}

void
p25_sm_set_cc_modulation(const dsd_opts* opts, dsd_state* state, int is_tdma, const char* reason, long advertised_hz) {
    if (!state) {
        return;
    }
    p25_sm_write_cc_type(opts, state, is_tdma ? 1 : 0, reason, advertised_hz, 0);
}

/* A suppressed LCCH TDMA write, logged once until its carrier, advertised channel or voice state changes: the
   broadcast repeats every few bursts. */
static void
p25_sm_log_cc_modulation_suppressed(const dsd_opts* opts, dsd_state* state, const char* reason, long rx_hz,
                                    long advertised_hz, int voice_tuned) {
    /* Nothing logged, nothing to repeat: a log the operator opens later records the suppression on its next repeat. */
    if (!dsd_p25_sm_log_enabled(opts)) {
        return;
    }
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    if (ctx->cc_mod_suppressed_logged && ctx->cc_mod_suppressed_log_generation == dsd_p25_sm_log_generation(opts)
        && ctx->cc_mod_suppressed_rx_hz == rx_hz && ctx->cc_mod_suppressed_adv_hz == advertised_hz
        && ctx->cc_mod_suppressed_voice == voice_tuned) {
        return;
    }
    p25_sm_diag_event(opts, state, "cc_modulation_suppressed",
                      "old=%d new=1 reason=%s rx_hz=%ld advertised_hz=%ld voice_tuned=%d", state->p25_cc_is_tdma,
                      reason ? reason : "unknown", rx_hz, advertised_hz, voice_tuned);
    /* Remembered only once it reached the log now open: a log that could not be opened or written (closed on the
       failure) gets the next repeat. */
    const unsigned int generation = dsd_p25_sm_log_generation(opts);
    if (generation == 0U) {
        return;
    }
    ctx->cc_mod_suppressed_log_generation = generation;
    ctx->cc_mod_suppressed_rx_hz = rx_hz;
    ctx->cc_mod_suppressed_adv_hz = advertised_hz;
    ctx->cc_mod_suppressed_voice = voice_tuned;
    ctx->cc_mod_suppressed_logged = 1;
}

/* Whether a burst heard now is attributable to @p freq_hz: on a tunable input (RTL, rigctl) the receiving carrier must
   be that frequency; a file or a raw stream, where the type drives no tune, attributes every burst as it always has. */
static int
p25_sm_burst_is_on_carrier(const dsd_opts* opts, long freq_hz, long* out_rx_hz) {
    const long rx_hz = p25_sm_receiving_carrier_hz(opts);
    if (out_rx_hz) {
        *out_rx_hz = rx_hz;
    }
    const int matches = rx_hz > 0 && freq_hz > 0 && rx_hz == freq_hz;
    /* A fixed-tuning input tunes nothing, but a replay batch's capture centre, or the receiver frequency an I/Q stream
       declares, names the carrier: that decides when known. */
    if (opts && dsd_opts_input_has_fixed_tuning(opts) && rx_hz > 0) {
        return matches;
    }
    const int tunable = opts && dsd_opts_session_can_tune(opts, opts->use_rigctl == 1);
    return !tunable || matches;
}

/* The type stays with the frequency it was learned for: a control channel a broadcast moved to another frequency,
   whose type nothing proved on the receiving carrier, has an unknown type rather than the one left behind. */
static void
p25_sm_forget_cc_modulation(const dsd_opts* opts, dsd_state* state, const char* reason, long advertised_hz) {
    char moved[64];
    DSD_SNPRINTF(moved, sizeof moved, "%s-moved", reason ? reason : "unknown");
    p25_sm_write_cc_type(opts, state, 2, moved, advertised_hz, 0);
}

int
p25_sm_note_lcch_cc_tdma(const dsd_opts* opts, dsd_state* state, long advertised_hz, long previous_cc_hz,
                         const char* reason) {
    if (!state) {
        return 0;
    }
    /* An LCCH names the control channel it is heard on as TDMA only when it names its own carrier: one on a followed
       voice channel, or one naming another carrier (a secondary naming its primary, a traffic visit naming the control
       channel), says nothing of that channel's access method. A tunable input with no carrier to attribute the burst
       to writes nothing; a file or a raw stream, where the type drives no tune, writes as it always has. The receiving
       carrier is read in every case (no peer query): a suppression on a followed voice channel names it too. */
    const int voice_tuned = opts && opts->trunk_is_tuned == 1;
    long rx_hz = 0;
    const int on_carrier = p25_sm_burst_is_on_carrier(opts, advertised_hz, &rx_hz);
    const int allowed = !voice_tuned && on_carrier;
    if (allowed) {
        /* An accepted observation ends the run of repeats: a later rejection, even the same one, is a new one. */
        p25_sm_get_ctx()->cc_mod_suppressed_logged = 0;
        if (state->p25_cc_is_tdma == 1) {
            return 0;
        }
        p25_sm_set_cc_modulation(opts, state, 1, reason, advertised_hz);
        return 1;
    }
    /* A type learned for the frequency the broadcast moved the control channel off (a secondary's own LCCH seeded TDMA
       there, a TSBK proved FDMA there) is not the advertised channel's, whichever it is. */
    if ((state->p25_cc_is_tdma == 0 || state->p25_cc_is_tdma == 1) && previous_cc_hz != advertised_hz) {
        /* The rejected TDMA write is logged as any suppression is, then the type left behind is forgotten. */
        p25_sm_log_cc_modulation_suppressed(opts, state, reason, rx_hz, advertised_hz, voice_tuned);
        p25_sm_forget_cc_modulation(opts, state, reason, advertised_hz);
        return 0;
    }
    /* A rejected write is logged whatever the stored type (a stale TDMA type included), once per repeat. */
    p25_sm_log_cc_modulation_suppressed(opts, state, reason, rx_hz, advertised_hz, voice_tuned);
    return 0;
}

static void
p25_sm_seed_cc_modulation_from_current_sync(const dsd_opts* opts, dsd_state* state, long freq) {
    if (!state) {
        return;
    }
    // Ordinary P25P2 sync is often a traffic-channel MAC on mixed FDMA-CC/P2-VC
    // systems. Only LCCH context proves that the seeded CC uses TDMA timing.
    if (state->p2_is_lcch == 1) {
        p25_sm_write_cc_type(opts, state, 1, "seed-lcch", 0, freq);
    } else if (DSD_SYNC_IS_P25P1(state->synctype)) {
        p25_sm_write_cc_type(opts, state, 0, "seed-p1", 0, freq);
    }
}

/* The control channel validated control was decoded on, with its type from the sync it came on. */
static void
p25_sm_seed_cc_at(const dsd_opts* opts, dsd_state* state, long freq) {
    state->p25_cc_freq = freq;
    state->trunk_cc_freq = freq;
    p25_sm_seed_cc_modulation_from_current_sync(opts, state, freq);
    if (state->trunk_lcn_freq[0] == 0) {
        (void)dsd_state_trunk_lcn_freq_write(state, 0, freq);
    }
}

static void
p25_sm_seed_cc_from_known_trunk_alias_if_unknown(const dsd_opts* opts, dsd_state* state) {
    if (!state || state->p25_cc_freq != 0 || state->trunk_cc_freq <= 0) {
        return;
    }
    state->p25_cc_freq = state->trunk_cc_freq;
    /* The alias names the return control channel; the burst at hand says something of its type only when it is heard
       on that carrier: not on a followed voice channel, and not on another carrier the receiver visits (a secondary,
       a traffic channel) while the alias names the primary. */
    if ((!opts || opts->trunk_is_tuned != 1) && p25_sm_burst_is_on_carrier(opts, state->trunk_cc_freq, NULL)) {
        p25_sm_seed_cc_modulation_from_current_sync(opts, state, state->trunk_cc_freq);
    }
    if (state->trunk_lcn_freq[0] == 0) {
        (void)dsd_state_trunk_lcn_freq_write(state, 0, state->trunk_cc_freq);
    }
}

/* The rigctl peer's frequency for a seed, asked when the hold after the last query has run out (real time: the wait is
   for the peer). A failure doubles the hold, up to P25_SM_SEED_QUERY_HOLD_MAX_S; an answer resets it. 0 when held off
   or unanswered. */
#define P25_SM_SEED_QUERY_HOLD_MIN_S 1.0
#define P25_SM_SEED_QUERY_HOLD_MAX_S 32.0

static long
p25_sm_seed_query_peer(p25_sm_ctx_t* ctx, const dsd_opts* opts) {
    if (dsd_realtime_mono_s() < ctx->cc_seed_query_after_s) {
        return 0;
    }
    const long freq = p25_sm_current_tuner_freq_hz(opts);
    /* The first hold, and the one after an answer, is the shortest; each failure after the first doubles it. */
    const int doubles = freq <= 0 && ctx->cc_seed_query_hold_s >= P25_SM_SEED_QUERY_HOLD_MIN_S;
    if (!doubles) {
        ctx->cc_seed_query_hold_s = P25_SM_SEED_QUERY_HOLD_MIN_S;
    } else if (ctx->cc_seed_query_hold_s < P25_SM_SEED_QUERY_HOLD_MAX_S) {
        ctx->cc_seed_query_hold_s *= 2.0;
    }
    /* From when the blocking query returned (a timeout can outlast the hold), so the hold is time the decoder runs. */
    ctx->cc_seed_query_after_s = dsd_realtime_mono_s() + ctx->cc_seed_query_hold_s;
    return freq;
}

void
p25_sm_seed_cc_from_current_tuner_if_unknown(const dsd_opts* opts, dsd_state* state) {
    if (!state || state->p25_cc_freq != 0) {
        return;
    }
    p25_sm_seed_cc_from_known_trunk_alias_if_unknown(opts, state);
    if (state->p25_cc_freq != 0) {
        p25_sm_diagf((dsd_opts*)opts, state, NULL, "cc_seed", "source=trunk-alias freq=%ld", state->p25_cc_freq);
        return;
    }
    if (!opts || opts->trunk_is_tuned == 1) {
        return;
    }
    /* A rigctl peer is read back where it is, as before, and the control channel seeded there with the type the sync
       names; but not at every checked block (a blocking round trip): a query is held off for a while after each one,
       longer after each failure, so a peer that did not answer is asked again once it may have recovered. Off rigctl
       the receiving carrier (the RTL centre applied, a fixed-tuning input's carrier, else the landed tune) seeds it. A
       fixed-tuning input (an I/Q replay or stream) never asks a peer beside it: the peer does not feed the samples. */
    const long freq = (opts->use_rigctl == 1 && !dsd_opts_input_has_fixed_tuning(opts))
                          ? p25_sm_seed_query_peer(p25_sm_get_ctx(), opts)
                          : p25_sm_receiving_carrier_hz(opts);
    if (freq <= 0) {
        return;
    }
    p25_sm_seed_cc_at(opts, state, freq);
    p25_sm_diagf((dsd_opts*)opts, state, NULL, "cc_seed", "source=current-tuner freq=%ld", freq);
}

/* When the tuner cannot say where it is (a rigctl peer that did not answer), the probe a startup hunt's tuner completed
   is the control channel: nothing but that hunt has moved the tuner while cold_start_probe_hz is set (issue #703). */
static void
p25_sm_cold_start_establish_probe_cc(const p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state) {
    if (ctx->cold_start_hunt && ctx->cold_start_probe_hz > 0 && !ctx->cc_tune_pending && state->p25_cc_freq == 0) {
        p25_sm_seed_cc_at(opts, state, ctx->cold_start_probe_hz);
    }
}

/* A checked block on the carrier the acquisition's rate-bearing tune landed on proves the phase it was decoded in works
   there: only that phase's failure bit goes, whatever rate the tune asked for (unlocked frame sync may have found the
   block at the other rate). Once per phase per binding: control blocks repeat, and the rows are looked up only then. */
static void
p25_sm_note_cc_rate_decoded(const dsd_opts* opts, dsd_state* state) {
    const int phase = p25_block_phase();
    const int bit = phase == DSD_P25_CC_PHASE_TDMA ? 0x02 : (phase == DSD_P25_CC_PHASE_FDMA ? 0x01 : 0);
    /* No failure rows at all: nothing to clear, and no carrier to work out at every block. */
    if (bit == 0 || opts->trunk_is_tuned == 1 || p25_cc_rate_row_count(state) == 0U) {
        return;
    }
    /* The carrier the block is heard on: the bound landing, else where the receiver is otherwise known to be (a manual
       return, a scan park, any tune without a rate binding). Charging stays with bound tunes; clearing does not. */
    const long freq_hz = p25_sm_receiving_carrier_hz(opts);
    if (freq_hz <= 0) {
        return;
    }
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    /* The cache holds only while no failure bit was set since, by this context or another sharing the rows. */
    const uint64_t generation = p25_cc_rate_failure_generation(state);
    if (ctx->cc_rate_cleared_freq_hz != freq_hz || ctx->cc_rate_cleared_generation != generation) {
        ctx->cc_rate_cleared_freq_hz = freq_hz;
        ctx->cc_rate_cleared_generation = generation;
        ctx->cc_rate_cleared_phases = 0;
    }
    if ((ctx->cc_rate_cleared_phases & bit) != 0) {
        return;
    }
    p25_cc_rate_note_success(state, freq_hz, phase);
    ctx->cc_rate_cleared_phases |= bit;
}

void
p25_sm_note_validated_cc(const dsd_opts* opts, dsd_state* state) {
    if (!state) {
        return;
    }
    p25_sm_note_cc_activity(state);
    /* A checked control channel message on this carrier: in the received identity it is the control channel of the
       system the record names, where the receiver is tuned (never an anchor or a return hint). */
    if (state->rx_id.family == (uint8_t)DSD_RXID_FAMILY_P25 && (state->rx_id.valid & DSD_RXID_P25_SYSID) != 0U) {
        dsd_rxid_note_cc_freq(state, DSD_RXID_FAMILY_P25, dsd_opts_tuned_freq_hz(opts));
    }
    if (opts && opts->trunk_enable == 1) {
        p25_sm_seed_cc_from_current_tuner_if_unknown(opts, state);
        // Here, before any handler of the same block (a grant) can end the probe's acquisition.
        p25_sm_cold_start_establish_probe_cc(p25_sm_get_ctx(), opts, state);
    }
    /* The rate rows outlive following: a block proven on its carrier with following off still clears its phase there,
       so a hunt after following resumes does not avoid a rate the carrier was just heard at. */
    if (opts) {
        p25_sm_note_cc_rate_decoded(opts, state);
    }
}

static int
p25_sm_current_cc_nac(const dsd_state* state) {
    if (!state) {
        return 0;
    }
    if (state->p2_hardset && p25_sm_valid_nac_ull(state->p2_cc)) {
        return (int)state->p2_cc;
    }
    if (DSD_SYNC_IS_P25P2(state->lastsynctype) && p25_sm_valid_nac_ull(state->p2_cc)) {
        return (int)state->p2_cc;
    }
    if (p25_sm_valid_nac_int(state->nac)) {
        return state->nac;
    }
    if (p25_sm_valid_nac_ull(state->p2_cc)) {
        return (int)state->p2_cc;
    }
    return 0;
}

static void
p25_sm_set_expected_cc_nac(p25_sm_ctx_t* ctx, const dsd_state* state, int replace) {
    if (!ctx || (!replace && p25_sm_valid_nac_int(ctx->expected_cc_nac))) {
        return;
    }
    int nac = p25_sm_current_cc_nac(state);
    if (p25_sm_valid_nac_int(nac)) {
        ctx->expected_cc_nac = nac;
        ctx->nac_mismatch_count = 0;
    }
}

static void
p25_sm_reset_cc_reacquire_tracking(p25_sm_ctx_t* ctx) {
    if (!ctx) {
        return;
    }
    ctx->t_cc_reacquire_m = 0.0;
    ctx->t_cc_first_no_sync_m = 0.0;
    ctx->cc_reacquire_attempted = 0;
    ctx->cc_no_sync_passes = 0U;
}

static void
p25_sm_reset_vc_reacquire_tracking(p25_sm_ctx_t* ctx) {
    if (!ctx) {
        return;
    }
    ctx->t_vc_reacquire_m = 0.0;
    ctx->t_vc_first_no_sync_m = 0.0;
    ctx->vc_reacquire_eligible = 0;
    ctx->vc_reacquire_attempted = 0;
    ctx->vc_no_sync_passes = 0U;
}

static void
p25_sm_note_vc_decode_activity(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, const char* source, int slot,
                               double now_m) {
    /* Decode progress is a fact about the demodulator, not about receive admission: traffic the receive policy is
       still checking or rejects keeps the reacquire watchdog quiet too (issue #637). */
    if (!ctx || !ctx->vc_reacquire_eligible) {
        return;
    }
    if (now_m <= 0.0) {
        now_m = dsd_decode_now_mono_s();
    }
    if (ctx->t_vc_reacquire_m > 0.0) {
        p25_sm_diagf(opts, state, ctx, "vc_reacquire_result",
                     "result=activity source=%s slot=%d latency=%.3f freq=%ld ch=0x%04X", source ? source : "unknown",
                     slot, now_m - ctx->t_vc_reacquire_m, ctx->vc_freq_hz, ctx->vc_channel & 0xFFFF);
    }
    ctx->t_vc_reacquire_m = 0.0;
    ctx->t_vc_first_no_sync_m = 0.0;
    ctx->vc_reacquire_eligible = 0;
    ctx->vc_no_sync_passes = 0U;
}

void
p25_sm_note_vc_frame_sync(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state) {
    if (!ctx || ctx->state != P25_SM_TUNED || !ctx->vc_is_tdma || ctx->vc_data_call) {
        return;
    }
    p25_sm_note_vc_decode_activity(ctx, opts, state, "frame-sync", -1, dsd_decode_now_mono_s());
}

void
p25_sm_note_cc_no_sync_pass(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    if (!ctx || ctx->state != P25_SM_ON_CC || ctx->cc_tune_pending || !ctx->cc_sync_pending
        || ctx->cc_acquisition_origin != P25_SM_CC_ACQUISITION_RETURN || ctx->t_cc_tune_m <= 0.0) {
        return;
    }

    const double now_m = dsd_decode_now_mono_s();
    if (now_m < ctx->t_cc_tune_m) {
        return;
    }
    if (ctx->cc_no_sync_passes < UINT32_MAX) {
        ctx->cc_no_sync_passes++;
    }
    if (ctx->t_cc_first_no_sync_m <= 0.0) {
        ctx->t_cc_first_no_sync_m = now_m;
    }
}

static void
p25_sm_log_vc_reacquire_no_activity(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, const char* reason) {
    if (!ctx || ctx->t_vc_reacquire_m <= 0.0) {
        return;
    }
    const double now_m = dsd_decode_now_mono_s();
    p25_sm_diagf(opts, state, ctx, "vc_reacquire_result",
                 "result=no-activity reason=%s elapsed=%.3f freq=%ld ch=0x%04X", reason ? reason : "unknown",
                 now_m - ctx->t_vc_reacquire_m, ctx->vc_freq_hz, ctx->vc_channel & 0xFFFF);
}

static void
p25_sm_start_cc_grace_after_tune(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double tune_start_m,
                                 const char* source, p25_sm_cc_acquisition_origin_e origin) {
    if (!ctx) {
        return;
    }
    ctx->cc_tune_request_id = 0U;
    ctx->cc_tune_pending = 0;
    p25_sm_reset_cc_reacquire_tracking(ctx);
    ctx->cc_acquisition_origin = origin;
    ctx->t_cc_sync_m = tune_start_m;
    if (state) {
        const double decoded_cc_m = state->p25_last_cc_msg_time_m;
        if (state->last_cc_sync_time_m <= 0.0 || state->last_cc_sync_time_m < tune_start_m) {
            state->last_cc_sync_time = dsd_decode_time();
            state->last_cc_sync_time_m = tune_start_m;
        }
        if (state->last_cc_sync_time_m > ctx->t_cc_sync_m && decoded_cc_m <= tune_start_m) {
            // Absorb a newer raw-sync timestamp only when no decoded CC block
            // already proves activity after the tune boundary. A block decoded
            // before asynchronous completion is resolved must remain eligible
            // to satisfy the strict decoded-after-tune check below.
            ctx->t_cc_sync_m = state->last_cc_sync_time_m;
        }
    }
    ctx->t_cc_tune_m = ctx->t_cc_sync_m;
    ctx->cc_sync_pending = 1;
    p25_sm_diagf(opts, state, ctx, "cc_acquire_start",
                 "source=%s origin=%s effective_grace=%.3f tune_start_m=%.3f tune_m=%.3f last_cc_m=%.3f "
                 "decoded_cc_m=%.3f",
                 source ? source : "unknown", p25_sm_cc_acquisition_origin_name(origin),
                 p25_sm_cc_acquire_grace_s(ctx, ctx->config.cc_grace_s), tune_start_m, ctx->t_cc_tune_m,
                 state ? state->last_cc_sync_time_m : 0.0, state ? state->p25_last_cc_msg_time_m : 0.0);
}

static void
p25_sm_wait_for_cc_tune_completion(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, uint64_t request_id,
                                   const char* source, p25_sm_cc_acquisition_origin_e origin) {
    if (!ctx) {
        return;
    }
    ctx->cc_tune_request_id = request_id;
    ctx->cc_tune_pending = 1;
    p25_sm_reset_cc_reacquire_tracking(ctx);
    ctx->cc_acquisition_origin = origin;
    ctx->t_cc_tune_m = 0.0;
    ctx->cc_sync_pending = 1;
    if (state && state->p25_cc_eval_freq != 0) {
        state->p25_cc_eval_start_m = 0.0;
    }
    p25_sm_diagf(opts, state, ctx, "cc_tune_pending",
                 "source=%s origin=%s effective_grace=%.3f request=%llu eval_freq=%ld", source ? source : "unknown",
                 p25_sm_cc_acquisition_origin_name(origin), p25_sm_cc_acquire_grace_s(ctx, ctx->config.cc_grace_s),
                 (unsigned long long)ctx->cc_tune_request_id, state ? state->p25_cc_eval_freq : 0);
}

static void
p25_sm_start_cc_acquisition_for_result(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state,
                                       dsd_trunk_tune_result tune_result, uint64_t request_id, double tune_start_m,
                                       const char* source, p25_sm_cc_acquisition_origin_e origin) {
    if (tune_result == DSD_TRUNK_TUNE_RESULT_PENDING && request_id != 0U) {
        p25_sm_wait_for_cc_tune_completion(ctx, opts, state, request_id, source, origin);
        return;
    }
    if (request_id != 0U) {
        double completed_m = 0.0;
        if (dsd_trunk_tuning_request_status(request_id, &completed_m) == DSD_TRUNK_TUNE_RESULT_OK
            && completed_m > 0.0) {
            tune_start_m = completed_m;
        }
    }
    p25_sm_start_cc_grace_after_tune(ctx, opts, state, tune_start_m, source, origin);
    if (state && state->p25_cc_eval_freq != 0) {
        state->p25_cc_eval_start_m = ctx->t_cc_tune_m;
    }
}

static int
p25_sm_refresh_cc_sync_from_state(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, const char* trigger) {
    if (!ctx) {
        return 0;
    }
    if (ctx->cc_sync_pending) {
        const double decoded_cc_m = state ? state->p25_last_cc_msg_time_m : 0.0;
        if (decoded_cc_m > ctx->t_cc_tune_m) {
            const double tune_m = ctx->t_cc_tune_m;
            const double reacquire_m = ctx->t_cc_reacquire_m;
            const int reacquire_attempted = ctx->cc_reacquire_attempted;
            const p25_sm_cc_acquisition_origin_e origin = ctx->cc_acquisition_origin;
            const int cold_start = ctx->cold_start_hunt;
            ctx->t_cc_sync_m = decoded_cc_m;
            ctx->t_cc_tune_m = 0.0;
            ctx->cc_sync_pending = 0;
            ctx->cc_acquisition_origin = P25_SM_CC_ACQUISITION_NONE;
            p25_sm_reset_cc_reacquire_tracking(ctx);
            p25_sm_set_expected_cc_nac(ctx, state, 1);
            p25_sm_diagf(opts, state, ctx, "cc_reacquired",
                         "source=%s origin=%s decoded_cc_m=%.3f tune_m=%.3f last_cc_m=%.3f expected_nac=0x%03X "
                         "reacquire_attempted=%d soft_reacquire=%d reacquire_latency=%.3f cold_start=%d",
                         trigger ? trigger : "state", p25_sm_cc_acquisition_origin_name(origin), decoded_cc_m, tune_m,
                         state ? state->last_cc_sync_time_m : 0.0, ctx->expected_cc_nac, reacquire_attempted,
                         reacquire_m > 0.0 ? 1 : 0,
                         reacquire_m > 0.0 && decoded_cc_m > reacquire_m ? decoded_cc_m - reacquire_m : 0.0,
                         cold_start);
            // Validated control ended any startup hunt (issue #703); p25_sm_cold_start_tick_locked() normally parks
            // it first, on the owner the same control named.
            p25_sm_cold_start_clear(ctx);
            return 1;
        }
        p25_sm_set_expected_cc_nac(ctx, state, 0);
        return 0;
    }
    if (state && state->last_cc_sync_time_m > ctx->t_cc_sync_m) {
        ctx->t_cc_sync_m = state->last_cc_sync_time_m;
        p25_sm_set_expected_cc_nac(ctx, state, 1);
        return 1;
    }
    p25_sm_set_expected_cc_nac(ctx, state, 0);
    return 0;
}

/* ----------------------------------------------------------------------------
 * The rate-bearing control-channel tune an acquisition is for
 * ---------------------------------------------------------------------------- */

static void
p25_sm_clear_cc_rate(p25_sm_ctx_t* ctx) {
    ctx->cc_rate_request_id = 0U;
    ctx->cc_rate_freq_hz = 0;
    ctx->cc_rate_phase = DSD_P25_CC_PHASE_NONE;
    ctx->cc_rate_completed = 0;
    ctx->cc_rate_after_request = 0U;
    ctx->cc_rate_cleared_freq_hz = 0;
    ctx->cc_rate_cleared_phases = 0;
    ctx->cc_rate_cleared_generation = 0U;
}

void
p25_sm_forget_cc_rate_binding(p25_sm_ctx_t* ctx) {
    if (ctx) {
        p25_sm_clear_cc_rate(ctx);
        /* Another carrier, or another connection: the peer may be asked again at once. */
        ctx->cc_seed_query_after_s = 0.0;
        ctx->cc_seed_query_hold_s = 0.0;
    }
}

void
p25_sm_bind_cc_tune_rate(p25_sm_ctx_t* ctx, dsd_trunk_tune_result result, uint64_t request_id, long freq_hz,
                         int phase) {
    if (!ctx) {
        return;
    }
    /* A tune that did not land charges nothing for the earlier landing; whether it moved the receiver off that landing
       is the landing's own check (a refused or deferred one did not: p25_sm_cc_rate_landed_hz()). */
    if (!dsd_trunk_tune_result_is_ok(result)) {
        ctx->cc_rate_phase = DSD_P25_CC_PHASE_NONE;
        return;
    }
    p25_sm_clear_cc_rate(ctx);
    if (freq_hz <= 0) {
        return;
    }
    /* Every landed control-channel tune of the machine is its carrier; only one at a picked rate (FDMA or TDMA) can be
       charged. A profile-neutral one (an override, no pick) lands with no rate to charge. */
    ctx->cc_rate_request_id = request_id;
    ctx->cc_rate_freq_hz = freq_hz;
    ctx->cc_rate_phase =
        (phase == DSD_P25_CC_PHASE_FDMA || phase == DSD_P25_CC_PHASE_TDMA) ? phase : DSD_P25_CC_PHASE_NONE;
    ctx->cc_rate_completed = result == DSD_TRUNK_TUNE_RESULT_OK;
    /* A tune with no correlated request (a direct rigctl leg) is current until any correlated request begins. */
    ctx->cc_rate_after_request = request_id != 0U ? request_id : dsd_trunk_tuning_last_request();
}

/* Whether the bound tune landed: promoted at completion, or completed in the tuning layer before the machine polled it.
   A request in flight or failed has not. */
static int
p25_sm_cc_rate_landed(const p25_sm_ctx_t* ctx) {
    if (ctx->cc_rate_freq_hz <= 0) {
        return 0;
    }
    if (ctx->cc_rate_completed) {
        return 1;
    }
    return ctx->cc_rate_request_id != 0U
           && dsd_trunk_tuning_request_status(ctx->cc_rate_request_id, NULL) == DSD_TRUNK_TUNE_RESULT_OK;
}

long
p25_sm_cc_rate_landed_hz(const p25_sm_ctx_t* ctx, const dsd_opts* opts) {
    if (!ctx || !p25_sm_cc_rate_landed(ctx)) {
        return 0;
    }
    /* Still where the receiver is: no correlated tune begun since may have moved it, and a tunable receiver is observed
       on the landing. Any move outside the correlated tunes changes that observation, whatever made it (a UDP control
       retune, an operator's tune, a rigctl reply that could not be read): the binding is then absent. (A carrier
       boundary also forgets it: p25_sm_forget_cc_rate_binding().) */
    if (dsd_trunk_tuning_retuned_since(ctx->cc_rate_after_request)) {
        return 0;
    }
    int observable = 0;
    const long observed_hz = p25_sm_observed_carrier_hz(opts, &observable);
    if (observable && observed_hz != ctx->cc_rate_freq_hz) {
        return 0;
    }
    return ctx->cc_rate_freq_hz;
}

/* Charge the bound tune's rate at its frequency, once: an acquisition that landed it and decoded no control block. The
   landing stays the carrier until a tune or a boundary moves it: a checked block heard there later still clears. */
static int
p25_sm_charge_cc_rate(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const char* origin) {
    const long freq_hz = p25_sm_cc_rate_landed_hz(ctx, opts);
    const int phase = ctx->cc_rate_phase;
    ctx->cc_rate_phase = DSD_P25_CC_PHASE_NONE;
    if (freq_hz <= 0 || phase == DSD_P25_CC_PHASE_NONE) {
        return 0;
    }
    p25_cc_rate_note_failure(opts, state, freq_hz, phase, origin);
    return 1;
}

void
p25_sm_diag_event(const dsd_opts* opts, const dsd_state* state, const char* event, const char* format, ...) {
    if (!dsd_p25_sm_log_enabled(opts) || !event) {
        return;
    }
    char extra[1024] = {0};
    if (format && format[0] != '\0') {
        va_list args;
        va_start(args, format);
        DSD_VSNPRINTF(extra, sizeof extra, format, args);
        va_end(args);
        extra[sizeof extra - 1] = '\0';
    }
    p25_sm_diagf((dsd_opts*)opts, state, p25_sm_get_ctx(), event, "%s", extra);
}

static void
p25_sm_cancel_pending_cc_acquisition(p25_sm_ctx_t* ctx) {
    if (!ctx) {
        return;
    }
    ctx->cc_tune_request_id = 0U;
    ctx->cc_tune_pending = 0;
    ctx->t_cc_tune_m = 0.0;
    ctx->cc_sync_pending = 0;
    ctx->cc_acquisition_origin = P25_SM_CC_ACQUISITION_NONE;
    p25_sm_reset_cc_reacquire_tracking(ctx);
    /* No acquisition is left to charge; the landing stays the carrier for its own checks to retire (a grant's tune moves
       it, a hunt parked in place keeps it). */
    ctx->cc_rate_phase = DSD_P25_CC_PHASE_NONE;
}

// Determine if channel is TDMA based on IDEN hints.
// Uses bitmask semantics for p25_chan_tdma_explicit[iden]:
//   bit0 (0x01) = has FDMA/non-TDMA entry
//   bit1 (0x02) = has TDMA entry (channel types 3, 4, or 5)
// Values: 0=unknown, 1=FDMA only, 2=TDMA only, 3=both (context-selected)
static inline int
is_tdma_channel(const dsd_state* state, int channel) {
    if (!state) {
        return 0;
    }
    int iden = (channel >> 12) & 0xF;
    if (iden >= 0 && iden < 16) {
        int explicit_hint = state->p25_chan_tdma_explicit[iden];

        if (explicit_hint == 0x03) {
            /* The phase of the checked block naming the channel first, then the sync, then the stored type. */
            const int block_phase = p25_block_phase();
            if (block_phase != DSD_P25_CC_PHASE_NONE) {
                return block_phase == DSD_P25_CC_PHASE_TDMA ? 1 : 0;
            }
            return (DSD_SYNC_IS_P25P2(state->synctype) || state->p25_cc_is_tdma == 1) ? 1 : 0;
        }
        // If bit1 is set (TDMA entry exists), this is a TDMA channel.
        if (explicit_hint & 0x02) {
            return 1;
        }
        // If only bit0 is set (FDMA entry exists, no TDMA entry), this is FDMA.
        if (explicit_hint & 0x01) {
            return 0;
        }

        // Neither bit set (explicit_hint == 0): no explicit IDEN info available.
        // Fall back to system-level TDMA knowledge. This covers systems with P25p1
        // CQPSK control channels that have not sent IDEN_UP_TDMA yet, preventing
        // Phase 2 grants from being treated as FDMA and avoiding SPS mismatch on VC hops.
        if (state->p25_sys_is_tdma == 1) {
            return 1;
        }
        return 0;
    }
    return 0;
}

static inline int
channel_slot(const dsd_state* state, int channel) {
    return is_tdma_channel(state, channel) ? ((channel & 1) ? 1 : 0) : -1;
}

// Compute TED SPS from the active input timing rate, using live RTL output when available.
static inline int
p25_ted_sps_for_bw(const dsd_opts* opts, int sym_rate_hz) {
    int demod_rate = dsd_opts_current_input_timing_rate(opts);
#ifdef USE_RADIO
    if (opts && opts->audio_in_type == AUDIO_IN_RTL) {
        int rtl_rate = (int)dsd_rtl_stream_metrics_hook_output_rate_hz();
        if (rtl_rate > 0) {
            demod_rate = rtl_rate;
        }
    }
#endif
    return dsd_opts_compute_sps_rate(opts, sym_rate_hz, demod_rate);
}

// Compute TED SPS for a control channel at the rate picked for it (DSD_P25_CC_PHASE_*).
static inline int
cc_ted_sps_for_phase(const dsd_opts* opts, const dsd_state* state, int phase) {
    /* No rate named (p25_cc_rate_pick() under an explicit override): the one the engine's tune lands. */
    if (phase == DSD_P25_CC_PHASE_NONE) {
        return p25_ted_sps_for_bw(opts,
                                  (opts && state && dsd_trunk_tuning_p25_cc_lands_tdma(opts, state)) ? 6000 : 4800);
    }
    return p25_ted_sps_for_bw(opts, phase == DSD_P25_CC_PHASE_TDMA ? 6000 : 4800);
}

// Log status tag for debugging
static void
sm_log(const dsd_opts* opts, dsd_state* state, const char* tag) {
    if (!opts || opts->verbose < 1 || !tag) {
        return;
    }
    if (state) {
        DSD_SNPRINTF(state->p25_sm_last_reason, sizeof(state->p25_sm_last_reason), "%s", tag);
        state->p25_sm_last_reason_time = dsd_decode_time();
        int idx = state->p25_sm_tag_head % 8;
        DSD_SNPRINTF(state->p25_sm_tags[idx], sizeof(state->p25_sm_tags[idx]), "%s", tag);
        state->p25_sm_tag_time[idx] = state->p25_sm_last_reason_time;
        state->p25_sm_tag_head++;
        if (state->p25_sm_tag_count < 8) {
            state->p25_sm_tag_count++;
        }
    }
    if (opts->verbose > 1) {
        DSD_FPRINTF(stderr, "\n[P25 SM] %s\n", tag);
    }
}

static int
p25_sm_ui_mode_from_ctx(const p25_sm_ctx_t* ctx) {
    if (!ctx) {
        return DSD_P25_SM_MODE_UNKNOWN;
    }
    switch (ctx->state) {
        case P25_SM_IDLE: return DSD_P25_SM_MODE_UNKNOWN;
        case P25_SM_ON_CC: return DSD_P25_SM_MODE_ON_CC;
        case P25_SM_HUNTING: return DSD_P25_SM_MODE_HUNTING;
        case P25_SM_TUNED:
            if (ctx->slots[0].voice_active || ctx->slots[1].voice_active) {
                return DSD_P25_SM_MODE_FOLLOW;
            }
            return ctx->vc_activity_seen ? DSD_P25_SM_MODE_HANG : DSD_P25_SM_MODE_ARMED;
    }
    return DSD_P25_SM_MODE_UNKNOWN;
}

static void
p25_sm_update_ui_mode(const p25_sm_ctx_t* ctx, dsd_state* state) {
    if (state) {
        state->p25_sm_mode = p25_sm_ui_mode_from_ctx(ctx);
    }
}

// Set state with logging
static void
set_state(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, p25_sm_state_e new_state, const char* reason) {
    if (!ctx) {
        return;
    }
    if (ctx->state == new_state) {
        p25_sm_update_ui_mode(ctx, state);
        return;
    }
    p25_sm_state_e old = ctx->state;
    ctx->state = new_state;
    p25_sm_update_ui_mode(ctx, state);

    if (opts && opts->verbose > 0) {
        DSD_FPRINTF(stderr, "\n[P25 SM] %s -> %s (%s)\n", p25_sm_state_name(old), p25_sm_state_name(new_state),
                    reason ? reason : "");
    }
    p25_sm_diagf((dsd_opts*)opts, state, ctx, "state", "old=%s new=%s reason=%s", p25_sm_state_name(old),
                 p25_sm_state_name(new_state), reason ? reason : "none");
    sm_log(opts, state, reason);
}

/* Return 1 after successful completion, 0 while still pending, and -1 on failure. */
static int
p25_sm_resolve_pending_cc_tune(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    if (!ctx || !ctx->cc_tune_pending) {
        return 1;
    }

    double completed_m = 0.0;
    const uint64_t request_id = ctx->cc_tune_request_id;
    dsd_trunk_tune_result result = dsd_trunk_tuning_request_status(request_id, &completed_m);
    if (result == DSD_TRUNK_TUNE_RESULT_PENDING) {
        return 0;
    }

    const p25_sm_cc_acquisition_origin_e origin = ctx->cc_acquisition_origin;
    ctx->cc_tune_request_id = 0U;
    ctx->cc_tune_pending = 0;
    if (ctx->cc_rate_request_id == request_id && ctx->cc_rate_freq_hz > 0) {
        /* The bound tune landed (promoted) or failed (no carrier, nothing tried, nothing to charge). */
        if (result == DSD_TRUNK_TUNE_RESULT_OK) {
            ctx->cc_rate_completed = 1;
        } else {
            p25_sm_clear_cc_rate(ctx);
        }
    }
    if (result == DSD_TRUNK_TUNE_RESULT_OK) {
        if (completed_m <= 0.0) {
            completed_m = dsd_decode_now_mono_s();
        }
        p25_sm_start_cc_grace_after_tune(ctx, opts, state, completed_m, "async-complete", origin);
        if (state && state->p25_cc_eval_freq != 0) {
            state->p25_cc_eval_start_m = ctx->t_cc_tune_m;
        }
        p25_sm_diagf(opts, state, ctx, "cc_tune_complete",
                     "request=%llu origin=%s effective_grace=%.3f completed_m=%.3f", (unsigned long long)request_id,
                     p25_sm_cc_acquisition_origin_name(origin), p25_sm_cc_acquire_grace_s(ctx, ctx->config.cc_grace_s),
                     completed_m);
        set_state(ctx, opts, state, P25_SM_ON_CC, "cc-tune-complete");
        return 1;
    }

    ctx->t_cc_tune_m = 0.0;
    ctx->t_cc_sync_m = completed_m > 0.0 ? completed_m : dsd_decode_now_mono_s();
    ctx->cc_sync_pending = 0;
    ctx->cc_acquisition_origin = P25_SM_CC_ACQUISITION_NONE;
    p25_sm_reset_cc_reacquire_tracking(ctx);
    ctx->t_hunt_try_m = 0.0;
    // A startup probe that failed never reached the tuner: the next probe or a settle tune replaces it (issue #703).
    ctx->cold_start_probe_hz = 0;
    p25_sm_diagf(opts, state, ctx, "cc_tune_complete", "request=%llu origin=%s result=%s",
                 (unsigned long long)request_id, p25_sm_cc_acquisition_origin_name(origin),
                 p25_tune_result_name(result));
    set_state(ctx, opts, state, P25_SM_HUNTING, "cc-tune-failed");
    return -1;
}

int
p25_sm_restart_pending_cc_acquisition(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double tune_start_m,
                                      const char* source) {
    if (!ctx) {
        return 0;
    }
    const char* reason = source ? source : "external-retune";
    if (tune_start_m <= 0.0) {
        tune_start_m = dsd_decode_now_mono_s();
    }
    p25_sm_start_cc_grace_after_tune(ctx, opts, state, tune_start_m, reason, P25_SM_CC_ACQUISITION_RETURN);
    if (state && state->p25_cc_eval_freq != 0) {
        state->p25_cc_eval_start_m = ctx->t_cc_tune_m;
    }
    ctx->t_hunt_try_m = 0.0;
    p25_sm_clear_cc_rate(ctx);    // a caller that tuned at a picked rate binds it after (p25_sm_bind_cc_tune_rate())
    p25_sm_cold_start_clear(ctx); // an external control-channel acquisition supersedes a startup hunt (issue #703)
    set_state(ctx, opts, state, P25_SM_ON_CC, reason);
    return 1;
}

int
p25_sm_await_pending_cc_tune(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, uint64_t request_id,
                             const char* source) {
    if (!ctx || request_id == 0U) {
        return 0;
    }
    const char* reason = source ? source : "external-retune";
    p25_sm_wait_for_cc_tune_completion(ctx, opts, state, request_id, reason, P25_SM_CC_ACQUISITION_RETURN);
    ctx->t_hunt_try_m = 0.0;
    p25_sm_clear_cc_rate(ctx);    // a caller that tuned at a picked rate binds it after (p25_sm_bind_cc_tune_rate())
    p25_sm_cold_start_clear(ctx); // an external control-channel acquisition supersedes a startup hunt (issue #703)
    set_state(ctx, opts, state, P25_SM_ON_CC, reason);
    return 1;
}

int
p25_sm_on_external_cc_tune(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, dsd_trunk_tune_result tune_result,
                           uint64_t request_id, const char* source) {
    if (!ctx || !opts || !state || !ctx->initialized || !dsd_trunk_tune_result_is_ok(tune_result)) {
        return 0;
    }
    if (ctx->state == P25_SM_IDLE) {
        return 0;
    }
    const char* reason = source ? source : "external-cc-tune";
    p25_sm_diagf(opts, state, ctx, "external_cc_tune",
                 "source=%s state=%s freq=%ld ch=0x%04X tg=%d result=%s request=%llu", reason,
                 p25_sm_state_name(ctx->state), ctx->vc_freq_hz, ctx->vc_channel & 0xFFFF, ctx->vc_tg,
                 p25_tune_result_name(tune_result), (unsigned long long)request_id);
    // Only a followed assignment has slot activity and a voice channel to drop.
    // A parked or hunting SM keeps its stale-regrant guard and followed history;
    // the radio still moved, so the acquisition gate is re-armed either way.
    if (ctx->state == P25_SM_TUNED) {
        p25_sm_clear_manual_selection_calls(ctx, opts, state);
        // The receiver left the voice channel on the user's word (Return to CC, a candidate cycle): what the Phase 2
        // playout queued there is dropped, not played on the control channel or ahead of the next call (issue #651).
        dsd_p25p2_playout_discard(opts, state);
    }
    // The same handoff the no-carrier and scan retunes use: grants stay gated
    // until the pending tune completes and a CC block decodes after that
    // boundary. In trunk-scan mode `ctx` is the coordinator's context on
    // purpose -- its TUNED hold is what kept the scan parked on this target.
    p25_sm_start_cc_acquisition_for_result(ctx, opts, state, tune_result, request_id, dsd_decode_now_mono_s(), reason,
                                           P25_SM_CC_ACQUISITION_RETURN);
    ctx->t_hunt_try_m = 0.0;
    p25_sm_clear_cc_rate(ctx); // a caller that tuned at a picked rate binds it after (p25_sm_bind_cc_tune_rate())
    set_state(ctx, opts, state, P25_SM_ON_CC, reason);
    return 1;
}

/* ============================================================================
 * Grant Filtering
 * ============================================================================ */

// Service option bit helpers
#define SVC_IS_DATA(svc) (((svc) & 0x10) != 0)
#define SVC_IS_ENC(svc)  (((svc) & 0x40) != 0)

static const char*
grant_block_log_tag(int is_indiv, uint32_t block_reasons) {
    static const struct {
        uint32_t reason;
        const char* indiv_tag;
        const char* group_tag;
    } k_tags[] = {
        {DSD_TG_POLICY_BLOCK_CALL_SKIP, "indiv-blocked-call-skip", "grant-blocked-call-skip"},
        {DSD_TG_POLICY_BLOCK_SESSION_AVOID, "indiv-blocked-session-avoid", "grant-blocked-session-avoid"},
        {DSD_TG_POLICY_BLOCK_HOLD, "indiv-blocked-hold", "grant-blocked-hold"},
        {DSD_TG_POLICY_BLOCK_PRIVATE_DISABLED, "indiv-blocked-private", "indiv-blocked-private"},
        {DSD_TG_POLICY_BLOCK_GROUP_DISABLED, "grant-blocked-group", "grant-blocked-group"},
        {DSD_TG_POLICY_BLOCK_DATA_DISABLED, "indiv-blocked-data", "grant-blocked-data"},
        {DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED, "indiv-blocked-enc", "grant-blocked-enc"},
        {DSD_TG_POLICY_BLOCK_ENC_LOCKOUT, "indiv-blocked-enc-lo", "grant-blocked-enc-lo"},
        {DSD_TG_POLICY_BLOCK_ALLOWLIST, "indiv-blocked-allowlist", "grant-blocked-allowlist"},
        {DSD_TG_POLICY_BLOCK_MODE, "indiv-blocked-mode", "grant-blocked-mode"},
        {DSD_TG_POLICY_BLOCK_SOURCE, "indiv-blocked-radio", "grant-blocked-radio"},
    };

    for (size_t i = 0; i < sizeof(k_tags) / sizeof(k_tags[0]); i++) {
        if (block_reasons & k_tags[i].reason) {
            return is_indiv ? k_tags[i].indiv_tag : k_tags[i].group_tag;
        }
    }
    return is_indiv ? "indiv-blocked-policy" : "grant-blocked-policy";
}

static int
lookup_policy_priority_for_tg(const dsd_state* state, int tg) {
    dsd_tg_policy_lookup lookup;
    if (!state || tg < 0) {
        return 0;
    }
    // The talkgroup's deciding row: a learned radio alias sharing its number never hides a range or pattern priority.
    if (dsd_tg_policy_lookup_group(state, (uint32_t)tg, &lookup) != 0) {
        return 0;
    }
    if (lookup.match == DSD_TG_POLICY_MATCH_NONE) {
        return 0;
    }
    return lookup.entry.priority;
}

static void
log_preempt_decision(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state,
                     const dsd_tg_policy_call_route* route, const dsd_tg_policy_decision* decision, const char* reason,
                     int allowed) {
    int current_priority = 0;
    if (!ctx || !opts || !state || !route || !decision || !reason || opts->verbose < 1) {
        return;
    }
    current_priority = lookup_policy_priority_for_tg(state, ctx->vc_tg);
    DSD_FPRINTF(stderr,
                "\n[P25 SM] preempt-%s reason=%s current_tg=%d current_prio=%d candidate_tg=%u candidate_prio=%d "
                "ch=0x%04X freq=%ld slot=%d\n",
                allowed ? "allow" : "deny", reason, ctx->vc_tg, current_priority, route->target_id, decision->priority,
                route->channel & 0xFFFF, route->freq_hz, route->slot);
}

/* An encryption-lockout release a grant would make. A clear-bit release is only committed when the grant is
 * accepted (p25_grant_commit_enc_release()), so a grant refused later -- by preemption dwell, a pending tune, a
 * duplicate -- leaves the ledger and its reprobe marking for the repeat that is accepted. */
typedef enum {
    P25_ENC_RELEASE_PLAN_NONE = 0,
    P25_ENC_RELEASE_PLAN_RESIDUE,      // a non-blocking (stale-epoch) entry: drop it with its backoff
    P25_ENC_RELEASE_PLAN_REPROBE,      // a blocking entry released on the grant bit: the call is a reprobe
    P25_ENC_RELEASE_PLAN_CORROBORATED, // prospective evaluation only: the corroborated release a commit would make
} p25_enc_release_plan_e;

typedef struct {
    int svc;
    int svc_valid;
    int data_call;
    int encrypted_call;
    int enc_override_clear;
    int probe_call;
    int enc_lockout_reprobe;
    int is_indiv;
    int tg;
    p25_enc_release_plan_e enc_release_plan;
} p25_grant_eval_ctx_t;

static int
p25_sm_svc_bits_valid(int svc_bits) {
    return svc_bits >= 0;
}

static p25_grant_eval_ctx_t
p25_grant_eval_ctx_from_event(const p25_sm_event_t* ev) {
    p25_grant_eval_ctx_t ctx;
    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    if (!ev) {
        return ctx;
    }
    ctx.svc_valid = p25_sm_svc_bits_valid(ev->svc_bits);
    ctx.svc = ctx.svc_valid ? ev->svc_bits : 0;
    if (ev->data_call_override > 0) {
        ctx.data_call = 1;
    } else if (ev->data_call_override < 0) {
        ctx.data_call = 0;
    } else {
        ctx.data_call = (ctx.svc_valid && SVC_IS_DATA(ctx.svc)) ? 1 : 0;
    }
    ctx.encrypted_call = (ctx.svc_valid && SVC_IS_ENC(ctx.svc)) ? 1 : 0;
    ctx.is_indiv = !ev->is_group;
    ctx.tg = ctx.is_indiv ? ev->dst : ev->tg;
    return ctx;
}

void
p25_sm_note_encrypted_call_typed(dsd_opts* opts, dsd_state* state, int target, int is_group, int algid, int keyid) {
    if (!opts || !state || target <= 0 || opts->trunk_tune_enc_calls != 0) {
        return;
    }
    is_group = is_group ? 1 : 0;
    if (is_group && (p25_patch_tg_key_is_clear(state, target) || p25_patch_sg_key_is_clear(state, target))) {
        return;
    }

    if (dsd_enc_lockout_note(state, (uint32_t)target, is_group, algid, keyid)) {
        p25_sm_diagf(opts, state, p25_sm_get_ctx(), "enc_lockout_arm", "kind=%s target=%d algid=0x%02X keyid=0x%04X",
                     is_group ? "group" : "private", target, algid & 0xFF, keyid & 0xFFFF);
        sm_log(opts, state, "enc-lockout-arm");
    }
}

static void
p25_grant_apply_clear_override(const dsd_opts* opts, const dsd_state* state, p25_grant_eval_ctx_t* eval_ctx) {
    if (!opts || !state || !eval_ctx) {
        return;
    }
    // Preserve P25 regroup clear-key override before policy evaluation.
    if (!eval_ctx->is_indiv && eval_ctx->encrypted_call && opts->trunk_tune_enc_calls == 0 && eval_ctx->tg > 0) {
        if (p25_patch_tg_key_is_clear(state, eval_ctx->tg) || p25_patch_sg_key_is_clear(state, eval_ctx->tg)) {
            eval_ctx->encrypted_call = 0;
            eval_ctx->enc_override_clear = 1;
        }
    }
}

static void
p25_grant_apply_crypto_probe(const dsd_opts* opts, p25_grant_eval_ctx_t* eval_ctx) {
    if (!opts || !eval_ctx || eval_ctx->data_call || eval_ctx->enc_override_clear || opts->trunk_tune_enc_calls != 0) {
        return;
    }
    if (!eval_ctx->svc_valid || eval_ctx->encrypted_call) {
        eval_ctx->probe_call = 1;
    }
}

static int
p25_grant_is_voice_call(const p25_grant_eval_ctx_t* eval_ctx) {
    return (eval_ctx && !eval_ctx->data_call) ? 1 : 0;
}

static int
p25_grant_patch_clear_key(const dsd_state* state, const p25_grant_eval_ctx_t* eval_ctx) {
    if (!state || !eval_ctx || eval_ctx->is_indiv || eval_ctx->tg <= 0) {
        return 0;
    }
    return (p25_patch_tg_key_is_clear(state, eval_ctx->tg) || p25_patch_sg_key_is_clear(state, eval_ctx->tg)) ? 1 : 0;
}

// Minimum spacing between two ledger re-admissions of the same target on
// clear-claiming grants. A site whose grant service bits do not track
// encryption repeats such an update about once a second for the life of the
// encrypted call, and each one released the ledger entry and re-admitted the
// call; with the carrier now released one hangtime after the last followed
// traffic, that became a tune/classify/release cycle per update. One reprobe
// per window keeps the designed recovery -- a talkgroup that stopped
// encrypting still tunes on its very next grant -- without letting a talkgroup
// that did not stop buy a retune per update.
#define P25_ENC_REPROBE_COOLDOWN_S 10.0

// The one place the memo key is spelled out, so widening it later cannot leave
// a lookup behind. Returns an index rather than a pointer so const and mutable
// callers can share it without laundering constness.
static int
p25_grant_enc_reprobe_index(const p25_sm_ctx_t* ctx, uint32_t target, int is_group) {
    if (!ctx) {
        return -1;
    }
    for (int i = 0; i < P25_SM_ENC_REPROBE_MEMO_MAX; i++) {
        const p25_sm_enc_reprobe_memo_t* memo = &ctx->enc_reprobes[i];
        if (memo->admitted_m > 0.0 && memo->target == target && memo->is_group == (uint8_t)(is_group ? 1 : 0)) {
            return i;
        }
    }
    return -1;
}

static int
p25_grant_enc_reprobe_memo_expired(const p25_sm_enc_reprobe_memo_t* memo, double now_m) {
    // A stamp in the future (a replayed or non-monotonic clock) counts as live:
    // failing closed costs one delayed reprobe, failing open costs the retune
    // loop the cooldown exists to damp.
    return (memo->admitted_m <= 0.0)
           || (now_m >= memo->admitted_m && (now_m - memo->admitted_m) >= P25_ENC_REPROBE_COOLDOWN_S);
}

static p25_sm_enc_reprobe_memo_t*
p25_grant_enc_reprobe_slot(p25_sm_ctx_t* ctx, uint32_t target, int is_group, double now_m) {
    const int found = p25_grant_enc_reprobe_index(ctx, target, is_group);
    if (!ctx) {
        return NULL;
    }
    if (found >= 0) {
        return &ctx->enc_reprobes[found];
    }
    p25_sm_enc_reprobe_memo_t* victim = NULL;
    for (int i = 0; i < P25_SM_ENC_REPROBE_MEMO_MAX; i++) {
        p25_sm_enc_reprobe_memo_t* memo = &ctx->enc_reprobes[i];
        if (!p25_grant_enc_reprobe_memo_expired(memo, now_m)) {
            continue;
        }
        // Free or expired: reuse the least recently admitted of those.
        if (!victim || memo->admitted_m < victim->admitted_m) {
            victim = memo;
        }
    }
    // When every entry holds a live cooldown there is no room. Recording
    // nothing costs this target its backoff; evicting a live entry would cost
    // some *other* target the backoff it already earned, which is how a busy
    // site's targets round-robin the table and disable the damping for all of
    // them.
    return victim;
}

static int
p25_grant_enc_reprobe_in_cooldown(const p25_sm_ctx_t* ctx, uint32_t target, int is_group, double now_m) {
    const int found = p25_grant_enc_reprobe_index(ctx, target, is_group);
    return (found >= 0 && !p25_grant_enc_reprobe_memo_expired(&ctx->enc_reprobes[found], now_m)) ? 1 : 0;
}

// Drop the backoff for a target whose voice actually classified clear or
// decryptable, or whose ledger entry went away on stronger evidence: the
// cooldown was earned against a claim that is no longer standing, so a later
// re-lock owes a fresh probe rather than serving out someone else's window.
static void
p25_grant_enc_reprobe_forget(p25_sm_ctx_t* ctx, uint32_t target, int is_group) {
    const int found = p25_grant_enc_reprobe_index(ctx, target, is_group);
    if (found >= 0) {
        DSD_MEMSET(&ctx->enc_reprobes[found], 0, sizeof(ctx->enc_reprobes[found]));
    }
}

static void
p25_grant_enc_reprobe_record(p25_sm_ctx_t* ctx, uint32_t target, int is_group, double now_m) {
    if (now_m <= 0.0) {
        // 0 is the "unused" sentinel, so a memo stamped there could never be
        // read back. Skip rather than write one the lookups must ignore.
        return;
    }
    p25_sm_enc_reprobe_memo_t* memo = p25_grant_enc_reprobe_slot(ctx, target, is_group, now_m);
    if (!memo) {
        return;
    }
    memo->target = target;
    memo->is_group = (uint8_t)(is_group ? 1 : 0);
    memo->admitted_m = now_m;
}

typedef enum {
    P25_ENC_RELEASE_NONE = 0,
    // The regroup clear-key override or an active patch clear key. p25_lcw.c
    // treats the same evidence as authoritative enough to reopen the Phase 1
    // audio gate immediately, so the call is followed traffic from its first
    // voice frame and owes no reprobe.
    P25_ENC_RELEASE_CORROBORATED,
    // Explicit clear service options: one uncorroborated grant bit against a
    // ledger armed from confirmed undecryptable voice.
    P25_ENC_RELEASE_GRANT_BIT,
} p25_enc_release_evidence_e;

static p25_enc_release_evidence_e
p25_grant_enc_release_evidence(const dsd_state* state, const p25_grant_eval_ctx_t* eval_ctx) {
    if (eval_ctx->enc_override_clear || p25_grant_patch_clear_key(state, eval_ctx)) {
        return P25_ENC_RELEASE_CORROBORATED;
    }
    return (eval_ctx->svc_valid && !eval_ctx->encrypted_call) ? P25_ENC_RELEASE_GRANT_BIT : P25_ENC_RELEASE_NONE;
}

static void
p25_grant_plan_enc_release_on_grant_bit(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state,
                                        p25_grant_eval_ctx_t* eval_ctx, uint32_t target, int is_group) {
    if (!dsd_enc_lockout_is_blocked(opts, state, target, is_group)) {
        // Nothing was blocking -- no entry, or a stale-epoch entry after new key
        // material. The grant is admitted either way, so drop any residue but do
        // not treat the call as a reprobe. The backoff goes with the entry it
        // was earned against, or a target that just had new key material loaded
        // serves out a cooldown from before the change.
        eval_ctx->enc_release_plan = P25_ENC_RELEASE_PLAN_RESIDUE;
        return;
    }
    // The target re-locked after its last re-admission on this same evidence,
    // so the grant bit has already been shown wrong once. Let the cooldown run
    // rather than spending another tune on it.
    const double now_m = dsd_decode_now_mono_s();
    if (p25_grant_enc_reprobe_in_cooldown(ctx, target, is_group, now_m)) {
        p25_sm_diagf((dsd_opts*)opts, state, ctx, "enc_lockout_reprobe_declined", "kind=%s target=%u reason=cooldown",
                     is_group ? "group" : "private", target);
        return;
    }
    // The ledger armed from corroborated undecryptable voice, while this
    // admission rests on one grant bit, so downstream timing treats the call
    // as a reprobe rather than followed traffic until its voice classifies.
    // Neither the release nor the cooldown happens here: handle_grant still
    // has several ways to reject this assignment, and a release spent on one
    // that never ran would hand the accepted repeat a followed call instead of
    // a reprobe. p25_grant_commit_enc_release() releases where the slot is
    // actually taken over, and p25_grant_note_enc_reprobe_admitted() records
    // the cooldown there.
    eval_ctx->enc_release_plan = P25_ENC_RELEASE_PLAN_REPROBE;
    eval_ctx->enc_lockout_reprobe = 1;
}

// Commit the release a grant planned, now that it is accepted.
static void
p25_grant_commit_enc_release(p25_sm_ctx_t* ctx, dsd_state* state, p25_grant_eval_ctx_t* eval_ctx) {
    if (!ctx || !state || !eval_ctx || eval_ctx->tg <= 0) {
        return;
    }
    const uint32_t target = (uint32_t)eval_ctx->tg;
    const int is_group = !eval_ctx->is_indiv;
    switch (eval_ctx->enc_release_plan) {
        case P25_ENC_RELEASE_PLAN_RESIDUE:
            (void)dsd_enc_lockout_release(state, target, is_group);
            p25_grant_enc_reprobe_forget(ctx, target, is_group);
            break;
        case P25_ENC_RELEASE_PLAN_REPROBE: (void)dsd_enc_lockout_release(state, target, is_group); break;
        case P25_ENC_RELEASE_PLAN_NONE:
        case P25_ENC_RELEASE_PLAN_CORROBORATED:
        default: break;
    }
    eval_ctx->enc_release_plan = P25_ENC_RELEASE_PLAN_NONE;
}

// Charge the backoff for a re-admission that actually claimed the carrier.
static void
p25_grant_note_enc_reprobe_admitted(p25_sm_ctx_t* ctx, const p25_grant_eval_ctx_t* eval_ctx, double now_m) {
    if (!eval_ctx || !eval_ctx->enc_lockout_reprobe || eval_ctx->tg <= 0) {
        return;
    }
    p25_grant_enc_reprobe_record(ctx, (uint32_t)eval_ctx->tg, !eval_ctx->is_indiv, now_m);
}

// Release a locked target before policy evaluates, so a talkgroup that stopped
// encrypting tunes again immediately. @p commit marks an assignment actually
// being processed: the policy-only and voice-start evaluations share this
// helper and would otherwise consume the one-shot ledger release on the weak
// evidence without carrying the reprobe marking into grant timing.
typedef enum {
    P25_GRANT_EVAL_RECHECK = 0,     // policy-only re-evaluations
    P25_GRANT_EVAL_ASSIGNMENT = 1,  // an assignment being processed: plans the clear-bit release
    P25_GRANT_EVAL_PROSPECTIVE = 2, // read-only: what an assignment would decide, writing nothing
    // A voice start whose own message, or whose talker, was not checked: as RECHECK, but it records no
    // affiliation (p25_grant_track_src_tg(), p25_voice_start_eval_mode()).
    P25_GRANT_EVAL_UNCHECKED_VOICE_START = 3,
} p25_grant_eval_mode_e;

static void
p25_grant_release_enc_lockout_if_clear(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state,
                                       p25_grant_eval_ctx_t* eval_ctx, p25_grant_eval_mode_e mode) {
    if (!opts || !state || !eval_ctx || !p25_grant_is_voice_call(eval_ctx) || eval_ctx->tg <= 0) {
        return;
    }
    // In follow mode the ledger is suspended, not erased: entries survive a
    // temporary toggle to following encrypted calls without owing a fresh
    // probe. handle_enc's sibling release is gated the same way.
    if (opts->trunk_tune_enc_calls != 0) {
        return;
    }
    const int is_group = !eval_ctx->is_indiv;
    const uint32_t target = (uint32_t)eval_ctx->tg;

    switch (p25_grant_enc_release_evidence(state, eval_ctx)) {
        case P25_ENC_RELEASE_CORROBORATED:
            if (mode == P25_GRANT_EVAL_PROSPECTIVE) {
                eval_ctx->enc_release_plan = P25_ENC_RELEASE_PLAN_CORROBORATED;
                break;
            }
            // Stronger evidence than the grant bit the backoff was earned
            // against, so it retires that backoff along with the entry.
            (void)dsd_enc_lockout_release(state, target, is_group);
            p25_grant_enc_reprobe_forget(ctx, target, is_group);
            break;
        case P25_ENC_RELEASE_GRANT_BIT:
            if (mode == P25_GRANT_EVAL_ASSIGNMENT || mode == P25_GRANT_EVAL_PROSPECTIVE) {
                p25_grant_plan_enc_release_on_grant_bit(ctx, opts, state, eval_ctx, target, is_group);
            }
            break;
        case P25_ENC_RELEASE_NONE:
        default: break;
    }
}

// Blocks that deny tuning; the rest only restrict media.
#define P25_GRANT_TUNE_DENY_BLOCKS                                                                                     \
    (~((uint32_t)DSD_TG_POLICY_BLOCK_AUDIO | (uint32_t)DSD_TG_POLICY_BLOCK_RECORD                                      \
       | (uint32_t)DSD_TG_POLICY_BLOCK_STREAM))

// Judge @p target as the planned lockout release leaves it: the ledger entry the release removes no longer blocks.
static void
p25_grant_apply_planned_release(const p25_grant_eval_ctx_t* eval_ctx, uint32_t target,
                                dsd_tg_policy_decision* decision) {
    if (!eval_ctx || !decision || eval_ctx->tg <= 0 || target != (uint32_t)eval_ctx->tg
        || (eval_ctx->enc_release_plan != P25_ENC_RELEASE_PLAN_REPROBE
            && eval_ctx->enc_release_plan != P25_ENC_RELEASE_PLAN_CORROBORATED)) {
        return;
    }
    decision->block_reasons &= ~(uint32_t)DSD_TG_POLICY_BLOCK_ENC_LOCKOUT;
    if ((decision->block_reasons & P25_GRANT_TUNE_DENY_BLOCKS & ~(uint32_t)DSD_TG_POLICY_BLOCK_SOURCE) == 0U) {
        decision->tg_tune_allowed = 1;
    }
    if ((decision->block_reasons & P25_GRANT_TUNE_DENY_BLOCKS) == 0U) {
        decision->tune_allowed = 1;
    }
}

// The resolver's adjust hook: judge each candidate as the planned lockout release leaves it.
static void
p25_grant_adjust_candidate(uint32_t target, dsd_tg_policy_decision* decision, const void* ctx) {
    p25_grant_apply_planned_release((const p25_grant_eval_ctx_t*)ctx, target, decision);
}

/* The source a grant is judged, stored and described with: a subscriber, or 0 for none. A special address in the source
   field ($FFFFFC-$FFFFFF) names no radio (issue #1041), so no radio row judges it; the identity claims still read the
   raw ev->src. */
static uint32_t
p25_grant_policy_source(const p25_sm_event_t* ev) {
    return (ev != NULL && ev->src > 0) ? p25_source_id_subscriber_or_zero((uint32_t)ev->src) : 0U;
}

/* A group grant is judged by the patch resolver (ADMIT): the supergroup, then its current members, with the planned
   lockout release applied to each candidate first. The candidates share the grant's source, so a radio block applies to
   whichever wins. */
static int
p25_grant_eval_group_policy(const dsd_opts* opts, const dsd_state* state, const p25_sm_event_t* ev,
                            const p25_grant_eval_ctx_t* eval_ctx, dsd_tg_policy_decision* out_decision) {
    dsd_p25_patch_resolution resolution;
    if (dsd_p25_patch_resolve(opts, state, (uint32_t)eval_ctx->tg, p25_grant_policy_source(ev),
                              eval_ctx->encrypted_call, eval_ctx->data_call, DSD_P25_PATCH_RESOLVE_ADMIT,
                              p25_grant_adjust_candidate, eval_ctx, &resolution)
        != 0) {
        return -1;
    }
    *out_decision = resolution.decision;
    return 0;
}

static int
p25_grant_eval_policy(const dsd_opts* opts, const dsd_state* state, const p25_sm_event_t* ev,
                      const p25_grant_eval_ctx_t* eval_ctx, dsd_tg_policy_decision* out_decision) {
    if (!opts || !state || !ev || !eval_ctx || !out_decision) {
        return -1;
    }
    p25_grant_eval_ctx_t policy_ctx = *eval_ctx;
    if (policy_ctx.probe_call) {
        policy_ctx.encrypted_call = 0;
    }
    if (policy_ctx.is_indiv) {
        if (dsd_tg_policy_evaluate_private_grant(opts, state, p25_grant_policy_source(ev), (uint32_t)ev->dst,
                                                 policy_ctx.encrypted_call, policy_ctx.data_call, out_decision)
            != 0) {
            return -1;
        }
        p25_grant_apply_planned_release(&policy_ctx, (uint32_t)ev->dst, out_decision);
        return 0;
    }
    return p25_grant_eval_group_policy(opts, state, ev, &policy_ctx, out_decision);
}

// A blocked grant never arms the encryption-lockout ledger. Grants only carry
// the service-options encryption bit, which is one uncorroborated observation
// and, on a simulcast site, one the demodulator can invent; the ledger's
// contract is that entries come from confirmed undecryptable *voice*
// (handle_enc), and an encrypted-looking grant is instead admitted as a single
// silent classification probe by p25_grant_apply_crypto_probe(). That probe is
// also why DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED cannot reach a group voice
// call here: the probe clears encrypted_call before policy evaluation, and the
// only survivor -- a data call -- is not a voice call. The emission that used
// to live here was therefore dead, and it named slot 0 unconditionally, so if
// it were ever revived a slot-1 target would write its lockout notice over
// whatever unrelated call slot 0 was carrying.
static int
p25_grant_handle_policy_block(const p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state,
                              const p25_grant_eval_ctx_t* eval_ctx, const dsd_tg_policy_decision* decision) {
    if (!opts || !state || !eval_ctx || !decision || decision->tune_allowed) {
        return 0;
    }
    if (decision->block_reasons & DSD_TG_POLICY_BLOCK_CALL_SKIP) {
        const double now_m = dsd_decode_now_mono_s();
        dsd_tg_policy_call_skip_touch(state, (uint32_t)eval_ctx->tg, now_m);
        if (decision->target_id != (uint32_t)eval_ctx->tg) {
            dsd_tg_policy_call_skip_touch(state, decision->target_id, now_m);
        }
    }
    p25_sm_diagf((dsd_opts*)opts, state, ctx, "grant_block",
                 "reason=%s tg=%d policy_tg=%u svc=0x%02X data=%d enc=%d indiv=%d block=0x%08X",
                 grant_block_log_tag(eval_ctx->is_indiv, decision->block_reasons), eval_ctx->tg, decision->target_id,
                 eval_ctx->svc, eval_ctx->data_call, eval_ctx->encrypted_call, eval_ctx->is_indiv,
                 decision->block_reasons);
    sm_log(opts, state, grant_block_log_tag(eval_ctx->is_indiv, decision->block_reasons));
    return 1;
}

static void
p25_grant_track_src_tg(dsd_state* state, const p25_sm_event_t* ev, const p25_grant_eval_ctx_t* eval_ctx,
                       p25_grant_eval_mode_e mode) {
    if (!state || !ev || !eval_ctx) {
        return;
    }
    // A voice start proves an affiliation only when its own message and its talker were both checked (issue #1136,
    // p25_voice_start_eval_mode()): an inherited talker keeps its verdict for the call's handling, not for this. An
    // assignment keeps the rule it has (an -F grant's pair is recorded on purpose).
    if (mode == P25_GRANT_EVAL_UNCHECKED_VOICE_START) {
        return;
    }
    // Track RID<->TG mapping for accepted group grants only: a private grant's eval_ctx->tg is its destination, a radio,
    // never a talkgroup (issue #1041).
    const uint32_t source = p25_grant_policy_source(ev);
    if (!eval_ctx->is_indiv && source != 0U && eval_ctx->tg > 0) {
        p25_ga_add(state, source, (uint16_t)eval_ctx->tg);
    }
}

// @p commit distinguishes an assignment actually being processed from the
// policy-only and voice-start re-evaluations that share this path: only the
// former may spend the one-shot encryption-lockout ledger release, whose
// outcome it carries into grant timing through @p out_eval_ctx.
static int
grant_allowed(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev,
              dsd_tg_policy_decision* out_decision, p25_grant_eval_ctx_t* out_eval_ctx, p25_grant_eval_mode_e commit) {
    p25_grant_eval_ctx_t eval_ctx;
    dsd_tg_policy_decision decision;
    // Filled before every return: the context carries enc_lockout_reprobe into
    // tuning and timing decisions, so a caller must never read stack residue
    // off a rejected grant.
    if (out_eval_ctx) {
        DSD_MEMSET(out_eval_ctx, 0, sizeof(*out_eval_ctx));
    }
    if (!opts || !state || !ev) {
        return 0;
    }

    eval_ctx = p25_grant_eval_ctx_from_event(ev);
    p25_grant_apply_clear_override(opts, state, &eval_ctx);
    p25_grant_apply_crypto_probe(opts, &eval_ctx);
    p25_grant_release_enc_lockout_if_clear(ctx, opts, state, &eval_ctx, commit);
    // Nothing below mutates eval_ctx, so this single copy covers every return
    // that follows.
    if (out_eval_ctx) {
        *out_eval_ctx = eval_ctx;
    }
    if (p25_grant_eval_policy(opts, state, ev, &eval_ctx, &decision) != 0) {
        return 0;
    }

    if (p25_grant_handle_policy_block(ctx, opts, state, &eval_ctx, &decision)) {
        if (out_decision) {
            *out_decision = decision;
        }
        return 0;
    }

    if (!eval_ctx.is_indiv && eval_ctx.enc_override_clear) {
        sm_log(opts, state, "enc-override-clear");
    }
    p25_grant_track_src_tg(state, ev, &eval_ctx, commit);

    if (out_decision) {
        *out_decision = decision;
    }
    return 1;
}

static int
p25_grant_target_id(const p25_sm_event_t* ev, const dsd_tg_policy_decision* decision) {
    if (!ev || !decision) {
        return 0;
    }
    if (decision->target_id > 0) {
        return (int)decision->target_id;
    }
    return ev->is_group ? ev->tg : ev->dst;
}

static int
p25_grant_ota_target_id(const p25_sm_event_t* ev) {
    if (!ev) {
        return 0;
    }
    return ev->is_group ? ev->tg : ev->dst;
}

static int
p25_source_id_known(int src) {
    return src > 0 && p25_source_id_is_subscriber((uint32_t)src);
}

/*
 * Identity provenance (spec 2.19). A call's source, target and kind (group or private) each carry a checked flag, in
 * the slot's assignment (p25_sm_slot_ctx_t.identity_checked) and in the record of its canonical call
 * (p25_sm_slot_ctx_t.published), by one rule:
 *  - the message that names a value sets that field's flag from its own check;
 *  - a later message naming the same value sets the flag when its check passed, and never clears it;
 *  - a message that omits a field (0 or absent) leaves the field and its flag as they are;
 *  - a message naming a different value replaces the field, whose flag takes that message's verdict;
 *  - a message whose source field holds a special address ($FFFFFC-$FFFFFF, p25_source_id_is_subscriber()) names no
 *    radio and is no evidence for one: the source the call keeps for display loses its flag, and a talker inherited
 *    through such a message is never checked (issue #800, fail closed); so is one whose source is not a complete
 *    local address (p25_sm_event_t::source_nonlocal: a home SUID of another or an unknown system, a Phase 1 link
 *    control needing a Source ID Extension), which keeps its value for display but is never checked;
 *  - the flags count only under the reception they were earned under: the whole reception generation
 *    (dsd_state_reception_generation(): the received identity's epoch, every applied trunking retune and every change
 *    of P25 phase; identity_rx_gen, published.rx_gen), so a Phase 2 talker never names a later call after a Phase 1
 *    transmission came between (issue #800, fail closed). A message applied after the generation moved first drops
 *    every flag inherited from the old one, then records the fields it checked itself under the current one
 *    (p25_slot_bind_reception()); every path that reuses a stored flag (a voice start inheriting the assignment's or
 *    the canonical call's talker, target or kind) reads it through p25_sm_verdicts_now(), which gives none earned under
 *    another generation. The one carry is a grant's: it stores its verdicts under the generation its own retune
 *    reached (p25_grant_store_slot_context(), after the tune), so its checked talker carries to the channel it sends
 *    the receiver to, and only there;
 *  - a new call epoch, a release or a reset clears all three.
 * A failed check never sets a flag. A claim carries only the fields the message itself named.
 */
typedef struct {
    uint32_t source;            // 0: not named (also a special address, which names no radio)
    uint32_t target;            // 0: not named
    uint8_t kind;               // dsd_call_kind; DSD_CALL_KIND_UNKNOWN: not named
    uint8_t checked;            // P25_SM_IDENTITY_CHECKED_* verdicts of the message
    uint8_t source_placeholder; // 1: the source field named no local radio (a special address, or source_nonlocal)
    uint8_t home_alone;         // 1: source 0 in a message that named the talker by its home SUID alone
} p25_sm_identity_claim;

/* A source field naming a special address: present, but no radio (p25_source_id_is_subscriber()). */
static uint8_t
p25_source_id_is_placeholder(int src) {
    return (uint8_t)(src > 0 && !p25_source_id_is_subscriber((uint32_t)src));
}

/* The slot's verdicts belong to the reception they were earned under: once the reception generation has moved
 * (another access code, system or site named on the carrier, a retune, a change of P25 phase), every flag the
 * assignment holds is dropped and the assignment is rebound to the current reception, so the message applied next
 * records only what it checked itself. */
static void
p25_slot_bind_reception(p25_sm_slot_ctx_t* slot_ctx, const dsd_state* state) {
    if (state == NULL) {
        return;
    }
    const uint64_t gen = dsd_state_reception_generation(state);
    if (slot_ctx->identity_rx_gen == gen) {
        return;
    }
    slot_ctx->identity_checked = 0U;
    slot_ctx->identity_rx_gen = gen;
}

/* The verdicts @p checked, earned under the reception generation @p rx_gen, as they count now: all of them under the
 * current generation, none under another (or with no state to tell). The one read of a stored verdict. */
static uint8_t
p25_sm_verdicts_now(const dsd_state* state, uint8_t checked, uint64_t rx_gen) {
    if (state == NULL || rx_gen != dsd_state_reception_generation(state)) {
        return 0U;
    }
    return (uint8_t)(checked & P25_SM_IDENTITY_CHECKED_ALL);
}

/* The slot assignment's verdicts as they count now (p25_sm_verdicts_now()). */
static uint8_t
p25_slot_verdicts_now(const p25_sm_slot_ctx_t* slot_ctx, const dsd_state* state) {
    return p25_sm_verdicts_now(state, slot_ctx->identity_checked, slot_ctx->identity_rx_gen);
}

/* The canonical call record's verdicts as they count now (p25_sm_verdicts_now()). */
static uint8_t
p25_published_verdicts_now(const p25_sm_published_identity* published, const dsd_state* state) {
    return p25_sm_verdicts_now(state, published->checked, published->rx_gen);
}

int
p25_sm_suid_home_is_local(const dsd_state* state, uint32_t wacn, uint32_t sysid) {
    return state != NULL && (state->rx_id.valid & DSD_RXID_P25_WACN) != 0U && state->rx_id.p25_wacn == wacn
           && (uint32_t)state->rx_id.p25_sysid == sysid;
}

/* The verdicts @p ev carries for its own fields: never the source's when its source field names no local radio (a
 * special address, or p25_sm_event_t::source_nonlocal). */
static uint8_t
p25_sm_event_verdicts(const p25_sm_event_t* ev) {
    uint8_t checked = (uint8_t)(ev->identity_checked & P25_SM_IDENTITY_CHECKED_ALL);
    if (ev->source_nonlocal || p25_source_id_is_placeholder(ev->src)) {
        checked &= (uint8_t)(P25_SM_IDENTITY_CHECKED_TARGET | P25_SM_IDENTITY_CHECKED_KIND);
    }
    return checked;
}

/* The fields @p claim names with exactly the values @p source, @p target and @p kind; a target only with its kind. */
static uint8_t
p25_sm_claim_names(const p25_sm_identity_claim* claim, uint32_t source, uint32_t target, uint8_t kind) {
    uint8_t named = 0U;
    if (claim->source != 0U && claim->source == source) {
        named |= (uint8_t)P25_SM_IDENTITY_CHECKED_SOURCE;
    }
    if (claim->kind != (uint8_t)DSD_CALL_KIND_UNKNOWN && claim->kind == kind) {
        named |= (uint8_t)P25_SM_IDENTITY_CHECKED_KIND;
        if (claim->target != 0U && claim->target == target) {
            named |= (uint8_t)P25_SM_IDENTITY_CHECKED_TARGET;
        }
    }
    return named;
}

/* The identity @p ev names itself, with its verdicts. */
static p25_sm_identity_claim
p25_sm_event_claim(const p25_sm_event_t* ev) {
    const int target = ev->is_group ? ev->tg : ev->dst;
    const p25_sm_identity_claim claim = {
        .source = p25_source_id_known(ev->src) ? (uint32_t)ev->src : 0U,
        .target = target > 0 ? (uint32_t)target : 0U,
        .kind = (uint8_t)(ev->is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE),
        .checked = p25_sm_event_verdicts(ev),
        .source_placeholder = (uint8_t)(p25_source_id_is_placeholder(ev->src) || ev->source_nonlocal),
        .home_alone = (uint8_t)(ev->source_nonlocal && ev->src == 0),
    };
    return claim;
}

/* The identity the slot's assignment holds, with its verdicts as they count now (p25_slot_verdicts_now()). */
static p25_sm_identity_claim
p25_sm_slot_claim(const p25_sm_slot_ctx_t* slot_ctx, const dsd_state* state) {
    const int target = slot_ctx->is_group ? slot_ctx->ota_tg : slot_ctx->dst;
    const p25_sm_identity_claim claim = {
        .source = p25_source_id_known(slot_ctx->src) ? (uint32_t)slot_ctx->src : 0U,
        .target = target > 0 ? (uint32_t)target : 0U,
        .kind = (uint8_t)(slot_ctx->is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE),
        .checked = p25_slot_verdicts_now(slot_ctx, state),
    };
    return claim;
}

/* The flags @p checked keeps after a message naming @p claim: a special address in its source field takes the source's
 * flag away. */
static uint8_t
p25_sm_claim_withdraws(const p25_sm_identity_claim* claim, uint8_t checked) {
    if (claim->source_placeholder) {
        checked &= (uint8_t)(P25_SM_IDENTITY_CHECKED_TARGET | P25_SM_IDENTITY_CHECKED_KIND);
    }
    return checked;
}

/* A message naming @p claim whose source check passed names the assignment's last checked talker
 * (p25_sm_slot_ctx_t::checked_src). */
static void
p25_slot_note_checked_talker(p25_sm_slot_ctx_t* slot_ctx, const p25_sm_identity_claim* claim) {
    if (claim->source != 0U && (claim->checked & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U) {
        slot_ctx->checked_src = claim->source;
    }
}

/* A message naming @p claim leaves the slot's assignment as it is: each field it names with the assignment's own
 * value gains the message's verdict, and no flag is cleared but the source's by a special address. Applied under the
 * current reception (p25_slot_bind_reception()). */
static void
p25_slot_promote_identity(p25_sm_slot_ctx_t* slot_ctx, const dsd_state* state, const p25_sm_identity_claim* claim) {
    p25_slot_bind_reception(slot_ctx, state);
    const p25_sm_identity_claim held = p25_sm_slot_claim(slot_ctx, state);
    const uint8_t named = p25_sm_claim_names(claim, held.source, held.target, held.kind);
    slot_ctx->identity_checked =
        p25_sm_claim_withdraws(claim, (uint8_t)((p25_slot_verdicts_now(slot_ctx, state) | (claim->checked & named))
                                                & P25_SM_IDENTITY_CHECKED_ALL));
    p25_slot_note_checked_talker(slot_ctx, claim);
}

/* A message naming @p claim about the call the slot's assignment already holds (a repeated grant): each field it names
 * with the assignment's own value gains the message's verdict, and each field it names with another value takes that
 * value with the message's verdict alone, the earlier value's flag never carried over. A target goes with its kind. A
 * special address in the source field takes the source's flag away. Applied under the current reception
 * (p25_slot_bind_reception()). */
static void
p25_slot_apply_identity_claim(p25_sm_slot_ctx_t* slot_ctx, const dsd_state* state, const p25_sm_identity_claim* claim) {
    p25_slot_bind_reception(slot_ctx, state);
    const p25_sm_identity_claim held = p25_sm_slot_claim(slot_ctx, state);
    const uint8_t named = p25_sm_claim_names(claim, held.source, held.target, held.kind);
    uint8_t checked =
        (uint8_t)((p25_slot_verdicts_now(slot_ctx, state) | (claim->checked & named)) & P25_SM_IDENTITY_CHECKED_ALL);
    if (claim->source != 0U && (named & P25_SM_IDENTITY_CHECKED_SOURCE) == 0U) {
        slot_ctx->src = (int)claim->source;
        checked = (uint8_t)((checked & (P25_SM_IDENTITY_CHECKED_TARGET | P25_SM_IDENTITY_CHECKED_KIND))
                            | (claim->checked & P25_SM_IDENTITY_CHECKED_SOURCE));
    }
    const int kind_named = claim->kind != (uint8_t)DSD_CALL_KIND_UNKNOWN;
    const int kind_changed = kind_named && (named & P25_SM_IDENTITY_CHECKED_KIND) == 0U;
    const int target_changed = kind_named && claim->target != 0U && (named & P25_SM_IDENTITY_CHECKED_TARGET) == 0U;
    if (kind_changed || target_changed) {
        const int is_group = claim->kind == (uint8_t)DSD_CALL_KIND_GROUP_VOICE;
        slot_ctx->is_group = is_group ? 1 : 0;
        slot_ctx->ota_tg = is_group ? (int)claim->target : 0;
        slot_ctx->dst = is_group ? 0 : (int)claim->target;
        /* A kind whose target the message left out has no target: nothing of the old one carries over. */
        checked =
            (uint8_t)((checked & P25_SM_IDENTITY_CHECKED_SOURCE) | (claim->checked & P25_SM_IDENTITY_CHECKED_KIND));
        if (claim->target != 0U) {
            checked |= (uint8_t)(claim->checked & P25_SM_IDENTITY_CHECKED_TARGET);
        }
        /* Another call: a source the message left out is unknown, never the earlier call's talker (issue #1041). */
        slot_ctx->source_absent = 0U; // another call: no longer the telephone call
        if (claim->source == 0U) {
            slot_ctx->src = 0;
            slot_ctx->checked_src = 0U;
            slot_ctx->judged_src = 0U;
            checked &= (uint8_t)(P25_SM_IDENTITY_CHECKED_TARGET | P25_SM_IDENTITY_CHECKED_KIND);
        }
    }
    slot_ctx->identity_checked = p25_sm_claim_withdraws(claim, checked);
    p25_slot_note_checked_talker(slot_ctx, claim);
}

/* A voice user observing the slot's call names who is talking now. Within the assignment it describes (the same kind
 * and target) it applies to the assignment as a repeated grant does (p25_slot_apply_identity_claim()): a talker it names
 * replaces the assignment's, with its own verdict, so a later source-less voice start inherits the latest talker, never
 * the grant's. One naming another kind or target is not the assignment's call: the assignment's source no longer names
 * who is talking on the slot, and is dropped with its flag. */
static void
p25_slot_note_voice_user(p25_sm_slot_ctx_t* slot_ctx, const dsd_state* state, const p25_sm_identity_claim* claim) {
    const p25_sm_identity_claim held = p25_sm_slot_claim(slot_ctx, state);
    const uint8_t same_call = (uint8_t)(P25_SM_IDENTITY_CHECKED_TARGET | P25_SM_IDENTITY_CHECKED_KIND);
    if (held.target != 0U
        && (p25_sm_claim_names(claim, held.source, held.target, held.kind) & same_call) == same_call) {
        p25_slot_apply_identity_claim(slot_ctx, state, claim);
        return;
    }
    slot_ctx->src = 0;
    slot_ctx->identity_checked &= 0xFEU /* ~P25_SM_IDENTITY_CHECKED_SOURCE */;
}

/* A message naming @p claim that withdraws the talker of slot @p slot's call @p call (a placeholder in its source
 * field) takes the talker's live position off the line: the call may keep its address for display, but someone else
 * talks. Not one that named the talker by its home alone when that home was named with the call's own address: the same
 * radio. */
static void
p25_sm_withdraw_live_position(dsd_state* state, int slot, const p25_sm_identity_claim* claim,
                              const dsd_call_snapshot* call) {
    const int same_radio = claim->home_alone && call->source_home.valid != 0U && call->ota_source_id != 0U
                           && (uint64_t)call->source_home.source == call->ota_source_id;
    if (claim->source_placeholder && !same_radio) {
        dsd_p25_live_position_clear(&state->p25_live_position[slot]);
        dsd_p25_l3h_alias_forget_talker(state, (uint8_t)slot);
    }
}

/* Brings the record @p rec of the slot's canonical call up to date after a message naming @p claim. The record takes
 * the call's current source, target and kind, its epoch and protocol, and the reception generation; a field keeps its
 * flag only within the same epoch, under the same reception generation and with the same value (the source's not past
 * a special address in the message's source field), and gains the message's verdict where the message named the value
 * the call now holds. A call that is not ACTIVE leaves no record. */
static void
p25_sm_merge_published_identity(p25_sm_published_identity* rec, dsd_state* state, int slot,
                                const p25_sm_identity_claim* claim) {
    dsd_call_snapshot call;
    const int call_held = dsd_call_state_get(state, (uint8_t)slot, &call) > 0;
    if (call_held) {
        p25_sm_withdraw_live_position(state, slot, claim, &call);
    }
    if (!call_held || call.phase != DSD_CALL_PHASE_ACTIVE || call.ota_source_id > UINT32_MAX
        || call.ota_target_id > UINT32_MAX) {
        DSD_MEMSET(rec, 0, sizeof(*rec));
        /* A message that withdraws or contradicts the source of the call the slot retains (hangtime) takes the verdict
           mirrored on that call away too; anything else leaves it, so an alias completed in hangtime is still learned. */
        if (call_held && (claim->source_placeholder || (claim->source != 0U && claim->source != call.ota_source_id))) {
            (void)dsd_call_state_note_source_verdict(state, (uint8_t)slot, call.epoch, 0U, 0,
                                                     dsd_state_reception_generation(state));
        }
        return;
    }
    const uint32_t source = (uint32_t)call.ota_source_id;
    const uint32_t target = (uint32_t)call.ota_target_id;
    const uint8_t kind = (uint8_t)call.kind;
    uint8_t kept = 0U;
    /* A flag earned under another reception (another access code or system named since, or a retune or a change of P25
       phase: another reception generation, issue #800, fail closed) is not this one's. */
    const uint64_t gen = dsd_state_reception_generation(state);
    if (rec->epoch == call.epoch && rec->rx_gen == gen) {
        const p25_sm_identity_claim held = {.source = rec->source, .target = rec->target, .kind = rec->kind};
        kept = p25_sm_claim_withdraws(
            claim, (uint8_t)(p25_published_verdicts_now(rec, state) & p25_sm_claim_names(&held, source, target, kind)));
    }
    rec->epoch = call.epoch;
    rec->source = source;
    rec->target = target;
    rec->rx_gen = gen;
    rec->protocol = call.protocol;
    rec->kind = kind;
    rec->is_group = (uint8_t)(call.kind == DSD_CALL_KIND_GROUP_VOICE);
    rec->checked = (uint8_t)((kept | (claim->checked & p25_sm_claim_names(claim, source, target, kind)))
                             & P25_SM_IDENTITY_CHECKED_ALL);
    /* The call carries the source verdict for the alias learners (dsd_call_state_source_learnable()). */
    (void)dsd_call_state_note_source_verdict(state, (uint8_t)slot, call.epoch, source,
                                             (rec->checked & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U, gen);
}

static void
p25_stale_regrant_guard_clear(p25_sm_recent_call_end_t* guard) {
    if (!guard) {
        return;
    }
    DSD_MEMSET(guard, 0, sizeof(*guard));
    guard->slot = -1;
}

static int
p25_stale_regrant_guard_slot_eligible(const p25_sm_slot_ctx_t* slot_ctx, int target) {
    return slot_ctx && !slot_ctx->data_call && slot_ctx->last_end_m > 0.0 && slot_ctx->freq_hz > 0 && target > 0;
}

static int
p25_stale_regrant_guard_same_epoch(const p25_sm_recent_call_end_t* guard, const p25_sm_slot_ctx_t* slot_ctx, int slot,
                                   int target) {
    return guard && slot_ctx && guard->valid && guard->freq_hz == slot_ctx->freq_hz && guard->slot == slot
           && guard->target == target && guard->src == slot_ctx->last_end_src
           && guard->is_group == (slot_ctx->is_group ? 1 : 0);
}

static int
p25_stale_regrant_guard_arm(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, int slot) {
    if (!ctx || slot < 0 || slot > 1) {
        return 0;
    }

    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    const int target = slot_ctx->is_group ? slot_ctx->last_end_tg : slot_ctx->dst;
    if (!p25_stale_regrant_guard_slot_eligible(slot_ctx, target)) {
        return 0;
    }

    p25_sm_recent_call_end_t* guard = &ctx->recent_call_ends[slot];
    if (p25_stale_regrant_guard_same_epoch(guard, slot_ctx, slot, target)) {
        // Repeated terminators describe the same completed epoch. Preserve the
        // original boundary so they cannot extend the validation window.
        return 1;
    }
    guard->end_m = dsd_decode_now_mono_s();
    // No CC assignment has been observed since returning from the VC yet. A
    // zero last-match timestamp makes the first ambiguous update eligible for
    // quarantine even when CC reacquisition itself took longer than quiet_s.
    guard->last_match_m = 0.0;
    guard->freq_hz = slot_ctx->freq_hz;
    guard->slot = slot;
    guard->target = target;
    guard->src = slot_ctx->last_end_src;
    guard->is_group = slot_ctx->is_group ? 1 : 0;
    guard->probe_attempted = 0;
    guard->valid = 1;
    p25_sm_diagf(opts, state, ctx, "grant_stale_guard_arm",
                 "freq=%ld slot=%d target=%d src=%d group=%d quiet=%.3f probe_after=%.3f max_age=%.3f", guard->freq_hz,
                 guard->slot, guard->target, guard->src, guard->is_group, P25_STALE_REGRANT_QUIET_S,
                 P25_STALE_REGRANT_PROBE_DELAY_S, P25_STALE_REGRANT_MAX_AGE_S);
    return 1;
}

static int
p25_stale_regrant_identity_matches(const p25_sm_recent_call_end_t* guard, const p25_sm_event_t* ev, long freq,
                                   int slot) {
    if (!guard || !ev) {
        return 0;
    }
    const int is_group = ev->is_group ? 1 : 0;
    const int target = p25_grant_ota_target_id(ev);
    return freq == guard->freq_hz && slot == guard->slot && is_group == guard->is_group && target == guard->target;
}

static int
p25_stale_regrant_has_new_source(const p25_sm_recent_call_end_t* guard, const p25_sm_event_t* ev) {
    return guard && ev && p25_source_id_known(guard->src) && p25_source_id_known(ev->src) && ev->src != guard->src;
}

static int
p25_stale_regrant_clear_for_new_epoch(const p25_sm_ctx_t* ctx, p25_sm_recent_call_end_t* guard, dsd_opts* opts,
                                      const dsd_state* state, const p25_sm_event_t* ev, long freq, int slot, int target,
                                      double age_s) {
    // A grant/assignment is a new call epoch. Updates describe continuing
    // assignments and can be indistinguishable from stale post-END traffic.
    if (ev->grant_provenance == P25_SM_GRANT_PROVENANCE_ASSIGNMENT) {
        p25_sm_diagf(opts, state, ctx, "grant_stale_guard_clear",
                     "reason=authoritative-assignment freq=%ld slot=%d target=%d src=%d age=%.3f", freq, slot, target,
                     ev->src, age_s);
        p25_stale_regrant_guard_clear(guard);
        return 1;
    }

    // When both grants identify their source, a changed RID proves this is a
    // new call even though the system reused the same TG, carrier, and slot.
    if (p25_stale_regrant_has_new_source(guard, ev)) {
        p25_sm_diagf(opts, state, ctx, "grant_stale_guard_clear",
                     "reason=new-source freq=%ld slot=%d target=%d old_src=%d new_src=%d age=%.3f", freq, slot, target,
                     guard->src, ev->src, age_s);
        p25_stale_regrant_guard_clear(guard);
        return 1;
    }

    return 0;
}

static int
p25_stale_regrant_update_blocked(const p25_sm_ctx_t* ctx, p25_sm_recent_call_end_t* guard, dsd_opts* opts,
                                 dsd_state* state, const p25_sm_event_t* ev, long freq, int slot, double age_s,
                                 double now_m, int* out_probe) {
    const int is_group = ev->is_group ? 1 : 0;
    const int target = p25_grant_ota_target_id(ev);
    // Bound the quarantine even if a system emits ambiguous assignments
    // continuously. This avoids starving a later legitimate call whose grant
    // happens to omit a source identifier.
    if (age_s >= P25_STALE_REGRANT_MAX_AGE_S) {
        p25_sm_diagf(opts, state, ctx, "grant_stale_guard_clear",
                     "reason=max-age freq=%ld ended_slot=%d slot=%d target=%d src=%d age=%.3f", freq, guard->slot, slot,
                     target, ev->src, age_s);
        p25_stale_regrant_guard_clear(guard);
        return 0;
    }

    const double quiet_s = guard->last_match_m > 0.0 ? now_m - guard->last_match_m : 0.0;
    if (quiet_s < 0.0) {
        p25_stale_regrant_guard_clear(guard);
        return 0;
    }

    // A matching assignment after a full observed quiet interval is eligible
    // again. Continuous source-less Motorola updates refresh this timestamp;
    // the independent maximum-age bound above prevents indefinite starvation.
    if (quiet_s >= P25_STALE_REGRANT_QUIET_S) {
        p25_sm_diagf(opts, state, ctx, "grant_stale_guard_clear",
                     "reason=quiet-gap freq=%ld slot=%d target=%d src=%d age=%.3f quiet=%.3f", freq, slot, target,
                     ev->src, age_s, quiet_s);
        p25_stale_regrant_guard_clear(guard);
        return 0;
    }

    // A live follow-up may be represented only by the same source-less update
    // sequence when its initial assignment was missed during the CC return.
    // Permit one validation tune after a short hold. If it produces no voice,
    // keep the identity quarantine active so later updates cannot loop tunes.
    // Observing the update is immediate; spending the probe waits for the grant to be accepted
    // (p25_grant_start_stale_regrant_probe()), so a grant refused later -- a preemption still in its dwell -- keeps it.
    if (age_s >= P25_STALE_REGRANT_PROBE_DELAY_S && !guard->probe_attempted) {
        guard->last_match_m = now_m;
        if (out_probe) {
            *out_probe = 1;
        }
        p25_sm_diagf(opts, state, ctx, "grant_stale_probe",
                     "ch=0x%04X freq=%ld slot=%d target=%d src=%d provenance=%s age=%.3f quiet=%.3f",
                     ev->channel & 0xFFFF, freq, slot, target, ev->src, p25_grant_provenance_name(ev->grant_provenance),
                     age_s, quiet_s);
        return 0;
    }

    p25_sm_diagf(opts, state, ctx, "grant_stale_skip",
                 "ch=0x%04X freq=%ld ended_slot=%d slot=%d target=%d src=%d group=%d provenance=%s age=%.3f "
                 "quiet=%.3f remaining=%.3f probe_attempted=%d",
                 ev->channel & 0xFFFF, freq, guard->slot, slot, target, ev->src, is_group,
                 p25_grant_provenance_name(ev->grant_provenance), age_s, quiet_s, P25_STALE_REGRANT_QUIET_S - quiet_s,
                 guard->probe_attempted);
    guard->last_match_m = now_m;
    sm_log(opts, state, "grant-stale-skip");
    return 1;
}

static int
p25_grant_stale_regrant_blocked(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev,
                                long freq, int slot, int data_call, double now_m, int* out_probe) {
    if (out_probe) {
        *out_probe = 0;
    }
    if (!ctx || !ev || data_call || slot < 0 || slot > 1) {
        return 0;
    }

    p25_sm_recent_call_end_t* guard = &ctx->recent_call_ends[slot];
    if (!guard->valid || !p25_stale_regrant_identity_matches(guard, ev, freq, slot)) {
        return 0;
    }

    const double age_s = now_m - guard->end_m;
    if (guard->end_m <= 0.0 || age_s < 0.0) {
        p25_stale_regrant_guard_clear(guard);
        return 0;
    }

    const int target = p25_grant_ota_target_id(ev);
    if (p25_stale_regrant_clear_for_new_epoch(ctx, guard, opts, state, ev, freq, slot, target, age_s)) {
        return 0;
    }

    return p25_stale_regrant_update_blocked(ctx, guard, opts, state, ev, freq, slot, age_s, now_m, out_probe);
}

/* A call's route for the policy's active-call ledger. Its target is the over-the-air one (a patched call's supergroup,
 * never the member its resolution chose), so the ledger holds a patch as one call whichever member judges it. */
static void
p25_grant_fill_route(dsd_tg_policy_call_route* route, const p25_sm_event_t* ev, long freq, int slot, int needs_retune,
                     int ota_target) {
    if (!route || !ev) {
        return;
    }
    DSD_MEMSET(route, 0, sizeof(*route));
    route->target_id = (uint32_t)ota_target;
    route->source_id = p25_grant_policy_source(ev);
    route->freq_hz = freq;
    route->channel = ev->channel;
    route->slot = slot;
    route->requires_tuner_retune = needs_retune;
}

/* Nothing the slot followed stands closed any more (p25_sm_closed_tx_t). */
static void
p25_closed_tx_clear(p25_sm_slot_ctx_t* slot_ctx) {
    if (slot_ctx->closed_tx.valid) {
        DSD_MEMSET(&slot_ctx->closed_tx, 0, sizeof(slot_ctx->closed_tx));
    }
}

/* Whether a voice assignment on the slot is still awaiting the voice its wait (acquire_since_m) began for: no voice
 * start or stop has ended that wait. */
static int
p25_slot_awaiting_voice(const p25_sm_slot_ctx_t* slot_ctx) {
    return slot_ctx->grant_active && !slot_ctx->data_call && !slot_ctx->voice_active && slot_ctx->acquire_since_m > 0.0
           && !slot_ctx->acquire_ended;
}

/* Whether the slot's followed conversation lapsed: its last transmission ended no earlier than the follow began and
 * nothing followed it for a whole hangtime (@p lapse_s), while a companion slot kept the carrier. */
static int
p25_slot_follow_lapsed(const p25_sm_slot_ctx_t* slot_ctx, double lapse_s, double now_m) {
    // The stop must postdate the slot's latest start: a conversation that resumed within its hangtime has not lapsed
    // because an older stop is far behind. A stop at the follow's own clock reading is an ending too: an assignment,
    // its voice and its end can share one decode-clock reading. A grant accepted within the hangtime whose voice is
    // still awaited continues the conversation: its repeats past the hangtime are no new call.
    return !slot_ctx->voice_active && !p25_slot_awaiting_voice(slot_ctx) && slot_ctx->last_stop_m > 0.0
           && slot_ctx->last_stop_m >= slot_ctx->followed_since_m && slot_ctx->last_stop_m >= slot_ctx->last_start_m
           && now_m - slot_ctx->last_stop_m >= lapse_s;
}

/* The over-the-air target of the slot's call: its talkgroup (a patched call's supergroup) or its destination radio.
 * Follow, dwell, duplicate and moved-slot matching key on it, never on the policy target a patch resolution chose. */
static int
p25_slot_ota_target(const p25_sm_slot_ctx_t* slot_ctx) {
    return slot_ctx->is_group ? slot_ctx->ota_tg : slot_ctx->dst;
}

/* Stamp when the slot began following this call (@p ota_target, the over-the-air target): a repeat or re-grant of the
 * same call on the same carrier within its conversation keeps the stamp, whichever member a patch resolution chose;
 * another call, or the same talkgroup again after the conversation lapsed, restarts it. Preemption dwell runs from
 * it. */
static void
p25_slot_note_follow(p25_sm_slot_ctx_t* slot_ctx, int ota_target, int is_group, long freq, double lapse_s,
                     double now_m) {
    is_group = is_group ? 1 : 0;
    if (slot_ctx->followed_since_m > 0.0 && slot_ctx->followed_target == ota_target
        && slot_ctx->followed_is_group == is_group && slot_ctx->followed_freq_hz == freq
        && !p25_slot_follow_lapsed(slot_ctx, lapse_s, now_m)) {
        return;
    }
    slot_ctx->followed_since_m = now_m;
    slot_ctx->followed_target = ota_target;
    slot_ctx->followed_is_group = is_group;
    slot_ctx->followed_freq_hz = freq;
}

/* A call accepted on logical slot @p slot after the slot's conversation lapsed is a new conversation: it is followed
 * from now. */
static void
p25_slot_forget_lapsed_follow(p25_sm_ctx_t* ctx, const dsd_state* state, int slot, double now_m) {
    if (slot >= 0 && slot <= 1
        && p25_slot_follow_lapsed(&ctx->slots[slot], p25_sm_effective_hangtime(state, ctx->config.hangtime_s), now_m)) {
        ctx->slots[slot].followed_since_m = now_m;
        p25_closed_tx_clear(&ctx->slots[slot]);
    }
}

static double
p25_slot_followed_since(const p25_sm_slot_ctx_t* slot_ctx, double now_m) {
    return slot_ctx->followed_since_m > 0.0 ? slot_ctx->followed_since_m : now_m;
}

/* The follow time of logical slot @p slot, or @p now_m when it names none. */
static double
p25_ctx_followed_since(const p25_sm_ctx_t* ctx, int slot, double now_m) {
    return (slot >= 0 && slot <= 1) ? p25_slot_followed_since(&ctx->slots[slot], now_m) : now_m;
}

static int
p25_grant_candidate_displaces_active(const p25_sm_ctx_t* ctx, const dsd_state* state,
                                     const dsd_tg_policy_call_route* route) {
    if (!ctx || !state || !route) {
        return 0;
    }
    if (route->requires_tuner_retune) {
        return 1;
    }
    if (route->slot == -1) {
        return (ctx->slots[0].voice_active || ctx->slots[1].voice_active || state->p25_p2_audio_allowed[0]
                || state->p25_p2_audio_allowed[1])
                   ? 1
                   : 0;
    }
    if (route->slot >= 0 && route->slot <= 1) {
        const p25_sm_slot_ctx_t* active_slot = &ctx->slots[route->slot];
        if (active_slot->voice_active || active_slot->last_active_m > 0.0 || state->p25_p2_audio_allowed[route->slot]) {
            return 1;
        }
    }
    return 0;
}

/* Tell the policy what the SM holds on its carrier right before asking whether a candidate may displace it: every
 * assigned slot, by its over-the-air target with the decision it is held by now (a patched call re-resolved), with the
 * time the SM began following that call. A transmission's end clears
 * its record while hangtime keeps the carrier, and a group list reload may have replaced the records; without this a
 * held conversation could never be outranked, or would restart its dwell. */
static int p25_voice_slot_epoch_active(const p25_sm_slot_ctx_t* slot_ctx);
static int p25_voice_slot_assignment_pending(const p25_sm_slot_ctx_t* slot_ctx);

/* Whether a TDMA slot still holds its call: live voice, an assignment awaiting its first voice, or the gap after its
 * transmission within the hangtime. A slot whose call ended longer ago than that keeps its assignment while the
 * companion slot goes on, but holds nothing a candidate must outrank. */
static int
p25_grant_slot_holds_call(const p25_sm_ctx_t* ctx, const dsd_state* state, const p25_sm_slot_ctx_t* slot_ctx,
                          double now_m) {
    if (p25_voice_slot_epoch_active(slot_ctx)) {
        return 1;
    }
    // An assignment awaiting its voice holds the slot for the acquisition window only: one that never produced voice
    // (a stale-regrant probe, say) must not shield the companion's call once the window has passed. The window runs
    // from when the wait began, so repeats of a grant whose voice never comes cannot renew it; the wait's own state,
    // not the order of clock readings, says it is outstanding. A data assignment produces no voice; its repeats are
    // what show it is still live.
    if (slot_ctx->data_call) {
        if (p25_voice_slot_assignment_pending(slot_ctx) && slot_ctx->last_grant_m > 0.0
            && now_m - slot_ctx->last_grant_m < ctx->config.grant_timeout_s) {
            return 1;
        }
    } else if (p25_slot_awaiting_voice(slot_ctx) && now_m - slot_ctx->acquire_since_m < ctx->config.grant_timeout_s) {
        return 1;
    }
    return slot_ctx->last_stop_m > 0.0 && now_m >= slot_ctx->last_stop_m
           && (now_m - slot_ctx->last_stop_m) < p25_sm_effective_hangtime(state, ctx->config.hangtime_s);
}

/* A held call no candidate in its patch may be followed by: any preempting candidate outranks it (talkgroup
 * priorities are 0..100). Dwell and cooldown still apply. */
#define P25_HELD_UNPROTECTED_PRIORITY (-1)

/* Whether the slot's group call is judged through the patch resolver: its supergroup is a live patch's, or an earlier
 * resolution left it on a member. Every other call keeps the policy target it was admitted with, and no evaluation is
 * spent on it. */
static int
p25_slot_is_patched(const dsd_state* state, const p25_sm_slot_ctx_t* slot_ctx) {
    return slot_ctx->grant_active && slot_ctx->is_group && slot_ctx->ota_tg > 0
           && (slot_ctx->target_id != slot_ctx->ota_tg || dsd_p25_patch_sg_live(state, (uint32_t)slot_ctx->ota_tg));
}

/* Point logical slot @p slot's call at policy target @p target in place: the slot, the carrier's talkgroup when it
 * named the old target, and the slot's ACTIVE canonical call of the same over-the-air target. No boundary: the
 * received identity and service options, the epoch, the follow time and the crypto stay. */
static void
p25_slot_set_policy_target(p25_sm_ctx_t* ctx, dsd_state* state, int slot, int target) {
    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (target <= 0 || slot_ctx->target_id == target) {
        return;
    }
    if (ctx->vc_tg == slot_ctx->target_id) {
        ctx->vc_tg = target;
    }
    slot_ctx->target_id = target;
    slot_ctx->tg = target;
    const int ota_target = p25_slot_ota_target(slot_ctx);
    dsd_call_snapshot call;
    if (state && ota_target > 0 && dsd_call_state_get(state, (uint8_t)slot, &call) > 0
        && call.phase == DSD_CALL_PHASE_ACTIVE && DSD_SYNC_IS_P25(call.protocol)
        && call.ota_target_id == (uint64_t)(uint32_t)ota_target) {
        (void)dsd_call_state_update_policy_target(state, (uint8_t)slot, call.epoch, (uint64_t)(uint32_t)target);
    }
}

/* Re-resolve logical slot @p slot's patched group call for admission. When a candidate may be followed the slot is
 * re-pointed at the winner and @p out is its decision; when none may (a final block on the supergroup, every listened
 * member gone) the stored target stays for the media gates to resolve on their own, and @p out carries no priority
 * protection. Returns 0, leaving @p out untouched, when the slot's call is not patched. */
static int
p25_slot_resolve_patch(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int slot,
                       dsd_tg_policy_decision* out) {
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (!p25_slot_is_patched(state, slot_ctx)) {
        return 0;
    }
    dsd_p25_patch_resolution resolution;
    (void)dsd_p25_patch_resolve(opts, state, (uint32_t)slot_ctx->ota_tg,
                                (uint32_t)(slot_ctx->src > 0 ? slot_ctx->src : 0), 0, slot_ctx->data_call,
                                DSD_P25_PATCH_RESOLVE_ADMIT, NULL, NULL, &resolution);
    *out = resolution.decision;
    if (!resolution.eligible) {
        out->priority = P25_HELD_UNPROTECTED_PRIORITY;
        return 1;
    }
    p25_slot_set_policy_target(ctx, state, slot, (int)resolution.policy_target);
    return 1;
}

/* Whether slot @p s of the carrier is a call the SM holds and describes to preemption. */
static int
p25_grant_slot_is_held(const p25_sm_ctx_t* ctx, const dsd_state* state, int s, double now_m) {
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[s];
    return slot_ctx->grant_active && slot_ctx->target_id > 0 && slot_ctx->freq_hz == ctx->vc_freq_hz
           && (!ctx->vc_is_tdma || p25_grant_slot_holds_call(ctx, state, slot_ctx, now_m));
}

/* Describe held slot @p s to the ledger: by its over-the-air target, with the decision it is held by now (a patched
 * call re-resolved; any other call by the target it was admitted with). */
static void
p25_grant_describe_held_slot(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int s, double now_m) {
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[s];
    const uint32_t src = (uint32_t)(slot_ctx->src > 0 ? slot_ctx->src : 0);
    dsd_tg_policy_decision held;
    if (!p25_slot_resolve_patch(ctx, opts, state, s, &held)) {
        const int evaluated =
            slot_ctx->is_group ? dsd_tg_policy_evaluate_group_call(opts, state, (uint32_t)slot_ctx->target_id, src, 0,
                                                                   slot_ctx->data_call, &held)
                               : dsd_tg_policy_evaluate_private_grant(opts, state, src, (uint32_t)slot_ctx->target_id,
                                                                      0, slot_ctx->data_call, &held);
        if (evaluated != 0) {
            return;
        }
    }
    dsd_tg_policy_call_route route;
    DSD_MEMSET(&route, 0, sizeof(route));
    route.target_id = (uint32_t)p25_slot_ota_target(slot_ctx);
    route.source_id = src;
    route.freq_hz = slot_ctx->freq_hz;
    route.channel = slot_ctx->channel;
    route.slot = ctx->vc_is_tdma ? s : -1;
    (void)dsd_tg_policy_describe_followed_call(state, &route, &held, p25_slot_followed_since(slot_ctx, now_m), now_m);
}

static void
p25_grant_describe_held_calls(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, double now_m) {
    const int slots = ctx->vc_is_tdma ? 2 : 1;
    for (int s = 0; s < slots; s++) {
        if (!p25_grant_slot_is_held(ctx, state, s, now_m)) {
            if (ctx->vc_is_tdma) {
                (void)dsd_tg_policy_clear_active_call(state, s);
            }
            continue;
        }
        p25_grant_describe_held_slot(ctx, opts, state, s, now_m);
    }
}

/* A followed patched call on logical slot @p slot is re-resolved on its events (an unchanged voice identity, the SM
 * tick): a member re-selected since (an edit, a member deleted or expired, a Hold, a final block on the supergroup)
 * judges it, and the ledger takes the priority the patch is held by. Nothing else is touched. */
static void
p25_slot_refresh_patch(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int slot, double now_m) {
    if (slot >= 0 && slot <= 1 && p25_slot_is_patched(state, &ctx->slots[slot])
        && p25_grant_slot_is_held(ctx, state, slot, now_m)) {
        p25_grant_describe_held_slot(ctx, opts, state, slot, now_m);
    }
}

/* Returns 1 when the grant may proceed (nothing displaced, or the displaced call was released for it) and 0 when it
 * is refused. @p out_preempted is set when the carrier was released for the candidate, so the caller commits the
 * takeover's cooldown once the candidate is acquired. */
static int
p25_grant_preempt_active_call_if_needed(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state,
                                        const dsd_tg_policy_call_route* route, const dsd_tg_policy_decision* decision,
                                        double now_m, int* out_preempted) {
    *out_preempted = 0;
    if (!ctx || !opts || !state || !route || !decision || ctx->state != P25_SM_TUNED) {
        return 1;
    }
    if (!p25_grant_candidate_displaces_active(ctx, state, route)) {
        return 1;
    }
    if (!decision->preempt_requested) {
        log_preempt_decision(ctx, opts, state, route, decision, "preempt-flag-off", 0);
        sm_log(opts, state, "grant-preempt-flag-off");
        return 0;
    }
    p25_grant_describe_held_calls(ctx, opts, state, now_m);
    if (!dsd_tg_policy_should_preempt(opts, state, route, decision, now_m)) {
        log_preempt_decision(ctx, opts, state, route, decision, "policy-reject", 0);
        sm_log(opts, state, "grant-preempt-reject");
        return 0;
    }
    log_preempt_decision(ctx, opts, state, route, decision, "policy-allow", 1);
    sm_log(opts, state, "grant-preempt-accept");
    // A return to the CC that fails or defers arms the force-release latch, and the next tick would drop the held
    // call for a candidate this grant never acquired. A refused preemption keeps the held call: the latch goes back
    // to what it was, and a later repeat of the candidate retries.
    const int prior_force_release = state->p25_sm_force_release;
    const int prior_forced_slot = ctx->forced_release_slot;
    if (!do_release(ctx, opts, state, "grant-preempt", 0)) {
        state->p25_sm_force_release = prior_force_release;
        ctx->forced_release_slot = prior_forced_slot;
        p25_sm_diagf(opts, state, ctx, "grant_preempt_release_refused", "target=%u freq=%ld", route->target_id,
                     route->freq_hz);
        return 0;
    }
    *out_preempted = 1;
    return 1;
}

static void
p25_sm_clear_one_slot_activity(p25_sm_ctx_t* ctx, int slot) {
    if (!ctx || slot < 0 || slot > 1) {
        return;
    }
    p25_ptt_marker_invalidate(ctx, slot);
    ctx->slots[slot].voice_active = 0;
    ctx->slots[slot].last_active_m = 0.0;
    ctx->slots[slot].last_start_m = 0.0;
    ctx->slots[slot].last_stop_m = 0.0;
    p25_closed_tx_clear(&ctx->slots[slot]);
}

#ifdef USE_RADIO
static void
p25_sm_clear_slot_activity(p25_sm_ctx_t* ctx) {
    p25_sm_clear_one_slot_activity(ctx, 0);
    p25_sm_clear_one_slot_activity(ctx, 1);
}
#endif

static void
p25_grant_clear_one_slot_state(p25_sm_ctx_t* ctx, int slot) {
    if (!ctx || slot < 0 || slot > 1) {
        return;
    }
    // An assignment still awaiting its first voice keeps the start of that wait through a clear: an assignment-form
    // repeat is replaced through here, and must not renew how long a voiceless assignment holds the slot. A new follow
    // restarts the wait (p25_slot_note_grant()).
    const p25_sm_slot_ctx_t* cleared = &ctx->slots[slot];
    const int still_awaited =
        cleared->grant_active && !cleared->voice_active && cleared->acquire_since_m > 0.0 && !cleared->acquire_ended;
    if (!still_awaited) {
        ctx->slots[slot].acquire_since_m = 0.0;
        ctx->slots[slot].acquire_ended = 0;
    }
    p25_sm_clear_one_slot_activity(ctx, slot);
    ctx->slots[slot].algid = 0;
    ctx->slots[slot].keyid = 0;
    ctx->slots[slot].tg = 0;
    ctx->slots[slot].grant_active = 0;
    ctx->slots[slot].freq_hz = 0;
    ctx->slots[slot].channel = 0;
    ctx->slots[slot].target_id = 0;
    ctx->slots[slot].ota_tg = 0;
    ctx->slots[slot].src = 0;
    ctx->slots[slot].judged_src = 0U;
    ctx->slots[slot].source_absent = 0U;
    ctx->slots[slot].dst = 0;
    ctx->slots[slot].is_group = 0;
    ctx->slots[slot].identity_checked = 0;
    ctx->slots[slot].data_call = 0;
    ctx->slots[slot].svc_bits = P25_SM_SVC_UNKNOWN;
    ctx->slots[slot].enc_override_clear = 0;
    ctx->slots[slot].enc_lockout_reprobe = 0;
    ctx->slots[slot].regroup_sg = 0U;
    ctx->slots[slot].checked_src = 0U;
    // last_followed_m is deliberately NOT cleared here. It is carrier history,
    // not assignment state, and this helper also runs for slots that are merely
    // being vacated (p25_grant_clear_moved_target_slots) -- wiping the countdown
    // origin as a side effect of tidying an unrelated slot is how the deadline
    // silently disappears. The two places that really do end that history reset
    // it by name: p25_grant_claim_slots() and p25_sm_clear_followed_history().
    ctx->slots[slot].last_grant_m = 0.0;
    ctx->slots[slot].crypto_attempt_m = 0.0;
    ctx->slots[slot].last_end_m = 0.0;
    ctx->slots[slot].last_end_tg = 0;
    ctx->slots[slot].last_end_src = 0;
    ctx->slots[slot].facch_end_m = 0.0;
    ctx->slots[slot].facch_end_tg = 0;
    ctx->slots[slot].facch_end_src = 0;
    ctx->slots[slot].facch_end_cc = 0;
    ctx->slots[slot].last_enc_suppress_m = 0.0;
}

static void
p25_grant_clear_slot_state(p25_sm_ctx_t* ctx) {
    if (!ctx) {
        return;
    }
    for (int s = 0; s < 2; s++) {
        p25_grant_clear_one_slot_state(ctx, s);
    }
}

static void
p25_grant_clear_policy_slot(dsd_state* state, int slot) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    (void)dsd_tg_policy_clear_active_call(state, slot);
}

static int
p25_grant_slot_call_identity_matches(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev) {
    if (!slot_ctx || !ev) {
        return 0;
    }

    const int is_group = ev->is_group ? 1 : 0;
    if (slot_ctx->is_group != is_group) {
        return 0;
    }
    return is_group ? (slot_ctx->ota_tg == ev->tg) : (slot_ctx->dst == ev->dst);
}

/* Whether the slot holds the call @p ev names (over-the-air target and kind, whichever member a patch resolution chose
 * on either side) and of the same voice/data class. */
static int
p25_grant_slot_matches_moved_target(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev, int data_call) {
    if (!slot_ctx || !ev || !slot_ctx->grant_active) {
        return 0;
    }
    if (slot_ctx->data_call != (data_call ? 1 : 0)) {
        return 0;
    }

    return p25_grant_slot_call_identity_matches(slot_ctx, ev);
}

/* The call left logical slot @p slot (it moved to another slot or carrier, or the site tore it down): nothing of its
 * assignment, its audio or its service options remains, and a later call there, even of the same talkgroup, is followed
 * anew. The carrier's followed history (last_followed_m) stays. */
static void
p25_slot_vacate(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot, double now_m) {
    if (!ctx || slot < 0 || slot > 1) {
        return;
    }
    p25_call_end_slot(opts, state, slot, now_m);
    p25_grant_clear_one_slot_state(ctx, slot);
    ctx->slots[slot].followed_since_m = 0.0;
    p25_grant_clear_policy_slot(state, slot);
    // The decoder's active slot is no longer this one: the companion's, when it still holds an assignment.
    if (state && ctx->vc_is_tdma && state->p25_p2_active_slot == slot) {
        state->p25_p2_active_slot = ctx->slots[slot ^ 1].grant_active ? (slot ^ 1) : -1;
    }
    if (state) {
        state->p25_p2_audio_allowed[slot] = 0;
        dsd_p25p2_flush_partial_audio_slot(opts, state, slot);
        p25_crypto_reset_slot(state, slot);
        // A voice user's service options for the call that left (a hangtime's own message writes them after the
        // transmission closed): the slot's next call brings its own.
        if (slot == 0) {
            state->dmr_so = 0;
        } else {
            state->dmr_soR = 0;
        }
    }
}

static void
p25_grant_clear_moved_target_slots(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int keep_slot,
                                   const p25_sm_event_t* ev, long freq, int data_call) {
    if (!ctx || !ev || p25_grant_ota_target_id(ev) <= 0) {
        return;
    }
    for (int s = 0; s < 2; s++) {
        const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[s];
        if (s == keep_slot || !p25_grant_slot_matches_moved_target(slot_ctx, ev, data_call)) {
            continue;
        }
        if (slot_ctx->freq_hz == freq && slot_ctx->channel == ev->channel) {
            continue;
        }
        p25_slot_vacate(ctx, opts, state, s, dsd_decode_now_mono_s());
    }
}

// Numbers the grant stamps of every slot from one counter that no re-init or snapshot restore winds back, so a grant
// never repeats a slot's grant_seq that an IDLE observation captured before it (issue #747).
static uint32_t g_p25_grant_seq;

/* The slot's crypto classification attempt begins (or begins again) at @p now_m, for the transmission after the slot's
 * latest stop: a stop and the classification after it can share one clock reading, so the attempt keeps the stop count
 * it began under (p25_slot_classification_holds_carrier()). */
static void
p25_slot_stamp_crypto_attempt(p25_sm_slot_ctx_t* slot_ctx, double now_m) {
    slot_ctx->crypto_attempt_m = now_m;
    slot_ctx->attempt_stops = slot_ctx->stops;
}

/* Whether the slot's crypto classification attempt belongs to its current transmission: begun, and no stop since. An
 * attempt a stop closed is over even while the crypto state stays pending (a MAC_IDLE whose own grant update kept the
 * assignment): the next transmission's classification begins one of its own, with its own budget. */
static int
p25_slot_crypto_attempt_current(const p25_sm_slot_ctx_t* slot_ctx) {
    return slot_ctx->crypto_attempt_m > 0.0 && slot_ctx->attempt_stops == slot_ctx->stops;
}

/* The slot's transmission stopped at @p now_m: stamped, and counted for the order of a classification at the same
 * reading. */
static void
p25_slot_note_stop(p25_sm_slot_ctx_t* slot_ctx, double now_m) {
    slot_ctx->last_stop_m = now_m;
    slot_ctx->stops++;
}

static void
p25_slot_note_grant(p25_sm_slot_ctx_t* slot_ctx, double now_m) {
    // A repeat of the grant while its voice is still awaited keeps the wait's start, also across the slot clear an
    // assignment-form repeat goes through; anything that ended that wait (another call followed, a transmission begun
    // or ended, a clear after voice) starts a new one. The flag, not the stamps, says the wait ended: the grant, its
    // voice and its end can share one clock reading.
    const double since_m = slot_ctx->acquire_since_m;
    if (since_m <= 0.0 || slot_ctx->followed_since_m > since_m || slot_ctx->acquire_ended) {
        slot_ctx->acquire_since_m = now_m;
        slot_ctx->acquire_ended = 0;
    }
    slot_ctx->last_grant_m = now_m;
    slot_ctx->grant_seq = ++g_p25_grant_seq;
}

/* Whether @p ev may spend a slot's regroup evidence (p25_sm_slot_ctx_t::regroup_sg; issue #903): only a message whose
 * own check passed establishes the call that replaces the regroup grant's. A failed-CRC grant -F lets through can still
 * drive the follow, but the checked evidence stays until checked input replaces it. */
static int
p25_grant_spends_regroup_evidence(const p25_sm_event_t* ev) {
    return ev != NULL && (ev->identity_checked & P25_SM_IDENTITY_CHECKED_ALL) != 0U;
}

static void
p25_grant_store_slot_context(p25_sm_ctx_t* ctx, const dsd_state* state, const p25_sm_event_t* ev, long freq,
                             int target_id, const p25_grant_eval_ctx_t* eval_ctx, int slot, double now_m) {
    if (!ctx || !ev || slot < 0 || slot > 1) {
        return;
    }
    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    p25_slot_note_follow(slot_ctx, p25_grant_ota_target_id(ev), ev->is_group, freq,
                         p25_sm_effective_hangtime(state, ctx->config.hangtime_s), now_m);
    slot_ctx->grant_active = 1;
    slot_ctx->freq_hz = freq;
    slot_ctx->channel = ev->channel;
    slot_ctx->target_id = target_id;
    slot_ctx->ota_tg = ev->is_group ? ev->tg : 0;
    slot_ctx->src = (int)p25_grant_policy_source(ev);
    slot_ctx->judged_src = p25_grant_policy_source(ev);
    slot_ctx->source_absent = 0U;
    slot_ctx->dst = ev->dst;
    slot_ctx->is_group = ev->is_group ? 1 : 0;
    slot_ctx->identity_checked = p25_sm_event_verdicts(ev);
    /* After the tune (p25_grant_try_tune_vc()): the grant's verdicts count on the channel it sends the receiver to. */
    slot_ctx->identity_rx_gen = dsd_state_reception_generation(state);
    slot_ctx->data_call = (eval_ctx && eval_ctx->data_call) ? 1 : 0;
    slot_ctx->svc_bits = ev->svc_bits;
    slot_ctx->enc_override_clear = (eval_ctx && eval_ctx->enc_override_clear) ? 1 : 0;
    slot_ctx->enc_lockout_reprobe = (eval_ctx && eval_ctx->enc_lockout_reprobe) ? 1 : 0;
    /* A new assignment: a regroup grant names its supergroup after its dispatch (p25_sm_note_regroup_grant()). */
    slot_ctx->regroup_sg = 0U;
    slot_ctx->checked_src = 0U;
    const p25_sm_identity_claim claim = p25_sm_event_claim(ev);
    p25_slot_note_checked_talker(slot_ctx, &claim);
    p25_slot_note_grant(slot_ctx, now_m);
    slot_ctx->tg = target_id;
}

static int
p25_grant_logical_slot(const p25_sm_ctx_t* ctx, int slot) {
    if (!ctx) {
        return -1;
    }
    return ctx->vc_is_tdma ? slot : 0;
}

static void
p25_grant_refresh_reused_carrier_watchdogs(dsd_state* state, double now_m) {
    if (!state) {
        return;
    }
    time_t now = dsd_decode_time();
    state->last_vc_sync_time = now;
    state->p25_last_vc_tune_time = now;
    state->last_vc_sync_time_m = now_m;
    state->p25_last_vc_tune_time_m = now_m;
}

static void
p25_grant_commit_decoder_tune(dsd_opts* opts, dsd_state* state, long freq) {
    if (!opts || !state || freq <= 0) {
        return;
    }
    const time_t now = dsd_decode_time();
    const double now_m = dsd_decode_now_mono_s();
    opts->trunk_is_tuned = 1;
    state->p25_vc_freq[0] = state->p25_vc_freq[1] = freq;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = freq;
    state->last_vc_sync_time = now;
    state->p25_last_vc_tune_time = now;
    state->last_vc_sync_time_m = now_m;
    state->p25_last_vc_tune_time_m = now_m;
}

/*
 * The hangtime countdown is one channel-wide deadline -- release this carrier
 * one hangtime after the last *followed* traffic on it -- but it is not a
 * channel-wide variable anybody arms. It is derived here from the per-slot
 * last_followed_m stamps, which are written only where followed traffic exists
 * or ends. That is what makes the rule enforceable rather than merely agreed:
 * a locked-out slot's MAC repeats, its ESS repeats, and the clear-claiming
 * grant updates that re-admit it never touch those stamps, so no amount of
 * signaling the SM is not following can restart or cancel the countdown, and a
 * new call site cannot get the rule wrong without first writing a stamp whose
 * name says what it means.
 */
double
p25_sm_hangtime_started_m(const p25_sm_ctx_t* ctx) {
    if (!ctx) {
        return 0.0;
    }
    const int slot_count = ctx->vc_is_tdma ? 2 : 1;
    double started_m = 0.0;
    for (int slot = 0; slot < slot_count; slot++) {
        if (ctx->slots[slot].voice_active) {
            // Followed traffic is on the air: no countdown is running.
            return 0.0;
        }
        if (ctx->slots[slot].last_followed_m > started_m) {
            started_m = ctx->slots[slot].last_followed_m;
        }
    }
    return started_m;
}

// Stamp the moment this slot stopped carrying traffic the SM was following.
// The only writer of the hangtime countdown's origin; callers that are not
// looking at followed traffic must not call it.
static void
p25_sm_note_followed_until(p25_sm_ctx_t* ctx, int slot, double until_m) {
    if (!ctx || slot < 0 || slot > 1 || until_m <= 0.0) {
        return;
    }
    ctx->slots[slot].last_followed_m = until_m;
}

// Forget that this carrier ever carried followed traffic. The countdown's only
// eraser: a physical retune lands on a different carrier, and a release ends
// the one the history described.
static void
p25_sm_clear_followed_history(p25_sm_ctx_t* ctx) {
    if (!ctx) {
        return;
    }
    for (int s = 0; s < 2; s++) {
        ctx->slots[s].last_followed_m = 0.0;
        ctx->slots[s].followed_since_m = 0.0;
        ctx->slots[s].followed_target = 0;
        ctx->slots[s].followed_is_group = 0;
        ctx->slots[s].followed_freq_hz = 0;
    }
}

static void
p25_grant_initialize_timing(p25_sm_ctx_t* ctx, dsd_state* state, double now_m, int reused_carrier, int data_call) {
    // Every accepted assignment owns a fresh acquisition window, even when no
    // physical retune is needed. Do not let the preceding transmission's hang
    // or activity state suppress the grant timeout for a retained carrier.
    ctx->t_tune_m = now_m;
    ctx->t_voice_m = 0.0;
    ctx->vc_activity_seen = 0;
    if (reused_carrier) {
        p25_grant_refresh_reused_carrier_watchdogs(state, now_m);
    } else {
        ctx->vc_cqpsk_retry_done = 0;
        p25_sm_reset_vc_reacquire_tracking(ctx);
        ctx->vc_reacquire_eligible = (ctx->vc_is_tdma && !data_call) ? 1 : 0;
    }
}

static void
p25_grant_begin_crypto_classification(p25_sm_ctx_t* ctx, dsd_state* state, const p25_sm_event_t* ev,
                                      const p25_grant_eval_ctx_t* eval_ctx, int slot, int data_call, double now_m) {
    if (!ctx || !state || !ev || data_call) {
        return;
    }
    const int crypto_slot = ctx->vc_is_tdma ? slot : 0;
    if (crypto_slot < 0 || crypto_slot > 1) {
        return;
    }
    const int force_clear = eval_ctx && eval_ctx->enc_override_clear;
    p25_crypto_begin_voice_call(state, ctx->vc_is_tdma ? DSD_P25_CRYPTO_PHASE2 : DSD_P25_CRYPTO_PHASE1, crypto_slot,
                                ev->svc_bits, force_clear);
    if (state->p25_crypto_state[crypto_slot] == DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
        p25_slot_stamp_crypto_attempt(&ctx->slots[crypto_slot], now_m);
    } else {
        ctx->slots[crypto_slot].crypto_attempt_m = 0.0;
    }
}

static void
p25_grant_clear_stale_cqpsk_override(dsd_state* state, int reused_carrier) {
    if (state && !reused_carrier) {
        state->p25_vc_cqpsk_override = -1;
    }
}

static void
p25_grant_store_vc_context(p25_sm_ctx_t* ctx, dsd_state* state, const p25_sm_event_t* ev, long freq, int target_id,
                           const p25_grant_eval_ctx_t* eval_ctx, double now_m, int slot, int reused_carrier) {
    if (!ctx || !ev) {
        return;
    }
    if (!reused_carrier) {
        /* A new carrier gets its own receive acquisition window; repeated grants to this one cannot extend it. */
        ctx->receive_check_started_m = 0.0;
    }
    ctx->vc_freq_hz = freq;
    ctx->vc_channel = ev->channel;
    ctx->vc_tg = target_id;
    ctx->vc_src = (int)p25_grant_policy_source(ev);
    ctx->vc_is_tdma = is_tdma_channel(state, ev->channel);
    if (state) {
        state->p25_p1_identity_pending = 0;
        state->p25_p1_identity_epoch_started = 0;
    }
    const int data_call = (eval_ctx && eval_ctx->data_call) ? 1 : 0;
    ctx->vc_data_call = data_call;
    p25_grant_initialize_timing(ctx, state, now_m, reused_carrier, data_call);
    const int logical_slot = p25_grant_logical_slot(ctx, slot);
    p25_grant_store_slot_context(ctx, state, ev, freq, target_id, eval_ctx, logical_slot, now_m);
    if (state) {
        if (ctx->vc_is_tdma && logical_slot >= 0 && logical_slot <= 1) {
            state->p25_p2_media_rejected[logical_slot] = 0;
            ctx->slots[logical_slot].rejected_target_id = 0;
        } else {
            state->p25_p2_media_rejected[0] = 0;
            ctx->slots[0].rejected_target_id = 0;
            state->p25_p2_media_rejected[1] = 0;
            ctx->slots[1].rejected_target_id = 0;
        }
    }
    p25_grant_begin_crypto_classification(ctx, state, ev, eval_ctx, slot, data_call, now_m);
    // Clear any stale one-shot VC CQPSK override from a previous attempt.
    p25_grant_clear_stale_cqpsk_override(state, reused_carrier);
}

static int
p25_grant_configure_channel_profile_for_tdma(int vc_is_tdma, const dsd_opts* opts, dsd_state* state, int slot) {
    int ted_sps = p25_ted_sps_for_bw(opts, 4800);
    if (!state) {
        return ted_sps;
    }
    if (vc_is_tdma) {
        ted_sps = p25_ted_sps_for_bw(opts, 6000);
        state->p25_p2_active_slot = slot;
        // P25P2 TDMA always uses CQPSK modulation.
        state->rf_mod = 1;
    } else {
        state->p25_p2_active_slot = -1;
    }
    dsd_state_set_symbol_timing(state, ted_sps, dsd_opts_symbol_center(ted_sps), vc_is_tdma ? 6000 : 4800);
    return ted_sps;
}

typedef struct {
    int p25_p2_active_slot;
    int rf_mod;
    int samples_per_symbol;
    int symbol_center;
    int symbol_rate_hz; /* dsd_state::symbol_timing_symbol_rate_hz, saved and restored with the pair */
    int vc_cqpsk_override;
} p25_grant_profile_snapshot_t;

static p25_grant_profile_snapshot_t
p25_grant_profile_snapshot_capture(const dsd_state* state) {
    p25_grant_profile_snapshot_t snapshot = {.p25_p2_active_slot = -1, .vc_cqpsk_override = -1};
    if (!state) {
        return snapshot;
    }
    snapshot.p25_p2_active_slot = state->p25_p2_active_slot;
    snapshot.rf_mod = state->rf_mod;
    snapshot.samples_per_symbol = state->samplesPerSymbol;
    snapshot.symbol_center = state->symbolCenter;
    snapshot.symbol_rate_hz = state->symbol_timing_symbol_rate_hz;
    snapshot.vc_cqpsk_override = state->p25_vc_cqpsk_override;
    return snapshot;
}

static void
p25_grant_profile_snapshot_restore(dsd_state* state, const p25_grant_profile_snapshot_t* snapshot) {
    if (!state || !snapshot) {
        return;
    }
    state->p25_p2_active_slot = snapshot->p25_p2_active_slot;
    state->rf_mod = snapshot->rf_mod;
    dsd_state_set_symbol_timing(state, snapshot->samples_per_symbol, snapshot->symbol_center, snapshot->symbol_rate_hz);
    state->p25_vc_cqpsk_override = snapshot->vc_cqpsk_override;
}

static int
p25_grant_try_tune_vc(const p25_sm_ctx_t* ctx, const p25_sm_event_t* ev, dsd_opts* opts, dsd_state* state, long freq,
                      int slot, int reused_carrier, int* out_ted_sps) {
    const int vc_is_tdma = is_tdma_channel(state, ev->channel);
    if (reused_carrier) {
        if (state && vc_is_tdma) {
            state->p25_p2_active_slot = slot;
            /* No tune withdraws the P25 proof here: a chain the frame sync had moved off CQPSK is another chain on the
               front end, which the proof given on it does not speak for. */
            if (state->rf_mod != 1) {
                dsd_rtl_stream_metrics_hook_forget_p25_proof();
            }
            state->rf_mod = 1;
        }
        if (out_ted_sps) {
            *out_ted_sps = state ? state->samplesPerSymbol : 0;
        }
        p25_sm_diagf(opts, state, ctx, "grant_tune_reuse", "ch=0x%04X freq=%ld slot=%d tdma=%d tg=%d src=%d dst=%d",
                     ev->channel & 0xFFFF, freq, slot, vc_is_tdma, ev->tg, ev->src, ev->dst);
        return 1;
    }

    p25_grant_profile_snapshot_t snapshot = p25_grant_profile_snapshot_capture(state);
    const int ted_sps = p25_grant_configure_channel_profile_for_tdma(vc_is_tdma, opts, state, slot);
    p25_sm_diagf(opts, state, ctx, "grant_tune_attempt",
                 "ch=0x%04X freq=%ld slot=%d tdma=%d sps=%d tg=%d src=%d dst=%d", ev->channel & 0xFFFF, freq, slot,
                 vc_is_tdma, ted_sps, ev->tg, ev->src, ev->dst);
    dsd_trunk_tune_result tune_result = dsd_trunk_tuning_hook_tune_to_freq(opts, state, freq, ted_sps, NULL);
    if (dsd_trunk_tune_result_is_ok(tune_result)) {
        p25_grant_commit_decoder_tune(opts, state, freq);
        *out_ted_sps = ted_sps;
        p25_sm_diagf(opts, state, ctx, "grant_tune_result", "ch=0x%04X freq=%ld slot=%d tdma=%d sps=%d result=%s",
                     ev->channel & 0xFFFF, freq, slot, vc_is_tdma, ted_sps, p25_tune_result_name(tune_result));
        return 1;
    }

    p25_grant_profile_snapshot_restore(state, &snapshot);
    p25_sm_diagf(opts, state, ctx, "grant_tune_result", "ch=0x%04X freq=%ld slot=%d tdma=%d sps=%d result=%s",
                 ev->channel & 0xFFFF, freq, slot, vc_is_tdma, ted_sps, p25_tune_result_name(tune_result));
    sm_log(opts, state, tune_result == DSD_TRUNK_TUNE_RESULT_DEFERRED ? "grant-tune-deferred" : "grant-tune-failed");
    return 0;
}

static void
p25_grant_debug_log_tdma(const dsd_opts* opts, const dsd_state* state, const p25_sm_ctx_t* ctx,
                         const p25_sm_event_t* ev, long freq, int ted_sps) {
    if (!opts || !state || !ctx || !ev || !ctx->vc_is_tdma) {
        return;
    }
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    const int debug_sync = (cfg && cfg->debug_sync_enable) ? 1 : 0;
    if (!debug_sync) {
        return;
    }
    DSD_FPRINTF(stderr,
                "[P25-SM] TDMA grant: ch=0x%04X freq=%ld slot=%d rf_mod=%d sps=%d center=%d ted_sps=%d "
                "tune_count=%u grant_count=%u\n",
                ev->channel & 0xFFFF, freq, state->p25_p2_active_slot, state->rf_mod, state->samplesPerSymbol,
                state->symbolCenter, ted_sps, ctx->tune_count, ctx->grant_count);
}

static int
p25_grant_decoder_tuned_to_freq(const dsd_opts* opts, const dsd_state* state, long freq) {
    if (!opts || !state || freq <= 0) {
        return 0;
    }
    if (opts->trunk_is_tuned != 1) {
        return 0;
    }
    return (state->p25_vc_freq[0] == freq || state->p25_vc_freq[1] == freq || state->trunk_vc_freq[0] == freq
            || state->trunk_vc_freq[1] == freq)
               ? 1
               : 0;
}

/* A repeat of the slot's call: the same carrier, voice/data class and over-the-air identity. A patched call whose
 * resolution re-selected another member is the same call. */
static int
p25_grant_slot_duplicate_matches(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev,
                                 const dsd_tg_policy_call_route* route, long freq, int data_call) {
    if (!slot_ctx || !ev || !route) {
        return 0;
    }
    if (slot_ctx->freq_hz != freq || slot_ctx->data_call != data_call) {
        return 0;
    }
    if (!p25_grant_slot_call_identity_matches(slot_ctx, ev)) {
        return 0;
    }
    return (slot_ctx->grant_active || slot_ctx->last_active_m > 0.0) ? 1 : 0;
}

/* A repeat on a carrier the grant names no slot of: the carrier's call by its policy target (vc_tg), or the call slot 0
 * holds under that target with the same over-the-air identity (a patched call re-judged on another member). */
static int
p25_grant_fallback_duplicate_matches(const p25_sm_ctx_t* ctx, const p25_sm_event_t* ev, int target_id, int data_call) {
    if (!ctx || ctx->vc_data_call != data_call) {
        return 0;
    }
    if (ctx->vc_tg == target_id) {
        return 1;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[0];
    return slot_ctx->grant_active && slot_ctx->target_id == ctx->vc_tg
           && p25_grant_slot_call_identity_matches(slot_ctx, ev);
}

static int
p25_grant_other_slot_voice_active(const p25_sm_ctx_t* ctx, int slot) {
    if (!ctx || slot < 0 || slot > 1) {
        return 0;
    }
    return ctx->slots[slot ^ 1].voice_active ? 1 : 0;
}

static void
p25_grant_refresh_duplicate_slot(p25_sm_ctx_t* ctx, dsd_state* state, const dsd_tg_policy_call_route* route,
                                 double now_m, int data_call) {
    if (!ctx || !route || route->slot < 0 || route->slot > 1) {
        return;
    }

    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[route->slot];
    const int hangtime_refresh =
        (!slot_ctx->grant_active && slot_ctx->last_active_m > 0.0 && !slot_ctx->voice_active) ? 1 : 0;

    slot_ctx->grant_active = 1;
    slot_ctx->freq_hz = route->freq_hz;
    slot_ctx->channel = route->channel;
    p25_slot_note_grant(slot_ctx, now_m);
    if (hangtime_refresh && !data_call) {
        slot_ctx->last_active_m = 0.0;
        if (!p25_grant_other_slot_voice_active(ctx, route->slot)) {
            ctx->t_voice_m = 0.0;
        }
    }
    if (state && ctx->vc_is_tdma) {
        state->p25_p2_active_slot = route->slot;
        state->p25_p2_media_rejected[route->slot] = 0;
        ctx->slots[route->slot].rejected_target_id = 0;
    }
}

static int
p25_grant_service_options_are_explicit_clear(int svc_bits) {
    return svc_bits >= 0 && (svc_bits & 0x40) == 0;
}

static int
p25_grant_duplicate_crypto_slot(const p25_sm_ctx_t* ctx, const dsd_state* state, const p25_sm_event_t* ev,
                                const dsd_tg_policy_call_route* route) {
    if (!ctx || !state || !ev || !route) {
        return -1;
    }
    const int slot = p25_grant_logical_slot(ctx, route->slot);
    return slot >= 0 && slot <= 1 ? slot : -1;
}

static int
p25_grant_duplicate_crypto_needs_restart(int previous_svc, int current_svc, int previous_clear_override,
                                         int force_clear, dsd_p25_crypto_state crypto_state) {
    const int was_explicit_clear = p25_grant_service_options_are_explicit_clear(previous_svc);
    const int is_explicit_clear = p25_grant_service_options_are_explicit_clear(current_svc);
    const int classification_changed = !force_clear && was_explicit_clear != is_explicit_clear;
    const int clear_override_removed = previous_clear_override && !force_clear && !is_explicit_clear;
    const int unapplied_clear_override = force_clear && crypto_state != DSD_P25_CRYPTO_CLEAR;
    return classification_changed || clear_override_removed || unapplied_clear_override;
}

/* Whether @p ev, a repeat of the grant the slot holds, names another call than the assignment's (spec 2.19): another
 * talker where both name one, or another kind or target. A source the assignment did not have is learned, not a
 * change. */
static int
p25_grant_duplicate_names_another_call_than(const p25_sm_identity_claim held, const p25_sm_event_t* ev) {
    const p25_sm_identity_claim claim = p25_sm_event_claim(ev);
    const uint8_t named = p25_sm_claim_names(&claim, held.source, held.target, held.kind);
    const int talker_changed =
        held.source != 0U && claim.source != 0U && (named & P25_SM_IDENTITY_CHECKED_SOURCE) == 0U;
    const int kind_changed =
        claim.kind != (uint8_t)DSD_CALL_KIND_UNKNOWN && (named & P25_SM_IDENTITY_CHECKED_KIND) == 0U;
    const int target_changed = claim.target != 0U && (named & P25_SM_IDENTITY_CHECKED_TARGET) == 0U;
    return talker_changed || kind_changed || target_changed;
}

static int
p25_grant_duplicate_names_another_call(const p25_sm_slot_ctx_t* slot_ctx, const dsd_state* state,
                                       const p25_sm_event_t* ev) {
    /* A repeat naming a talker on a telephone call's assignment (issue #1041) names a radio's call: another call. */
    return p25_grant_duplicate_names_another_call_than(p25_sm_slot_claim(slot_ctx, state), ev)
           || (slot_ctx->source_absent != 0U && p25_grant_policy_source(ev) != 0U);
}

/* A checked repeat @p ev naming another call than the assignment's as its checked messages named it (its talker the
 * last checked one, p25_sm_slot_ctx_t::checked_src) starts the slot's next call: the regroup evidence is spent. One
 * whose check failed, or the talker a failed-CRC repeat put on the slot, decides nothing. */
static void
p25_grant_duplicate_spend_another_call(p25_sm_slot_ctx_t* slot_ctx, const dsd_state* state, const p25_sm_event_t* ev) {
    if (!p25_grant_spends_regroup_evidence(ev)) {
        return;
    }
    p25_sm_identity_claim held = p25_sm_slot_claim(slot_ctx, state);
    held.source = slot_ctx->checked_src;
    if (p25_grant_duplicate_names_another_call_than(held, ev)) {
        slot_ctx->regroup_sg = 0U;
    }
}

/* A repeat naming another call (p25_grant_duplicate_names_another_call()) starts that call with nothing of the earlier
 * one's call-specific state: not its ALG ID, key ID or MI, not its service options (emergency, priority), not its talker
 * alias. Only what the repeat itself establishes classifies it: its own service options, or none (encryption pending
 * until the traffic channel says). */
static void
p25_grant_duplicate_start_new_call(p25_sm_ctx_t* ctx, dsd_state* state, const p25_sm_event_t* ev,
                                   const dsd_tg_policy_call_route* route, const p25_grant_eval_ctx_t* eval_ctx,
                                   int crypto_slot, int data_call, double now_m) {
    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[crypto_slot];
    const int svc_known = p25_sm_svc_bits_valid(ev->svc_bits);
    const int force_clear = svc_known && eval_ctx && eval_ctx->enc_override_clear;
    slot_ctx->svc_bits = svc_known ? ev->svc_bits : P25_SM_SVC_UNKNOWN;
    slot_ctx->enc_override_clear = force_clear ? 1 : 0;
    slot_ctx->algid = 0;
    slot_ctx->keyid = 0;
    if (data_call) {
        return;
    }
    state->generic_talker_alias[crypto_slot][0] = '\0';
    p25_sm_event_t crypto_ev = *ev;
    crypto_ev.svc_bits = slot_ctx->svc_bits;
    p25_grant_eval_ctx_t crypto_eval = eval_ctx ? *eval_ctx : p25_grant_eval_ctx_from_event(&crypto_ev);
    crypto_eval.enc_override_clear = force_clear ? 1 : 0;
    p25_grant_begin_crypto_classification(ctx, state, &crypto_ev, &crypto_eval, route->slot, 0, now_m);
}

static void
p25_grant_refresh_duplicate_crypto(p25_sm_ctx_t* ctx, dsd_state* state, const p25_sm_event_t* ev,
                                   const dsd_tg_policy_call_route* route, const p25_grant_eval_ctx_t* eval_ctx,
                                   int data_call, double now_m) {
    const int crypto_slot = p25_grant_duplicate_crypto_slot(ctx, state, ev, route);
    if (crypto_slot < 0) {
        return;
    }
    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[crypto_slot];
    p25_grant_duplicate_spend_another_call(slot_ctx, state, ev);
    if (p25_grant_duplicate_names_another_call(slot_ctx, state, ev)) {
        p25_grant_duplicate_start_new_call(ctx, state, ev, route, eval_ctx, crypto_slot, data_call, now_m);
        return;
    }
    const int previous_svc = slot_ctx->svc_bits;
    const int previous_clear_override = slot_ctx->enc_override_clear;
    const int force_clear = eval_ctx && eval_ctx->enc_override_clear;
    // A duplicate without service options carries no classification evidence.
    // Control channels interleave explicit and implicit updates for one call;
    // letting the implicit copies demote the retained service bits toggled the
    // slot between clear and encryption-pending once per update, purging audio
    // each time. The regroup clear-key override derives from those same
    // service options, so an implicit copy may neither grant nor remove it.
    const int svc_known = p25_sm_svc_bits_valid(ev->svc_bits);
    const int current_svc = svc_known ? ev->svc_bits : previous_svc;
    const int current_clear_override = svc_known ? (force_clear ? 1 : 0) : previous_clear_override;
    if (svc_known) {
        slot_ctx->svc_bits = ev->svc_bits;
    }
    slot_ctx->enc_override_clear = current_clear_override;
    if (data_call) {
        return;
    }

    if (p25_grant_duplicate_crypto_needs_restart(previous_svc, current_svc, previous_clear_override,
                                                 current_clear_override, state->p25_crypto_state[crypto_slot])) {
        p25_sm_event_t crypto_ev = *ev;
        crypto_ev.svc_bits = current_svc;
        p25_grant_eval_ctx_t crypto_eval = eval_ctx ? *eval_ctx : p25_grant_eval_ctx_from_event(&crypto_ev);
        crypto_eval.enc_override_clear = current_clear_override;
        p25_grant_begin_crypto_classification(ctx, state, &crypto_ev, &crypto_eval, route->slot, 0, now_m);
    }
}

static int
p25_grant_duplicate_route_matches(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state,
                                  const p25_sm_event_t* ev, const dsd_tg_policy_call_route* route, long freq,
                                  int target_id, int data_call) {
    if (!ctx || !ev || !route || ctx->state != P25_SM_TUNED || ctx->vc_freq_hz != freq
        || !p25_grant_decoder_tuned_to_freq(opts, state, freq)) {
        return 0;
    }
    if (route->slot >= 0 && route->slot <= 1) {
        return p25_grant_slot_duplicate_matches(&ctx->slots[route->slot], ev, route, freq, data_call);
    }
    return p25_grant_fallback_duplicate_matches(ctx, ev, target_id, data_call);
}

static int
p25_grant_duplicate_starts_new_epoch(const p25_sm_ctx_t* ctx, const p25_sm_event_t* ev,
                                     const dsd_tg_policy_call_route* route) {
    if (!ctx || !ev || !route || ev->grant_provenance != P25_SM_GRANT_PROVENANCE_ASSIGNMENT || !ctx->vc_activity_seen) {
        return 0;
    }
    const int assignment_slot = p25_grant_logical_slot(ctx, route->slot);
    return assignment_slot >= 0 && assignment_slot <= 1 && !p25_voice_slot_epoch_active(&ctx->slots[assignment_slot]);
}

/* The repeat names the call on @p call_slot by its own fields (spec 2.19): one naming the value the call already has is
 * promoted by a passed check and left by a failed one; one naming another value (a new talker on the same slot and
 * talkgroup, or another target the carrier's call is judged by) replaces it with the repeat's verdict. */
static void
p25_grant_duplicate_apply_identity(p25_sm_ctx_t* ctx, dsd_state* state, int call_slot, const p25_sm_event_t* ev,
                                   int data_call) {
    if (call_slot < 0 || call_slot > 1) {
        return;
    }
    const p25_sm_identity_claim claim = p25_sm_event_claim(ev);
    const int talker_before = ctx->slots[call_slot].src;
    p25_slot_apply_identity_claim(&ctx->slots[call_slot], state, &claim);
    /* The carrier's source follows the call the repeat now describes (issue #1041). */
    if (ctx->vc_src == talker_before && ctx->vc_tg == ctx->slots[call_slot].target_id
        && ctx->slots[call_slot].src != talker_before) {
        ctx->vc_src = ctx->slots[call_slot].src;
    }
    /* The repeat passed admission naming this subscriber: the assignment was judged with it, and is a radio's call, no
       longer a telephone call (issue #1041). A voice user's note leaves the telephone mark for its voice start, which
       starts the radio's call in full (p25_voice_start_crosses_telephone_call()). */
    if (p25_grant_policy_source(ev) != 0U) {
        ctx->slots[call_slot].judged_src = p25_grant_policy_source(ev);
        ctx->slots[call_slot].source_absent = 0U;
    }
    if (!data_call) {
        p25_sm_merge_published_identity(&ctx->slots[call_slot].published, state, call_slot, &claim);
    }
}

/* The repeated call on logical slot @p call_slot: its resolution (@p target_id) judges it from now on, a patched call
 * possibly on another member, and live voice republishes the call. */
static void
p25_grant_duplicate_refresh_call(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int call_slot,
                                 int target_id, int data_call, double now_m) {
    if (call_slot < 0 || call_slot > 1) {
        return;
    }
    p25_slot_set_policy_target(ctx, state, call_slot, target_id);
    if (!data_call && ctx->slots[call_slot].voice_active) {
        p25_call_publish_observation(ctx, opts, state, call_slot, 0, 0, 0, P25_CALL_OBS_ASSIGNMENT_REPEAT, now_m);
    }
}

/* A checked repeat (@p ev) accepted on logical slot @p slot after the call its assignment carried ended (no epoch
 * open, and voice came since the assignment's wait began) assigns the slot's next call: the ended call's regroup
 * evidence is spent, and only a regroup grant naming the next call marks it again (p25_sm_note_regroup_grant(), after
 * the repeat's dispatch). A repeat whose check failed spends nothing (p25_grant_spends_regroup_evidence()). */
static void
p25_grant_duplicate_spend_ended_call(p25_sm_ctx_t* ctx, const p25_sm_event_t* ev, int slot) {
    if (slot < 0 || slot > 1 || !p25_grant_spends_regroup_evidence(ev)) {
        return;
    }
    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (!p25_voice_slot_epoch_active(slot_ctx) && (!slot_ctx->grant_active || slot_ctx->acquire_ended)) {
        slot_ctx->regroup_sg = 0U;
    }
}

/* Whether a repeat at @p now_m comes after a lapse in the slot's grants: none for a whole hangtime or grant timeout,
 * whichever is longer, since the previous one or the stop the record was taken at, whichever came later (the time the
 * transmission's voice took is no lapse). A site repeats its hangtime signalling far more often, so a repeat after such
 * a lapse names the slot's next call, whatever it says. */
static int
p25_grant_duplicate_after_lapse(const p25_sm_ctx_t* ctx, const dsd_state* state, const p25_sm_slot_ctx_t* slot_ctx,
                                double now_m) {
    const double hangtime_s = p25_sm_effective_hangtime(state, ctx->config.hangtime_s);
    const double lapse_s = hangtime_s > ctx->config.grant_timeout_s ? hangtime_s : ctx->config.grant_timeout_s;
    const double since_m =
        slot_ctx->last_grant_m > slot_ctx->closed_tx.stop_m ? slot_ctx->last_grant_m : slot_ctx->closed_tx.stop_m;
    return since_m > 0.0 && now_m - since_m >= lapse_s;
}

/* Whether service options @p svc_bits that a repeat carries contradict the encryption of the transmission @p closed
 * describes: encryption named for one the call store held clear, clear named for one it held encrypted, or any named
 * for one whose classification was never resolved (unknown, or still pending). Options the repeat leaves out say
 * nothing. */
static int
p25_closed_tx_svc_contradicts(const p25_sm_closed_tx_t* closed, int svc_bits) {
    if (!p25_sm_svc_bits_valid(svc_bits)) {
        return 0;
    }
    const int clear_tx = closed->crypto == (uint8_t)DSD_CALL_CRYPTO_CLEAR;
    const int encrypted_tx =
        closed->crypto == (uint8_t)DSD_CALL_CRYPTO_ENCRYPTED || closed->crypto == (uint8_t)DSD_CALL_CRYPTO_DECRYPTABLE;
    if (!clear_tx && !encrypted_tx) {
        return 1;
    }
    return ((svc_bits & 0x40) != 0) == clear_tx;
}

/* A repeat accepted for logical slot @p slot at @p now_m, before it is stamped: only a source-less update that follows
 * the slot's previous grant without a lapse, and whose service options do not contradict the transmission's
 * encryption, repeats the call whose transmission its hangtime closed (the hangtime's own signalling). An assignment, a
 * repeat naming a talker, one after a lapse or one naming other encryption is the slot's next call, and the closed
 * transmission's teardown speaks for the slot no more. */
static void
p25_grant_duplicate_note_closed_tx(p25_sm_ctx_t* ctx, const dsd_state* state, const p25_sm_event_t* ev, int slot,
                                   double now_m) {
    if (slot < 0 || slot > 1) {
        p25_closed_tx_clear(&ctx->slots[0]);
        p25_closed_tx_clear(&ctx->slots[1]);
        return;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (!slot_ctx->closed_tx.valid) {
        return;
    }
    if (ev->grant_provenance != P25_SM_GRANT_PROVENANCE_UPDATE || p25_source_id_known(ev->src)
        || p25_grant_policy_source(ev) != 0U || p25_grant_duplicate_after_lapse(ctx, state, slot_ctx, now_m)
        || p25_closed_tx_svc_contradicts(&slot_ctx->closed_tx, ev->svc_bits)) {
        p25_closed_tx_clear(&ctx->slots[slot]);
    }
}

static int
p25_grant_handle_duplicate(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev,
                           const dsd_tg_policy_call_route* route, const dsd_tg_policy_decision* decision, long freq,
                           int target_id, p25_grant_eval_ctx_t* eval_ctx, double now_m) {
    int data_call = (eval_ctx && eval_ctx->data_call) ? 1 : 0;
    if (!p25_grant_duplicate_route_matches(ctx, opts, state, ev, route, freq, target_id, data_call)) {
        return 0;
    }

    // An authoritative assignment received after traffic activity begins a
    // new acquisition epoch even when it reuses the same slot and identity.
    // Route it through normal grant replacement so timing, crypto, and ended
    // identity state are reset together. Continuing updates remain duplicates.
    if (p25_grant_duplicate_starts_new_epoch(ctx, ev, route)) {
        return 0;
    }

    // The repeat is accepted: the clear-bit release it planned is spent now, before anything re-reads the ledger.
    p25_grant_commit_enc_release(ctx, state, eval_ctx);
    p25_grant_duplicate_spend_ended_call(ctx, ev, p25_grant_logical_slot(ctx, route->slot));
    // An update accepted after the slot's conversation lapsed (a new talker on a held destination) is a new call.
    p25_slot_forget_lapsed_follow(ctx, state, p25_grant_logical_slot(ctx, route->slot), now_m);
    p25_grant_duplicate_note_closed_tx(ctx, state, ev, p25_grant_logical_slot(ctx, route->slot), now_m);
    p25_grant_refresh_duplicate_slot(ctx, state, route, now_m, data_call);
    p25_grant_refresh_duplicate_crypto(ctx, state, ev, route, eval_ctx, data_call, now_m);
    // A duplicate can still be the update that spent the ledger release, and
    // this path never reaches p25_grant_store_slot_context(). Carry the marking
    // in -- only ever setting it, so an ordinary repeat of an already-marked
    // assignment cannot launder it away.
    if (eval_ctx && eval_ctx->enc_lockout_reprobe && route->slot >= 0 && route->slot <= 1) {
        ctx->slots[route->slot].enc_lockout_reprobe = 1;
    }
    p25_grant_note_enc_reprobe_admitted(ctx, eval_ctx, now_m);
    const int call_slot = p25_grant_logical_slot(ctx, route->slot);
    p25_grant_duplicate_apply_identity(ctx, state, call_slot, ev, data_call);
    p25_grant_duplicate_refresh_call(ctx, opts, state, call_slot, target_id, data_call, now_m);
    if (data_call) {
        ctx->t_tune_m = now_m;
        ctx->t_voice_m = 0.0;
    }
    p25_grant_refresh_reused_carrier_watchdogs(state, now_m);
    // A repeat describes the call already followed: its dwell runs from when it was first followed, and it is no
    // takeover (dsd_tg_policy_describe_followed_call()).
    (void)dsd_tg_policy_describe_followed_call(state, route, decision, p25_ctx_followed_since(ctx, call_slot, now_m),
                                               now_m);
    p25_sm_diagf((dsd_opts*)opts, state, ctx, "grant_duplicate", "freq=%ld tg=%d target=%d slot=%d data=%d", freq,
                 ctx->vc_tg, target_id, route->slot, data_call);
    sm_log(opts, state, "grant-same-freq");
    return 1;
}

static void
p25_grant_seed_cc_before_vc_tune(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, double now_m) {
    if (!ctx || !state) {
        return;
    }
    if (state->p25_cc_freq == 0) {
        p25_sm_seed_cc_from_known_trunk_alias_if_unknown(opts, state);
        if (state->p25_cc_freq != 0) {
            p25_sm_diagf((dsd_opts*)opts, state, ctx, "cc_seed", "source=trunk-alias-before-grant freq=%ld",
                         state->p25_cc_freq);
        }
    }
    if (state->p25_cc_freq == 0 || ctx->state != P25_SM_IDLE) {
        return;
    }

    if (state->last_cc_sync_time_m <= 0.0 || state->last_cc_sync_time_m < now_m) {
        state->last_cc_sync_time = dsd_decode_time();
        state->last_cc_sync_time_m = now_m;
    }
    ctx->t_cc_sync_m =
        (state->p25_last_cc_msg_time_m > 0.0) ? state->p25_last_cc_msg_time_m : state->last_cc_sync_time_m;
    ctx->t_cc_tune_m = 0.0;
    ctx->cc_sync_pending = 0;
    ctx->cc_acquisition_origin = P25_SM_CC_ACQUISITION_NONE;
    p25_sm_reset_cc_reacquire_tracking(ctx);
    p25_sm_set_expected_cc_nac(ctx, state, 0);
    set_state(ctx, opts, state, P25_SM_ON_CC, "grant-cc-seed");
}

typedef struct {
    dsd_tg_policy_call_route route;
    int slot;
    int logical_slot;
    int target_id;
    int stale_regrant_probe;
    int needs_retune;
    int clear_policy_slot_only;
    int reused_carrier;
    int ted_sps;
    long freq;
    double now_m;
} p25_grant_route_ctx_t;

static int
p25_grant_is_sticky_block_candidate(const p25_sm_ctx_t* ctx, const dsd_state* state,
                                    const p25_grant_eval_ctx_t* eval_ctx, const p25_grant_route_ctx_t* grant) {
    if (!ctx || !state || !eval_ctx || !grant) {
        return 0;
    }
    if (ctx->state != P25_SM_TUNED || grant->slot < 0 || grant->slot > 1) {
        return 0;
    }
    return eval_ctx->probe_call && state->p25_crypto_state[grant->slot] == DSD_P25_CRYPTO_BLOCKED;
}

static int
p25_grant_matches_sticky_block(const p25_sm_ctx_t* ctx, const dsd_state* state, const p25_sm_event_t* ev,
                               const p25_grant_eval_ctx_t* eval_ctx, const p25_grant_route_ctx_t* grant) {
    if (!ev || !p25_grant_is_sticky_block_candidate(ctx, state, eval_ctx, grant)) {
        return 0;
    }

    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[grant->slot];
    if (slot_ctx->freq_hz != grant->freq || slot_ctx->channel != ev->channel
        || slot_ctx->data_call != (eval_ctx->data_call ? 1 : 0)) {
        return 0;
    }
    return p25_grant_slot_call_identity_matches(slot_ctx, ev);
}

static void
p25_grant_log_freq(dsd_opts* opts, const dsd_state* state, const p25_sm_ctx_t* ctx, const p25_sm_event_t* ev, long freq,
                   const p25_freq_trace_t* freq_trace) {
    if (!freq_trace) {
        return;
    }
    p25_sm_diagf(opts, state, ctx, "grant_freq",
                 "ch=0x%04X freq=%ld source=%s failure=%s iden=%d type=%d tdma=%d denom=%d step=%d cached=%d "
                 "ambiguous=%d base=%lld spacing=%lld tg=%d src=%d dst=%d svc=0x%02X provenance=%s",
                 ev->channel & 0xFFFF, freq, freq_trace->source, freq_trace->failure[0] ? freq_trace->failure : "none",
                 freq_trace->iden, freq_trace->chan_type, freq_trace->use_tdma, freq_trace->denom, freq_trace->step,
                 freq_trace->cached, freq_trace->ambiguous, freq_trace->base_hz, freq_trace->spacing_hz, ev->tg,
                 ev->src, ev->dst, ev->svc_bits, p25_grant_provenance_name(ev->grant_provenance));
}

static int
p25_grant_should_clear_slot_only(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state,
                                 const p25_sm_event_t* ev, long freq, int slot) {
    if (!ctx || !state || !ev) {
        return 0;
    }
    if (ctx->state != P25_SM_TUNED || ctx->vc_freq_hz != freq || !p25_grant_decoder_tuned_to_freq(opts, state, freq)) {
        return 0;
    }
    if (ctx->vc_is_tdma) {
        return (slot >= 0 && slot <= 1 && is_tdma_channel(state, ev->channel)) ? 1 : 0;
    }
    return is_tdma_channel(state, ev->channel) ? 0 : 1;
}

/* Whether the receive policy lets a grant to @p channel's @p slot at @p freq be followed (issue #637): its slot, and the
   NAC last verified on that voice channel, which a rejected one makes not worth the acquisition window again. */
static int
p25_receive_grant_allowed(const p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int channel, int slot,
                          long freq) {
    if (!dsd_receive_grant_allows(opts, is_tdma_channel(state, channel) ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS,
                                  slot)) {
        return 0;
    }
    if (dsd_receive_carriers_rejects(&ctx->receive_carriers, opts, freq)) {
        sm_log(opts, state, "grant-receive-rejected");
        return 0;
    }
    return 1;
}

/* A grant's channel frequency. One none of whose fields passed a check (a Phase 2 MAC -F let through) is still
   followed, but teaches the channel map no row. */
static long
p25_grant_channel_freq(const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev, p25_freq_trace_t* trace) {
    return ev->identity_checked != 0U ? process_channel_to_freq_trace(opts, state, ev->channel, trace)
                                      : process_channel_to_freq_unlearned(opts, state, ev->channel, trace);
}

static int
p25_grant_prepare_route(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev,
                        const dsd_tg_policy_decision* decision, const p25_grant_eval_ctx_t* eval_ctx,
                        p25_grant_route_ctx_t* out) {
    p25_freq_trace_t freq_trace;
    if (!ctx || !opts || !state || !ev || !decision || !eval_ctx || !out) {
        return 0;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    out->freq = p25_grant_channel_freq(opts, state, ev, &freq_trace);
    p25_grant_log_freq(opts, state, ctx, ev, out->freq, &freq_trace);
    if (out->freq == 0) {
        sm_log(opts, state, "grant-no-freq");
        return 0;
    }

    out->now_m = dsd_decode_now_mono_s();
    out->slot = channel_slot(state, ev->channel);
    out->logical_slot = is_tdma_channel(state, ev->channel) ? out->slot : 0;
    if (!p25_receive_grant_allowed(ctx, opts, state, ev->channel, out->logical_slot, out->freq)) {
        return 0;
    }
    if (p25_grant_stale_regrant_blocked(ctx, opts, state, ev, out->freq, out->logical_slot, eval_ctx->data_call,
                                        out->now_m, &out->stale_regrant_probe)) {
        return 0;
    }
    out->needs_retune = (ctx->state == P25_SM_TUNED && ctx->vc_freq_hz != 0 && ctx->vc_freq_hz != out->freq) ? 1 : 0;
    out->clear_policy_slot_only = p25_grant_should_clear_slot_only(ctx, opts, state, ev, out->freq, out->slot);
    out->reused_carrier = out->clear_policy_slot_only;
    out->target_id = p25_grant_target_id(ev, decision);
    p25_grant_fill_route(&out->route, ev, out->freq, out->slot, out->needs_retune, p25_grant_ota_target_id(ev));
    return 1;
}

// The TDMA burst descrambler is seeded from WACN/SYSID/NAC, so a Phase 2 voice
// channel tuned before the Network Status Broadcast has been decoded cannot be
// descrambled -- the tune just burns the grant-voice timeout. 0 and the
// all-ones broadcast placeholders are the "not yet known" values.
static int
p25_grant_tdma_site_known(const dsd_state* state) {
    return state->p2_wacn != 0 && state->p2_sysid != 0 && state->p2_cc != 0 && state->p2_wacn != 0xFFFFF
           && state->p2_sysid != 0xFFF && state->p2_cc != 0xFFF;
}

// Defer TDMA grants until the site identity needed to seed the descrambler is
// known. Runs before anything is released or retuned, so a deferred grant
// leaves the receiver parked on the CC; grants repeat there, and NET_STS_BCST
// cycles every few seconds, so the deferral self-resolves.
static int
p25_grant_deferred_for_tdma_site(const p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev,
                                 const p25_grant_route_ctx_t* grant) {
    if (!ctx || !state || !ev || !grant) {
        return 0;
    }
    if (!is_tdma_channel(state, ev->channel) || p25_grant_tdma_site_known(state)) {
        return 0;
    }
    p25_sm_diagf(opts, state, ctx, "grant_tdma_site_defer",
                 "ch=0x%04X freq=%ld slot=%d target=%d wacn=0x%05llX sysid=0x%03llX nac=0x%03llX", ev->channel & 0xFFFF,
                 grant->freq, grant->slot, grant->target_id, state->p2_wacn, state->p2_sysid, state->p2_cc);
    sm_log(opts, state, "grant-tdma-site-defer");
    return 1;
}

static int
p25_grant_blocked_by_pending_cc(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev,
                                const p25_grant_route_ctx_t* grant) {
    if (!ctx || !ev || !grant || (!ctx->cc_tune_pending && !ctx->cc_sync_pending)) {
        return 0;
    }
    if (ctx->cc_tune_pending) {
        int tune_status = p25_sm_resolve_pending_cc_tune(ctx, opts, state);
        if (tune_status <= 0) {
            p25_sm_diagf(opts, state, ctx, "grant_cc_pending",
                         "ch=0x%04X freq=%ld slot=%d tg=%d src=%d request=%llu tune_pending=%d", ev->channel & 0xFFFF,
                         grant->freq, grant->slot, ev->tg, ev->src, (unsigned long long)ctx->cc_tune_request_id,
                         ctx->cc_tune_pending);
            return 1;
        }
    }
    (void)p25_sm_refresh_cc_sync_from_state(ctx, opts, state, "grant");
    if (!ctx->cc_sync_pending) {
        if (ctx->state == P25_SM_HUNTING) {
            set_state(ctx, opts, state, P25_SM_ON_CC, "grant-cc-reacquired");
        }
        return 0;
    }

    p25_sm_diagf(opts, state, ctx, "grant_cc_pending",
                 "ch=0x%04X freq=%ld slot=%d tg=%d src=%d tune_m=%.3f last_cc_m=%.3f decoded_cc_m=%.3f",
                 ev->channel & 0xFFFF, grant->freq, grant->slot, ev->tg, ev->src, ctx->t_cc_tune_m,
                 state ? state->last_cc_sync_time_m : 0.0, state ? state->p25_last_cc_msg_time_m : 0.0);
    return 1;
}

// Take the slot(s) over for an accepted assignment. Clearing a slot's state is
// what resets its followed history -- the "cancel" the hangtime countdown used
// to be given explicitly -- so a lockout reprobe, which is not followed traffic,
// keeps its stamp. The site repeats a clear-claiming grant update for the life
// of the encrypted call, and letting each one pass for followed traffic having
// resumed held the carrier until that call ended.
static void
p25_grant_claim_slots(p25_sm_ctx_t* ctx, dsd_state* state, const p25_sm_event_t* ev, const p25_grant_route_ctx_t* grant,
                      const p25_grant_eval_ctx_t* eval_ctx) {
    const int slot = grant->logical_slot;
    /* A grant whose check failed replaces the assignment but spends no regroup evidence it held for the same group. */
    const uint32_t kept_regroup_sg =
        (slot >= 0 && slot <= 1 && !p25_grant_spends_regroup_evidence(ev)) ? ctx->slots[slot].regroup_sg : 0U;
    const uint32_t kept_checked_src = kept_regroup_sg != 0U ? ctx->slots[slot].checked_src : 0U;
    if (grant->clear_policy_slot_only) {
        // A slot whose conversation lapsed while the companion kept the carrier starts a new one: read it before the
        // clear wipes the slot's last stop.
        p25_slot_forget_lapsed_follow(ctx, state, slot, grant->now_m);
        p25_grant_clear_one_slot_state(ctx, slot);
        // Taking the slot over is the cancel the countdown used to be given
        // explicitly -- but only for an assignment the SM has reason to follow.
        // A lockout reprobe is not followed traffic, and the site repeats its
        // clear-claiming grant update for the life of the encrypted call, so
        // letting each one pass for followed traffic having resumed held the
        // carrier until that call ended.
        if (!eval_ctx->enc_lockout_reprobe && slot >= 0 && slot <= 1) {
            ctx->slots[slot].last_followed_m = 0.0;
        }
    } else {
        // A physical retune: the followed history described the carrier being
        // left behind.
        p25_grant_clear_slot_state(ctx);
        p25_sm_clear_followed_history(ctx);
    }
    p25_grant_store_vc_context(ctx, state, ev, grant->freq, grant->target_id, eval_ctx, grant->now_m, grant->slot,
                               grant->reused_carrier);
    if (kept_regroup_sg != 0U && ctx->slots[slot].is_group && (uint32_t)ctx->slots[slot].ota_tg == kept_regroup_sg) {
        ctx->slots[slot].regroup_sg = kept_regroup_sg;
        ctx->slots[slot].checked_src = kept_checked_src;
    }
}

/* A grant allowed through as the stale-regrant guard's one validation probe was accepted (followed, or taken as a
 * repeat of the call already followed): the probe is spent. A grant refused later keeps it. */
static void
p25_grant_spend_stale_probe(p25_sm_ctx_t* ctx, const p25_grant_route_ctx_t* grant) {
    if (grant->stale_regrant_probe && grant->logical_slot >= 0 && grant->logical_slot <= 1) {
        ctx->recent_call_ends[grant->logical_slot].probe_attempted = 1;
    }
}

static void
p25_grant_start_stale_regrant_probe(p25_sm_ctx_t* ctx, const p25_grant_route_ctx_t* grant) {
    if (!ctx || !grant) {
        return;
    }
    ctx->vc_stale_regrant_probe = grant->stale_regrant_probe;
    ctx->vc_stale_regrant_probe_slot = grant->stale_regrant_probe ? grant->logical_slot : -1;
    p25_grant_spend_stale_probe(ctx, grant);
}

/* The accepted call is what the SM now holds; a re-grant of the call it already followed keeps that call's dwell.
 * Only a preemption is a takeover, and it commits its cooldown explicitly: the release cleared the records of the
 * call it displaced. */
static void
p25_grant_note_followed(const p25_sm_ctx_t* ctx, dsd_state* state, const p25_grant_route_ctx_t* grant,
                        const dsd_tg_policy_decision* decision, int preempted) {
    const int follow_slot = grant->logical_slot >= 0 && grant->logical_slot <= 1 ? grant->logical_slot : 0;
    (void)dsd_tg_policy_describe_followed_call(state, &grant->route, decision,
                                               p25_ctx_followed_since(ctx, follow_slot, grant->now_m), grant->now_m);
    if (preempted) {
        (void)dsd_tg_policy_commit_preemption(state, grant->now_m);
    }
}

/* What an assignment would decide for @p ev, without writing anything: no ledger release, no backoff, no call-skip
 * touch, no log. Patch-aware like the assignment path. */
static int
p25_grant_prospective_decision(const p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state,
                               const p25_sm_event_t* ev, dsd_tg_policy_decision* out) {
    p25_grant_eval_ctx_t eval_ctx = p25_grant_eval_ctx_from_event(ev);
    p25_grant_apply_clear_override(opts, state, &eval_ctx);
    p25_grant_apply_crypto_probe(opts, &eval_ctx);
    p25_grant_release_enc_lockout_if_clear((p25_sm_ctx_t*)ctx, opts, state, &eval_ctx, P25_GRANT_EVAL_PROSPECTIVE);
    return p25_grant_eval_policy(opts, state, ev, &eval_ctx, out) == 0;
}

/* A grant announced on a voice channel for another carrier (ev->preempt_only) only matters as a preemption: it is
 * considered while the SM holds a voice channel, for a talkgroup whose policy asks to preempt. Anything else is
 * dropped before it touches SM state, so the continuous updates a site sends for other calls cannot restart the
 * held call's timers. Returns 1 for every other grant. */
static int
p25_grant_preempt_only_candidate(const p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state,
                                 const p25_sm_event_t* ev) {
    if (!ev->preempt_only) {
        return 1;
    }
    if (ctx->state != P25_SM_TUNED || ctx->vc_freq_hz == 0) {
        return 0;
    }
    const long freq = p25_grant_channel_freq(opts, state, ev, NULL);
    if (freq == 0 || freq == ctx->vc_freq_hz) {
        return 0;
    }
    dsd_tg_policy_decision decision;
    if (!p25_grant_prospective_decision(ctx, opts, state, ev, &decision)) {
        return 0;
    }
    // A skipped call announced here is still on the air: keep its skip alive as the control channel's grants would,
    // or it expires mid-call and the skipped call takes the receiver.
    if (decision.block_reasons & DSD_TG_POLICY_BLOCK_CALL_SKIP) {
        const uint32_t ota_target = (uint32_t)(ev->is_group ? ev->tg : ev->dst);
        const double now_m = dsd_decode_now_mono_s();
        dsd_tg_policy_call_skip_touch(state, ota_target, now_m);
        if (decision.target_id != ota_target) {
            dsd_tg_policy_call_skip_touch(state, decision.target_id, now_m);
        }
    }
    return decision.tune_allowed && decision.preempt_requested;
}

/* ============================================================================
 * Event Handlers
 * ============================================================================ */

static void
handle_grant(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    dsd_tg_policy_decision decision;
    p25_grant_eval_ctx_t eval_ctx;
    p25_grant_route_ctx_t grant;
    if (!ctx || !ev || !opts || !state) {
        return;
    }

    dsd_trunk_recovery_note_protocol(state, DSD_TRUNK_RECOVERY_P25);

    if (!p25_grant_preempt_only_candidate(ctx, opts, state, ev)) {
        return;
    }

    // Check grant policy
    if (!grant_allowed(ctx, opts, state, ev, &decision, &eval_ctx, P25_GRANT_EVAL_ASSIGNMENT)) {
        return;
    }

    if (!p25_grant_prepare_route(ctx, opts, state, ev, &decision, &eval_ctx, &grant)) {
        return;
    }
    if (p25_grant_deferred_for_tdma_site(ctx, opts, state, ev, &grant)) {
        return;
    }
    if (p25_grant_blocked_by_pending_cc(ctx, opts, state, ev, &grant)) {
        return;
    }
    if (p25_grant_matches_sticky_block(ctx, state, ev, &eval_ctx, &grant)) {
        p25_sm_diagf(opts, state, ctx, "grant_crypto_sticky_block", "ch=0x%04X freq=%ld slot=%d target=%d",
                     ev->channel & 0xFFFF, grant.freq, grant.slot, grant.target_id);
        sm_log(opts, state, "grant-crypto-sticky-block");
        return;
    }

    // Skip only true duplicate grants; same-RF grants for a different call context
    // still need normal grant handling so the slot context is replaced.
    if (p25_grant_handle_duplicate(ctx, opts, state, ev, &grant.route, &decision, grant.freq, grant.target_id,
                                   &eval_ctx, grant.now_m)) {
        p25_grant_spend_stale_probe(ctx, &grant);
        return;
    }

    int preempted = 0;
    if (!p25_grant_preempt_active_call_if_needed(ctx, opts, state, &grant.route, &decision, grant.now_m, &preempted)) {
        return;
    }
    grant.clear_policy_slot_only = p25_grant_should_clear_slot_only(ctx, opts, state, ev, grant.freq, grant.slot);
    grant.reused_carrier = grant.clear_policy_slot_only;

    p25_grant_seed_cc_before_vc_tune(ctx, opts, state, grant.now_m);

    if (!p25_grant_try_tune_vc(ctx, ev, opts, state, grant.freq, grant.slot, grant.reused_carrier, &grant.ted_sps)) {
        return;
    }
    p25_sm_cancel_pending_cc_acquisition(ctx);
    p25_grant_commit_enc_release(ctx, state, &eval_ctx);
    p25_grant_clear_moved_target_slots(ctx, opts, state, grant.slot, ev, grant.freq, eval_ctx.data_call);
    p25_grant_claim_slots(ctx, state, ev, &grant, &eval_ctx);
    p25_grant_note_enc_reprobe_admitted(ctx, &eval_ctx, grant.now_m);
    p25_grant_start_stale_regrant_probe(ctx, &grant);
    if (!grant.reused_carrier) {
        ctx->tune_count++;
        state->p25_sm_tune_count++;
    }
    ctx->grant_count++;
    p25_grant_debug_log_tdma(opts, state, ctx, ev, grant.freq, grant.ted_sps);

    p25_grant_note_followed(ctx, state, &grant, &decision, preempted);
    p25_sm_diagf(opts, state, ctx, "grant_accept",
                 "ch=0x%04X freq=%ld slot=%d target=%d ota_tg=%d src=%d needs_retune=%d "
                 "prio=%d preempt=%d data=%d reused_carrier=%d stale_probe=%d",
                 ev->channel & 0xFFFF, grant.freq, grant.slot, grant.target_id, ev->tg, ev->src, grant.needs_retune,
                 decision.priority, decision.preempt_requested, eval_ctx.data_call, grant.reused_carrier,
                 grant.stale_regrant_probe);

    set_state(ctx, opts, state, P25_SM_TUNED, "grant");
}

int
p25_sm_grant_candidate_rank(const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev,
                            p25_sm_grant_rank_t* out) {
    dsd_tg_policy_decision decision;
    if (!opts || !state || !ev || !out) {
        return 0;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!p25_grant_prospective_decision(p25_sm_get_ctx(), opts, state, ev, &decision)) {
        return 0;
    }
    out->tune_allowed = decision.tune_allowed ? 1 : 0;
    out->hold_match = decision.tg_hold_match ? 1 : 0;
    out->priority = decision.priority;
    out->preempt = decision.preempt_requested ? 1 : 0;
    return 1;
}

int
p25_sm_grant_is_silent_probe(const dsd_opts* opts, const dsd_state* state, int tg, int svc_bits) {
    if (!opts || opts->trunk_tune_enc_calls != 0 || (svc_bits >= 0 && (svc_bits & 0x10) != 0)) {
        return 0;
    }
    if (p25_patch_tg_key_is_clear(state, tg) || p25_patch_sg_key_is_clear(state, tg)) {
        return 0;
    }
    return svc_bits < 0 || (svc_bits & 0x40) != 0;
}

void
p25_sm_note_regroup_grant(p25_sm_ctx_t* ctx, int sg) {
    if (!ctx || sg <= 0 || sg > 0xFFFF) {
        return;
    }
    for (int slot = 0; slot < 2; slot++) {
        p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
        if (slot_ctx->grant_active && slot_ctx->is_group && slot_ctx->ota_tg == sg) {
            slot_ctx->regroup_sg = (uint32_t)sg;
        }
    }
}

int
p25_sm_followed_regroup(const p25_sm_ctx_t* ctx, int slot, uint32_t group) {
    if (!ctx || slot < 0 || slot > 1 || group == 0U) {
        return 0;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[ctx->vc_is_tdma ? slot : 0];
    return slot_ctx->grant_active && slot_ctx->is_group && (uint32_t)slot_ctx->ota_tg == group
           && slot_ctx->regroup_sg == group;
}

void
p25_sm_apply_group_grant_policy(dsd_opts* opts, dsd_state* state, int channel, int svc_bits, int tg, int src) {
    if (!opts || !state || opts->trunk_enable != 1) {
        return;
    }

    p25_sm_event_t ev = p25_sm_ev_group_grant(channel, 0, tg, src, svc_bits);
    dsd_tg_policy_decision decision;
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    if (grant_allowed(ctx, opts, state, &ev, &decision, NULL, P25_GRANT_EVAL_RECHECK)) {
        p25_sm_diagf(opts, state, ctx, "grant_policy_only", "ch=0x%04X tg=%d src=%d svc=0x%02X policy_tg=%u",
                     channel & 0xFFFF, tg, src, svc_bits & 0xFF, decision.target_id);
    }
}

static int
p25_voice_state_slot_tg(const dsd_state* state, int slot) {
    if (!state || slot < 0 || slot > 1) {
        return 0;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.ota_target_id > (uint64_t)INT_MAX) {
        return 0;
    }
    return (int)call.ota_target_id;
}

static int
p25_voice_state_slot_src(const dsd_state* state, int slot) {
    if (!state || slot < 0 || slot > 1) {
        return 0;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.ota_source_id > (uint64_t)INT_MAX) {
        return 0;
    }
    return (int)call.ota_source_id;
}

static int
p25_voice_slot_diag_tg(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    const int decoded_tg = p25_voice_state_slot_tg(state, slot);
    if (decoded_tg > 0) {
        return decoded_tg;
    }
    if (!ctx || slot < 0 || slot > 1) {
        return 0;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (slot_ctx->is_group && slot_ctx->ota_tg > 0) {
        return slot_ctx->ota_tg;
    }
    return slot_ctx->is_group ? slot_ctx->target_id : 0;
}

static int
p25_voice_slot_diag_src(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    const int decoded_src = p25_voice_state_slot_src(state, slot);
    if (decoded_src > 0) {
        return decoded_src;
    }
    if (!ctx || slot < 0 || slot > 1) {
        return 0;
    }
    return ctx->slots[slot].src;
}

static const char*
p25_voice_phase_name(const p25_sm_ctx_t* ctx) {
    return ctx && ctx->vc_is_tdma ? "p2" : "p1";
}

static void
p25_voice_set_state_identity(dsd_state* state, int slot, const p25_sm_event_t* ev) {
    if (!state || !ev || slot < 0 || slot > 1) {
        return;
    }
    if (slot == 0) {
        state->dmr_so = p25_sm_svc_bits_valid(ev->svc_bits) ? (unsigned int)ev->svc_bits : 0U;
    } else {
        state->dmr_soR = p25_sm_svc_bits_valid(ev->svc_bits) ? (unsigned int)ev->svc_bits : 0U;
    }
}

static int
p25_call_protocol(const p25_sm_ctx_t* ctx, const dsd_state* state) {
    if (state && DSD_SYNC_IS_P25(state->lastsynctype)) {
        return state->lastsynctype;
    }
    return ctx && ctx->vc_is_tdma ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS;
}

static dsd_call_crypto_state
p25_call_crypto_classification(const dsd_state* state, int slot) {
    if (!state || slot < 0 || slot > 1) {
        return DSD_CALL_CRYPTO_UNKNOWN;
    }
    switch (state->p25_crypto_state[slot]) {
        case DSD_P25_CRYPTO_CLEAR: return DSD_CALL_CRYPTO_CLEAR;
        case DSD_P25_CRYPTO_ENCRYPTED_PENDING: return DSD_CALL_CRYPTO_ENCRYPTED_PENDING;
        case DSD_P25_CRYPTO_DECRYPTABLE: return DSD_CALL_CRYPTO_DECRYPTABLE;
        case DSD_P25_CRYPTO_BLOCKED: return DSD_CALL_CRYPTO_ENCRYPTED;
        default: return DSD_CALL_CRYPTO_UNKNOWN;
    }
}

static void
p25_call_publish_crypto_update(const dsd_opts* opts, dsd_state* state, int slot, double observed_m, int include_ended,
                               int svc_says_encrypted) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    // Only a P25 call is described (the store refuses another protocol's: a frame heard while no assignment is followed
    // can leave the slot holding one); which P25 call, open or a retained ended one, is the store's choice.
    // Live values a replaced conventional call left behind are still what decryption uses, but not this call's.
    const int carried = p25_crypto_live_is_inherited(state, slot);
    dsd_call_crypto_update update = {
        .classification =
            carried ? p25_crypto_carried_classification(state, slot) : p25_call_crypto_classification(state, slot),
        .algid = (uint8_t)(slot == 0 ? state->payload_algid : state->payload_algidR),
        .kid = (uint16_t)(slot == 0 ? state->payload_keyid : state->payload_keyidR),
        .mi = slot == 0 ? state->payload_miP : state->payload_miN,
        .audio_permitted = (uint8_t)(p25_crypto_audio_permitted(opts, state, slot) ? 1 : 0),
        .observed_m = observed_m,
        .carried = (uint8_t)carried,
    };
    if (svc_says_encrypted) {
        update.enc_observed = DSD_CALL_ENC_OBSERVED_ENCRYPTED;
    }
    if (include_ended) {
        (void)dsd_call_state_update_retained_crypto(state, (uint8_t)slot, DSD_SYNC_P25P1_POS, &update);
    } else {
        (void)dsd_call_state_update_crypto(state, (uint8_t)slot, DSD_SYNC_P25P1_POS, &update);
    }
}

static void
p25_call_publish_crypto(const dsd_opts* opts, dsd_state* state, int slot, double observed_m) {
    p25_call_publish_crypto_update(opts, state, slot, observed_m, 0, 0);
}

// Whether @p observation's own service options are checked evidence that the call is encrypted: they carry the
// encryption bit and did not come from a link control only a soft-erasure RS retry recovered.
static int
p25_call_svc_says_encrypted(const dsd_state* state, const dsd_call_observation* observation) {
    return observation->has_service_metadata != 0U && (observation->service_options & 0x40U) != 0U
           && state->p25_p1_lcw_soft == 0U;
}

static uint32_t
p25_call_positive_id(int value) {
    return value > 0 ? (uint32_t)value : 0U;
}

static dsd_call_kind
p25_call_kind_from_slot(const p25_sm_slot_ctx_t* slot_ctx) {
    if (slot_ctx->data_call) {
        return DSD_CALL_KIND_DATA;
    }
    return slot_ctx->is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE;
}

static int
p25_call_begin_coalesces_into_active_epoch(const dsd_state* state, int slot, const dsd_call_observation* observation,
                                           double observed_m, int continuous_activity) {
    // A voice start raised by MAC_ACTIVE follows the traffic-channel GVCU
    // observation of the same transmission, which already began the canonical
    // epoch moments earlier. Forcing a second epoch would push the first
    // epoch's freshly built row as a duplicate event. Coalesce only into a
    // young matching epoch: an identity reused after the window (missed END
    // plus a fresh start) still begins its own epoch. Continuously observed
    // voice extends the window -- a first-seen MAC_PTT can decode several
    // seconds into a transmission whose GVCU began the epoch, and with no END
    // between them it names the transmission already on the air, not a fresh
    // start.
    dsd_call_snapshot current;
    if (dsd_call_state_get(state, (uint8_t)slot, &current) <= 0 || current.phase != DSD_CALL_PHASE_ACTIVE) {
        return 0;
    }
    if (current.kind != observation->kind || current.ota_target_id != observation->ota_target_id) {
        return 0;
    }
    // Mirror the store's own family rule. Without it a Phase 1 -> Phase 2
    // handover on the same talkgroup reports a coalesce that
    // dsd_call_state_observe() then overrides with a fresh epoch, so the SM
    // logs both canonical_epoch_coalesce and canonical_epoch_begin for one
    // observation.
    if (current.protocol != DSD_SYNC_NONE && observation->protocol != DSD_SYNC_NONE
        && dsd_call_state_protocol_family(current.protocol) != dsd_call_state_protocol_family(observation->protocol)) {
        return 0;
    }
    // The store's own identity rule, a telephone call against a radio's included (issue #1041).
    if (dsd_call_snapshot_contradicted_by(&current, observation)) {
        return 0;
    }
    const double now_m = observed_m > 0.0 ? observed_m : dsd_decode_now_mono_s();
    if (current.started_m <= 0.0 || now_m < current.started_m) {
        return 0;
    }
    return (now_m - current.started_m) <= P25_CANONICAL_EPOCH_COALESCE_S || continuous_activity;
}

// Whether the slot has decoded voice continuously up to this observation: no
// END was accepted after the epoch began, and the last voice activity is at
// most one coalesce window old. A gap means a terminator may have been missed,
// so an identity reuse past the window must fork its own epoch.
static int
p25_call_slot_activity_is_continuous(const p25_sm_slot_ctx_t* slot_ctx, double observed_m) {
    if (!slot_ctx || !slot_ctx->voice_active || slot_ctx->last_active_m <= 0.0) {
        return 0;
    }
    if (slot_ctx->last_end_m > 0.0 && slot_ctx->last_end_m >= slot_ctx->last_start_m) {
        return 0;
    }
    const double now_m = observed_m > 0.0 ? observed_m : dsd_decode_now_mono_s();
    return now_m >= slot_ctx->last_active_m && (now_m - slot_ctx->last_active_m) <= P25_CANONICAL_EPOCH_COALESCE_S;
}

static dsd_call_boundary
p25_call_publish_boundary(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, int slot,
                          int new_epoch, int allow_coalesce, int continuous_activity,
                          const dsd_call_observation* observation, double observed_m) {
    if (!new_epoch) {
        return DSD_CALL_BOUNDARY_CONTINUE;
    }
    if (allow_coalesce
        && p25_call_begin_coalesces_into_active_epoch(state, slot, observation, observed_m, continuous_activity)) {
        p25_sm_diagf((dsd_opts*)opts, state, ctx, "canonical_epoch_coalesce", "path=trunk slot=%d tg=%llu src=%llu",
                     slot, (unsigned long long)observation->ota_target_id,
                     (unsigned long long)observation->ota_source_id);
        return DSD_CALL_BOUNDARY_CONTINUE;
    }
    return DSD_CALL_BOUNDARY_BEGIN;
}

// A source-less grant repeat keeps arriving from the control channel through
// hangtime. When it re-describes the call that just ended it is retention, not
// a new transmission, and must not resurrect the ended epoch. Matching on
// identity rather than phase alone matters twice over: a repeat naming a
// different call is fresh evidence that must open its own epoch, and only the
// call the observation describes may take the retained-crypto write, so a
// finished clear call cannot be relabelled encrypted by the next assignment.
static int
p25_call_observation_retains_ended_call(const dsd_state* state, int slot, p25_call_obs_provenance provenance,
                                        int new_epoch, const dsd_call_observation* observation) {
    if (provenance != P25_CALL_OBS_ASSIGNMENT_REPEAT || new_epoch || observation->ota_source_id != 0U) {
        return 0;
    }
    dsd_call_snapshot current;
    return dsd_call_state_get(state, (uint8_t)slot, &current) > 0 && current.phase == DSD_CALL_PHASE_ENDED
           && current.kind == observation->kind && current.ota_target_id == observation->ota_target_id;
}

/* Records the identity the SM just published for the slot's canonical call (spec 2.19): the assignment's fields, each
 * with the assignment's verdict, merged into the call's record. A verdict earned under another reception than this one
 * (another access code or system named since the assignment was accepted) is not carried. */
static void
p25_sm_note_published_identity(p25_sm_slot_ctx_t* slot_ctx, dsd_state* state, const dsd_call_observation* observation) {
    const p25_sm_identity_claim claim = {
        .source = p25_source_id_known(slot_ctx->src) ? (uint32_t)slot_ctx->src : 0U,
        .target = observation->ota_target_id <= UINT32_MAX ? (uint32_t)observation->ota_target_id : 0U,
        .kind = (uint8_t)observation->kind,
        .checked = p25_slot_verdicts_now(slot_ctx, state),
    };
    p25_sm_merge_published_identity(&slot_ctx->published, state, observation->slot, &claim);
}

/* The source slot @p slot's call names, open or ended (a reacquired call goes on from it); 0 for none. */
static uint64_t
p25_call_held_source(const dsd_state* state, int slot) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, (uint8_t)slot, &call) > 0 ? call.ota_source_id : 0U;
}

/* Whether slot @p slot's call goes on with a transmission an earlier call of the slot began: an ended call taken up
 * again after a sync loss, whose home the new one was seeded with. */
static int
p25_call_is_reacquired(const dsd_state* state, int slot) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && dsd_call_snapshot_transmission(&call) != call.epoch;
}

/* An observation that gave the open Phase 2 call, or the ended one it took up again, a working address that call did
 * not name (@p source_before) takes the home, with its alias, an earlier talker left on the call, as a voice user
 * naming only the address does (p25p2_note_voice_home()): a grant repeat names the talker so, on its own or through the
 * next voice start. Only for a checked address: a talker named by its home alone withdraws the verdict of the one the
 * assignment holds. */
static void
p25_call_note_filled_address(const dsd_opts* opts, dsd_state* state, const p25_sm_slot_ctx_t* slot_ctx,
                             const dsd_call_observation* observation, uint64_t source_before) {
    if (observation->ota_source_id != source_before && DSD_SYNC_IS_P25P2(observation->protocol)
        && p25_source_id_is_subscriber(observation->ota_source_id)
        && (p25_slot_verdicts_now(slot_ctx, state) & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U) {
        p25p2_note_voice_home(opts, state, observation->slot, (uint32_t)observation->ota_source_id, NULL);
    }
}

static void
p25_call_publish_observation(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int slot, int new_epoch,
                             int allow_coalesce, int continuous_activity, p25_call_obs_provenance provenance,
                             double observed_m) {
    if (!ctx || !state || slot < 0 || slot > 1) {
        return;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    const uint32_t ota_target = (uint32_t)(slot_ctx->is_group ? slot_ctx->ota_tg : slot_ctx->dst);
    if (ota_target == 0U) {
        return;
    }
    const int service_options = p25_sm_svc_bits_valid(slot_ctx->svc_bits) ? slot_ctx->svc_bits : 0;
    dsd_call_observation observation = {
        .protocol = p25_call_protocol(ctx, state),
        .slot = (uint8_t)slot,
        .kind = p25_call_kind_from_slot(slot_ctx),
        .ota_target_id = ota_target,
        .policy_target_id = p25_call_positive_id(slot_ctx->target_id),
        .ota_source_id = p25_call_positive_id(slot_ctx->src),
        .source_absent = (uint8_t)(slot_ctx->source_absent != 0U && !p25_source_id_known(slot_ctx->src)),
        .channel = p25_call_positive_id(slot_ctx->channel),
        .frequency_hz = slot_ctx->freq_hz,
        .service_options = (uint16_t)service_options,
        .emergency = (uint8_t)((service_options & 0x80) != 0),
        .priority = (uint8_t)(service_options & 0x07),
        .has_service_metadata = (uint8_t)p25_sm_svc_bits_valid(slot_ctx->svc_bits),
        .observed_m = observed_m,
    };
    if (p25_call_observation_retains_ended_call(state, slot, provenance, new_epoch, &observation)) {
        p25_call_publish_crypto_update(opts, state, slot, observed_m, 1,
                                       p25_call_svc_says_encrypted(state, &observation));
        return;
    }
    const dsd_call_boundary boundary = p25_call_publish_boundary(ctx, opts, state, slot, new_epoch, allow_coalesce,
                                                                 continuous_activity, &observation, observed_m);
    const uint64_t source_before = p25_call_held_source(state, slot);
    const int began = dsd_call_state_observe(state, &observation, boundary);
    if (began == 0 || (began > 0 && p25_call_is_reacquired(state, slot))) {
        p25_call_note_filled_address(opts, state, slot_ctx, &observation, source_before);
    }
    if (began >= 0) {
        p25_sm_note_published_identity(&ctx->slots[slot], state, &observation);
        p25_call_publish_crypto_update(opts, state, slot, observed_m, 0,
                                       p25_call_svc_says_encrypted(state, &observation));
        dsd_signal_search_note_call(state, (uint8_t)slot);
    }
    if (began > 0) {
        p25_sm_diagf((dsd_opts*)opts, state, ctx, "canonical_epoch_begin",
                     "path=trunk new_epoch=%d slot=%d tg=%llu src=%llu svc=%d", new_epoch, slot,
                     (unsigned long long)observation.ota_target_id, (unsigned long long)observation.ota_source_id,
                     service_options);
    }
}

static void
p25_call_end_slot_ex(dsd_opts* opts, dsd_state* state, int slot, double observed_m, dsd_call_end_reason reason) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    if (dsd_call_state_end_ex(state, (uint8_t)slot, observed_m, reason) > 0 && opts) {
        dsd_event_sync_slot(opts, state, (uint8_t)slot);
    }
}

// Teardown/retune wrapper: says nothing about how the transmission ended on the air. Call
// sites reacting to decoded OTA end signaling (MAC_END_PTT, MAC Release, TDU, FACCH end,
// LCW termination/EOT) must use p25_call_end_slot_ex with DSD_CALL_END_TERMINATOR so the
// event layer can keep an audible epoch whose call identity never decoded.
static void
p25_call_end_slot(dsd_opts* opts, dsd_state* state, int slot, double observed_m) {
    p25_call_end_slot_ex(opts, state, slot, observed_m, DSD_CALL_END_EXPLICIT);
}

/* The slot's call ends when it is a P25 call. A slot the machine gives up may meanwhile hold another protocol's call in
 * the call store, which a P25 teardown must leave open (as the crypto publication does, p25_crypto_publish_canonical()):
 * dsd_call_state_end_ex() itself ends whatever the slot holds. */
static void
p25_call_end_slot_p25(dsd_opts* opts, dsd_state* state, int slot, double observed_m) {
    dsd_call_snapshot call;
    if (!state || slot < 0 || slot > 1 || dsd_call_state_get(state, (uint8_t)slot, &call) <= 0
        || !DSD_SYNC_IS_P25(call.protocol)) {
        return;
    }
    p25_call_end_slot(opts, state, slot, observed_m);
}

static void
p25_lockout_note_phase1_epoch(dsd_state* state, int slot) {
    // The post-lockout ESS suppression keys off the epoch the lockout ended.
    // Record it wherever the call actually reaches ENDED rather than only on
    // the matching-call emit path: handle_enc() ends the slot unconditionally,
    // so a non-matching lockout (kind or target differs from the canonical
    // call) or a build with no event history would otherwise leave the
    // following LDU2 ESS repeats free to mint a phantom identity-less epoch.
    dsd_call_snapshot call;
    if (!state || slot != 0 || dsd_call_state_get(state, (uint8_t)slot, &call) <= 0
        || call.phase != DSD_CALL_PHASE_ENDED || !DSD_SYNC_IS_P25P1(call.protocol)) {
        return;
    }
    p25_crypto_note_phase1_lockout_epoch(state, call.epoch);
}

static void
p25_voice_clear_state_source(dsd_state* state, int slot) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    if (slot == 0) {
        state->payload_miP = 0;
        state->payload_algid = 0;
        state->payload_keyid = 0;
        state->dmr_so = 0;
    } else {
        state->payload_miN = 0;
        state->payload_algidR = 0;
        state->payload_keyidR = 0;
        state->dmr_soR = 0;
    }
    state->generic_talker_alias[slot][0] = '\0';
    state->p25_p2_audio_allowed[slot] = 0;
}

static void
p25_voice_clear_state_source_preserve_crypto(dsd_state* state, int slot) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    const int algid = slot == 0 ? state->payload_algid : state->payload_algidR;
    const int keyid = slot == 0 ? state->payload_keyid : state->payload_keyidR;
    const uint64_t mi = slot == 0 ? state->payload_miP : state->payload_miN;

    p25_voice_clear_state_source(state, slot);
    if (slot == 0) {
        state->payload_algid = algid;
        state->payload_keyid = keyid;
        state->payload_miP = mi;
    } else {
        state->payload_algidR = algid;
        state->payload_keyidR = keyid;
        state->payload_miN = mi;
    }
}

static void
p25_voice_flush_partial_audio(const p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot) {
    if (!ctx->vc_is_tdma) {
        return;
    }
    dsd_p25p2_flush_partial_audio_slot(opts, state, slot);
}

static void
p25_voice_close_slot_output(dsd_opts* opts, dsd_state* state, int slot) {
    if (!opts) {
        return;
    }
    /* The state machine also runs from the watchdog, outside any dispatch: it names P25 (either phase) itself, so it
       never closes another protocol's capture (issue #661). */
    dsd_mbe_out_close_protocol(opts, state, slot == 0 ? DSD_MBE_OUT_SLOT1 : DSD_MBE_OUT_SLOT2, DSD_SYNC_P25P2_POS);
}

static void
p25_voice_close_slot_media(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot) {
    if (!ctx || slot < 0 || slot > 1) {
        return;
    }
    if (state) {
        p25_voice_flush_partial_audio(ctx, opts, state, slot);
        p25_voice_close_slot_output(opts, state, slot);
        p25_voice_clear_state_source(state, slot);
        p25_crypto_reset_slot(state, slot);
    }
    ctx->slots[slot].voice_active = 0;
    ctx->slots[slot].last_active_m = 0.0;
    ctx->slots[slot].algid = 0;
    ctx->slots[slot].keyid = 0;
    ctx->slots[slot].src = 0;
    ctx->slots[slot].judged_src = 0U; // the next transmission is judged afresh
    ctx->slots[slot].source_absent = 0U;
    ctx->slots[slot].identity_checked &= 0xFEU /* ~P25_SM_IDENTITY_CHECKED_SOURCE */;
    ctx->slots[slot].crypto_attempt_m = 0.0;
}

static void
p25_voice_close_slot_media_preserve_grant(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot) {
    if (!ctx || slot < 0 || slot > 1) {
        return;
    }
    if (state) {
        p25_voice_flush_partial_audio(ctx, opts, state, slot);
        p25_voice_close_slot_output(opts, state, slot);
        state->p25_p2_audio_allowed[slot] = 0;
    }
    ctx->slots[slot].voice_active = 0;
    ctx->slots[slot].last_active_m = 0.0;
}

static void
p25_voice_close_slot_media_preserve_crypto(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot) {
    if (!ctx || slot < 0 || slot > 1) {
        return;
    }
    if (state) {
        p25_voice_flush_partial_audio(ctx, opts, state, slot);
        p25_voice_close_slot_output(opts, state, slot);
        p25_voice_clear_state_source_preserve_crypto(state, slot);
    }
    ctx->slots[slot].voice_active = 0;
    ctx->slots[slot].last_active_m = 0.0;
    ctx->slots[slot].src = 0;
    ctx->slots[slot].judged_src = 0U; // the next transmission is judged afresh
    ctx->slots[slot].source_absent = 0U;
    ctx->slots[slot].identity_checked &= 0xFEU /* ~P25_SM_IDENTITY_CHECKED_SOURCE */;
}

static void
p25_voice_close_slot_media_for_end(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot,
                                   int preserve_recent_idle_grant) {
    if (preserve_recent_idle_grant) {
        p25_voice_close_slot_media_preserve_grant(ctx, opts, state, slot);
        return;
    }
    p25_voice_close_slot_media(ctx, opts, state, slot);
}

static int
p25_voice_slot_epoch_active(const p25_sm_slot_ctx_t* slot_ctx) {
    if (!slot_ctx || !slot_ctx->grant_active) {
        return 0;
    }
    return slot_ctx->voice_active || (slot_ctx->last_start_m > 0.0 && slot_ctx->last_start_m > slot_ctx->last_stop_m);
}

static int
p25_ptt_signature_range_matches(const uint8_t lhs[P25_SM_PTT_SIGNATURE_BYTES],
                                const uint8_t rhs[P25_SM_PTT_SIGNATURE_BYTES], int first) {
    for (int i = first; i < P25_SM_PTT_SIGNATURE_BYTES; i++) {
        if (lhs[i] != rhs[i]) {
            return 0;
        }
    }
    return 1;
}

static int
p25_ptt_signature_algid_is_clear(uint8_t algid) {
    return algid == 0x00U || algid == 0x80U;
}

static int
p25_ptt_signature_matches(const uint8_t lhs[P25_SM_PTT_SIGNATURE_BYTES],
                          const uint8_t rhs[P25_SM_PTT_SIGNATURE_BYTES]) {
    const uint8_t lhs_algid = lhs[P25_PTT_SIGNATURE_ALGID_INDEX];
    const uint8_t rhs_algid = rhs[P25_PTT_SIGNATURE_ALGID_INDEX];
    const int lhs_clear = p25_ptt_signature_algid_is_clear(lhs_algid);
    const int rhs_clear = p25_ptt_signature_algid_is_clear(rhs_algid);

    if (lhs_clear || rhs_clear) {
        // MI and KID do not delimit a clear call. Some systems vary those
        // fields across redundant MAC_PTT copies, so compare the normalized
        // clear classification and the authoritative source/target identity.
        return lhs_clear && rhs_clear && p25_ptt_signature_range_matches(lhs, rhs, P25_PTT_SIGNATURE_IDENTITY_INDEX);
    }
    return p25_ptt_signature_range_matches(lhs, rhs, 0);
}

static int
p25_ptt_marker_matches(const p25_sm_ctx_t* ctx, int slot, const p25_sm_event_t* ev, double observed_m,
                       double* out_elapsed_s) {
    if (out_elapsed_s) {
        *out_elapsed_s = 0.0;
    }
    if (!ctx || !ev || slot < 0 || slot > 1 || ev->type != P25_SM_EV_PTT || !ev->ptt_signature_valid
        || ev->observed_m <= 0.0) {
        return 0;
    }

    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (!slot_ctx->ptt_signature_valid || slot_ctx->ptt_last_seen_m <= 0.0
        || !p25_ptt_signature_matches(slot_ctx->ptt_signature, ev->ptt_signature)) {
        return 0;
    }

    const double elapsed_s = observed_m - slot_ctx->ptt_last_seen_m;
    if (elapsed_s < 0.0 || elapsed_s > P25_PTT_RETRANSMIT_WINDOW_S) {
        return 0;
    }
    if (out_elapsed_s) {
        *out_elapsed_s = elapsed_s;
    }
    return 1;
}

static int
p25_voice_ptt_is_retransmission(const p25_sm_ctx_t* ctx, int slot, const p25_sm_event_t* ev, double observed_m,
                                double* out_elapsed_s) {
    return ctx && ctx->vc_is_tdma && slot >= 0 && slot <= 1 && p25_voice_slot_epoch_active(&ctx->slots[slot])
           && p25_ptt_marker_matches(ctx, slot, ev, observed_m, out_elapsed_s);
}

static void
p25_voice_accept_ptt_marker(p25_sm_ctx_t* ctx, int slot, const p25_sm_event_t* ev, double observed_m) {
    if (!ctx || !ev || slot < 0 || slot > 1 || ev->type != P25_SM_EV_PTT) {
        return;
    }
    if (!ev->ptt_signature_valid || ev->observed_m <= 0.0) {
        p25_ptt_marker_invalidate(ctx, slot);
        return;
    }

    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    DSD_MEMCPY(slot_ctx->ptt_signature, ev->ptt_signature, sizeof(slot_ctx->ptt_signature));
    slot_ctx->ptt_last_seen_m = observed_m;
    slot_ctx->ptt_signature_valid = 1;
}

static int
p25_voice_start_follows_completed_epoch(const p25_sm_slot_ctx_t* slot_ctx) {
    return slot_ctx && slot_ctx->last_start_m > 0.0 && !p25_voice_slot_epoch_active(slot_ctx);
}

// After an accepted MAC_END_PTT the FNE keeps describing the completed call for a few bursts:
// END repeats interleave with SACCH voice-user copies whose four-burst assembly began before
// the END decoded. A voice user naming the completed talker -- or naming no talker -- on the
// unchanged target inside that tail is retention of the transmission that just ended, and
// reopening an epoch from it commits a duplicate history row once the phantom epoch dies at
// hangtime or at the next talker's PTT. The time bound is what the retired identity-only
// guards lacked: outside the tail, a genuinely ACTIVE-typed voice user re-naming the same
// talker is the next transmission and still reopens the call. A changed source is fresh
// evidence and is never suppressed.
static int
p25_voice_end_repeat_tail_active(const p25_sm_slot_ctx_t* slot_ctx, double now_m) {
    // The tail belongs to the transmission the END ended: a whole later transmission inside its second (its own voice
    // start, then a close that does not restamp the END) ends it. A flag, not a stamp comparison: an END and the next
    // MAC_PTT can share one clock reading.
    return slot_ctx && slot_ctx->end_tail_open && slot_ctx->last_end_m > 0.0 && now_m >= slot_ctx->last_end_m
           && (now_m - slot_ctx->last_end_m) <= P25_POST_END_VOICE_USER_REPEAT_S;
}

static int
p25_voice_user_repeats_recent_end(const p25_sm_slot_ctx_t* slot_ctx, int target, int src, double now_m) {
    if (!slot_ctx || target <= 0 || target != slot_ctx->last_end_tg) {
        return 0;
    }
    if (p25_voice_slot_epoch_active(slot_ctx)) {
        return 0;
    }
    if (p25_source_id_known(src) && src != slot_ctx->last_end_src) {
        return 0;
    }
    return p25_voice_end_repeat_tail_active(slot_ctx, now_m);
}

int
p25_sm_voice_user_repeats_recent_end(int slot, int target, int src, double now_m) {
    const p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    if (slot < 0 || slot > 1 || ctx->state != P25_SM_TUNED || !ctx->vc_is_tdma) {
        return 0;
    }
    return p25_voice_user_repeats_recent_end(&ctx->slots[slot], target, src, now_m);
}

int
p25_sm_phase1_crypto_epoch_allowed(const dsd_opts* opts) {
    // Mirrors the voice-start rule: a trunked receiver with no traffic
    // assignment is parked on (or hunting) the control channel, where a
    // Phase 1 ESS observation can only be noise briefly false-syncing as an
    // LDU. Minting an identity-less epoch for it leaves a stale ACTIVE call
    // that the next real call's teardown flushes as a phantom TGT 0 row.
    const p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    return !(opts && opts->trunk_enable == 1 && ctx->state != P25_SM_TUNED);
}

int
p25_sm_phase1_assignment_identity(int* is_group, uint32_t* ota_target, uint32_t* policy_target) {
    const p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    if (!is_group || !ota_target || !policy_target || ctx->state != P25_SM_TUNED || ctx->vc_is_tdma) {
        return 0;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[0];
    if (!slot_ctx->grant_active || slot_ctx->data_call) {
        return 0;
    }
    const int target = slot_ctx->is_group ? slot_ctx->ota_tg : slot_ctx->dst;
    if (target <= 0) {
        return 0;
    }
    *is_group = slot_ctx->is_group ? 1 : 0;
    *ota_target = (uint32_t)target;
    *policy_target = slot_ctx->target_id > 0 ? (uint32_t)slot_ctx->target_id : 0U;
    return 1;
}

static int
p25_voice_start_target_changed(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev) {
    if (!slot_ctx || !ev || slot_ctx->is_group != (ev->is_group ? 1 : 0)) {
        return 1;
    }
    return ev->is_group ? (slot_ctx->ota_tg != ev->tg) : (slot_ctx->dst != ev->dst);
}

static int
p25_voice_start_assignment_source_is_fresh(const p25_sm_slot_ctx_t* slot_ctx) {
    // The retained source identifies the current assignment only until a
    // transmission completes on it. After that, only a newer grant or an
    // identity-bearing start re-validates it; inheriting it into the next
    // epoch would attribute a new transmission to the previous talker.
    if (!slot_ctx) {
        return 0;
    }
    return !p25_voice_start_follows_completed_epoch(slot_ctx) || slot_ctx->last_grant_m > slot_ctx->last_stop_m;
}

static int
p25_voice_start_source_changed(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev) {
    return slot_ctx && ev && p25_source_id_known(slot_ctx->src) && p25_source_id_known(ev->src)
           && slot_ctx->src != ev->src;
}

static int
p25_voice_start_assignment_service_is_fresh(const p25_sm_slot_ctx_t* slot_ctx) {
    // The retained service options follow the same freshness rule as the
    // retained source: they describe the next transmission only while a grant
    // re-validates the assignment. Control channels keep repeating the call's
    // grant (with its clear/enc service bits) through hangtime, so a completed
    // transmission whose assignment the CC has re-announced since the stop may
    // classify the next same-identity transmission from those bits instead of
    // starting every one encryption-pending and muting clear voice until ESS
    // decodes.
    return p25_voice_start_assignment_source_is_fresh(slot_ctx);
}

static int
p25_voice_start_is_p2_ptt(const p25_sm_ctx_t* ctx, const p25_sm_event_t* ev) {
    return ctx && ev && ctx->vc_is_tdma && ev->type == P25_SM_EV_PTT;
}

/* A telephone interconnect call carries no source field (issue #1041): a voice start that enters one on a slot whose call
 * names a talker, or names a talker on a slot whose call is one, starts another call. */
static int
p25_voice_start_crosses_telephone_call(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* input) {
    if (!input->identity_valid) {
        return 0;
    }
    if (input->source_absent) {
        return p25_source_id_known(slot_ctx->src);
    }
    return slot_ctx->source_absent != 0U && p25_source_id_known(input->src);
}

/* A telephone voice user on a slot not yet known to carry one publishes that its call has no source (issue #1041). */
static int
p25_voice_start_learns_telephone_call(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* input) {
    return input->identity_valid && input->source_absent && slot_ctx->source_absent == 0U;
}

static int
p25_voice_start_begins_new_epoch(const p25_sm_ctx_t* ctx, const p25_sm_slot_ctx_t* slot_ctx,
                                 const p25_sm_event_t* input, const p25_sm_event_t* call_ev, int ptt_retransmit) {
    return (p25_voice_start_is_p2_ptt(ctx, input) && !ptt_retransmit) || !p25_voice_slot_epoch_active(slot_ctx)
           || p25_voice_start_target_changed(slot_ctx, call_ev) || p25_voice_start_source_changed(slot_ctx, call_ev)
           || p25_voice_start_crosses_telephone_call(slot_ctx, input);
}

static int
p25_voice_start_requires_unknown_service(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev) {
    return !p25_voice_start_assignment_service_is_fresh(slot_ctx) || p25_voice_start_target_changed(slot_ctx, ev)
           || p25_voice_start_source_changed(slot_ctx, ev);
}

/* The verdict of @p src, the source the slot's ACTIVE canonical call carries: the published identity's when that call
 * is the epoch the SM last published and that publication named @p src, as it counts now (p25_published_verdicts_now():
 * none earned under another reception); unchecked when anything else set it. */
static uint8_t
p25_voice_canonical_source_checked(const dsd_state* state, int slot, const p25_sm_slot_ctx_t* slot_ctx, int src) {
    const p25_sm_published_identity* published = &slot_ctx->published;
    dsd_call_snapshot call;
    if (!p25_source_id_known(src) || published->epoch == 0U || published->source != (uint32_t)src
        || dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.epoch != published->epoch) {
        return 0U;
    }
    return (uint8_t)(p25_published_verdicts_now(published, state) & P25_SM_IDENTITY_CHECKED_SOURCE);
}

/* The source of the slot's ACTIVE canonical call, while that call is the assignment's: the same kind and target. A
 * call of another target (a voice user of another talkgroup took the slot) names no talker of the assignment's call, so
 * an addressless voice start never pairs its talker with the assignment's target. */
static int
p25_voice_assignment_call_src(const dsd_state* state, int slot, const p25_sm_slot_ctx_t* slot_ctx) {
    dsd_call_snapshot call;
    if (!state || dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.ota_source_id > (uint64_t)INT_MAX) {
        return 0;
    }
    const p25_sm_identity_claim held = p25_sm_slot_claim(slot_ctx, state);
    if (held.target == 0U || call.ota_target_id != (uint64_t)held.target || (uint8_t)call.kind != held.kind) {
        return 0;
    }
    return (int)call.ota_source_id;
}

static void
p25_voice_start_fill_anonymous_identity(const dsd_state* state, int slot, const p25_sm_slot_ctx_t* slot_ctx,
                                        p25_sm_event_t* out) {
    out->is_group = slot_ctx->is_group;
    out->tg = slot_ctx->is_group ? slot_ctx->ota_tg : 0;
    out->dst = slot_ctx->is_group ? 0 : slot_ctx->dst;
    // One call's identity: the talker of the canonical call only while it is the assignment's call.
    out->src = p25_voice_assignment_call_src(state, slot, slot_ctx);
    // Every field comes from somewhere else, and keeps the verdict it has there.
    const uint8_t assignment = p25_slot_verdicts_now(slot_ctx, state);
    uint8_t source_checked = p25_voice_canonical_source_checked(state, slot, slot_ctx, out->src);
    if (!p25_source_id_known(out->src) && p25_voice_start_assignment_source_is_fresh(slot_ctx)) {
        out->src = slot_ctx->src;
        source_checked = (uint8_t)(assignment & P25_SM_IDENTITY_CHECKED_SOURCE);
    }
    out->identity_checked =
        (uint8_t)((assignment & (P25_SM_IDENTITY_CHECKED_TARGET | P25_SM_IDENTITY_CHECKED_KIND)) | source_checked);

    // A source-less PTT/ACTIVE after a completed transmission inherits no
    // service options from the preceding epoch. Only a grant that re-validated
    // the assignment since the stop may classify the new epoch; otherwise keep
    // crypto classification pending until ESS/LCW proves it clear.
    out->svc_bits = p25_voice_start_assignment_service_is_fresh(slot_ctx) ? slot_ctx->svc_bits : P25_SM_SVC_UNKNOWN;
}

static void
p25_voice_start_preserve_assignment_source(const p25_sm_slot_ctx_t* slot_ctx, const dsd_state* state,
                                           p25_sm_event_t* out) {
    if (slot_ctx && out && !p25_source_id_known(out->src) && !p25_voice_start_target_changed(slot_ctx, out)
        && p25_voice_start_assignment_source_is_fresh(slot_ctx)) {
        // A source-less message names no talker: the inherited one keeps the assignment's verdict as it counts now,
        // never this message's.
        out->src = slot_ctx->src;
        out->identity_checked = (uint8_t)((out->identity_checked & 0xFEU /* ~P25_SM_IDENTITY_CHECKED_SOURCE */)
                                          | (p25_slot_verdicts_now(slot_ctx, state) & P25_SM_IDENTITY_CHECKED_SOURCE));
    }
}

static int
p25_voice_start_resolve_service_bits(const p25_sm_ctx_t* ctx, const p25_sm_slot_ctx_t* slot_ctx,
                                     const p25_sm_event_t* input, const p25_sm_event_t* call_ev) {
    if (p25_sm_svc_bits_valid(input->svc_bits)) {
        return input->svc_bits;
    }
    if (p25_voice_start_is_p2_ptt(ctx, input) && p25_voice_slot_epoch_active(slot_ctx)) {
        return P25_SM_SVC_UNKNOWN;
    }
    return p25_voice_start_requires_unknown_service(slot_ctx, call_ev) ? P25_SM_SVC_UNKNOWN : slot_ctx->svc_bits;
}

static void
p25_voice_start_apply_decoded_identity(const p25_sm_ctx_t* ctx, const p25_sm_slot_ctx_t* slot_ctx,
                                       const dsd_state* state, const p25_sm_event_t* input, p25_sm_event_t* out) {
    // Phase 2 MAC_PTT exposes a 16-bit group-address field, but no 24-bit
    // private destination. Preserve an accepted private assignment instead of
    // reclassifying that field as an authoritative group.
    if (input->type == P25_SM_EV_PTT && !slot_ctx->is_group && input->is_group) {
        out->is_group = 0;
        out->tg = 0;
        out->dst = slot_ctx->dst;
        // The destination and the private kind are the assignment's, with its verdicts.
        out->identity_checked = (uint8_t)((out->identity_checked & P25_SM_IDENTITY_CHECKED_SOURCE)
                                          | (p25_slot_verdicts_now(slot_ctx, state)
                                             & (P25_SM_IDENTITY_CHECKED_TARGET | P25_SM_IDENTITY_CHECKED_KIND)));
    }
    if (!input->source_absent) {
        // Skipped for message types that carry no source field at all
        // (telephone interconnect): there is no talker to recover, so
        // inheriting the assignment's source would misattribute the call.
        p25_voice_start_preserve_assignment_source(slot_ctx, state, out);
    }
    out->svc_bits = p25_voice_start_resolve_service_bits(ctx, slot_ctx, input, out);
}

static int
p25_voice_start_build_identity(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot, const p25_sm_event_t* input,
                               p25_sm_event_t* out) {
    if (!ctx || !input || !out || slot < 0 || slot > 1) {
        return 0;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (!slot_ctx->grant_active || slot_ctx->freq_hz <= 0) {
        return 0;
    }

    *out = *input;
    out->type = P25_SM_EV_GRANT;
    out->slot = ctx->vc_is_tdma ? slot : -1;
    out->channel = slot_ctx->channel;
    out->freq_hz = slot_ctx->freq_hz;
    out->grant_provenance = P25_SM_GRANT_PROVENANCE_ASSIGNMENT;
    out->data_call_override = -1;
    out->facch = 0;
    if (!p25_source_id_known(out->src)) {
        // Normalize the fixed-network placeholders (0xFFFFFD call processing,
        // 0xFFFFFF all-subscribers) to "no source" up front, before anything
        // downstream reads out->src. Normalizing only at the end would let a
        // placeholder look like a present source to the inherit step below and
        // discard a real talker the grant already named.
        out->src = 0;
    }

    if (!input->identity_valid) {
        p25_voice_start_fill_anonymous_identity(state, slot, slot_ctx, out);
    } else {
        p25_voice_start_apply_decoded_identity(ctx, slot_ctx, state, input, out);
    }
    out->identity_valid = 1;
    if (!p25_source_id_known(out->src)) {
        out->src = 0;
    }
    return p25_grant_ota_target_id(out) > 0;
}

static int
p25_voice_start_service_changed(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev) {
    return slot_ctx && ev && p25_sm_svc_bits_valid(ev->svc_bits) && slot_ctx->svc_bits != ev->svc_bits;
}

typedef struct {
    int new_epoch;
    int service_changed;
    int requires_update;
    int preserve_crypto_classification;
    int coalesce_canonical_epoch;
    // Captured before commit closes slot media: whether voice was decoded
    // continuously right up to this observation. Extends the coalesce window
    // for a first-seen PTT naming the transmission already on the air.
    int continuous_activity;
    int ptt_evidence;
    // The update only puts back on the canonical slot an identity it lost (p25_voice_canonical_lacks_identity()):
    // the call and its crypto are unchanged, so nothing is reclassified.
    int identity_recovery;
    // The decoded message's source field held a special address: whatever talker the call keeps, it is not checked.
    int source_placeholder;
    // It named the talker by its home SUID alone (p25_sm_identity_claim::home_alone).
    int home_alone;
} p25_voice_start_changes_t;

static int
p25_p1_identity_is_pending(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    if (!ctx || !state) {
        return 0;
    }
    return !ctx->vc_is_tdma && slot == 0 && state->p25_p1_identity_pending;
}

static void
p25_p1_identity_clear(dsd_state* state) {
    if (state) {
        state->p25_p1_identity_pending = 0;
        state->p25_p1_identity_epoch_started = 0;
    }
}

static void
p25_p1_hdu_crypto_consume_identity(const p25_sm_ctx_t* ctx, dsd_state* state, const p25_sm_event_t* input) {
    if (ctx && state && input && !ctx->vc_is_tdma && input->identity_valid) {
        state->p25_p1_hdu_crypto_fresh = 0;
    }
}

// A PTT normally keeps its own canonical epoch: PTT is per-transmission
// evidence. The exception is the transmission that is already being observed
// live: a tune that lands so a GVCU/MAC_ACTIVE decodes before one of the
// transmission-start MAC_PTT repeats begins the canonical epoch from that
// observation, and letting the first-seen PTT force a second epoch commits
// the observation epoch's freshly built row as a duplicate event. The PTT may
// therefore fold into a young matching epoch only while that epoch has not
// already accepted a PTT of its own -- a second, differently-signed PTT is
// the next transmission and must begin its own epoch.
static int
p25_voice_ptt_start_may_coalesce(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    dsd_call_snapshot current;
    if (dsd_call_state_get(state, (uint8_t)slot, &current) <= 0 || current.phase != DSD_CALL_PHASE_ACTIVE) {
        return 0;
    }
    return ctx->slots[slot].ptt_canonical_epoch != current.epoch;
}

// Whether the canonical slot has lost the call a decoded identity-bearing event names, while the SM still follows it.
// The engine's no-carrier pass ends the canonical calls as a sync loss without telling the SM, so after a fade longer
// than the reacquire window the call either stays ended (an LC decodes before the ESS) or comes back without its
// source: the clear ESS reopens it from the assignment's target alone (p25_crypto_ensure_phase1_call()). Every later
// LC re-describes what the SM already holds, so without this the radio ID never returns for the rest of the
// transmission. Only a source the event decoded itself counts: one inherited from the assignment could belong to the
// talker before the fade. Terminator, unverified-terminator and explicit ends are not reopened here.
static int
p25_voice_canonical_lacks_identity(const dsd_state* state, int slot, const p25_sm_event_t* input,
                                   const p25_sm_event_t* call_ev) {
    if (!input->identity_valid || !p25_source_id_known(input->src)) {
        return 0;
    }
    dsd_call_snapshot current;
    if (dsd_call_state_get(state, (uint8_t)slot, &current) <= 0) {
        return 0;
    }
    if (current.phase == DSD_CALL_PHASE_ENDED) {
        return current.end_reason == (uint8_t)DSD_CALL_END_SYNC_LOSS;
    }
    if (current.phase != DSD_CALL_PHASE_ACTIVE || !DSD_SYNC_IS_P25(current.protocol)) {
        return 0;
    }
    if (current.ota_target_id == 0U && current.policy_target_id == 0U) {
        return 1;
    }
    const uint64_t target = (uint64_t)(uint32_t)p25_grant_ota_target_id(call_ev);
    return current.ota_target_id == target && current.ota_source_id == 0U;
}

/* A telephone voice user (issue #1041) on a call the canonical slot lost or reopened without its telephone mark (a
 * sync-loss end, or the ESS reopening it from the assignment's target alone after a long fade): put the mark back
 * as identity recovery does, without reclassifying the call. */
static int
p25_voice_canonical_lacks_telephone_mark(const dsd_state* state, int slot, const p25_sm_event_t* input,
                                         const p25_sm_event_t* call_ev) {
    if (!input->identity_valid || !input->source_absent) {
        return 0;
    }
    dsd_call_snapshot current;
    if (dsd_call_state_get(state, (uint8_t)slot, &current) <= 0) {
        return 0;
    }
    if (current.phase == DSD_CALL_PHASE_ENDED) {
        return current.end_reason == (uint8_t)DSD_CALL_END_SYNC_LOSS;
    }
    if (current.phase != DSD_CALL_PHASE_ACTIVE || !DSD_SYNC_IS_P25(current.protocol) || current.ota_source_id != 0U
        || current.source_absent != 0U) {
        return 0;
    }
    // An identity-less epoch the vocoder opened after a fade, or the assignment's own target reopened by the ESS.
    return (current.ota_target_id == 0U && current.policy_target_id == 0U)
           || current.ota_target_id == (uint64_t)(uint32_t)p25_grant_ota_target_id(call_ev);
}

static int
p25_voice_canonical_needs_identity(const dsd_state* state, int slot, const p25_sm_event_t* input,
                                   const p25_sm_event_t* call_ev) {
    return p25_voice_canonical_lacks_identity(state, slot, input, call_ev)
           || p25_voice_canonical_lacks_telephone_mark(state, slot, input, call_ev);
}

static p25_voice_start_changes_t
p25_voice_start_classify_changes(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot,
                                 const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* input,
                                 const p25_sm_event_t* call_ev, int ptt_retransmit) {
    p25_voice_start_changes_t changes = {0};
    const int learned_source = !p25_source_id_known(slot_ctx->src) && p25_source_id_known(call_ev->src);
    const int learned_telephone = p25_voice_start_learns_telephone_call(slot_ctx, input);

    changes.service_changed = p25_voice_start_service_changed(slot_ctx, call_ev);
    changes.new_epoch = p25_voice_start_begins_new_epoch(ctx, slot_ctx, input, call_ev, ptt_retransmit);
    changes.requires_update = changes.new_epoch || changes.service_changed || learned_source || learned_telephone;
    if (!changes.requires_update && p25_voice_slot_epoch_active(slot_ctx)
        && p25_voice_canonical_needs_identity(state, slot, input, call_ev)) {
        // new_epoch stays 0: the publish is a CONTINUE, which fills the ACTIVE epoch in place or, after a sync-loss
        // end, opens the resumed segment with the identity this event decoded.
        changes.requires_update = 1;
        changes.identity_recovery = 1;
    }
    changes.ptt_evidence = p25_voice_start_is_p2_ptt(ctx, input);
    changes.source_placeholder =
        input->identity_valid ? (int)(p25_source_id_is_placeholder(input->src) || input->source_nonlocal) : 0;
    changes.home_alone = input->identity_valid ? (int)p25_sm_event_claim(input).home_alone : 0;
    // An ACTIVE-driven start may always fold into the epoch the
    // traffic-channel observation of the same transmission just began. A PTT
    // may do the same only for an epoch no PTT has claimed yet; identity and
    // age matching stay with p25_call_begin_coalesces_into_active_epoch().
    changes.coalesce_canonical_epoch =
        input->type == P25_SM_EV_ACTIVE
        || (changes.new_epoch && changes.ptt_evidence && p25_voice_ptt_start_may_coalesce(ctx, state, slot));
    changes.continuous_activity =
        p25_call_slot_activity_is_continuous(slot_ctx, input->observed_m > 0.0 ? input->observed_m : 0.0);
    return changes;
}

static int
p25_voice_start_has_current_p1_crypto(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    if (!ctx || !state || ctx->vc_is_tdma || slot < 0 || slot > 1 || ctx->slots[slot].data_call) {
        return 0;
    }

    // A definitive ALGID is safe to retain within the current identity, after
    // an explicit boundary, or when a fresh HDU proves it belongs to the
    // transmission that is now occupying a carrier with a missed terminator.
    // An armed clear-service conflict is also definitive metadata even though
    // its classification remains pending corroboration.
    return state->payload_algid != 0
           && (p25_crypto_audio_ready(state, 0) || state->p25_crypto_state[0] == DSD_P25_CRYPTO_BLOCKED
               || state->p25_p1_crypto_conflict.active);
}

static int
p25_voice_start_should_preserve_p1_crypto(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot,
                                          const p25_sm_event_t* input, const p25_voice_start_changes_t* changes) {
    if (!state || !input || !changes || !p25_voice_start_has_current_p1_crypto(ctx, state, slot)) {
        return 0;
    }

    // HDU belongs to the transmission currently occupying the carrier, even
    // when the retained assignment still names the preceding target. Preserve
    // its tuple while policy and media wait for an identity-bearing LCW.
    return state->p25_p1_identity_pending || state->p25_p1_hdu_crypto_fresh || !changes->new_epoch
           || !input->identity_valid;
}

static int
p25_voice_start_finish_p1_identity(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot,
                                   const p25_sm_event_t* call_ev) {
    if (!p25_p1_identity_is_pending(ctx, state, slot)) {
        return 1;
    }

    p25_p1_identity_clear(state);
    if (state->payload_algid == 0) {
        return 1;
    }
    if (p25_crypto_p1_defer_clear_conflict(state, call_ev->svc_bits)) {
        p25_sm_event_t pending = p25_sm_ev_crypto_pending_epoch(0);
        handle_crypto_pending(ctx, opts, state, &pending);
        return 1;
    }
    if (state->p25_crypto_state[0] == DSD_P25_CRYPTO_BLOCKED) {
        const int target = call_ev->is_group ? call_ev->tg : call_ev->dst;
        p25_sm_event_t enc = p25_sm_ev_enc(0, state->payload_algid, state->payload_keyid, target);
        handle_enc(ctx, opts, state, &enc);
        return ctx->state == P25_SM_TUNED && ctx->slots[0].grant_active;
    }
    state->p25_p2_audio_allowed[0] = dsd_p25p2_decode_audio_allowed(opts, state, 0, state->payload_algid);
    return 1;
}

static void
p25_voice_start_update_crypto(p25_sm_ctx_t* ctx, dsd_state* state, int slot, int logical_slot,
                              const p25_sm_event_t* call_ev, const p25_grant_eval_ctx_t* eval_ctx,
                              const p25_voice_start_changes_t* changes, double now_m) {
    if (changes->identity_recovery) {
        // Not even for a regroup clear override: the ESS that reopened the call already classified it, and starting
        // the classification again would drop that tuple and reset the running vocoder.
        return;
    }
    const int force_clear = eval_ctx && eval_ctx->enc_override_clear;
    const int pending_p1_identity = p25_p1_identity_is_pending(ctx, state, slot);
    if (changes->preserve_crypto_classification && !force_clear) {
        if (state && state->p25_p1_crypto_conflict.active) {
            if (!p25_slot_crypto_attempt_current(&ctx->slots[slot])) {
                p25_slot_stamp_crypto_attempt(&ctx->slots[slot], now_m);
            }
        } else {
            ctx->slots[slot].crypto_attempt_m = 0.0;
        }
        return;
    }
    if (!changes->new_epoch && !changes->service_changed && !force_clear && !pending_p1_identity) {
        return;
    }

    const int restore_clear_audio = state && state->p25_p2_audio_allowed[logical_slot];
    p25_grant_begin_crypto_classification(ctx, state, call_ev, eval_ctx, slot, 0, now_m);
    if (restore_clear_audio && p25_crypto_audio_ready(state, logical_slot)) {
        state->p25_p2_audio_allowed[logical_slot] = 1;
    }
}

// A slot that changes hands drops any reprobe marking: it belonged to the
// identity being replaced, and leaving it on would deny the new call the
// acquisition deferral it never had reason to lose.
static void
p25_voice_start_clear_stale_reprobe(p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* call_ev) {
    const int is_group = call_ev->is_group ? 1 : 0;
    if (slot_ctx->is_group != is_group || p25_slot_ota_target(slot_ctx) != p25_grant_ota_target_id(call_ev)) {
        slot_ctx->enc_lockout_reprobe = 0;
    }
}

/* The slot's flags once @p call_ev is committed: each field's verdict as the voice start resolved it (the message's
 * own, or the assignment's for an inherited one), plus, within the epoch (@p changes new_epoch 0), the flag the field
 * already had at the same value. A field with no value carries none, and a source the message's special address left
 * for display carries none either. Read before media close drops the slot's source. */
static uint8_t
p25_voice_start_committed_verdicts(const p25_sm_slot_ctx_t* slot_ctx, const dsd_state* state,
                                   const p25_sm_event_t* call_ev, const p25_voice_start_changes_t* changes) {
    const p25_sm_identity_claim held = p25_sm_slot_claim(slot_ctx, state);
    const p25_sm_identity_claim next = p25_sm_event_claim(call_ev);
    uint8_t verdicts = next.checked;
    if (!changes->new_epoch) {
        verdicts |= (uint8_t)(held.checked & p25_sm_claim_names(&held, next.source, next.target, next.kind));
    }
    if (next.source == 0U || changes->source_placeholder) {
        verdicts &= (uint8_t)(P25_SM_IDENTITY_CHECKED_TARGET | P25_SM_IDENTITY_CHECKED_KIND);
    }
    return verdicts;
}

/* A voice start that changes nothing about the call still confirms the fields it names: a passed check promotes them
 * in the assignment and in the call's record, without a new epoch or a new crypto classification. */
static void
p25_voice_start_promote_identity(p25_sm_ctx_t* ctx, dsd_state* state, int slot, const p25_sm_event_t* input) {
    if (!input->identity_valid) {
        return;
    }
    const p25_sm_identity_claim claim = p25_sm_event_claim(input);
    p25_slot_promote_identity(&ctx->slots[slot], state, &claim);
    p25_sm_merge_published_identity(&ctx->slots[slot].published, state, slot, &claim);
}

/* A voice start whose message named a special address in its source field: the call's record loses its source flag
 * too, however the call came out (the same epoch or a new one). */
static void
p25_voice_start_withdraw_placeholder_source(p25_sm_slot_ctx_t* slot_ctx, dsd_state* state, int slot,
                                            const p25_voice_start_changes_t* changes) {
    if (changes->source_placeholder) {
        const p25_sm_identity_claim withdraw = {.kind = (uint8_t)DSD_CALL_KIND_UNKNOWN,
                                                .source_placeholder = 1U,
                                                .home_alone = (uint8_t)(changes->home_alone != 0)};
        p25_sm_merge_published_identity(&slot_ctx->published, state, slot, &withdraw);
    }
}

/* A committed voice start whose own source check passed names the assignment's last checked talker
 * (p25_sm_slot_ctx_t::checked_src); a source it inherited from the assignment names none. */
static void
p25_voice_start_note_checked_talker(p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* input) {
    if (input->identity_valid) {
        const p25_sm_identity_claim claim = p25_sm_event_claim(input);
        p25_slot_note_checked_talker(slot_ctx, &claim);
    }
}

/* The telephone-call mark belongs to the continuing call (issue #1041): kept by a start that names neither a talker nor
 * another call, set by one that carries no source field, dropped otherwise. */
static uint8_t
p25_voice_start_next_source_absent(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* call_ev,
                                   const p25_voice_start_changes_t* changes) {
    if (call_ev->source_absent) {
        return 1U;
    }
    /* A new transmission a PTT begins (not folded into the epoch on the air) is not the telephone call either. */
    const int new_ptt_transmission = changes->new_epoch && changes->ptt_evidence && !changes->coalesce_canonical_epoch;
    if (p25_source_id_known(call_ev->src) || p25_voice_start_target_changed(slot_ctx, call_ev)
        || new_ptt_transmission) {
        return 0U;
    }
    return slot_ctx->source_absent;
}

/* The slot's telephone-call mark (issue #1041); entering a telephone call forgets the radio's checked talker: the radio's
 * call was another. */
static void
p25_slot_set_source_absent(p25_sm_slot_ctx_t* slot_ctx, uint8_t source_absent, const p25_sm_event_t* call_ev) {
    slot_ctx->source_absent = source_absent;
    if (call_ev->source_absent) {
        slot_ctx->checked_src = 0U;
    }
}

static void
p25_voice_start_commit_identity(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot,
                                const p25_sm_event_t* call_ev, const dsd_tg_policy_decision* decision,
                                const p25_grant_eval_ctx_t* eval_ctx, const p25_voice_start_changes_t* changes,
                                double now_m) {
    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    const int logical_slot = ctx->vc_is_tdma ? slot : 0;
    const uint8_t verdicts = p25_voice_start_committed_verdicts(slot_ctx, state, call_ev, changes);
    const uint8_t source_absent =
        p25_voice_start_next_source_absent(slot_ctx, call_ev, changes); // read before the slot changes

    if (changes->new_epoch) {
        p25_ptt_marker_invalidate(ctx, slot);
    }
    if (changes->new_epoch && slot_ctx->voice_active) {
        (void)dsd_tg_policy_clear_active_call(state, ctx->vc_is_tdma ? slot : -1);
        if (changes->preserve_crypto_classification) {
            p25_voice_close_slot_media_preserve_crypto(ctx, opts, state, slot);
        } else {
            p25_voice_close_slot_media(ctx, opts, state, slot);
        }
    }

    const int target_id = p25_grant_target_id(call_ev, decision);
    const int ota_target = p25_grant_ota_target_id(call_ev);
    dsd_tg_policy_call_route route;
    p25_grant_fill_route(&route, call_ev, slot_ctx->freq_hz, ctx->vc_is_tdma ? slot : -1, 0, ota_target);
    p25_voice_start_clear_stale_reprobe(slot_ctx, call_ev);
    p25_slot_note_follow(slot_ctx, ota_target, call_ev->is_group, slot_ctx->freq_hz,
                         p25_sm_effective_hangtime(state, ctx->config.hangtime_s), now_m);
    slot_ctx->target_id = target_id;
    slot_ctx->ota_tg = call_ev->is_group ? call_ev->tg : 0;
    slot_ctx->dst = call_ev->is_group ? 0 : call_ev->dst;
    slot_ctx->src = call_ev->src;
    slot_ctx->judged_src = p25_call_positive_id(call_ev->src); // the recheck's subscriber (build_identity: 0 or one)
    p25_slot_set_source_absent(slot_ctx, source_absent, call_ev);
    slot_ctx->is_group = call_ev->is_group ? 1 : 0;
    slot_ctx->identity_checked = verdicts;
    slot_ctx->identity_rx_gen = dsd_state_reception_generation(state); // the verdicts were all read as they count now
    slot_ctx->svc_bits = call_ev->svc_bits;
    slot_ctx->enc_override_clear = eval_ctx->enc_override_clear ? 1 : 0;
    p25_slot_note_grant(slot_ctx, now_m);
    slot_ctx->tg = target_id;
    ctx->vc_tg = target_id;
    ctx->vc_src = call_ev->src;
    p25_voice_set_state_identity(state, slot, call_ev);
    // Voice on the carrier the SM holds describes what it follows; only an accepted grant is a takeover.
    (void)dsd_tg_policy_describe_followed_call(state, &route, decision, p25_slot_followed_since(slot_ctx, now_m),
                                               now_m);
    p25_voice_start_update_crypto(ctx, state, slot, logical_slot, call_ev, eval_ctx, changes, now_m);
    p25_call_publish_observation(ctx, opts, state, slot, changes->new_epoch, changes->coalesce_canonical_epoch,
                                 changes->continuous_activity, P25_CALL_OBS_VOICE_EVIDENCE, now_m);
    p25_voice_start_withdraw_placeholder_source(slot_ctx, state, slot, changes);
    if (changes->ptt_evidence) {
        // Whether this PTT began the epoch or folded into one an ACTIVE
        // observation began, the epoch now contains a PTT: the next
        // differently-signed PTT is the next transmission and must not
        // coalesce into it. Read back rather than assumed: the publish may
        // have declined (no assignment target), leaving no epoch to claim.
        dsd_call_snapshot current;
        if (dsd_call_state_get(state, (uint8_t)slot, &current) > 0 && current.phase == DSD_CALL_PHASE_ACTIVE) {
            slot_ctx->ptt_canonical_epoch = current.epoch;
        }
    }
}

/* A recheck rejected the call for more than a radio reason: the slot is released as before; the companion slot is
 * untouched (p25_voice_release_or_preserve_companion()). */
static void
p25_voice_start_release_rejected(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot, double now_m) {
    p25_call_end_slot_p25(opts, state, slot, now_m);
    p25_voice_close_slot_media(ctx, opts, state, slot);
    p25_voice_clear_slot_grant(ctx, opts, state, slot);
    p25_voice_clear_slot_burst(state, slot);
    p25_voice_release_or_preserve_companion(ctx, opts, state, slot, "policy-reject", "policy_reject_slot_only",
                                            "policy-reject-slot-only");
}

/* Whether the voice start's own message names, with its source check passed (p25_sm_event_verdicts(): not soft, not
 * a special address, not a home of another system), a subscriber the slot's assignment was not judged with
 * (p25_sm_slot_ctx_t::judged_src). An inherited or anonymous source never counts. */
static int
p25_voice_start_names_unjudged_talker(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* input) {
    return input->identity_valid && p25_source_id_known(input->src)
           && (p25_sm_event_verdicts(input) & P25_SM_IDENTITY_CHECKED_SOURCE) != 0U
           && (uint32_t)input->src != slot_ctx->judged_src;
}

/* A voice start that changes nothing else about the call but names a talker no committed decision judged (issue
 * #1041: a Phase 2 MAC_ACTIVE whose voice user the VPDU pass already moved onto the slot): judge it as the voice start
 * does, and nothing more. A rejection that is not only a radio's releases the slot; otherwise the followed-call ledger
 * takes the call with that talker. No crypto, grant timing, media or epoch change. 0 when released. */
/* How a voice start is judged (grant_allowed()). It notes an affiliation only when both were checked: its own
   message, read before any inheritance, and the talker the call is judged with (issue #1136). So neither of these
   notes one, though each is judged as any voice start: a start whose own message names a call identity without having
   checked its talker (a Phase 1 link control that only the soft-erasure RS retry recovered), even when the talker it
   is judged with is a checked one the call inherited from the assignment
   (p25_voice_start_preserve_assignment_source()); and a checked start that names no talker of its own and inherits
   one nothing checked. A start that names no identity of its own (an activity mark) on a checked talker, and a
   checked start, are judged as before. */
static p25_grant_eval_mode_e
p25_voice_start_eval_mode(const p25_sm_event_t* input, const p25_sm_event_t* call_ev) {
    /* The message: its own check, and a source that a Source ID Extension qualifies names no local radio. One that
       names no talker at all (source 0, a special address) is judged by the talker the call inherits. The talker: as
       p25_sm_event_verdicts() gives it, where a source that names no local radio is never checked. */
    const int message_unchecked =
        input->identity_valid
        && ((input->identity_checked & P25_SM_IDENTITY_CHECKED_SOURCE) == 0U || input->source_nonlocal);
    const int talker_unchecked = (p25_sm_event_verdicts(call_ev) & P25_SM_IDENTITY_CHECKED_SOURCE) == 0U;
    return (message_unchecked || talker_unchecked) ? P25_GRANT_EVAL_UNCHECKED_VOICE_START : P25_GRANT_EVAL_RECHECK;
}

static int
p25_voice_start_recheck_named_talker(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot,
                                     const p25_sm_event_t* call_ev, double now_m) {
    dsd_tg_policy_decision decision;
    DSD_MEMSET(&decision, 0, sizeof(decision));
    p25_grant_eval_ctx_t eval_ctx;
    // Only a talker its own checked message names reaches this (p25_voice_start_names_unjudged_talker()).
    const int admitted = grant_allowed(ctx, opts, state, call_ev, &decision, &eval_ctx, P25_GRANT_EVAL_RECHECK);
    if (!admitted && !dsd_tg_policy_decision_only_radio_blocks(&decision)) {
        p25_voice_start_release_rejected(ctx, opts, state, slot, now_m);
        return 0;
    }
    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    p25_sm_diagf(opts, state, ctx, admitted ? "voice_source_recheck" : "voice_radio_blocked",
                 "slot=%d target=%d src=%d", slot, p25_grant_ota_target_id(call_ev), call_ev->src);
    dsd_tg_policy_call_route route;
    p25_grant_fill_route(&route, call_ev, slot_ctx->freq_hz, ctx->vc_is_tdma ? slot : -1, 0,
                         p25_grant_ota_target_id(call_ev));
    (void)dsd_tg_policy_describe_followed_call(state, &route, &decision, p25_slot_followed_since(slot_ctx, now_m),
                                               now_m);
    ctx->vc_tg = p25_grant_target_id(call_ev, &decision); // the carrier's pair, as a committed voice start sets it
    ctx->vc_src = call_ev->src;
    slot_ctx->judged_src = (uint32_t)call_ev->src;
    return 1;
}

/* A voice start that changes nothing about the call: a talker its own checked message names for the first time is
 * judged (p25_voice_start_recheck_named_talker(), 0 when that released the slot); otherwise the fields it names are
 * promoted, and a patched call is re-resolved on it. */
static int
p25_voice_start_apply_unchanged(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot,
                                const p25_sm_event_t* input, const p25_sm_event_t* call_ev, double now_m) {
    if (p25_voice_start_names_unjudged_talker(&ctx->slots[slot], input)
        && !p25_voice_start_recheck_named_talker(ctx, opts, state, slot, call_ev, now_m)) {
        return 0;
    }
    p25_voice_start_promote_identity(ctx, state, slot, input);
    p25_p1_hdu_crypto_consume_identity(ctx, state, input);
    p25_slot_refresh_patch(ctx, opts, state, slot, now_m);
    return 1;
}

static int
p25_voice_start_apply_identity(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot,
                               const p25_sm_event_t* input, double now_m, int ptt_retransmit, int* out_new_epoch) {
    p25_sm_event_t call_ev;
    if (out_new_epoch) {
        *out_new_epoch = !ctx->slots[slot].voice_active;
    }
    /* Verdicts the assignment earned under an earlier reception are not this one's: nothing inherits them. */
    p25_slot_bind_reception(&ctx->slots[slot], state);
    if (!p25_voice_start_build_identity(ctx, state, slot, input, &call_ev)) {
        p25_sm_diagf(opts, state, ctx, "voice_activity_ignored", "reason=no-assignment slot=%d kind=%d", slot,
                     (int)input->type);
        return 0;
    }

    const int pending_p1_identity = state && state->p25_p1_identity_pending && !ctx->vc_is_tdma && slot == 0;
    if (pending_p1_identity && !input->identity_valid) {
        state->p25_p2_audio_allowed[0] = 0;
        p25_sm_diagf(opts, state, ctx, "voice_identity_wait", "slot=0 algid=0x%02X keyid=0x%04X", state->payload_algid,
                     state->payload_keyid);
        return 1;
    }

    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    p25_voice_start_changes_t changes =
        p25_voice_start_classify_changes(ctx, state, slot, slot_ctx, input, &call_ev, ptt_retransmit);
    if (pending_p1_identity) {
        // A fresh HDU's identity completion, not a recovery: its crypto still has to be applied.
        changes.requires_update = 1;
        changes.identity_recovery = 0;
    }
    changes.preserve_crypto_classification =
        p25_voice_start_should_preserve_p1_crypto(ctx, state, slot, input, &changes);
    if (out_new_epoch) {
        *out_new_epoch = changes.new_epoch;
    }

    if (!changes.requires_update) {
        return p25_voice_start_apply_unchanged(ctx, opts, state, slot, input, &call_ev, now_m);
    }

    dsd_tg_policy_decision decision;
    DSD_MEMSET(&decision, 0, sizeof(decision));
    p25_grant_eval_ctx_t eval_ctx;
    // Voice on the carrier the machine follows that names a radio the radio list blocks keeps its call (never released
    // mid-call for a radio rule): its identity is committed, and the per-frame media gates mute it and stop recording
    // it. Any other rejection releases the slot as before; the companion slot is untouched either way.
    const int admitted =
        grant_allowed(ctx, opts, state, &call_ev, &decision, &eval_ctx, p25_voice_start_eval_mode(input, &call_ev));
    if (!admitted && !dsd_tg_policy_decision_only_radio_blocks(&decision)) {
        p25_voice_start_release_rejected(ctx, opts, state, slot, now_m);
        return 0;
    }
    if (!admitted) {
        p25_sm_diagf(opts, state, ctx, "voice_radio_blocked", "slot=%d target=%d src=%d", slot,
                     p25_grant_ota_target_id(&call_ev), call_ev.src);
    }

    p25_voice_start_commit_identity(ctx, opts, state, slot, &call_ev, &decision, &eval_ctx, &changes, now_m);
    p25_voice_start_note_checked_talker(&ctx->slots[slot], input);
    p25_p1_hdu_crypto_consume_identity(ctx, state, input);
    return p25_voice_start_finish_p1_identity(ctx, opts, state, slot, &call_ev);
}

static void
p25_voice_start_clear_facch_end_tracking(p25_sm_ctx_t* ctx) {
    ctx->slots[0].facch_end_m = ctx->slots[1].facch_end_m = 0.0;
    ctx->slots[0].facch_end_tg = ctx->slots[1].facch_end_tg = 0;
    ctx->slots[0].facch_end_src = ctx->slots[1].facch_end_src = 0;
    ctx->slots[0].facch_end_cc = ctx->slots[1].facch_end_cc = 0;
}

static void
p25_voice_start_clear_activity_guards(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, int slot,
                                      const char* why, double now_m) {
    if (ctx->recent_call_ends[slot].valid) {
        p25_sm_diagf(opts, state, ctx, "grant_stale_guard_clear",
                     "reason=in-band-activity freq=%ld slot=%d target=%d src=%d", ctx->vc_freq_hz, slot,
                     ctx->slots[slot].target_id, ctx->slots[slot].src);
        p25_stale_regrant_guard_clear(&ctx->recent_call_ends[slot]);
    }
    p25_voice_start_clear_facch_end_tracking(ctx);

    if (!ctx->vc_stale_regrant_probe || slot != ctx->vc_stale_regrant_probe_slot) {
        return;
    }
    const double latency_s = ctx->t_tune_m > 0.0 ? now_m - ctx->t_tune_m : 0.0;
    p25_sm_diagf(opts, state, ctx, "grant_stale_probe_result",
                 "result=activity source=%s slot=%d latency=%.3f freq=%ld ch=0x%04X", why, slot, latency_s,
                 ctx->vc_freq_hz, ctx->vc_channel & 0xFFFF);
    ctx->vc_stale_regrant_probe = 0;
    ctx->vc_stale_regrant_probe_slot = -1;
    p25_stale_regrant_guard_clear(&ctx->recent_call_ends[slot]);
}

static int
p25_voice_start_crypto_suppressed(const dsd_opts* opts, const dsd_state* state, int slot) {
    if (!opts || !state || opts->trunk_tune_enc_calls != 0) {
        return 0;
    }
    return p25_crypto_companion_suppressed(state, slot);
}

static int
p25_voice_start_wait_for_classification(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot, const char* why,
                                        double now_m) {
    const int identity_pending = state && !ctx->vc_is_tdma && slot == 0 && state->p25_p1_identity_pending;
    const int crypto_suppressed = p25_voice_start_crypto_suppressed(opts, state, slot);
    if (!identity_pending && !crypto_suppressed) {
        return 0;
    }

    // The lockout policy may have been enabled after follow mode marked this
    // blocked slot active. Clear that stale activity before ignoring subsequent
    // voice indications so the tuned timer can release it.
    //
    // Only two of the starts that land here were followed traffic, and only
    // those two move this slot's followed stamp:
    //
    //   - a slot that *was* active: lockout just took a call the SM had been
    //     following, so its followed history ends where that activity did;
    //   - a Phase 1 identity wait: a followed call whose LCW identity has not
    //     decoded yet. It keeps the stamp current, or an over that keys up late
    //     in the window is released while its voice is on the air.
    //
    // Everything else here is a locked-out slot repeating MAC_PTT/MAC_ACTIVE
    // for the life of a transmission the SM is not following. Those repeats
    // leave the stamp alone, so they can neither restart the countdown nor
    // start one -- no guard needed, because they write nothing.
    const int was_active = ctx->slots[slot].voice_active;
    const double followed_until_m =
        (was_active && ctx->slots[slot].last_active_m > 0.0) ? ctx->slots[slot].last_active_m : now_m;
    ctx->slots[slot].voice_active = 0;
    ctx->slots[slot].last_active_m = 0.0;
    ctx->t_voice_m = 0.0;
    if (state->p25_crypto_state[slot] == DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
        // Classification owns the wait: p25_sm_tick_tuned() holds the hangtime
        // release off while this budget runs, so a call that resolves clear is
        // not torn down mid-classification, and p25_sm_tick_crypto_
        // classification() releases the carrier when the budget lapses.
        if (!p25_slot_crypto_attempt_current(&ctx->slots[slot])) {
            p25_slot_stamp_crypto_attempt(&ctx->slots[slot], now_m);
        }
    } else if (was_active || identity_pending) {
        p25_sm_note_followed_until(ctx, slot, followed_until_m);
    } else if (!ctx->slots[0].voice_active && !ctx->slots[1].voice_active && p25_sm_hangtime_started_m(ctx) <= 0.0) {
        // Not followed traffic, so it may not move a countdown that is already
        // running -- and with no slot active, started_m <= 0 means no slot has
        // ever carried followed traffic on this carrier. Without a stamp here
        // that carrier has no release deadline at all: the FDMA fall-through in
        // p25_sm_tick_tuned() is inert (p25_sm_has_pending_voice_grant() and
        // p25_sm_has_pending_data_grant() are TDMA-only) and vc_activity_seen
        // is already set. main armed the countdown unconditionally here; start
        // one exactly once, so the repeats that follow find it running and
        // leave it alone.
        p25_sm_note_followed_until(ctx, slot, now_m);
    }
    p25_sm_diagf(opts, state, ctx, "voice_classification_wait", "kind=%s slot=%d crypto_state=%d identity_pending=%d",
                 why, slot, (int)state->p25_crypto_state[slot], identity_pending);
    p25_sm_update_ui_mode(ctx, state);
    return 1;
}

static int
p25_voice_start_apply_event(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot, const p25_sm_event_t* ev,
                            double now_m, int* out_new_epoch) {
    double ptt_elapsed_s = 0.0;
    const int ptt_retransmit = p25_voice_ptt_is_retransmission(ctx, slot, ev, now_m, &ptt_elapsed_s);
    if (!p25_voice_start_apply_identity(ctx, opts, state, slot, ev, now_m, ptt_retransmit, out_new_epoch)) {
        if (state && ctx->vc_is_tdma) {
            state->p25_p2_media_rejected[slot] = 1;
            if (ev->is_group && ev->tg > 0) {
                ctx->slots[slot].rejected_target_id = (uint32_t)ev->tg;
            }
            state->p25_p2_audio_allowed[slot] = 0;
        }
        return 0;
    }

    p25_voice_accept_ptt_marker(ctx, slot, ev, now_m);
    if (ptt_retransmit) {
        p25_sm_diagf(opts, state, ctx, "ptt_retransmit", "slot=%d tg=%d src=%d elapsed=%.3f provenance=%s", slot,
                     ev->tg, ev->src, ptt_elapsed_s, ev->facch ? "facch" : "sacch");
    }
    if (state && ctx->vc_is_tdma) {
        state->p25_p2_media_rejected[slot] = 0;
        ctx->slots[slot].rejected_target_id = 0;
    }
    return 1;
}

// Phase 2 only: the post-END retention tail is a TDMA artifact (END repeats
// interleaving with the four-burst SACCH assembly). Phase 1's post-TDU
// same-identity signaling drives its own HDU/LCW crypto machinery and must
// keep flowing. Retention is still channel activity, so the liveness clock
// advances, but the hangtime timer keeps running and no epoch reopens.
static int
p25_voice_start_suppress_post_end_repeat(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, int slot,
                                         const p25_sm_event_t* ev, const char* why, double now_m) {
    if (!ctx->vc_is_tdma) {
        return 0;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    int repeats = 0;
    if (ev->type == P25_SM_EV_ACTIVE) {
        int target = ev->is_group ? ev->tg : ev->dst;
        if (target <= 0) {
            // An identity-less ACTIVE (a live-typed PDU whose MAC payload is
            // not a voice-user block) would re-fill the retained assignment
            // identity with unknown service options, so judge it against the
            // identity it would reopen -- otherwise it resurrects the ended
            // call as a crypto-pending phantom.
            target = slot_ctx->is_group ? slot_ctx->ota_tg : slot_ctx->dst;
        }
        repeats = p25_voice_user_repeats_recent_end(slot_ctx, target, ev->src, now_m);
    } else if (ev->type == P25_SM_EV_PTT) {
        // A SACCH MAC_PTT repeat whose four-burst assembly straddled the END
        // arrives after the END was accepted, still signed like the marker
        // the completed transmission refreshed. The END keeps that marker
        // precisely so this repeat stays recognizable; the next transmission
        // carries a fresh signature (new MI) or lands outside the one-second
        // marker and retention windows.
        double elapsed_s = 0.0;
        repeats = !p25_voice_slot_epoch_active(slot_ctx) && p25_voice_end_repeat_tail_active(slot_ctx, now_m)
                  && p25_ptt_marker_matches(ctx, slot, ev, now_m, &elapsed_s);
    }
    if (!repeats) {
        return 0;
    }
    p25_sm_note_vc_decode_activity(ctx, opts, state, why, slot, now_m);
    p25_sm_diagf(opts, state, ctx, "voice_observation_suppressed", "reason=repeats-recent-end slot=%d tg=%d src=%d",
                 slot, ev->tg, ev->src);
    return 1;
}

/* The receive policy's say on a voice start (issue #637): -1 refuses one it rejects; 1 accepts one it is still checking,
   so the caller still takes the PTT's crypto fields (the audio gates judge admission), but no voice activity holds the
   channel until the slot is admitted; 0 lets an admitted start through. */
static int
p25_voice_start_receive_gate(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, int slot) {
    const dsd_receive_verdict receive =
        dsd_receive_status(opts, state, ctx->vc_is_tdma ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS, slot);
    if (receive == DSD_RECEIVE_REJECTED) {
        return -1;
    }
    return receive == DSD_RECEIVE_CHECKING ? 1 : 0;
}

static int
handle_voice_start(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev, const char* why) {
    if (!ctx || !ev) {
        return 0;
    }
    if (ctx->state != P25_SM_TUNED) {
        return 1;
    }

    double now_m = ev->observed_m > 0.0 ? ev->observed_m : dsd_decode_now_mono_s();
    int s = (ev->slot >= 0 && ev->slot <= 1) ? ev->slot : 0;
    const int receive = p25_voice_start_receive_gate(ctx, opts, state, s);
    if (receive < 0) {
        return 0;
    }
    if (p25_voice_start_suppress_post_end_repeat(ctx, opts, state, s, ev, why, now_m)) {
        return 1;
    }
    // The slot's next transmission: the teardown of the one its hangtime closed speaks for it no more, and neither does
    // the repeat tail of an END before it.
    p25_closed_tx_clear(&ctx->slots[s]);
    ctx->slots[s].end_tail_open = 0U;
    int new_epoch = !ctx->slots[s].voice_active;
    if (!p25_voice_start_apply_event(ctx, opts, state, s, ev, now_m, &new_epoch)) {
        return 0;
    }
    if (receive > 0) {
        /* Still checking: the start's identity and epoch are kept, so the crypto fields its PTT brings survive until
           the slot is admitted, but no voice activity holds the channel before then. */
        return 1;
    }
    const int reused = ctx->vc_activity_seen && new_epoch;
    if (new_epoch) {
        ctx->slots[s].last_start_m = now_m;
    }
    ctx->slots[s].acquire_ended = 1; // the assignment's voice came: a later grant awaits a new transmission
    p25_voice_start_clear_activity_guards(ctx, opts, state, s, why, now_m);
    p25_sm_note_vc_decode_activity(ctx, opts, state, why, s, now_m);

    ctx->vc_activity_seen = 1;

    if (p25_voice_start_wait_for_classification(ctx, opts, state, s, why, now_m)) {
        dsd_event_sync_slot(opts, state, (uint8_t)s);
        return 1;
    }

    // Update slot activity. Marking the slot active is what stops the hangtime
    // countdown: a classification-suppressed start never reaches here, so it
    // cannot stop one it is not entitled to.
    ctx->slots[s].voice_active = 1;
    ctx->slots[s].last_active_m = now_m;
    (void)dsd_call_state_update_media(state, (uint8_t)s, 1, now_m);

    // NOTE: Audio gating is managed by MAC_PTT/MAC_ACTIVE handlers in xcch.c,
    // ENC event handler, and ESS processing in frame.c.
    // This event just marks voice as active for state machine timing purposes.

    ctx->t_voice_m = now_m;
    if (reused) {
        p25_sm_diagf(opts, state, ctx, "traffic_reuse", "phase=%s freq=%ld slot=%d tg=%d src=%d reason=%s",
                     p25_voice_phase_name(ctx), ctx->vc_freq_hz, s, p25_voice_slot_diag_tg(ctx, state, s),
                     p25_voice_slot_diag_src(ctx, state, s), why);
    }
    p25_sm_diagf(opts, state, ctx, "voice_activity",
                 "kind=%s slot=%d now_m=%.3f freq=%ld target=%d tg=%d src=%d grant=%d", why, ev->slot, now_m,
                 ctx->vc_freq_hz, ctx->slots[s].target_id, p25_voice_slot_diag_tg(ctx, state, s),
                 p25_voice_slot_diag_src(ctx, state, s), ctx->slots[s].grant_active);
    sm_log(opts, state, why);
    p25_sm_update_ui_mode(ctx, state);
    dsd_event_sync_slot(opts, state, (uint8_t)s);
    return 1;
}

static int
p25_voice_slot_assignment_pending(const p25_sm_slot_ctx_t* slot_ctx) {
    if (!slot_ctx || !slot_ctx->grant_active || slot_ctx->voice_active) {
        return 0;
    }
    // The wait's own flag covers a grant accepted at the clock reading of the stop before it, which the stamps cannot
    // order: the receiver decodes bursts in batches (issue #747), and a replayed capture's clock stands still between
    // a stop and the update its MAC_HANGTIME carries, which live decoding reads apart.
    return slot_ctx->data_call || slot_ctx->last_start_m <= 0.0 || slot_ctx->last_start_m > slot_ctx->last_stop_m
           || slot_ctx->last_grant_m > slot_ctx->last_stop_m || p25_slot_awaiting_voice(slot_ctx);
}

static int
p25_voice_slot_retains_carrier(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    if (!ctx || slot < 0 || slot > 1) {
        return 0;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (slot_ctx->voice_active || p25_voice_slot_assignment_pending(slot_ctx)) {
        return 1;
    }
    if (state && state->p25_p2_audio_allowed[slot]) {
        return 1;
    }
    // A transmission whose voice start waits for its crypto classification (encryption lockout holds the ACTIVE) may
    // still resolve followable.
    return p25_slot_classification_holds_carrier(ctx, state, slot);
}

static int
p25_voice_end_diag_other_active(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    (void)state;
    if (!ctx || !ctx->vc_is_tdma) {
        return 0;
    }
    int other = slot ^ 1;
    return p25_voice_slot_epoch_active(&ctx->slots[other]) || p25_voice_slot_assignment_pending(&ctx->slots[other]);
}

static int
p25_voice_end_tg_conflicts(int event_tg, int current_tg) {
    return event_tg > 0 && current_tg > 0 && event_tg != current_tg;
}

static int
p25_voice_end_src_conflicts(int event_src, int current_src) {
    return p25_source_id_known(event_src) && p25_source_id_known(current_src) && event_src != current_src;
}

static int
p25_voice_end_grant_identity_conflicts(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev) {
    if (!slot_ctx->grant_active) {
        return 0;
    }
    if (slot_ctx->is_group && p25_voice_end_tg_conflicts(ev->tg, slot_ctx->ota_tg)) {
        return 1;
    }
    return p25_voice_end_src_conflicts(ev->src, slot_ctx->src);
}

static int
p25_voice_end_active_identity_conflicts(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev, int decoded_tg,
                                        int decoded_src) {
    if (!slot_ctx->voice_active) {
        return 0;
    }
    if (slot_ctx->is_group && p25_voice_end_tg_conflicts(ev->tg, decoded_tg)) {
        return 1;
    }
    return p25_voice_end_src_conflicts(ev->src, decoded_src);
}

static int
p25_voice_end_identity_conflicts(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot, const p25_sm_event_t* ev) {
    if (!ctx || !ev || slot < 0 || slot > 1) {
        return 0;
    }

    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    const int decoded_tg = p25_voice_state_slot_tg(state, slot);
    const int decoded_src = p25_voice_state_slot_src(state, slot);

    // Once voice is active, the per-slot decoder identity is the closest
    // match to the MAC_END_PTT carried on that traffic channel.
    if (slot_ctx->voice_active) {
        return p25_voice_end_active_identity_conflicts(slot_ctx, ev, decoded_tg, decoded_src);
    }

    // Before PTT arrives, an accepted same-slot assignment is authoritative.
    // Do not let a delayed END from the preceding call erase it.
    return p25_voice_end_grant_identity_conflicts(slot_ctx, ev);
}

static const char*
p25_voice_end_newer_event_reason(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev) {
    if (ev->observed_m <= 0.0) {
        return NULL;
    }
    if (slot_ctx->last_grant_m > ev->observed_m) {
        return "newer-grant";
    }
    if (slot_ctx->last_active_m > ev->observed_m) {
        return "newer-activity";
    }
    if (slot_ctx->last_start_m > ev->observed_m) {
        return "newer-start";
    }
    return NULL;
}

static int
p25_voice_end_is_duplicate(const p25_sm_slot_ctx_t* slot_ctx) {
    return slot_ctx->last_end_m > 0.0 && slot_ctx->last_start_m <= slot_ctx->last_end_m && !slot_ctx->voice_active ? 1
                                                                                                                   : 0;
}

static const char*
p25_voice_end_reject_reason(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot, const p25_sm_event_t* ev) {
    if (!ctx || !ev || slot < 0 || slot > 1) {
        return NULL;
    }

    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    const char* newer_event_reason = p25_voice_end_newer_event_reason(slot_ctx, ev);
    if (newer_event_reason) {
        return newer_event_reason;
    }
    if (p25_voice_end_identity_conflicts(ctx, state, slot, ev)) {
        return "identity-mismatch";
    }
    if (p25_voice_end_is_duplicate(slot_ctx)) {
        return "duplicate";
    }
    return NULL;
}

// An IDLE keeps a grant accepted after it was observed. A decoder that observed the IDLE before dispatching its payload
// says so with the slot's grant sequence at that moment, because the grants the payload carries are stamped at the
// IDLE's own clock reading whenever the clock does not move while the payload is dispatched (issue #747).
static int
p25_voice_end_preserve_recent_idle_grant(const p25_sm_ctx_t* ctx, int slot, int is_explicit_end,
                                         const p25_sm_event_t* ev) {
    if (!ctx || !ev || slot < 0 || slot > 1 || is_explicit_end) {
        return 0;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (!slot_ctx->grant_active) {
        return 0;
    }
    if (ev->grant_seq_valid) {
        return slot_ctx->grant_seq != ev->grant_seq ? 1 : 0;
    }
    return (ev->observed_m > 0.0 && slot_ctx->last_grant_m > ev->observed_m) ? 1 : 0;
}

static const char*
p25_voice_end_event_reject_reason(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot, int is_explicit_end,
                                  int arm_stale_regrant_guard, const p25_sm_event_t* ev) {
    if (is_explicit_end && arm_stale_regrant_guard && ev) {
        const char* reason = p25_voice_end_reject_reason(ctx, state, slot, ev);
        if (reason) {
            return reason;
        }
    }
    if (!p25_voice_slot_epoch_active(&ctx->slots[slot])) {
        return ctx->slots[slot].grant_active ? "inactive" : "no-assignment";
    }
    return NULL;
}

static int
p25_voice_end_event_tg(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot, const p25_sm_event_t* ev) {
    return ev && ev->tg > 0 ? ev->tg : p25_voice_slot_diag_tg(ctx, state, slot);
}

static int
p25_voice_end_event_src(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot, const p25_sm_event_t* ev) {
    // MAC_END_PTT often names the fixed-network placeholder (0xFFFFFF) rather
    // than the completed talker. Recording the placeholder as the ended
    // source made every post-END voice-user copy naming the real talker look
    // like a changed source, defeating the retention-tail suppression and
    // reopening the ended call between END repeats.
    return ev && p25_source_id_known(ev->src) ? ev->src : p25_voice_slot_diag_src(ctx, state, slot);
}

static void
p25_voice_end_record(p25_sm_slot_ctx_t* slot_ctx, int is_explicit_end, int arm_stale_regrant_guard, double now_m,
                     int tg, int src) {
    (void)is_explicit_end;
    if (!arm_stale_regrant_guard) {
        return;
    }
    slot_ctx->last_end_m = now_m;
    slot_ctx->last_end_tg = tg;
    slot_ctx->last_end_src = src;
    slot_ctx->end_tail_open = 1U;
}

static void
p25_voice_end_log_ignored(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, int slot, const char* why,
                          const char* reason, const p25_sm_event_t* ev) {
    p25_sm_diagf(opts, state, ctx, "voice_end_ignored",
                 "reason=%s slot=%d event_tg=%d event_src=%d current_tg=%d current_src=%d grant=%d active=%d kind=%s",
                 reason, slot, ev ? ev->tg : 0, ev ? ev->src : 0, p25_voice_slot_diag_tg(ctx, state, slot),
                 p25_voice_slot_diag_src(ctx, state, slot), ctx->slots[slot].grant_active,
                 ctx->slots[slot].voice_active, why);
}

static void
p25_voice_end_clear_policy_route(const p25_sm_ctx_t* ctx, dsd_state* state, int slot, int preserve_recent_idle_grant) {
    if (!state || preserve_recent_idle_grant) {
        return;
    }
    (void)dsd_tg_policy_clear_active_call(state, ctx->vc_is_tdma ? slot : -1);
}

// A suppressed companion's transmission announces its own end here: the
// explicit MAC END still decodes after lockout erased the assignment, so it
// arrives only to be rejected as no-assignment. Terminate the suppression
// stamp anyway -- whatever identity the END names, it ends the transmission
// occupying this slot -- or the FACCH double-END fast release stays held
// against a companion that already stopped transmitting, for up to one
// hangtime of stamp aging. A new encrypted over re-creates the stamp through
// the full lockout action.
static void
p25_voice_end_terminate_enc_suppression(p25_sm_ctx_t* ctx, int slot, int is_explicit_end) {
    if (!is_explicit_end || ctx->slots[slot].last_enc_suppress_m <= 0.0) {
        return;
    }
    ctx->slots[slot].last_enc_suppress_m = 0.0;
}

/* What the slot's record (p25_sm_closed_tx_t) becomes as its transmission ends (@p ev), read before the close: when
 * MAC_HANGTIME closes followed group voice (live, admitted voice, not an encryption-lockout reprobe) whose call the call
 * store holds live under the assignment's own talkgroup, that transmission, its talker @p src and its stop @p now_m; any
 * other end leaves no record. */
static p25_sm_closed_tx_t
p25_closed_tx_capture(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot, const p25_sm_event_t* ev, int src,
                      double now_m) {
    p25_sm_closed_tx_t closed;
    DSD_MEMSET(&closed, 0, sizeof(closed));
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    dsd_call_snapshot call;
    if (!ev || ev->type != P25_SM_EV_HANGTIME || !ctx->vc_is_tdma || !slot_ctx->voice_active
        || slot_ctx->enc_lockout_reprobe || !slot_ctx->grant_active || slot_ctx->data_call || slot_ctx->ota_tg <= 0
        || !state || dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.kind != DSD_CALL_KIND_GROUP_VOICE || call.ota_target_id != (uint64_t)slot_ctx->ota_tg) {
        return closed;
    }
    closed.valid = 1U;
    closed.crypto = (uint8_t)call.crypto;
    closed.epoch = call.epoch;
    closed.tg = slot_ctx->ota_tg;
    closed.src = p25_source_id_known(src) ? src : 0;
    closed.stop_m = now_m;
    return closed;
}

// `end_reason` records what the triggering event actually said about the air:
// DSD_CALL_END_TERMINATOR for over-the-air end signaling (a MAC_END_PTT, a Phase 1 TDU), so the
// event layer can keep an audible epoch whose call identity never decoded, and
// DSD_CALL_END_EXPLICIT for inactivity-driven teardowns (idle, hangtime), which say nothing
// about how the transmission ended.
static int
handle_voice_end(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot, const char* why, int is_explicit_end,
                 int arm_stale_regrant_guard, const p25_sm_event_t* ev, dsd_call_end_reason end_reason) {
    if (!ctx) {
        return 0;
    }
    if (ctx->state != P25_SM_TUNED) {
        // Conventional Phase 2 decoding still owns decoder/media teardown.
        // Accept END as a follower no-op when no trunk assignment is active.
        return 1;
    }

    int s = (slot >= 0 && slot <= 1) ? slot : 0;
    p25_voice_end_terminate_enc_suppression(ctx, s, is_explicit_end);
    const char* reject_reason =
        p25_voice_end_event_reject_reason(ctx, state, s, is_explicit_end, arm_stale_regrant_guard, ev);
    if (reject_reason) {
        p25_voice_end_log_ignored(ctx, opts, state, s, why, reject_reason, ev);
        return 0;
    }

    // The PTT retransmission marker deliberately survives an explicit END: a
    // SACCH MAC_PTT repeat whose assembly straddled the END is recognized as
    // retention only by matching it (p25_voice_start_suppress_post_end_repeat).
    // Epoch-active gating keeps it inert otherwise, and slot clear/release
    // still invalidates it. Inactivity teardowns have no straddle to
    // recognize, so they drop the marker as before.
    if (!is_explicit_end) {
        p25_ptt_marker_invalidate(ctx, s);
    }
    const double now_m = dsd_decode_now_mono_s();
    const int ended_tg = p25_voice_end_event_tg(ctx, state, s, ev);
    const int ended_src = p25_voice_end_event_src(ctx, state, s, ev);
    const int preserve_recent_idle_grant = p25_voice_end_preserve_recent_idle_grant(ctx, s, is_explicit_end, ev);
    const p25_sm_closed_tx_t closed = p25_closed_tx_capture(ctx, state, s, ev, ended_src, now_m);

    p25_sm_note_vc_decode_activity(ctx, opts, state, why, s, now_m);

    p25_voice_end_record(&ctx->slots[s], is_explicit_end, arm_stale_regrant_guard, now_m, ended_tg, ended_src);
    p25_voice_end_clear_policy_route(ctx, state, s, preserve_recent_idle_grant);
    p25_voice_close_slot_media_for_end(ctx, opts, state, s, preserve_recent_idle_grant);
    p25_call_end_slot_ex(opts, state, s, now_m, end_reason);
    if (state && !ctx->vc_is_tdma && arm_stale_regrant_guard) {
        state->p25_p1_identity_pending = 1;
        state->p25_p1_identity_epoch_started = 0;
    }
    p25_slot_note_stop(&ctx->slots[s], now_m);
    ctx->slots[s].acquire_ended = 1;
    ctx->slots[s].closed_tx = closed;
    // This slot followed traffic right up to now: an observation, not a
    // decision about the carrier, and a companion that is still busy keeps the
    // countdown from running on its own. The one assignment that is not
    // followed traffic is an encryption-lockout reprobe whose voice has not
    // classified yet -- the site's END for the call the ledger says is
    // encrypted must not restart the countdown any more than its grant repeats
    // may. handle_enc clears the marking the moment that voice proves the grant
    // bit right, so a reprobe that really did resolve clear still stamps here.
    if (!ctx->slots[s].enc_lockout_reprobe) {
        p25_sm_note_followed_until(ctx, s, now_m);
    }
    ctx->vc_activity_seen = 1;
    const int other_active = p25_voice_end_diag_other_active(ctx, state, s);
    if (!other_active) {
        ctx->t_voice_m = 0.0;
    }
    if (arm_stale_regrant_guard) {
        (void)p25_stale_regrant_guard_arm(ctx, opts, state, s);
    }

    sm_log(opts, state, why);
    p25_sm_diagf(opts, state, ctx, "transmission_end",
                 "phase=%s freq=%ld slot=%d tg=%d src=%d reason=%s explicit=%d other_active=%d",
                 p25_voice_phase_name(ctx), ctx->vc_freq_hz, s, ended_tg, ended_src, why, is_explicit_end,
                 other_active);
    if (!other_active) {
        p25_sm_diagf(opts, state, ctx, "traffic_hang",
                     "phase=%s freq=%ld slot=%d tg=%d src=%d reason=%s started_m=%.3f", p25_voice_phase_name(ctx),
                     ctx->vc_freq_hz, s, ended_tg, ended_src, why, p25_sm_hangtime_started_m(ctx));
    }
    p25_sm_update_ui_mode(ctx, state);
    return 1;
}

/* Whether an END naming color code @p observed names another system than the recorded END, which named @p recorded: a
 * usable color code (0x001-0xFFE) other than that one. An END naming none (0x000, 0xFFF) names no other system. */
static int
p25_end_names_another_color_code(int recorded, int observed) {
    return p25p1_nid_nac_usable(observed) && observed != recorded;
}

static int
p25_facch_end_identity_matches(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev) {
    if (!slot_ctx || !ev || slot_ctx->facch_end_m <= 0.0) {
        return 0;
    }
    const int event_tg = ev->tg > 0 ? ev->tg : slot_ctx->last_end_tg;
    // MAC_END_PTT repeats often carry the fixed-network placeholder source
    // (0xFFFFFF) while the recorded end identity resolved the placeholder to
    // the completed talker (p25_voice_end_event_src). Resolve the event the
    // same way, or a placeholder-sourced repeat looks like a different talker
    // and the double-END fast release never fires.
    const int event_src = p25_source_id_known(ev->src) ? ev->src : slot_ctx->last_end_src;
    if (event_tg != slot_ctx->facch_end_tg) {
        return 0;
    }
    if (p25_source_id_known(event_src) || p25_source_id_known(slot_ctx->facch_end_src)) {
        return event_src == slot_ctx->facch_end_src;
    }
    return 1;
}

static int
p25_facch_all_slots_inactive(const p25_sm_ctx_t* ctx, const dsd_state* state) {
    if (!ctx) {
        return 0;
    }
    for (int slot = 0; slot < 2; slot++) {
        if (p25_voice_slot_retains_carrier(ctx, state, slot)) {
            return 0;
        }
    }
    return 1;
}

/* Whether a grant was accepted after the one numbered @p recorded_seq (g_p25_grant_seq when an END was recorded),
 * whatever became of its assignment since (abandoned by a lockout, released): by the grant sequence, not the stamps,
 * since a grant and the END before it can share one clock reading. */
static int
p25_facch_has_newer_grant(uint32_t recorded_seq) {
    return (int32_t)(g_p25_grant_seq - recorded_seq) > 0;
}

// Whether the companion slot carries a transmission that encryption lockout is
// actively suppressing. Lockout tears down the suppressed call's assignment,
// epoch, and audio gate -- everything p25_facch_all_slots_inactive() reads --
// so to the double-END fast release the carrier looks like it is closing while
// the site is in fact still transmitting the locked-out call on it, and the
// ended conversation's next over gets re-granted on this same channel moments
// later. The suppression stamp refreshes on every FEC-accepted ESS repeat
// (via p25_sm_note_enc_suppressed) for as long as that call keeps
// transmitting, so a stamp fresh within the effective hangtime means
// "occupied right now" while surviving ESS decode stalls.
//
// What the hold buys is the hangtime window, not an indefinite stay: the
// hangtime-expiry tick owns the release either way, and it now fires one
// hangtime after the last *followed* traffic whether or not the locked-out call
// is still transmitting. Declining the fast release here is what leaves that
// window open, so the ended conversation's next over can still be re-granted on
// this same channel instead of the carrier closing the instant the double END
// lands.
static int
p25_facch_companion_enc_suppressed(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot, double now_m) {
    if (!ctx->vc_is_tdma) {
        return 0;
    }
    const p25_sm_slot_ctx_t* other_ctx = &ctx->slots[slot ^ 1];
    if (other_ctx->last_enc_suppress_m <= 0.0 || now_m < other_ctx->last_enc_suppress_m) {
        return 0;
    }
    return (now_m - other_ctx->last_enc_suppress_m) < p25_sm_effective_hangtime(state, ctx->config.hangtime_s);
}

static int p25_voice_companion_gap_within_hangtime(const p25_sm_ctx_t* ctx, const dsd_state* state, int other,
                                                   double now_m);

/* Whether the call store holds a live call on the slot, whoever opened it. */
static int
p25_voice_state_slot_call_live(const dsd_state* state, int slot) {
    dsd_call_snapshot call;
    return state && dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
}

/* Whether nothing is live on the TDMA slot whose record stands: it holds its voice assignment, no voice, no open epoch or
 * audio, and the call store still holds the record's call, ended (nothing opened another call there, by any path). */
static int
p25_facch_closed_slot_rests(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    dsd_call_snapshot call;
    if (ctx->state != P25_SM_TUNED || !ctx->vc_is_tdma || !slot_ctx->closed_tx.valid || !slot_ctx->grant_active
        || slot_ctx->data_call || slot_ctx->voice_active || p25_voice_slot_epoch_active(slot_ctx) || !state
        || state->p25_p2_audio_allowed[slot]) {
        return 0;
    }
    return dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ENDED
           && call.epoch == slot_ctx->closed_tx.epoch;
}

/* Whether a FACCH MAC_END_PTT (@p ev, observed at @p observed_m) is the site's teardown of the transmission its slot's
 * hangtime closed: nothing on the slot is live; the END names the assignment's talkgroup, and the network address, no
 * address, or that transmission's talker; and nothing was granted, started or heard on the slot after it was observed. */
static int
p25_facch_end_is_teardown(const p25_sm_ctx_t* ctx, const dsd_state* state, const p25_sm_event_t* ev,
                          double observed_m) {
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[ev->slot];
    const p25_sm_closed_tx_t* closed = &slot_ctx->closed_tx;
    if (!p25_facch_closed_slot_rests(ctx, state, ev->slot) || slot_ctx->ota_tg != closed->tg || ev->tg != closed->tg
        || observed_m < closed->stop_m || p25_voice_end_newer_event_reason(slot_ctx, ev) != NULL) {
        return 0;
    }
    return !p25_source_id_known(ev->src) || ev->src == closed->src;
}

static int p25_slot_crypto_classification_in_flight(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot,
                                                    double now_m, double grant_timeout);

/* Whether logical slot @p slot carries a call the receiver still waits on at @p now_m: live voice or an open epoch, an
 * open audio gate, a voice assignment whose wait for voice no stop, END, IDLE or MAC Release ended, granted within the
 * grant timeout, or a data assignment granted within it. As for the hang timer (p25_sm_followable_assignment_acquiring())
 * each grant of the call renews the hold: a fresh assignment that keeps an older wait's start is still awaited. */
static int
p25_facch_slot_call_pending(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot, double now_m) {
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (slot_ctx->voice_active || p25_voice_slot_epoch_active(slot_ctx)
        || (state && state->p25_p2_audio_allowed[slot])) {
        return 1;
    }
    if (!slot_ctx->grant_active) {
        return 0;
    }
    const double grant_timeout_s = ctx->config.grant_timeout_s;
    if (slot_ctx->data_call) {
        return slot_ctx->last_grant_m > 0.0 && now_m - slot_ctx->last_grant_m < grant_timeout_s;
    }
    return p25_slot_awaiting_voice(slot_ctx) && slot_ctx->last_grant_m > 0.0
           && now_m - slot_ctx->last_grant_m < grant_timeout_s;
}

/* Whether the companion of @p slot still holds the carrier, as of now: a call it still waits on
 * (p25_facch_slot_call_pending()), a live call in the call store, a crypto classification inside its budget,
 * encryption lockout suppressing its call, or, for an assignment it still holds and has followed traffic on, its last
 * transmission's gap inside the hangtime. */
static int
p25_facch_companion_holds_carrier(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    const int other = slot ^ 1;
    const p25_sm_slot_ctx_t* other_ctx = &ctx->slots[other];
    const double now_m = dsd_decode_now_mono_s();
    return p25_facch_slot_call_pending(ctx, state, other, now_m) || p25_voice_state_slot_call_live(state, other)
           || p25_slot_classification_holds_carrier(ctx, state, other)
           || p25_facch_companion_enc_suppressed(ctx, state, slot, now_m)
           || (other_ctx->grant_active && other_ctx->last_followed_m > 0.0
               && p25_voice_companion_gap_within_hangtime(ctx, state, other, now_m));
}

/* A FACCH MAC_END_PTT of the site's teardown after its hangtime (p25_facch_end_is_teardown()). The first is only
 * counted: no call end, no stamp, no guard. A second within 1 s, with no grant accepted for the slot in between, is the
 * teardown: the call has left the slot. The carrier is released, or, while the companion still holds it, only the slot
 * is given up and the existing rules leave the carrier later. An END after a grant for the slot, or more than 1 s
 * after the first, is a first END again; one observed before the END already counted is ignored. */
static int
p25_facch_teardown_end(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev,
                       double observed_m) {
    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[ev->slot];
    p25_sm_closed_tx_t* closed = &slot_ctx->closed_tx;
    p25_voice_end_terminate_enc_suppression(ctx, ev->slot, 1);
    p25_sm_note_vc_decode_activity(ctx, opts, state, "end", ev->slot, observed_m);

    const double elapsed = observed_m - closed->end_m;
    const int counted = closed->ends != 0U && closed->end_seq == slot_ctx->grant_seq;
    if (counted && elapsed < 0.0) {
        return P25_SM_END_IGNORED;
    }
    // An END naming another system's color code than the counted one is no second END of the same teardown: it is the
    // first again, so a pair binds to one color code.
    if (!counted || elapsed > 1.0 || p25_end_names_another_color_code(closed->end_cc, ev->color_code)) {
        closed->ends = 1U;
        closed->end_m = observed_m;
        closed->end_seq = slot_ctx->grant_seq;
        closed->end_cc = ev->color_code;
        p25_sm_diagf(opts, state, ctx, "teardown_end", "phase=p2 freq=%ld slot=%d tg=%d src=%d", ctx->vc_freq_hz,
                     ev->slot, closed->tg, closed->src);
        return P25_SM_END_IGNORED;
    }
    const int tg = closed->tg;
    const int src = closed->src;
    if (p25_facch_companion_holds_carrier(ctx, state, ev->slot)) {
        p25_sm_diagf(opts, state, ctx, "teardown_slot_only", "phase=p2 freq=%ld slot=%d tg=%d src=%d elapsed=%.3f",
                     ctx->vc_freq_hz, ev->slot, tg, src, elapsed);
        sm_log(opts, state, "teardown-slot-only");
        p25_slot_vacate(ctx, opts, state, ev->slot, observed_m);
        p25_sm_update_ui_mode(ctx, state);
        return P25_SM_END_APPLIED;
    }
    p25_sm_diagf(opts, state, ctx, "facch_release_hint", "phase=p2 freq=%ld slot=%d tg=%d src=%d elapsed=%.3f",
                 ctx->vc_freq_hz, ev->slot, tg, src, elapsed);
    return do_release_for_slot(ctx, opts, state, "facch-double-end", 0, ev->slot) ? P25_SM_END_CHANNEL_RELEASED
                                                                                  : P25_SM_END_IGNORED;
}

/* Whether a FACCH END (@p ev, observed at @p observed_m) falls in the slot's recorded END-first pair while that pair can
 * still complete: its identity matches, it falls within the pair's second, and nothing was granted since (a grant voids
 * the pair whatever END comes next). */
static int
p25_facch_end_in_open_pair(const p25_sm_slot_ctx_t* slot_ctx, const p25_sm_event_t* ev, double observed_m) {
    const double elapsed = observed_m - slot_ctx->facch_end_m;
    return slot_ctx->facch_end_m > 0.0 && elapsed >= 0.0 && elapsed <= 1.0
           && !p25_facch_has_newer_grant(slot_ctx->facch_end_grant_seq) && p25_facch_end_identity_matches(slot_ctx, ev);
}

static int
handle_facch_voice_end(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    if (!ctx || !ev || ev->slot < 0 || ev->slot > 1) {
        return P25_SM_END_IGNORED;
    }
    p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[ev->slot];
    const double observed_m = ev->observed_m > 0.0 ? ev->observed_m : dsd_decode_now_mono_s();
    const double elapsed = observed_m - slot_ctx->facch_end_m;
    const int in_open_pair = p25_facch_end_in_open_pair(slot_ctx, ev, observed_m);
    // Another system's END, which names another usable color code than the pair's first: it starts the pair anew from
    // its own time instead of completing it. Written here, not through handle_voice_end(), which refuses an END for the
    // slot the first END closed.
    if (in_open_pair && p25_end_names_another_color_code(slot_ctx->facch_end_cc, ev->color_code)) {
        p25_sm_diagf(opts, state, ctx, "facch_end_other_cc", "phase=p2 freq=%ld slot=%d cc=%03X recorded_cc=%03X",
                     ctx->vc_freq_hz, ev->slot, ev->color_code, slot_ctx->facch_end_cc);
        slot_ctx->facch_end_m = observed_m;
        slot_ctx->facch_end_cc = ev->color_code;
        slot_ctx->facch_end_grant_seq = g_p25_grant_seq;
        return P25_SM_END_IGNORED;
    }
    if (in_open_pair && p25_facch_all_slots_inactive(ctx, state)) {
        if (p25_facch_companion_enc_suppressed(ctx, state, ev->slot, observed_m)) {
            p25_sm_diagf(opts, state, ctx, "facch_double_end_enc_hold", "phase=p2 freq=%ld slot=%d other=%d gap=%.3f",
                         ctx->vc_freq_hz, ev->slot, ev->slot ^ 1,
                         observed_m - ctx->slots[ev->slot ^ 1].last_enc_suppress_m);
            sm_log(opts, state, "facch-double-end-enc-hold");
        } else {
            p25_sm_diagf(opts, state, ctx, "facch_release_hint", "phase=p2 freq=%ld slot=%d tg=%d src=%d elapsed=%.3f",
                         ctx->vc_freq_hz, ev->slot, slot_ctx->facch_end_tg, slot_ctx->facch_end_src, elapsed);
            return do_release_for_slot(ctx, opts, state, "facch-double-end", 0, ev->slot) ? P25_SM_END_CHANNEL_RELEASED
                                                                                          : P25_SM_END_IGNORED;
        }
    }

    if (p25_facch_end_is_teardown(ctx, state, ev, observed_m)) {
        return p25_facch_teardown_end(ctx, opts, state, ev, observed_m);
    }

    int applied = handle_voice_end(ctx, opts, state, ev->slot, "end", 1, 1, ev, DSD_CALL_END_TERMINATOR);
    if (!applied) {
        return P25_SM_END_IGNORED;
    }
    slot_ctx->facch_end_m = observed_m;
    slot_ctx->facch_end_tg = slot_ctx->last_end_tg;
    slot_ctx->facch_end_src = slot_ctx->last_end_src;
    slot_ctx->facch_end_cc = ev->color_code;
    slot_ctx->facch_end_grant_seq = g_p25_grant_seq;
    return P25_SM_END_APPLIED;
}

static int
p25_sm_slot_waiting_for_voice(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    if (!ctx || slot < 0 || slot > 1) {
        return 0;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (slot_ctx->data_call || slot_ctx->voice_active || !p25_voice_slot_assignment_pending(slot_ctx)) {
        return 0;
    }
    if (state && state->p25_p2_audio_allowed[slot]) {
        return 0;
    }
    return 1;
}

static int
p25_sm_has_pending_voice_grant(const p25_sm_ctx_t* ctx, const dsd_state* state) {
    if (!ctx || !ctx->vc_is_tdma) {
        return 0;
    }
    return p25_sm_slot_waiting_for_voice(ctx, state, 0) || p25_sm_slot_waiting_for_voice(ctx, state, 1);
}

static int
p25_sm_has_pending_data_grant(const p25_sm_ctx_t* ctx) {
    if (!ctx || !ctx->vc_is_tdma) {
        return 0;
    }
    for (int s = 0; s < 2; s++) {
        if (ctx->slots[s].grant_active && ctx->slots[s].data_call) {
            return 1;
        }
    }
    return 0;
}

static double
p25_sm_pending_voice_grant_timeout_start_m(const p25_sm_ctx_t* ctx, const dsd_state* state) {
    double latest_wait_m = 0.0;
    if (!ctx || !ctx->vc_is_tdma) {
        return 0.0;
    }
    for (int s = 0; s < 2; s++) {
        if (!p25_sm_slot_waiting_for_voice(ctx, state, s)) {
            continue;
        }
        if (ctx->slots[s].last_grant_m > latest_wait_m) {
            latest_wait_m = ctx->slots[s].last_grant_m;
        }
        // An in-band crypto transition starts a new wait window even when the
        // original grant and tune are older than the configured timeout.
        if (state && state->p25_crypto_state[s] == DSD_P25_CRYPTO_ENCRYPTED_PENDING
            && ctx->slots[s].crypto_attempt_m > latest_wait_m) {
            latest_wait_m = ctx->slots[s].crypto_attempt_m;
        }
    }
    return latest_wait_m;
}

static void
p25_voice_clear_slot_grant(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot) {
    if (!ctx || !state || slot < 0 || slot > 1) {
        return;
    }
    // The assignment is abandoned, so is the slot's call: it would otherwise stay live in the call store until the
    // carrier's release, where the call view, its history end and the teardown's companion check
    // (p25_facch_companion_holds_carrier()) read it. A caller that ended it first finds it ended, which leaves it so.
    p25_call_end_slot_p25(opts, state, slot, dsd_decode_now_mono_s());
    p25_ptt_marker_invalidate(ctx, slot);
    ctx->slots[slot].grant_active = 0;
    ctx->slots[slot].judged_src = 0U;
    ctx->slots[slot].crypto_attempt_m = 0.0;
    p25_closed_tx_clear(&ctx->slots[slot]);
    // The slot's assignment is abandoned: a later call there, even of the same talkgroup, is followed anew.
    ctx->slots[slot].followed_since_m = 0.0;
    (void)dsd_tg_policy_clear_active_call(state, ctx->vc_is_tdma ? slot : -1);
}

static int
p25_voice_other_slot_active(const p25_sm_ctx_t* ctx, const dsd_state* state, int other) {
    return p25_voice_slot_retains_carrier(ctx, state, other);
}

static int
p25_enc_lockout_precheck(const p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int slot, int allow_audio,
                         dsd_p25_crypto_state crypto_state) {
    if (opts->trunk_tune_enc_calls != 0) {
        state->p25_p2_audio_allowed[slot] = allow_audio;
        return 1;
    }
    if (opts->trunk_enable != 1 || ctx->state != P25_SM_TUNED) {
        return 1;
    }
    if (p25_crypto_audio_ready(state, slot)) {
        state->p25_p2_audio_allowed[slot] = allow_audio;
        return 1;
    }
    if (crypto_state != DSD_P25_CRYPTO_BLOCKED) {
        state->p25_p2_audio_allowed[slot] = 0;
        return 1;
    }
    return 0;
}

static void
p25_voice_clear_slot_burst(dsd_state* state, int slot) {
    if (!state) {
        return;
    }
    if (slot == 0) {
        state->dmrburstL = 0;
    } else {
        state->dmrburstR = 0;
    }
}

// Whether the companion slot sits inside the hangtime window of a transmission
// that just ended on it. The retains-carrier check reads exactly that instant
// as inactive -- MAC_END clears voice_active and the audio gate -- but the
// window is the SM's promise to bridge a conversation's talker gaps. The
// companion's own stop timestamp decides it rather than the global hangtime
// timer, which the locked-out slot's suppressed voice starts re-arm on every
// repeat and which therefore cannot distinguish the companion's bridged gap
// from an enc-only carrier that must still release. Once the gap outlives the
// effective hangtime the caller releases as before, and a companion with no
// recorded stop (never carried a call, or torn down without an END) never
// holds at all.
static int
p25_voice_companion_gap_within_hangtime(const p25_sm_ctx_t* ctx, const dsd_state* state, int other, double now_m) {
    const p25_sm_slot_ctx_t* other_ctx = &ctx->slots[other];
    if (other_ctx->last_stop_m <= 0.0 || now_m < other_ctx->last_stop_m) {
        return 0;
    }
    return (now_m - other_ctx->last_stop_m) < p25_sm_effective_hangtime(state, ctx->config.hangtime_s);
}

static void
p25_voice_release_or_preserve_companion(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot,
                                        const char* release_reason, const char* slot_diag, const char* slot_log) {
    if (!ctx->vc_is_tdma) {
        do_release(ctx, opts, state, release_reason, 0);
        return;
    }

    const int other = slot ^ 1;
    if (!p25_voice_other_slot_active(ctx, state, other)) {
        do_release_for_slot(ctx, opts, state, release_reason, 0, slot);
        return;
    }

    p25_sm_diagf(opts, state, ctx, slot_diag, "slot=%d other=%d", slot, other);
    sm_log(opts, state, slot_log);
}

static void
handle_cc_sync(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state) {
    if (!ctx) {
        return;
    }
    const double now_m = dsd_decode_now_mono_s();
    if (state) {
        state->last_cc_sync_time = dsd_decode_time();
        state->last_cc_sync_time_m = now_m;
    }
    if (ctx->cc_sync_pending) {
        (void)p25_sm_refresh_cc_sync_from_state(ctx, (dsd_opts*)opts, state, "sm-event");
    } else {
        ctx->t_cc_sync_m = state ? state->last_cc_sync_time_m : now_m;
        p25_sm_set_expected_cc_nac(ctx, state, 1);
    }
    p25_sm_diagf((dsd_opts*)opts, state, ctx, "cc_sync",
                 "pending=%d expected_nac=0x%03X nac=0x%03X last_cc_m=%.3f decoded_cc_m=%.3f", ctx->cc_sync_pending,
                 ctx->expected_cc_nac, state ? state->nac : 0, state ? state->last_cc_sync_time_m : 0.0,
                 state ? state->p25_last_cc_msg_time_m : 0.0);

    if (!ctx->cc_sync_pending && (ctx->state == P25_SM_IDLE || ctx->state == P25_SM_HUNTING)) {
        set_state(ctx, opts, state, P25_SM_ON_CC, "cc-sync");
    }
}

static int
p25_crypto_pending_deadline_reused(const p25_sm_event_t* ev, dsd_p25_crypto_state previous,
                                   const p25_sm_slot_ctx_t* slot_ctx) {
    return ev && !ev->crypto_new_epoch && previous == DSD_P25_CRYPTO_ENCRYPTED_PENDING
           && p25_slot_crypto_attempt_current(slot_ctx);
}

static void
handle_crypto_pending(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    if (!ctx || !state || !ev || ev->slot < 0 || ev->slot > 1) {
        return;
    }

    const int slot = ev->slot;
    p25_sm_note_vc_decode_activity(ctx, opts, state, "crypto-pending", slot, dsd_decode_now_mono_s());
    // Voice on the slot whose crypto still classifies (its start is withheld until then): the slot's next transmission,
    // so the teardown of the one its hangtime closed speaks for it no more.
    p25_closed_tx_clear(&ctx->slots[slot]);
    const dsd_p25_crypto_state previous = state->p25_crypto_state[slot];
    p25_crypto_mark_encrypted_pending(state, slot);
    if (state->p25_crypto_state[slot] != DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
        return;
    }
    dsd_event_sync_slot(opts, state, (uint8_t)slot);

    if (!ctx->vc_is_tdma && slot == 0 && state->p25_p1_crypto_conflict.active) {
        const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[0];
        const int target = slot_ctx->is_group ? slot_ctx->ota_tg : slot_ctx->dst;
        p25_sm_diagf(opts, state, ctx, "crypto_conflict_deferred",
                     "slot=0 algid=0x%02X keyid=0x%04X svc=0x%02X target=%d", state->payload_algid,
                     state->payload_keyid, slot_ctx->svc_bits, target);
    }

    ctx->slots[slot].voice_active = 0;
    if (p25_crypto_pending_deadline_reused(ev, previous, &ctx->slots[slot])) {
        return;
    }

    const double now_m = dsd_decode_now_mono_s();
    p25_slot_stamp_crypto_attempt(&ctx->slots[slot], now_m);
    if (opts && opts->trunk_tune_enc_calls == 0) {
        // Pending metadata suppresses voice events under lockout. Discard the
        // preceding clear-voice hangtime so this new deadline owns the wait.
        ctx->slots[slot].last_active_m = 0.0;
        ctx->t_voice_m = 0.0;
    }
    p25_sm_diagf(opts, state, ctx, "crypto_classification_start", "slot=%d previous=%d freq=%ld tg=%d", slot,
                 (int)previous, ctx->vc_freq_hz, ctx->vc_tg);
    sm_log(opts, state, "crypto-classify-start");
}

static int
p25_enc_accept_known_identity(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot, int algid, int keyid,
                              int target) {
    if (!p25_p1_identity_is_pending(ctx, state, slot)) {
        ctx->slots[slot].tg = target;
        return 1;
    }

    state->p25_p2_audio_allowed[0] = 0;
    p25_sm_diagf(opts, state, ctx, "enc_lockout_deferred", "slot=0 algid=0x%02X keyid=0x%04X", algid, keyid);
    sm_log(opts, state, "enc-lockout-deferred");
    return 0;
}

static int
p25_enc_lockout_target(const p25_sm_slot_ctx_t* slot_ctx, int fallback, int* is_group) {
    *is_group = 1;
    if (slot_ctx->is_group && slot_ctx->ota_tg > 0) {
        return slot_ctx->ota_tg;
    }
    if (!slot_ctx->is_group && slot_ctx->dst > 0) {
        *is_group = 0;
        return slot_ctx->dst;
    }
    return fallback;
}

// The lockout action runs on every classification transition -- each
// locked-out transmission's first BLOCKED resolve, or a key-identity change
// -- so it still revisits stay-or-release inside the companion conversation's
// normal talker gaps, where the retains-carrier check reads the companion as
// inactive and a release here would tear down the channel the hangtime window
// is bridging, clipping the head of every following clear transmission. Hold
// through the companion's unexpired gap; once only the locked-out call
// remains, the gap outlives the hangtime and the next transition (or the
// hangtime-expired tick) releases the emptied channel.
static void
p25_enc_lockout_release_or_hold(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot) {
    const int other = slot ^ 1;
    const double now_m = dsd_decode_now_mono_s();
    if (ctx->vc_is_tdma && !p25_voice_other_slot_active(ctx, state, other)
        && p25_voice_companion_gap_within_hangtime(ctx, state, other, now_m)) {
        p25_sm_diagf(opts, state, ctx, "enc_lockout_hangtime_hold", "slot=%d other=%d gap=%.3f", slot, other,
                     now_m - ctx->slots[other].last_stop_m);
        sm_log(opts, state, "enc-lockout-hangtime-hold");
        return;
    }
    p25_voice_release_or_preserve_companion(ctx, opts, state, slot, "enc-lockout", "enc_lockout_slot_only",
                                            "enc-lockout-slot-only");
}

static void
handle_enc(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    if (!ctx || !ev || !opts || !state) {
        return;
    }

    int slot = (ev->slot >= 0 && ev->slot <= 1) ? ev->slot : 0;
    p25_sm_note_vc_decode_activity(ctx, opts, state, "enc", slot, dsd_decode_now_mono_s());
    int algid = ev->algid;
    int tg = ev->tg;
    int allow_audio = 0;
    dsd_p25_crypto_state crypto_state = state->p25_crypto_state[slot];

    // Store encryption params in slot context
    ctx->slots[slot].algid = algid;
    ctx->slots[slot].keyid = ev->keyid;
    if (!p25_enc_accept_known_identity(ctx, opts, state, slot, algid, ev->keyid, tg)) {
        return;
    }
    allow_audio = dsd_p25p2_decode_audio_allowed(opts, state, slot, algid);

    if (p25_enc_lockout_precheck(ctx, opts, state, slot, allow_audio, crypto_state)) {
        // A call that classifies clear or decryptable releases any retained
        // lockout entry: this is how a stale-epoch probe converges after new
        // key material, and how mixed clear/encrypted talkgroups recover.
        // Only while lockout is enabled, though -- in follow mode the ledger
        // is suspended, not erased, so entries survive a temporary toggle to
        // following encrypted calls without owing a fresh probe.
        if (opts->trunk_tune_enc_calls == 0 && p25_crypto_audio_ready(state, slot)) {
            int rel_is_group = 1;
            const int rel_target = p25_enc_lockout_target(&ctx->slots[slot], tg, &rel_is_group);
            if (rel_target > 0) {
                (void)dsd_enc_lockout_release(state, (uint32_t)rel_target, rel_is_group);
                p25_grant_enc_reprobe_forget(ctx, (uint32_t)rel_target, rel_is_group);
            }
            // The voice settled the question this assignment was admitted to
            // ask: the grant bit was right. Stop treating it as evidence-free,
            // or a verified-clear call stays excluded from the acquisition
            // deferral for the rest of its assignment.
            ctx->slots[slot].enc_lockout_reprobe = 0;
        }
        p25_call_publish_crypto(opts, state, slot, dsd_decode_now_mono_s());
        dsd_event_sync_slot(opts, state, (uint8_t)slot);
        return;
    }

    // Single-indication lockout: trigger immediately on encrypted stream
    p25_sm_diagf(opts, state, ctx, "enc_lockout",
                 "slot=%d algid=0x%02X keyid=0x%04X tg=%d crypto_state=%d allow_audio=%d", slot, algid, ev->keyid, tg,
                 (int)crypto_state, allow_audio);
    sm_log(opts, state, "enc-lockout");

    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    int is_group = 1;
    const int target = p25_enc_lockout_target(slot_ctx, tg, &is_group);
    if (target > 0) {
        p25_emit_enc_lockout_with_ctx(ctx, opts, state, (uint8_t)slot, target, 0x40, is_group, algid, ev->keyid);
    }

    p25_call_end_slot_p25(opts, state, slot, dsd_decode_now_mono_s());

    // Gate audio for this slot
    state->p25_p2_audio_allowed[slot] = 0;

    // Clear voice activity indicator to prevent audio routing logic from
    // treating this locked-out slot as having active voice. Lockout just took a
    // call the SM had been following, so -- exactly as in
    // p25_voice_start_wait_for_classification() -- its followed history ends
    // where that activity did, or the countdown falls back to a stale stamp
    // from an earlier transmission and expires the moment the hold is granted.
    if (ctx->slots[slot].voice_active) {
        p25_sm_note_followed_until(
            ctx, slot, ctx->slots[slot].last_active_m > 0.0 ? ctx->slots[slot].last_active_m : dsd_decode_now_mono_s());
    }
    ctx->slots[slot].voice_active = 0;
    p25_voice_clear_slot_grant(ctx, opts, state, slot);
    p25_voice_clear_slot_burst(state, slot);
    // The locked-out transmission still occupies this slot on the carrier even
    // though the teardown above erased every assignment and audio trace of it.
    // Stamped before the release decision: a release wipes the slot context
    // with the channel, while a hold leaves the stamp for release heuristics
    // that read an otherwise idle companion as "channel closing".
    ctx->slots[slot].last_enc_suppress_m = dsd_decode_now_mono_s();
    p25_enc_lockout_release_or_hold(ctx, opts, state, slot);

    // Record last, after the slot teardown above. The teardown runs
    // p25_crypto_reset_slot(), which clears the lockout epoch -- recording any
    // earlier (including inside p25_emit_enc_lockout_once_typed) leaves the
    // following LDU2 ESS repeats with no suppression context, which is exactly
    // the phantom identity-less epoch this record exists to prevent.
    p25_lockout_note_phase1_epoch(state, slot);
}

/* ============================================================================
 * Release to CC
 * ============================================================================ */

static int
p25_release_should_return_to_cc(const p25_sm_ctx_t* ctx, const dsd_opts* opts) {
    const int opts_tuned = (opts && (opts->trunk_is_tuned == 1)) ? 1 : 0;
    return (ctx && (ctx->state == P25_SM_TUNED || opts_tuned)) ? 1 : 0;
}

static int
p25_release_ctx_is_stale(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    const int opts_tuned = (opts && (opts->trunk_is_tuned == 1)) ? 1 : 0;
    const int state_has_vc = (state
                              && (state->p25_vc_freq[0] != 0 || state->p25_vc_freq[1] != 0
                                  || state->trunk_vc_freq[0] != 0 || state->trunk_vc_freq[1] != 0))
                                 ? 1
                                 : 0;
    return (ctx && ctx->state == P25_SM_TUNED && !opts_tuned && !state_has_vc) ? 1 : 0;
}

/* The rate a release's return picks for @p cc_freq: none when it will tune no control channel (none known, or trunking
   off: the engine retunes nothing), so the timing on the carrier it stays on is left as it is. */
/* Whether a release's return tunes a control channel (one known, trunking on): it is timed then, picked or not. */
static int
p25_release_cc_retunes(const dsd_opts* opts, long cc_freq) {
    return cc_freq > 0 && opts && opts->trunk_enable == 1;
}

static int
p25_release_cc_pick(const dsd_opts* opts, dsd_state* state, long cc_freq) {
    if (!p25_release_cc_retunes(opts, cc_freq)) {
        return DSD_P25_CC_PHASE_NONE;
    }
    return p25_cc_rate_pick(opts, state, cc_freq);
}

static const char*
p25_release_cc_pick_name(int phase) {
    if (phase == DSD_P25_CC_PHASE_TDMA) {
        return "tdma";
    }
    return phase == DSD_P25_CC_PHASE_FDMA ? "fdma" : "none";
}

static int
p25_release_return_to_cc_accepted(const p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int had_force_release,
                                  double* out_tune_start_m, dsd_trunk_tune_result* out_tune_result,
                                  uint64_t* out_request_id, long* out_cc_freq, int* out_cc_phase) {
    *out_tune_start_m = dsd_decode_now_mono_s();
    /* One pick for the control channel the return goes to, carried through the engine's return and its nested tune. */
    const long cc_freq = state ? ((state->p25_cc_freq != 0) ? state->p25_cc_freq : state->trunk_cc_freq) : 0;
    const int cc_phase = p25_release_cc_pick(opts, state, cc_freq);
    *out_cc_freq = cc_freq;
    *out_cc_phase = cc_phase;
    p25_sm_diagf(opts, state, ctx, "release_cc_attempt",
                 "freq=%ld ch=0x%04X tg=%d force=%d tdma=%d data=%d cc_tdma=%d cc_pick=%s cc_sps=%d", cc_freq,
                 ctx->vc_channel & 0xFFFF, ctx->vc_tg, had_force_release, ctx->vc_is_tdma, ctx->vc_data_call,
                 state ? state->p25_cc_is_tdma : 0, p25_release_cc_pick_name(cc_phase),
                 p25_release_cc_retunes(opts, cc_freq) ? cc_ted_sps_for_phase(opts, state, cc_phase) : 0);
    // The return tune may end the calls (the engine's hook releases the tuned call state) before the drain below:
    // the Phase 2 playout takes their talkgroup verdict while they are still active (issue #651).
    if (ctx->vc_is_tdma && opts && state) {
        dsd_p25p2_playout_note_policy(opts, state);
    }
    const int outer_phase = dsd_trunk_tuning_p25_cc_phase_push(cc_phase);
    dsd_trunk_tune_result tune_result = dsd_trunk_tuning_hook_return_to_cc(opts, state, out_request_id);
    dsd_trunk_tuning_p25_cc_phase_pop(outer_phase);
    if (out_tune_result) {
        *out_tune_result = tune_result;
    }
    if (dsd_trunk_tune_result_is_ok(tune_result)) {
        p25_sm_diagf(opts, state, ctx, "release_cc_result", "result=%s tune_start_m=%.3f",
                     p25_tune_result_name(tune_result), *out_tune_start_m);
        // The receiver is leaving the voice channel: what the Phase 2 playout holds plays now. Each queued frame
        // carries the verdict it was decoded with, so this need not run before the attempt; a failed or deferred
        // attempt keeps the channel and must not split a pair whose second burst is still to come (issue #651).
        if (ctx->vc_is_tdma && opts && state) {
            dsd_p25_optional_hook_p25p2_flush_partial_audio(opts, state);
        }
        return 1;
    }

    p25_sm_diagf(opts, state, ctx, "release_cc_result", "result=%s tune_start_m=%.3f",
                 p25_tune_result_name(tune_result), *out_tune_start_m);
    sm_log(opts, state, tune_result == DSD_TRUNK_TUNE_RESULT_DEFERRED ? "release-cc-deferred" : "release-cc-failed");
    if (state) {
        // Every accepted lifecycle teardown remains authoritative even when
        // the tuner temporarily defers or fails the CC return. Keep one latch
        // armed so the next SM tick retries instead of leaving an inert VC.
        state->p25_sm_force_release = 1;
    }
    return 0;
}

static void
p25_release_clear_context(p25_sm_ctx_t* ctx, int count_return) {
    ctx->receive_check_started_m = 0.0;
    ctx->receive_check_freq_hz = 0;
    p25_grant_clear_slot_state(ctx);
    p25_sm_clear_followed_history(ctx);
    ctx->vc_freq_hz = 0;
    ctx->vc_channel = 0;
    ctx->vc_tg = 0;
    ctx->vc_src = 0;
    ctx->vc_data_call = 0;
    ctx->vc_stale_regrant_probe = 0;
    ctx->vc_stale_regrant_probe_slot = -1;
    ctx->t_tune_m = 0.0;
    ctx->t_voice_m = 0.0;
    ctx->vc_activity_seen = 0;
    p25_sm_reset_vc_reacquire_tracking(ctx);
    if (count_return) {
        ctx->release_count++;
        ctx->cc_return_count++;
    }
}

static void
p25_release_clear_decoder_state(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int count_return) {
    if (state) {
        (void)dsd_tg_policy_clear_active_call(state, -1);
        state->p25_p2_audio_allowed[0] = 0;
        state->p25_p2_audio_allowed[1] = 0;
        state->p25_p2_media_rejected[0] = 0;
        ctx->slots[0].rejected_target_id = 0;
        state->p25_p2_media_rejected[1] = 0;
        ctx->slots[1].rejected_target_id = 0;
        state->p25_p1_identity_pending = 0;
        state->p25_p1_identity_epoch_started = 0;
        state->p25_p2_active_slot = -1;
        state->p25_vc_freq[0] = 0;
        state->p25_vc_freq[1] = 0;
        state->trunk_vc_freq[0] = 0;
        state->trunk_vc_freq[1] = 0;
        state->payload_algid = 0;
        state->payload_algidR = 0;
        state->payload_keyid = 0;
        state->payload_keyidR = 0;
        state->payload_miP = 0;
        state->payload_miN = 0;
        state->dmr_so = 0;
        state->dmr_soR = 0;
        p25_crypto_reset_slot(state, 0);
        p25_crypto_reset_slot(state, 1);
        // Mirror of ctx->cc_return_count for readers without the ctx (UI, NULL-ctx
        // diag lines); p25_release_clear_context() bumps the ctx side on the same
        // two release paths that call this helper.
        if (count_return) {
            state->p25_sm_release_count++;
            state->p25_sm_cc_return_count++;
        }
    }
    if (opts) {
        opts->trunk_is_tuned = 0;
    }
}

void
p25_sm_clear_manual_selection_calls(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    const double ended_m = dsd_decode_now_mono_s();
    p25_call_end_slot(opts, state, 0, ended_m);
    p25_call_end_slot(opts, state, 1, ended_m);
    p25_release_clear_context(ctx, 0);
    p25_release_clear_decoder_state(ctx, opts, state, 0);
    ctx->vc_is_tdma = 0;
    ctx->vc_cqpsk_retry_done = 0;
    DSD_MEMSET(ctx->recent_call_ends, 0, sizeof(ctx->recent_call_ends));
    state->p25_sm_force_release = 0;
    ctx->forced_release_slot = -1;
    state->trunk_sm_force_release = 0;
    state->p25_sm_posthang_start = 0;
    state->p25_sm_posthang_start_m = 0.0;
    state->payload_mi = state->payload_miR = 0;
    state->last_vc_sync_time = 0;
    state->last_vc_sync_time_m = 0.0;
    state->p2_is_lcch = 0;
    state->p25_vc_cqpsk_override = -1;
    state->p25_p1_nid_evidence = 0;
    state->p25_p1_nid_evidence_symbolcnt = 0;
    (void)dsd_recent_activity_clear_all(state);
}

static void
p25_release_log_failed_vc(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, const char* reason,
                          int failed_stale_probe) {
    p25_sm_log_vc_reacquire_no_activity(ctx, opts, state, reason);
    if (failed_stale_probe) {
        p25_sm_diagf(opts, state, ctx, "grant_stale_probe_result",
                     "result=no-activity source=%s slot=%d freq=%ld ch=0x%04X", reason ? reason : "release",
                     ctx->vc_stale_regrant_probe_slot, ctx->vc_freq_hz, ctx->vc_channel & 0xFFFF);
    }
}

static int
p25_release_take_force_request(dsd_state* state) {
    if (!state) {
        return 0;
    }
    const int had_force_release = state->p25_sm_force_release != 0;
    state->p25_sm_force_release = 0;
    return had_force_release;
}

#ifdef USE_RADIO
static int
p25_release_hold_for_reacquire(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, const char* reason,
                               int had_force_release) {
    return had_force_release
           && p25_sm_hold_release_for_vc_cqpsk_reacquire(ctx, opts, state, reason, dsd_decode_now_mono_s());
}
#endif

static int
p25_release_diag_slot(const p25_sm_ctx_t* ctx, const dsd_state* state) {
    int slot = ctx->vc_is_tdma && state ? state->p25_p2_active_slot : 0;
    if (slot < 0 || slot > 1) {
        slot = 0;
    }
    return slot;
}

/* The channel_release line for logical slot @p slot, the one the release speaks for: its talkgroup and talker; once a
 * hangtime closed its transmission, that transmission's talkgroup and talker; after another end, the last END's
 * talker. */
static void
p25_release_log_channel(const p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, const char* reason, int slot) {
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    // Once its transmission closed by hangtime, the slot's call is the one that record describes: its talkgroup with its
    // talker, as the teardown lines name them.
    const int closed = slot_ctx->closed_tx.valid && slot_ctx->src <= 0;
    const int tg = closed ? slot_ctx->closed_tx.tg : slot_ctx->target_id;
    const int src = slot_ctx->src > 0 ? slot_ctx->src : (closed ? slot_ctx->closed_tx.src : slot_ctx->last_end_src);
    p25_sm_diagf(opts, state, ctx, "channel_release", "phase=%s freq=%ld slot=%d tg=%d src=%d reason=%s",
                 p25_voice_phase_name(ctx), ctx->vc_freq_hz, slot, tg, src, reason);
}

/* Releases the carrier for @p reason. @p diag_slot is the logical slot the release speaks for (0 or 1), or -1 for the
 * decoder's active slot; either is read before the return to the control channel clears that hint. */
static int
p25_release_locked(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason, int diag_slot) {
    double tune_start_m = 0.0;
    dsd_trunk_tune_result tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    uint64_t tune_request_id = 0U;
    long cc_freq = 0;
    int cc_phase = DSD_P25_CC_PHASE_NONE;
    const int had_force_release = p25_release_take_force_request(state);
    const int failed_stale_probe = ctx && ctx->vc_stale_regrant_probe;
    // The latch is taken: the slot a failed return recorded for it goes with it.
    ctx->forced_release_slot = -1;
    const char* safe_reason = reason ? reason : "none";

    if (!p25_release_should_return_to_cc(ctx, opts)) {
        p25_sm_diagf(opts, state, ctx, "release_skip", "reason=%s opts_tuned=%d", safe_reason,
                     opts ? ((opts->trunk_is_tuned == 1) ? 1 : 0) : 0);
        atomic_store(&g_p25_sm_release_lock, 0);
        return 0;
    }

#ifdef USE_RADIO
    // The frame-sync no-sync path is stronger evidence of a stalled VC than a
    // fixed delay after a grant. Give one queued demodulator-only recovery a
    // bounded opportunity to produce decode activity, while leaving the
    // original grant timeout as the hard deadline.
    if (p25_release_hold_for_reacquire(ctx, opts, state, reason, had_force_release)) {
        atomic_store(&g_p25_sm_release_lock, 0);
        return 1;
    }
#endif

    p25_sm_diagf(opts, state, ctx, "release_request", "reason=%s force=%d stale_probe=%d", safe_reason,
                 had_force_release, failed_stale_probe);
    sm_log(opts, state, reason);
    const int released_slot = (diag_slot >= 0 && diag_slot <= 1) ? diag_slot : p25_release_diag_slot(ctx, state);

    // Return to CC. On failure/defer, leave VC state untouched so the watchdog
    // can retry through the same state machine instead of pretending the tuner moved.
    if (!p25_release_return_to_cc_accepted(ctx, opts, state, had_force_release, &tune_start_m, &tune_result,
                                           &tune_request_id, &cc_freq, &cc_phase)) {
        // The latch the failed return armed retries this release: its channel_release line names this slot.
        ctx->forced_release_slot = released_slot;
        atomic_store(&g_p25_sm_release_lock, 0);
        return 0;
    }

    p25_release_log_channel(ctx, opts, state, safe_reason, released_slot);

    p25_release_log_failed_vc(ctx, opts, state, reason, failed_stale_probe);

    const double ended_m = dsd_decode_now_mono_s();
    p25_call_end_slot(opts, state, 0, ended_m);
    p25_call_end_slot(opts, state, 1, ended_m);

    p25_release_clear_context(ctx, 1);
    p25_release_clear_decoder_state(ctx, opts, state, 1);
    p25_sm_start_cc_acquisition_for_result(ctx, opts, state, tune_result, tune_request_id, tune_start_m, "release",
                                           P25_SM_CC_ACQUISITION_RETURN);
    /* A return with no control channel to go to tuned nothing (the engine answers OK): it named no rate, and binds none. */
    p25_sm_bind_cc_tune_rate(ctx, tune_result, tune_request_id, p25_release_cc_retunes(opts, cc_freq) ? cc_freq : 0,
                             cc_phase);

    // Transition to ON_CC state
    set_state(ctx, opts, state, P25_SM_ON_CC, "release->cc");

    atomic_store(&g_p25_sm_release_lock, 0);
    return 1;
}

static int
do_release(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason, int recover_stale_ctx) {
    return do_release_for_slot(ctx, opts, state, reason, recover_stale_ctx, -1);
}

/* do_release() for a release that speaks for logical slot @p diag_slot (-1: the decoder's active slot). */
static int
do_release_for_slot(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason, int recover_stale_ctx,
                    int diag_slot) {
    if (!ctx) {
        return 0;
    }

    // Avoid double-return-to-CC thrash if multiple callers attempt to release at
    // nearly the same time (e.g., explicit call termination + watchdog tick).
    int expected = 0;
    if (!atomic_compare_exchange_strong(&g_p25_sm_release_lock, &expected, 1)) {
        // The trace must show the lost race: the winner logs its own release
        // under its own reason, and without this line a deadline that fired
        // here is indistinguishable from one that never fired.
        p25_sm_diagf(opts, state, ctx, "release_contended", "reason=%s", reason ? reason : "none");
        return 0;
    }

    // Only public release paths normalize externally cleared decoder state.
    if (recover_stale_ctx && p25_release_ctx_is_stale(ctx, opts, state)) {
        const uint32_t tune_count = ctx->tune_count;
        const uint32_t grant_count = ctx->grant_count;
        p25_sm_diagf(opts, state, ctx, "release_stale_reset", "reason=%s", reason ? reason : "none");
        const double ended_m = dsd_decode_now_mono_s();
        p25_call_end_slot(opts, state, 0, ended_m);
        p25_call_end_slot(opts, state, 1, ended_m);
        p25_release_clear_context(ctx, 1);
        const uint32_t release_count = ctx->release_count;
        const uint32_t cc_return_count = ctx->cc_return_count;
        // The reprobe backoff is session state, like the counters below: it
        // exists precisely to outlive the carrier release a failed reprobe ends
        // in, because the ledger entry it consumed is already gone. Wiping it
        // here would hand every locked-out target a free reprobe on the site's
        // next grant repeat.
        p25_sm_enc_reprobe_memo_t enc_reprobes[P25_SM_ENC_REPROBE_MEMO_MAX];
        DSD_MEMCPY(enc_reprobes, ctx->enc_reprobes, sizeof(enc_reprobes));
        p25_release_clear_decoder_state(ctx, opts, state, 1);
        p25_sm_init_ctx(ctx, opts, state);
        DSD_MEMCPY(ctx->enc_reprobes, enc_reprobes, sizeof(ctx->enc_reprobes));
        ctx->tune_count = tune_count;
        ctx->release_count = release_count;
        ctx->grant_count = grant_count;
        ctx->cc_return_count = cc_return_count;
        atomic_store(&g_p25_sm_release_lock, 0);
        return 1;
    }

    return p25_release_locked(ctx, opts, state, reason, diag_slot);
}

/* ============================================================================
 * CC Hunting Helpers
 * ============================================================================ */

// Default hunting interval: try a new candidate every 5 seconds (aligned with op25 CC_HUNT_TIME)
#define CC_HUNT_INTERVAL_S 5.0

/* Get next LCN frequency from user-provided list. @p out_row gets the row picked, or -1 when the pick is the known
   control channel instead (no list, or a 0 Hz row). */
static int
next_lcn_freq(dsd_state* state, long* out_freq, int* out_row) {
    if (!state || !out_freq || !out_row) {
        return 0;
    }
    *out_row = -1;
    if (state->lcn_freq_count <= 0) {
        long cc = (state->p25_cc_freq != 0) ? state->p25_cc_freq : state->trunk_cc_freq;
        if (cc > 0) {
            *out_freq = cc;
            return 1;
        }
        return 0;
    }
    if (state->lcn_freq_roll >= state->lcn_freq_count) {
        state->lcn_freq_roll = 0;
    }
    // Skip duplicates
    if (state->lcn_freq_roll > 0) {
        long prev = *dsd_state_trunk_lcn_slot(state, state->lcn_freq_roll - 1);
        long cur = *dsd_state_trunk_lcn_slot(state, state->lcn_freq_roll);
        if (prev == cur) {
            state->lcn_freq_roll++;
            if (state->lcn_freq_roll >= state->lcn_freq_count) {
                state->lcn_freq_roll = 0;
            }
        }
    }
    const int row = state->lcn_freq_roll;
    long f = (row < state->lcn_freq_count) ? *dsd_state_trunk_lcn_slot(state, row) : 0;
    state->lcn_freq_roll++;
    if (f != 0) {
        *out_freq = f;
        *out_row = row;
        return 1;
    }
    {
        long cc = (state->p25_cc_freq != 0) ? state->p25_cc_freq : state->trunk_cc_freq;
        if (cc > 0) {
            *out_freq = cc;
            return 1;
        }
    }
    return 0;
}

static int
p25_has_user_lcn_list(const dsd_opts* opts, const dsd_state* state) {
    // Trunk-scan seeds entry 0 with the target CC. Additional entries mean a
    // per-target chan_csv was imported; learned grant caches only populate the
    // sparse channel map and must not disable current-site CC candidate hunts.
    return dsd_state_trunk_lcn_user_list_present(opts, state);
}

static int
next_primary_cc_freq(dsd_state* state, long* out_freq) {
    if (!state || !out_freq) {
        return 0;
    }
    long cc = (state->p25_cc_freq != 0) ? state->p25_cc_freq : state->trunk_cc_freq;
    if (cc <= 0) {
        return 0;
    }
    *out_freq = cc;
    return 1;
}

/* ----------------------------------------------------------------------------
 * Startup control-channel hunt (issue #703)
 *
 * A single-system session whose start frequency yields no validated control within the CC grace walks its channel
 * map with the ordinary hunt below. It is the decoder thread's: p25_sm_cold_start_tick_locked() runs under the tick
 * guard between frames and on every outer-loop pass, and the watchdog never ticks a machine whose cold_start_hunt is
 * set, so every decoder field the hunt reads is read on the thread that writes it.
 * ---------------------------------------------------------------------------- */

static void
p25_sm_cold_start_clear(p25_sm_ctx_t* ctx) {
    ctx->t_cold_start_armed_m = 0.0;
    ctx->cold_start_hunt = 0;
    ctx->cold_start_park_pending = 0;
    ctx->cold_start_probe_hz = 0;
}

static int
p25_sm_cold_start_may_run(const dsd_opts* opts, const dsd_state* state) {
    return dsd_state_trunk_cold_start_eligible(opts, state)
           && (dsd_trunk_p25_recovery_allowed(opts, state) || dsd_trunk_p25_cold_start_presumed(opts, state));
}

/* The window runs from the later of its opening and the last DMR content that passed its colour-code gate or NXDN frame
   whose own CRCs confirmed its transmission: validated traffic means the frequency is not dead, even when it carries no
   control channel (a Hytera XPT call, a conventional NXDN call under Auto). Neither names an owner. */
static int
p25_sm_cold_start_window_expired(const p25_sm_ctx_t* ctx, const dsd_state* state, double now_m) {
    double start_m = ctx->t_cold_start_armed_m;
    if (state->dmr_confidence_lock_m > start_m) {
        start_m = state->dmr_confidence_lock_m;
    }
    if (state->nxdn_confirm_lock_m > start_m) {
        start_m = state->nxdn_confirm_lock_m;
    }
    return (now_m - start_m) > ctx->config.cc_grace_s;
}

/* Leave the startup hunt for IDLE: only once the tuning layer is settled, or when trunking or the input went away. */
static void
p25_sm_cold_start_park_now(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int keep_window, const char* reason) {
    const double armed_m = ctx->t_cold_start_armed_m;
    p25_sm_cancel_pending_cc_acquisition(ctx);
    state->p25_cc_eval_freq = 0;
    state->p25_cc_eval_start_m = 0.0;
    ctx->t_hunt_try_m = 0.0;
    p25_sm_cold_start_clear(ctx);
    if (keep_window) {
        ctx->t_cold_start_armed_m = armed_m;
    }
    p25_sm_diagf(opts, state, ctx, "cold_start_park", "reason=%s keep_window=%d", reason, keep_window);
    set_state(ctx, opts, state, P25_SM_IDLE, reason);
}

/* Validated control named an owner: the hunt ends where it is, and the owner's ordinary recovery takes over. A P25 owner
   has its control channel: the decode boundary established it (p25_sm_note_validated_cc()), or does so here if the
   probe's tune was still unresolved there. A grant followed meanwhile stands: only the startup bookkeeping ends. */
static void
p25_sm_cold_start_end_named(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    if (state->trunk_recovery_protocol == (int)DSD_TRUNK_RECOVERY_P25) {
        p25_sm_cold_start_establish_probe_cc(ctx, opts, state);
    }
    if (ctx->state == P25_SM_TUNED) {
        p25_sm_cold_start_clear(ctx);
        p25_sm_diagf(opts, state, ctx, "cold_start_end", "reason=cold-start-owner-named followed_grant=1");
        return;
    }
    p25_sm_cold_start_park_now(ctx, opts, state, 0, "cold-start-owner-named");
}

/* Park once settled. The tuning layer withholds frames while any request is unresolved, and an in-flight or failed
   probe leaves the decoder's tuner options naming a frequency the radio may not be on: so a probe in flight is
   resolved here (never by a new probe), any other tune in flight (a settle tune, or one the hunt does not track) is
   waited for, and only a failure is replaced, by a settle tune to the frequency the options name, whose success makes
   radio and options agree and retires every older failure. A settle tune carries no symbol profile of its own: it keeps
   the receive profile in force, which a mode change may have chosen. The hunt never disowns, publishes or completes a
   request. */
static void
p25_sm_cold_start_settle(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int keep_window, const char* reason) {
    ctx->cold_start_park_pending = keep_window ? 1 : 2;
    if (ctx->cc_tune_pending && p25_sm_resolve_pending_cc_tune(ctx, opts, state) == 0) {
        return;
    }
    const uint64_t newest = dsd_trunk_tuning_pending_request();
    if (newest != 0U) {
        if (dsd_trunk_tuning_request_status(newest, NULL) != DSD_TRUNK_TUNE_RESULT_PENDING) {
            const long freq = p25_sm_current_tuner_freq_hz(opts);
            const long alias_before = state->trunk_cc_freq;
            uint64_t request_id = 0U;
            const dsd_trunk_tune_result result =
                freq > 0 ? dsd_trunk_tuning_hook_tune_to_cc(opts, state, freq, 0, &request_id)
                         : DSD_TRUNK_TUNE_RESULT_FAILED;
            state->trunk_cc_freq = alias_before;
            p25_sm_diagf(opts, state, ctx, "cold_start_settle_tune", "freq=%ld result=%s request=%llu", freq,
                         p25_tune_result_name(result), (unsigned long long)request_id);
        }
        return;
    }
    p25_sm_cold_start_park_now(ctx, opts, state, keep_window, reason);
}

/* Whether a startup hunt goes on probing; otherwise it is ended, parked, or settling toward a park. At a probe
   decision point (@p decision) an unexpired window parks it too. */
static int
p25_sm_cold_start_gate(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m, int decision) {
    if (state->trunk_recovery_protocol != (int)DSD_TRUNK_RECOVERY_UNKNOWN) {
        p25_sm_cold_start_end_named(ctx, opts, state);
        return 0;
    }
    if (opts->trunk_enable != 1 || state->input_boundary != 0) {
        // The tuning layer retires failures once no tune owner is active, and the engine resets its requests when the
        // input is replaced: nothing is left for this hunt to settle.
        p25_sm_cold_start_park_now(ctx, opts, state, 0, "cold-start-trunking-or-input-left");
        return 0;
    }
    if (!p25_sm_cold_start_may_run(opts, state)) {
        p25_sm_cold_start_settle(ctx, opts, state, 0, "cold-start-not-admitted");
        return 0;
    }
    if (ctx->cold_start_park_pending != 0) {
        p25_sm_cold_start_settle(ctx, opts, state, ctx->cold_start_park_pending == 1, "cold-start-operator-move");
        return 0;
    }
    if (decision && !p25_sm_cold_start_window_expired(ctx, state, now_m)) {
        p25_sm_cold_start_settle(ctx, opts, state, 1, "cold-start-window");
        return 0;
    }
    return 1;
}

/* Whether try_next_cc() may pick and tune a probe now: a startup hunt settles first, and parks when it must. */
static int
p25_sm_hunt_may_probe(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    if (!ctx || !state) {
        return 0;
    }
    return !ctx->cold_start_hunt || !opts || p25_sm_cold_start_gate(ctx, opts, state, now_m, 1);
}

/* A hunt probe's tune. A startup probe is no control channel until its control validates: the shared alias keeps no
   unproven frequency (as DMR probes do), and p25_sm_note_validated_cc() establishes the control channel from the tuner
   (issue #703). */
static dsd_trunk_tune_result
p25_sm_hunt_tune_to_cc(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, long cand, int phase,
                       uint64_t* out_request_id) {
    const long alias_before = state->trunk_cc_freq;
    const int outer_phase = dsd_trunk_tuning_p25_cc_phase_push(phase);
    const dsd_trunk_tune_result result =
        dsd_trunk_tuning_hook_tune_to_cc(opts, state, cand, cc_ted_sps_for_phase(opts, state, phase), out_request_id);
    dsd_trunk_tuning_p25_cc_phase_pop(outer_phase);
    if (ctx->cold_start_hunt && dsd_trunk_tune_result_is_ok(result)) {
        state->trunk_cc_freq = alias_before;
        ctx->cold_start_probe_hz = cand;
    }
    return result;
}

/* Where try_next_cc() picked a probe from, so that a deferred tune can put the pick back: the candidate walk, or the
   user list's cursor (lcn_freq_roll) for a user-lcn pick, with the list row picked (-1 for none: a candidate, the
   primary CC, or the CC a 0 Hz row falls back to). */
typedef struct {
    int from_candidates;
    dsd_trunk_cc_candidates_cursor candidates;
    int lcn_roll;
    int lcn_row;
} p25_hunt_pick;

/* A hunt probe's tune of @p cand from @p source that did not land. A deferral schedules no retune and asks to be retried
   without advancing state (trunk_tuning_hooks.h), so the pick goes back and the next hunt retries the same entry
   (issue #666); a refusal or timeout keeps it passed. The row heard follows a manual Next's rules: an accepted pick
   records it (try_next_cc()), a deferral leaves it alone, and a refused list row, which the cursor now stands past
   without the receiver ever on it, leaves no row heard unless one is recorded (dsd_state_lcn_on_air_note_refused()). */
static void
p25_hunt_reject_outcome(const p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* source, long cand,
                        dsd_trunk_tune_result tune_result, const p25_hunt_pick* pick) {
    const int deferred = tune_result == DSD_TRUNK_TUNE_RESULT_DEFERRED;
    p25_sm_diagf(opts, state, ctx, "hunt_tune_result", "source=%s freq=%ld result=%s", source, cand,
                 p25_tune_result_name(tune_result));
    if (pick->from_candidates) {
        sm_log(opts, state, deferred ? "hunt-cand-deferred" : "hunt-cand-failed");
    } else {
        sm_log(opts, state, deferred ? "hunt-lcn-deferred" : "hunt-lcn-failed");
    }
    if (!deferred) {
        if (pick->lcn_row >= 0) {
            dsd_state_lcn_on_air_note_refused(state);
        }
        return;
    }
    if (pick->from_candidates) {
        dsd_trunk_cc_candidates_restore(state, &pick->candidates);
    } else {
        state->lcn_freq_roll = pick->lcn_roll;
    }
}

// Try tuning to next CC candidate or LCN freq
static void
try_next_cc(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    if (!p25_sm_hunt_may_probe(ctx, opts, state, now_m)) {
        return;
    }
    /* A probe is a forward start, as Next is, whichever leg picks it and whatever its tune does: it drops the row a
       refused Previous left to retry (issue #666). */
    dsd_state_lcn_back_retry_clear(state);
    long cand = 0;

    const int has_user_lcn_list = p25_has_user_lcn_list(opts, state);
    p25_hunt_pick pick = {.from_candidates = 1, .lcn_roll = state->lcn_freq_roll, .lcn_row = -1};
    dsd_trunk_cc_candidates_checkpoint(state, &pick.candidates);

    // In no-import operation, only explicit current-site candidates are eligible
    // before falling back to the known primary CC.
    if (((opts && opts->p25_prefer_candidates == 1) || !has_user_lcn_list)
        && dsd_trunk_cc_candidates_next(state, now_m, DSD_TRUNK_CC_CANDIDATE_CURRENT_SITE, &cand)) {
        /* The frequency first, then the rate picked for it. */
        const int phase = p25_cc_rate_pick(opts, state, cand);
        p25_sm_diagf(opts, state, ctx, "hunt_tune_attempt",
                     "source=current-site-candidate freq=%ld sps=%d in_cand=%d in_lcn=%d in_neighbor=%d", cand,
                     cc_ted_sps_for_phase(opts, state, phase), p25_diag_freq_in_current_site_candidates(state, cand),
                     p25_diag_freq_in_lcn_list(state, cand), p25_diag_freq_in_neighbors(state, cand));
        uint64_t tune_request_id = 0U;
        dsd_trunk_tune_result tune_result = p25_sm_hunt_tune_to_cc(ctx, opts, state, cand, phase, &tune_request_id);
        if (!dsd_trunk_tune_result_is_ok(tune_result)) {
            p25_hunt_reject_outcome(ctx, opts, state, "current-site-candidate", cand, tune_result, &pick);
            return;
        }
        p25_sm_diagf(opts, state, ctx, "hunt_tune_result", "source=current-site-candidate freq=%ld result=%s", cand,
                     p25_tune_result_name(tune_result));
        state->p25_cc_eval_freq = cand;
        state->p25_cc_eval_start_m = 0.0;
        p25_sm_start_cc_acquisition_for_result(ctx, opts, state, tune_result, tune_request_id, now_m, "hunt-cand",
                                               P25_SM_CC_ACQUISITION_HUNT_PROBE);
        p25_sm_bind_cc_tune_rate(ctx, tune_result, tune_request_id, cand, phase);
        set_state(ctx, opts, state, P25_SM_ON_CC, "hunt-cand");
        sm_log(opts, state, "hunt-cand-tune");
        return;
    }

    // Fall back only to an explicit user channel map; otherwise return to the known primary CC.
    pick.from_candidates = 0;
    if ((has_user_lcn_list ? next_lcn_freq(state, &cand, &pick.lcn_row) : next_primary_cc_freq(state, &cand))) {
        const char* source = has_user_lcn_list ? "user-lcn" : "primary-cc";
        const int phase = p25_cc_rate_pick(opts, state, cand);
        p25_sm_diagf(opts, state, ctx, "hunt_tune_attempt",
                     "source=%s freq=%ld sps=%d in_cand=%d in_lcn=%d in_neighbor=%d", source, cand,
                     cc_ted_sps_for_phase(opts, state, phase), p25_diag_freq_in_current_site_candidates(state, cand),
                     p25_diag_freq_in_lcn_list(state, cand), p25_diag_freq_in_neighbors(state, cand));
        uint64_t tune_request_id = 0U;
        dsd_trunk_tune_result tune_result = p25_sm_hunt_tune_to_cc(ctx, opts, state, cand, phase, &tune_request_id);
        if (!dsd_trunk_tune_result_is_ok(tune_result)) {
            p25_hunt_reject_outcome(ctx, opts, state, source, cand, tune_result, &pick);
            return;
        }
        p25_sm_diagf(opts, state, ctx, "hunt_tune_result", "source=%s freq=%ld result=%s", source, cand,
                     p25_tune_result_name(tune_result));
        p25_sm_start_cc_acquisition_for_result(ctx, opts, state, tune_result, tune_request_id, now_m, "hunt-lcn",
                                               P25_SM_CC_ACQUISITION_HUNT_PROBE);
        p25_sm_bind_cc_tune_rate(ctx, tune_result, tune_request_id, cand, phase);
        /* An accepted pick is the row heard, as a manual step's is, so Previous goes back from it (issue #666); a
           primary-CC pick (-1) records nothing. */
        dsd_state_lcn_on_air_note(state, pick.lcn_row);
        set_state(ctx, opts, state, P25_SM_ON_CC, "hunt-lcn");
        sm_log(opts, state, "hunt-lcn-tune");
        return;
    }

    // No candidates - stay in HUNTING and wait for CC_SYNC
    p25_sm_diagf(opts, state, ctx, "hunt_no_candidate", "has_user_lcn=%d prefer_candidates=%d", has_user_lcn_list,
                 opts ? opts->p25_prefer_candidates : 0);
}

void
p25_sm_cold_start_tick_locked(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    if (!ctx || !opts || !state) {
        return;
    }
    if (!ctx->initialized) {
        p25_sm_init_ctx(ctx, opts, state);
    }
    const double now_m = dsd_decode_now_mono_s();
    if (ctx->cold_start_hunt) {
        if (p25_sm_cold_start_gate(ctx, opts, state, now_m, 0)) {
            p25_sm_tick_ctx(ctx, opts, state); // probe acquisitions; try_next_cc() is the decision point
        }
        return;
    }
    if (ctx->state != P25_SM_IDLE || !p25_sm_cold_start_may_run(opts, state)) {
        ctx->t_cold_start_armed_m = 0.0;
        return;
    }
    if (ctx->t_cold_start_armed_m <= 0.0) {
        ctx->t_cold_start_armed_m = now_m;
        p25_sm_diagf(opts, state, ctx, "cold_start_armed", "grace=%.3f", ctx->config.cc_grace_s);
        return;
    }
    if (!p25_sm_cold_start_window_expired(ctx, state, now_m)) {
        return;
    }
    ctx->cold_start_hunt = 1;
    ctx->t_hunt_try_m = now_m;
    set_state(ctx, opts, state, P25_SM_HUNTING, "cold-start");
    try_next_cc(ctx, opts, state, now_m);
}

void
p25_sm_cold_start_note_retune(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    if (!ctx || !ctx->initialized) {
        return;
    }
    const double now_m = dsd_decode_now_mono_s();
    if (ctx->cold_start_hunt) {
        // Parks keeping a window that runs from the move, once the tuning layer is settled; the probe is not where
        // the receiver is any more.
        ctx->t_cold_start_armed_m = now_m;
        ctx->cold_start_park_pending = 1;
        ctx->cold_start_probe_hz = 0;
    } else if (ctx->state == P25_SM_IDLE && ctx->t_cold_start_armed_m > 0.0) {
        ctx->t_cold_start_armed_m = now_m;
    }
}

int
p25_sm_cold_start_active(const p25_sm_ctx_t* ctx) {
    return ctx && (ctx->cold_start_hunt || ctx->t_cold_start_armed_m > 0.0);
}

int
p25_sm_hunt_probe_in_flight(const p25_sm_ctx_t* ctx) {
    if (!ctx || !ctx->initialized) {
        return 0;
    }
    return ctx->state == P25_SM_HUNTING
           || (ctx->state == P25_SM_ON_CC && ctx->cc_acquisition_origin == P25_SM_CC_ACQUISITION_HUNT_PROBE
               && ctx->cc_sync_pending);
}

int
p25_sm_cold_start_due(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    if (p25_sm_cold_start_active(ctx)) {
        return 1;
    }
    return ctx && opts && state && ctx->state == P25_SM_IDLE && p25_sm_cold_start_may_run(opts, state);
}

/* ============================================================================
 * Public API - Core State Machine
 * ============================================================================ */

const char*
p25_sm_state_name(p25_sm_state_e state) {
    switch (state) {
        case P25_SM_IDLE: return "IDLE";
        case P25_SM_ON_CC: return "ON_CC";
        case P25_SM_TUNED: return "TUNED";
        case P25_SM_HUNTING: return "HUNT";
        default: return "?";
    }
}

/* The state machine's timers: the op25 defaults, then -t, then the runtime config (env/config), whose hangtime wins
   over -t; --p25-grant-voice-timeout wins over DSD_NEO_P25_GRANT_TIMEOUT (issue #1037 D5). The parser stores an
   explicit 0 as the 3 s it means, so a positive value is one the command line gave. */
static void
p25_sm_init_timers(p25_sm_ctx_t* ctx, const dsd_opts* opts) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();

    ctx->config.hangtime_s = 2.0;      // op25: TGID_HOLD_TIME = 2.0s
    ctx->config.grant_timeout_s = 3.0; // op25: TSYS_HOLD_TIME = 3.0s
    ctx->config.cc_grace_s = 5.0;      // op25: CC_HUNT_TIME = 5.0s

    if (opts && opts->trunk_hangtime >= 0.0) { // including zero for immediate release
        ctx->config.hangtime_s = opts->trunk_hangtime;
    }
    if (cfg && cfg->p25_hangtime_is_set) {
        ctx->config.hangtime_s = cfg->p25_hangtime_s;
    }
    if (cfg && cfg->p25_grant_timeout_is_set) {
        ctx->config.grant_timeout_s = cfg->p25_grant_timeout_s;
    }
    if (opts && opts->p25_grant_voice_to_s > 0.0) {
        ctx->config.grant_timeout_s = opts->p25_grant_voice_to_s;
    }
    if (cfg && cfg->p25_cc_grace_is_set) {
        ctx->config.cc_grace_s = cfg->p25_cc_grace_s;
    }
}

void
p25_sm_init_ctx(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state) {
    if (!ctx) {
        return;
    }

    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    ctx->vc_stale_regrant_probe_slot = -1;
    ctx->forced_release_slot = -1;
    p25_p1_identity_clear(state);
    p25_crypto_clear_phase1_lockout_epoch(state);
    p25_sm_init_timers(ctx, opts);

    // Set initial state based on CC presence
    if (state && state->p25_cc_freq != 0) {
        ctx->state = P25_SM_ON_CC;
        // Sync CC timestamp from state
        if (state->last_cc_sync_time_m > 0.0) {
            ctx->t_cc_sync_m = state->last_cc_sync_time_m;
        } else {
            ctx->t_cc_sync_m = dsd_decode_now_mono_s();
        }
        state->p25_sm_mode = DSD_P25_SM_MODE_ON_CC;
        p25_sm_set_expected_cc_nac(ctx, state, 0);
    } else {
        ctx->state = P25_SM_IDLE;
        if (state) {
            state->p25_sm_mode = DSD_P25_SM_MODE_UNKNOWN;
        }
    }

    ctx->initialized = 1;
    p25_sm_diagf((dsd_opts*)opts, state, ctx, "init",
                 "cc_grace=%.3f hangtime=%.3f grant_timeout=%.3f expected_nac=0x%03X", ctx->config.cc_grace_s,
                 ctx->config.hangtime_s, ctx->config.grant_timeout_s, ctx->expected_cc_nac);
}

static int
p25_sm_vc_sync_slot(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    if (!ctx) {
        return -1;
    }
    if (slot >= 0 && slot <= 1) {
        return slot;
    }
    if (!ctx->vc_is_tdma) {
        return 0;
    }
    if (state && state->p25_p2_active_slot >= 0 && state->p25_p2_active_slot <= 1) {
        return state->p25_p2_active_slot;
    }

    int candidate = -1;
    for (int s = 0; s < 2; s++) {
        if (!ctx->slots[s].grant_active || ctx->slots[s].data_call) {
            continue;
        }
        if (candidate >= 0) {
            return -1;
        }
        candidate = s;
    }
    return candidate;
}

static void
p25_sm_note_successful_vc_timing(const p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state) {
#ifdef USE_RADIO
    /* Learn successful TDMA VC acquisition only for the OP25-style CQPSK timing
     * chain. */
    if (opts && state && ctx->vc_is_tdma && opts->audio_in_type == AUDIO_IN_RTL) {
        int cqpsk = 0;
        int timing = 0;
        dsd_rtl_stream_metrics_hook_cqpsk_status(&cqpsk, &timing);
        if (cqpsk && timing) {
            state->p25_vc_cqpsk_pref = 1;
        }
    }
#else
    (void)ctx;
    (void)opts;
    (void)state;
#endif
}

static void
p25_sm_handle_vc_sync_event(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int slot) {
    if (!ctx || ctx->state != P25_SM_TUNED) {
        return;
    }
    double now_m = dsd_decode_now_mono_s();
    int sync_slot = p25_sm_vc_sync_slot(ctx, state, slot);
    /* The sync proves the receiver is locked whatever the receive policy says of its traffic: the reacquire watchdog
       and the CQPSK timing memory see it. Only admitted traffic holds the voice channel (issue #637). */
    p25_sm_note_vc_decode_activity(ctx, (dsd_opts*)opts, state, "sync", sync_slot, now_m);
    p25_sm_diagf((dsd_opts*)opts, state, ctx, "vc_sync", "freq=%ld ch=0x%04X tg=%d tdma=%d slot=%d", ctx->vc_freq_hz,
                 ctx->vc_channel & 0xFFFF, ctx->vc_tg, ctx->vc_is_tdma, sync_slot);
    p25_sm_note_successful_vc_timing(ctx, opts, state);
    if (!dsd_receive_allows(opts, state, ctx->vc_is_tdma ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS, sync_slot)) {
        return;
    }
    ctx->t_voice_m = now_m;
    if (sync_slot >= 0 && sync_slot <= 1 && ctx->slots[sync_slot].grant_active && !ctx->slots[sync_slot].data_call) {
        ctx->slots[sync_slot].last_active_m = now_m;
    }
}

static void
p25_sm_handle_event_grant(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    handle_grant(ctx, (dsd_opts*)opts, state, ev);
}

static void
p25_sm_handle_event_ptt(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    handle_voice_start(ctx, (dsd_opts*)opts, state, ev, "ptt");
}

static void
p25_sm_handle_event_active(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    handle_voice_start(ctx, (dsd_opts*)opts, state, ev, "active");
}

static void
p25_sm_handle_event_end(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    if (ev->facch) {
        (void)handle_facch_voice_end(ctx, (dsd_opts*)opts, state, ev);
        return;
    }
    (void)handle_voice_end(ctx, (dsd_opts*)opts, state, ev->slot, "end", 1, 1, ev, DSD_CALL_END_TERMINATOR);
}

static void
p25_sm_handle_event_idle(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    // MAC_IDLE may occur during brief gaps - use hangtime, not immediate release.
    (void)handle_voice_end(ctx, (dsd_opts*)opts, state, ev->slot, "idle", 0, 0, ev, DSD_CALL_END_EXPLICIT);
}

static void
p25_sm_handle_event_tdu(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    (void)handle_voice_end(ctx, (dsd_opts*)opts, state, 0, "tdu", 0, 1, ev, DSD_CALL_END_TERMINATOR);
}

static void
p25_sm_handle_event_hangtime(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    (void)handle_voice_end(ctx, (dsd_opts*)opts, state, ev->slot, "mac-hangtime", 0, 0, ev, DSD_CALL_END_EXPLICIT);
}

static void
p25_sm_handle_event_cc_sync(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    (void)ev;
    handle_cc_sync(ctx, opts, state);
}

static void
p25_sm_handle_event_vc_sync(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    p25_sm_handle_vc_sync_event(ctx, opts, state, ev ? ev->slot : -1);
}

static void
p25_sm_handle_event_sync_lost(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    (void)ctx;
    (void)opts;
    (void)state;
    (void)ev;
    // Handled in tick based on timeouts.
}

static void
p25_sm_handle_event_enc(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    handle_enc(ctx, (dsd_opts*)opts, state, ev);
}

static void
p25_sm_handle_event_crypto_pending(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state,
                                   const p25_sm_event_t* ev) {
    handle_crypto_pending(ctx, (dsd_opts*)opts, state, ev);
}

typedef void (*p25_sm_event_handler_fn)(p25_sm_ctx_t*, const dsd_opts*, dsd_state*, const p25_sm_event_t*);

static const p25_sm_event_handler_fn g_p25_sm_event_handlers[] = {
    [P25_SM_EV_GRANT] = p25_sm_handle_event_grant,
    [P25_SM_EV_PTT] = p25_sm_handle_event_ptt,
    [P25_SM_EV_ACTIVE] = p25_sm_handle_event_active,
    [P25_SM_EV_END] = p25_sm_handle_event_end,
    [P25_SM_EV_IDLE] = p25_sm_handle_event_idle,
    [P25_SM_EV_TDU] = p25_sm_handle_event_tdu,
    [P25_SM_EV_HANGTIME] = p25_sm_handle_event_hangtime,
    [P25_SM_EV_CC_SYNC] = p25_sm_handle_event_cc_sync,
    [P25_SM_EV_VC_SYNC] = p25_sm_handle_event_vc_sync,
    [P25_SM_EV_SYNC_LOST] = p25_sm_handle_event_sync_lost,
    [P25_SM_EV_ENC] = p25_sm_handle_event_enc,
    [P25_SM_EV_CRYPTO_PENDING] = p25_sm_handle_event_crypto_pending,
};

static int
p25_sm_tick_handle_forced_release(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    if (!ctx || !state || state->p25_sm_force_release == 0) {
        return 0;
    }
    if (ctx->state == P25_SM_TUNED) {
        do_release_for_slot(ctx, opts, state, "release-forced", 0, ctx->forced_release_slot);
    } else {
        state->p25_sm_force_release = 0;
        ctx->forced_release_slot = -1;
    }
    return 1;
}

static void
p25_sm_tick_on_cc_sync_from_state(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state) {
    (void)p25_sm_refresh_cc_sync_from_state(ctx, opts, state, "tick");
}

#ifdef USE_RADIO
static int
p25_sm_cc_reacquire_context_ready(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    if (!ctx || !opts || !state) {
        return 0;
    }
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return 0;
    }
    if (ctx->cc_reacquire_attempted || !ctx->cc_sync_pending || ctx->cc_tune_pending) {
        return 0;
    }
    if (ctx->t_cc_tune_m <= 0.0 || ctx->cc_acquisition_origin != P25_SM_CC_ACQUISITION_RETURN) {
        return 0;
    }
    return 1;
}
#endif

static void
p25_sm_tick_try_cc_reacquire(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, double now_m, double cc_grace) {
#ifdef USE_RADIO
    if (!p25_sm_cc_reacquire_context_ready(ctx, opts, state)) {
        return;
    }

    const double acquire_grace = p25_sm_cc_acquire_grace_s(ctx, cc_grace);
    const double elapsed = now_m - ctx->t_cc_tune_m;
    const double remaining = acquire_grace - elapsed;
    if (ctx->cc_no_sync_passes < P25_CC_RETURN_REACQUIRE_NO_SYNC_PASSES || remaining <= 0.0) {
        return;
    }

    int cqpsk = 0;
    int timing = 0;
    (void)dsd_rtl_stream_metrics_hook_cqpsk_status(&cqpsk, &timing);
    if (!cqpsk) {
        return;
    }

    const uint32_t generation = dsd_rtl_stream_metrics_hook_stream_generation();
    const double snr_db = dsd_rtl_stream_metrics_hook_snr_cqpsk_db();
    ctx->cc_reacquire_attempted = 1;
    const int request_rc = dsd_rtl_stream_metrics_hook_request_cqpsk_reacquire();
    if (request_rc > 0) {
        ctx->t_cc_reacquire_m = now_m;
    }
    const double no_sync_span = ctx->t_cc_first_no_sync_m > 0.0 ? now_m - ctx->t_cc_first_no_sync_m : 0.0;
    const char* result = request_rc > 0 ? "queued" : (request_rc == 0 ? "inactive" : "unavailable");
    p25_sm_diagf(opts, state, ctx, "cc_reacquire_request",
                 "trigger=frame-sync-no-progress result=%s rc=%d elapsed=%.3f remaining=%.3f no_sync_passes=%u "
                 "no_sync_span=%.3f cqpsk=%d timing=%d snr_db=%.3f generation=%u",
                 result, request_rc, elapsed, remaining, ctx->cc_no_sync_passes, no_sync_span, cqpsk, timing, snr_db,
                 generation);
#else
    (void)ctx;
    (void)opts;
    (void)state;
    (void)now_m;
    (void)cc_grace;
#endif
}

static int
p25_sm_tick_on_cc_nac_mismatch(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    if (!ctx || !state || !p25_sm_valid_nac_int(ctx->expected_cc_nac) || !p25_sm_valid_nac_int(state->nac)) {
        if (ctx) {
            ctx->nac_mismatch_count = 0;
        }
        return 0;
    }
    if (state->nac == ctx->expected_cc_nac) {
        ctx->nac_mismatch_count = 0;
        return 0;
    }
    ctx->nac_mismatch_count++;
    if (ctx->nac_mismatch_count < 3) {
        return 0;
    }
    if (opts && opts->verbose > 0) {
        DSD_FPRINTF(stderr, "\n[P25 SM] NAC mismatch: expected 0x%03llX, got 0x%03X (%d consecutive)\n",
                    (unsigned long long)ctx->expected_cc_nac, state->nac, ctx->nac_mismatch_count);
    }
    p25_sm_diagf(opts, state, ctx, "cc_lost", "reason=nac-mismatch expected=0x%03X got=0x%03X consecutive=%d",
                 ctx->expected_cc_nac, state->nac, ctx->nac_mismatch_count);
    ctx->nac_mismatch_count = 0;
    p25_sm_reset_cc_reacquire_tracking(ctx);
    set_state(ctx, opts, state, P25_SM_HUNTING, "cc-lost-nac-mismatch");
    ctx->t_hunt_try_m = now_m;
    try_next_cc(ctx, opts, state, now_m);
    return 1;
}

static void
p25_sm_tick_on_cc_eval_cooldown(const p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    const double eval_window_s = 3.0;
    double eval_dt = 0.0;
    double cc_ts = 0.0;
    if (!ctx || !state || state->p25_cc_eval_freq == 0) {
        return;
    }
    // Return acquisition owns the longer deadline and applies cooldown on timeout.
    if (ctx->cc_sync_pending && ctx->t_cc_tune_m > 0.0 && ctx->cc_acquisition_origin == P25_SM_CC_ACQUISITION_RETURN) {
        return;
    }
    eval_dt = (state->p25_cc_eval_start_m > 0.0) ? (now_m - state->p25_cc_eval_start_m) : 0.0;
    if (eval_dt < eval_window_s) {
        return;
    }

    cc_ts = ctx->t_cc_sync_m;
    if (state->last_cc_sync_time_m > 0.0 && state->last_cc_sync_time_m < cc_ts) {
        cc_ts = state->last_cc_sync_time_m;
    }
    if (cc_ts <= 0.0 || (now_m - cc_ts) >= eval_window_s) {
        dsd_trunk_cc_candidates_set_cooldown(state, state->p25_cc_eval_freq, now_m + 10.0);
        p25_sm_diagf(opts, state, ctx, "hunt_candidate_cooldown", "freq=%ld seconds=10.000 eval_dt=%.3f",
                     state->p25_cc_eval_freq, eval_dt);
    }
    state->p25_cc_eval_freq = 0;
    state->p25_cc_eval_start_m = 0.0;
}

static int
p25_sm_tick_on_cc_is_lost(const p25_sm_ctx_t* ctx, const dsd_state* state, double now_m, double cc_grace,
                          int* out_acquire_timeout) {
    double cc_ts = 0.0;
    if (out_acquire_timeout) {
        *out_acquire_timeout = 0;
    }
    if (!ctx) {
        return 0;
    }
    if (ctx->cc_tune_pending) {
        return 0;
    }
    if (ctx->cc_sync_pending && ctx->t_cc_tune_m > 0.0) {
        const double acquire_grace = p25_sm_cc_acquire_grace_s(ctx, cc_grace);
        if ((now_m - ctx->t_cc_tune_m) > acquire_grace) {
            if (out_acquire_timeout) {
                *out_acquire_timeout = 1;
            }
            return 1;
        }
    }
    cc_ts = ctx->t_cc_sync_m;
    if (state) {
        if (state->last_cc_sync_time_m <= 0.0) {
            cc_ts = 0.0;
        } else if (state->last_cc_sync_time_m < cc_ts) {
            cc_ts = state->last_cc_sync_time_m;
        }
    }
    if (cc_ts <= 0.0 && ctx->t_cc_sync_m > 0.0) {
        return 1;
    }
    if (cc_ts > 0.0 && (now_m - cc_ts) > cc_grace) {
        return 1;
    }
    return 0;
}

static void
p25_sm_tick_on_cc(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m, double cc_grace) {
    int acquire_timeout = 0;
    int tune_status = p25_sm_resolve_pending_cc_tune(ctx, opts, state);
    if (tune_status == 0) {
        return;
    }
    if (tune_status < 0) {
        if (state && state->p25_cc_eval_freq != 0) {
            dsd_trunk_cc_candidates_set_cooldown(state, state->p25_cc_eval_freq, now_m + 10.0);
            state->p25_cc_eval_freq = 0;
            state->p25_cc_eval_start_m = 0.0;
        }
        ctx->t_hunt_try_m = now_m;
        try_next_cc(ctx, opts, state, now_m);
        return;
    }
    p25_sm_tick_on_cc_sync_from_state(ctx, opts, state);
    p25_sm_tick_try_cc_reacquire(ctx, opts, state, now_m, cc_grace);
    if (p25_sm_tick_on_cc_nac_mismatch(ctx, opts, state, now_m)) {
        return;
    }
    p25_sm_tick_on_cc_eval_cooldown(ctx, opts, state, now_m);
    if (!p25_sm_tick_on_cc_is_lost(ctx, state, now_m, cc_grace, &acquire_timeout)) {
        return;
    }
    if (acquire_timeout) {
        const p25_sm_cc_acquisition_origin_e origin = ctx->cc_acquisition_origin;
        p25_sm_diagf(opts, state, ctx, "cc_lost",
                     "reason=acquire-timeout origin=%s effective_grace=%.3f cc_grace=%.3f tune_m=%.3f "
                     "last_cc_m=%.3f decoded_cc_m=%.3f now_m=%.3f",
                     p25_sm_cc_acquisition_origin_name(origin), p25_sm_cc_acquire_grace_s(ctx, cc_grace), cc_grace,
                     ctx->t_cc_tune_m, state ? state->last_cc_sync_time_m : 0.0,
                     state ? state->p25_last_cc_msg_time_m : 0.0, now_m);
        /* The rate the landed tune tried decoded nothing there: the next visit of that frequency tries the other. */
        (void)p25_sm_charge_cc_rate(ctx, opts, state, p25_sm_cc_acquisition_origin_name(origin));
        if (state && state->p25_cc_eval_freq != 0) {
            dsd_trunk_cc_candidates_set_cooldown(state, state->p25_cc_eval_freq, now_m + 10.0);
            p25_sm_diagf(opts, state, ctx, "hunt_candidate_cooldown", "freq=%ld seconds=10.000 reason=acquire-timeout",
                         state->p25_cc_eval_freq);
            state->p25_cc_eval_freq = 0;
            state->p25_cc_eval_start_m = 0.0;
        }
    } else {
        p25_sm_diagf(opts, state, ctx, "cc_lost",
                     "reason=timeout cc_grace=%.3f last_cc_m=%.3f decoded_cc_m=%.3f now_m=%.3f", cc_grace,
                     state ? state->last_cc_sync_time_m : 0.0, state ? state->p25_last_cc_msg_time_m : 0.0, now_m);
    }
    p25_sm_reset_cc_reacquire_tracking(ctx);
    set_state(ctx, opts, state, P25_SM_HUNTING, "cc-lost");
    ctx->t_hunt_try_m = now_m;
    try_next_cc(ctx, opts, state, now_m);
}

double
p25_sm_effective_hangtime(const dsd_state* state, double hangtime) {
    if (!state || hangtime <= 0.0) {
        return hangtime;
    }
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    double thr_pct = (cfg && cfg->p25p1_err_hold_pct_is_set) ? cfg->p25p1_err_hold_pct : 0.0;
    double add_s = (cfg && cfg->p25p1_err_hold_s_is_set) ? cfg->p25p1_err_hold_s : 0.0;
    if (thr_pct > 0.0 && add_s > 0.0 && state->p25_p1_voice_err_hist_count > 0) {
        double avg = (double)state->p25_p1_voice_err_hist_sum / (double)state->p25_p1_voice_err_hist_count;
        if (avg >= thr_pct) {
            return hangtime + add_s;
        }
    }
    return hangtime;
}

// An accepted assignment the SM has positive reason to follow keeps the carrier
// until its acquisition window closes: the hangtime deadline bridges a
// conversation's talker gaps, it does not cut short a call the site has already
// granted on the other slot. An encryption-lockout reprobe is the exception --
// it rests on one grant bit the ledger contradicts, so it may acquire but not
// outlive the countdown the last followed transmission left running.
static int
p25_sm_followable_assignment_acquiring(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state,
                                       double now_m, double grant_timeout) {
    if (!ctx || grant_timeout <= 0.0) {
        return 0;
    }
    const int slot_count = ctx->vc_is_tdma ? 2 : 1;
    for (int slot = 0; slot < slot_count; slot++) {
        const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
        const int pending = slot_ctx->data_call ? (slot_ctx->grant_active && ctx->vc_is_tdma)
                                                : p25_sm_slot_waiting_for_voice(ctx, state, slot);
        // An assignment whose voice encryption lockout is refusing to follow is
        // not one the SM is waiting on, however live it looks: its transmission
        // may outlast several hangtimes and the carrier would never come back.
        if (slot_ctx->enc_lockout_reprobe || !pending || p25_voice_start_crypto_suppressed(opts, state, slot)) {
            continue;
        }
        // This slot's own acquisition window, never the channel-wide tune
        // stamp: t_tune_m is refreshed by every accepted assignment, including
        // the reprobe this loop deliberately skips, so flooring on it would let
        // a reprobe re-open some other slot's expired window once per repeat
        // and hold the carrier for the life of the encrypted call.
        const double started_m = slot_ctx->last_grant_m > 0.0 ? slot_ctx->last_grant_m : ctx->t_tune_m;
        if (started_m > 0.0 && now_m >= started_m && (now_m - started_m) < grant_timeout) {
            return 1;
        }
    }
    return 0;
}

static int
p25_sm_tick_tuned_check_hangtime(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m, double hangtime,
                                 double grant_timeout) {
    const double started_m = p25_sm_hangtime_started_m(ctx);
    if (started_m <= 0.0 || now_m < started_m) {
        return 0;
    }
    const double dt_hang = now_m - started_m;
    const double effective_hangtime = p25_sm_effective_hangtime(state, hangtime);
    if (dt_hang < effective_hangtime) {
        return 0;
    }
    // A crypto classification still inside its budget owns the release instead:
    // the call may yet resolve clear and become followed traffic, and
    // p25_sm_tick_crypto_classification() gives the carrier up when it lapses.
    if (p25_sm_crypto_classification_in_flight(ctx, state, now_m, grant_timeout)
        || p25_sm_followable_assignment_acquiring(ctx, opts, state, now_m, grant_timeout)) {
        return 0;
    }
    int slot = ctx->vc_is_tdma && state ? state->p25_p2_active_slot : 0;
    if (slot < 0 || slot > 1) {
        slot = 0;
    }
    p25_sm_diagf(opts, state, ctx, "hang_expired",
                 "phase=%s freq=%ld slot=%d tg=%d src=%d reason=inactivity elapsed=%.3f hangtime=%.3f",
                 p25_voice_phase_name(ctx), ctx->vc_freq_hz, slot, ctx->slots[slot].target_id,
                 ctx->slots[slot].src > 0 ? ctx->slots[slot].src : ctx->slots[slot].last_end_src, dt_hang,
                 effective_hangtime);
    // The deadline fired and this tick belongs to it, whatever the release
    // came back with. do_release() returns 0 when another thread already holds
    // the release lock, and when the tuner defers or refuses the CC return --
    // and that path latches state->p25_sm_force_release so the next tick
    // retries. Reporting "not handled" would instead let this same tick fall
    // through and issue a second, differently-labelled release on top of it.
    (void)do_release(ctx, opts, state, "hangtime-expired", 0);
    return 1;
}

#ifdef USE_RADIO
static double
p25_vc_cqpsk_reacquire_timeout_start_m(const p25_sm_ctx_t* ctx, const dsd_state* state) {
    double timeout_start_m = p25_sm_pending_voice_grant_timeout_start_m(ctx, state);
    if (ctx && ctx->t_tune_m > timeout_start_m) {
        timeout_start_m = ctx->t_tune_m;
    }
    return timeout_start_m;
}

static int
p25_vc_cqpsk_reacquire_timeout_expired(const p25_sm_ctx_t* ctx, const dsd_state* state, double now_m) {
    if (!ctx || ctx->config.grant_timeout_s <= 0.0) {
        return 0;
    }
    const double timeout_start_m = p25_vc_cqpsk_reacquire_timeout_start_m(ctx, state);
    return timeout_start_m > 0.0 && (now_m - timeout_start_m) >= ctx->config.grant_timeout_s;
}

static int
p25_vc_cqpsk_reacquire_tune_current(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    if (!ctx || !opts || !state) {
        return 0;
    }
    if (opts->trunk_enable != 1 || opts->trunk_is_tuned != 1 || ctx->vc_freq_hz <= 0
        || opts->audio_in_type != AUDIO_IN_RTL) {
        return 0;
    }
    return (state->p25_vc_freq[0] == ctx->vc_freq_hz || state->p25_vc_freq[1] == ctx->vc_freq_hz
            || state->trunk_vc_freq[0] == ctx->vc_freq_hz || state->trunk_vc_freq[1] == ctx->vc_freq_hz)
               ? 1
               : 0;
}

static int
p25_vc_cqpsk_reacquire_waiting_voice(const p25_sm_ctx_t* ctx, const dsd_state* state) {
    if (ctx->state != P25_SM_TUNED || !ctx->vc_is_tdma || ctx->vc_data_call || !ctx->vc_reacquire_eligible
        || ctx->vc_reacquire_attempted) {
        return 0;
    }
    if (ctx->t_voice_m > 0.0 || ctx->slots[0].voice_active || ctx->slots[1].voice_active
        || !p25_sm_has_pending_voice_grant(ctx, state)) {
        return 0;
    }
    return 1;
}

static int
p25_vc_cqpsk_reacquire_candidate(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, double now_m) {
    if (!p25_vc_cqpsk_reacquire_tune_current(ctx, opts, state) || !p25_vc_cqpsk_reacquire_waiting_voice(ctx, state)) {
        return 0;
    }
    return p25_vc_cqpsk_reacquire_timeout_expired(ctx, state, now_m) ? 0 : 1;
}

static int
p25_sm_try_vc_cqpsk_reacquire(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, double now_m,
                              const char* trigger) {
    if (!p25_vc_cqpsk_reacquire_candidate(ctx, opts, state, now_m)) {
        return 0;
    }

    int cqpsk = 0;
    int timing = 0;
    (void)dsd_rtl_stream_metrics_hook_cqpsk_status(&cqpsk, &timing);
    if (!cqpsk) {
        return 0;
    }

    const uint32_t generation = dsd_rtl_stream_metrics_hook_stream_generation();
    const double snr_db = dsd_rtl_stream_metrics_hook_snr_cqpsk_db();
    ctx->vc_reacquire_attempted = 1;
    const int request_rc = dsd_rtl_stream_metrics_hook_request_cqpsk_reacquire();
    if (request_rc > 0) {
        ctx->t_vc_reacquire_m = now_m;
    }
    const double timeout_start_m = p25_vc_cqpsk_reacquire_timeout_start_m(ctx, state);
    const double elapsed = timeout_start_m > 0.0 ? now_m - timeout_start_m : 0.0;
    const double remaining = ctx->config.grant_timeout_s > 0.0 ? ctx->config.grant_timeout_s - elapsed : -1.0;
    const double no_sync_span = ctx->t_vc_first_no_sync_m > 0.0 ? now_m - ctx->t_vc_first_no_sync_m : 0.0;
    const char* result = request_rc > 0 ? "queued" : (request_rc == 0 ? "inactive" : "unavailable");
    p25_sm_diagf(opts, state, ctx, "vc_reacquire_request",
                 "trigger=%s result=%s rc=%d elapsed=%.3f remaining=%.3f no_sync_passes=%u no_sync_span=%.3f "
                 "cqpsk=%d timing=%d snr_db=%.3f generation=%u pref=%d freq=%ld ch=0x%04X",
                 trigger ? trigger : "unknown", result, request_rc, elapsed, remaining, ctx->vc_no_sync_passes,
                 no_sync_span, cqpsk, timing, snr_db, generation, state->p25_vc_cqpsk_pref, ctx->vc_freq_hz,
                 ctx->vc_channel & 0xFFFF);
    return request_rc > 0 ? 1 : 0;
}

void
p25_sm_note_vc_no_sync_pass(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state) {
    const double now_m = dsd_decode_now_mono_s();
    if (!p25_vc_cqpsk_reacquire_candidate(ctx, opts, state, now_m) || ctx->t_tune_m <= 0.0 || now_m < ctx->t_tune_m) {
        return;
    }

    if (ctx->vc_no_sync_passes < UINT32_MAX) {
        ctx->vc_no_sync_passes++;
    }
    if (ctx->t_vc_first_no_sync_m <= 0.0) {
        ctx->t_vc_first_no_sync_m = now_m;
    }

    const double elapsed_tune = now_m - ctx->t_tune_m;
    if (ctx->vc_no_sync_passes < P25_VC_CQPSK_REACQUIRE_NO_SYNC_PASSES
        || elapsed_tune < P25_VC_CQPSK_REACQUIRE_MIN_DELAY_S) {
        return;
    }

    const double timeout_start_m = p25_vc_cqpsk_reacquire_timeout_start_m(ctx, state);
    const double elapsed = timeout_start_m > 0.0 ? now_m - timeout_start_m : 0.0;
    const double remaining = ctx->config.grant_timeout_s > 0.0 ? ctx->config.grant_timeout_s - elapsed : -1.0;
    if (remaining >= 0.0 && remaining < P25_VC_CQPSK_REACQUIRE_MIN_REMAINING_S) {
        return;
    }

    (void)p25_sm_try_vc_cqpsk_reacquire(ctx, opts, state, now_m, "frame-sync-no-progress");
}

static int
p25_sm_hold_release_for_vc_cqpsk_reacquire(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state,
                                           const char* reason, double now_m) {
    if (!reason || strcmp(reason, "frame-sync-no-sync") != 0) {
        return 0;
    }

    if (ctx && ctx->t_vc_reacquire_m > 0.0) {
        return p25_sm_vc_reacquire_hold_active(ctx, opts, state, now_m);
    }

    return p25_sm_try_vc_cqpsk_reacquire(ctx, opts, state, now_m, "frame-sync-no-sync");
}

static int
p25_cqpsk_retry_candidate(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, double dt_tune) {
    if (!ctx || !opts || !state || opts->audio_in_type != AUDIO_IN_RTL) {
        return 0;
    }
    if (!ctx->vc_is_tdma || ctx->vc_cqpsk_retry_done || dt_tune < P25_VC_CQPSK_MODE_RETRY_DELAY_S
        || state->p25_vc_cqpsk_pref == 1) {
        return 0;
    }
    return 1;
}

static int
p25_cqpsk_retry_runtime_allowed(p25_sm_ctx_t* ctx, long vc_freq_hz) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (!cfg) {
        dsd_neo_config_init();
        cfg = dsd_neo_get_config();
    }
    if ((cfg && cfg->cqpsk_is_set) || vc_freq_hz <= 0) {
        return 0;
    }

    int cqpsk = 0;
    dsd_rtl_stream_metrics_hook_cqpsk_status(&cqpsk, NULL);
    if (!cqpsk) {
        return 1;
    }
    ctx->vc_cqpsk_retry_done = 1;
    return 0;
}

static int
p25_cqpsk_retry_tune(const p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int ted_sps, int symbol_rate_hz) {
    int prev_override = state->p25_vc_cqpsk_override;
    int prev_sps = state->samplesPerSymbol;
    int prev_center = state->symbolCenter;
    const int prev_symbol_rate_hz = state->symbol_timing_symbol_rate_hz;
    state->p25_vc_cqpsk_override = 1;
    dsd_state_set_symbol_timing(state, ted_sps, dsd_opts_symbol_center(ted_sps), symbol_rate_hz);
    p25_sm_diagf(opts, state, ctx, "cqpsk_retry_attempt", "freq=%ld ch=0x%04X sps=%d", ctx->vc_freq_hz,
                 ctx->vc_channel & 0xFFFF, ted_sps);
    dsd_trunk_tune_result tune_result = dsd_trunk_tuning_hook_tune_to_freq(opts, state, ctx->vc_freq_hz, ted_sps, NULL);
    if (dsd_trunk_tune_result_is_ok(tune_result)) {
        p25_sm_diagf(opts, state, ctx, "cqpsk_retry_result", "freq=%ld result=%s", ctx->vc_freq_hz,
                     p25_tune_result_name(tune_result));
        return 1;
    }

    state->p25_vc_cqpsk_override = prev_override;
    dsd_state_set_symbol_timing(state, prev_sps, prev_center, prev_symbol_rate_hz);
    p25_sm_diagf(opts, state, ctx, "cqpsk_retry_result", "freq=%ld result=%s", ctx->vc_freq_hz,
                 p25_tune_result_name(tune_result));
    sm_log(opts, state, tune_result == DSD_TRUNK_TUNE_RESULT_DEFERRED ? "cqpsk-retry-deferred" : "cqpsk-retry-failed");
    return 0;
}
#else
void
p25_sm_note_vc_no_sync_pass(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state) {
    (void)ctx;
    (void)opts;
    (void)state;
}
#endif

int
p25_sm_vc_reacquire_hold_active(const p25_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, double now_m) {
#ifdef USE_RADIO
    if (!ctx || !opts || !state || opts->audio_in_type != AUDIO_IN_RTL || ctx->state != P25_SM_TUNED
        || ctx->vc_freq_hz <= 0 || ctx->t_vc_reacquire_m <= 0.0 || now_m < ctx->t_vc_reacquire_m) {
        return 0;
    }
    if (state->p25_vc_freq[0] != ctx->vc_freq_hz && state->p25_vc_freq[1] != ctx->vc_freq_hz) {
        return 0;
    }
    if (p25_vc_cqpsk_reacquire_timeout_expired(ctx, state, now_m)) {
        return 0;
    }
    return (now_m - ctx->t_vc_reacquire_m) < P25_VC_CQPSK_REACQUIRE_HOLD_S ? 1 : 0;
#else
    (void)ctx;
    (void)opts;
    (void)state;
    (void)now_m;
    return 0;
#endif
}

static void
p25_sm_tick_try_cqpsk_retry(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m, double dt_tune) {
#ifdef USE_RADIO
    if (!p25_cqpsk_retry_candidate(ctx, opts, state, dt_tune)) {
        return;
    }

    if (!p25_cqpsk_retry_runtime_allowed(ctx, ctx->vc_freq_hz)) {
        return;
    }

    int ted_sps = p25_ted_sps_for_bw(opts, 6000);
    if (!p25_cqpsk_retry_tune(ctx, opts, state, ted_sps, 6000)) {
        return;
    }
    ctx->vc_cqpsk_retry_done = 1;
    // Restart the tune and per-slot classification timers for the new attempt.
    ctx->t_tune_m = now_m;
    const int slot_count = ctx->vc_is_tdma ? 2 : 1;
    for (int slot = 0; slot < slot_count; slot++) {
        if (ctx->slots[slot].grant_active && !ctx->slots[slot].data_call
            && state->p25_crypto_state[slot] == DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
            p25_slot_stamp_crypto_attempt(&ctx->slots[slot], now_m);
        }
    }
    ctx->t_voice_m = 0.0;
    p25_sm_clear_slot_activity(ctx);
    sm_log(opts, state, "cqpsk-retry-on");
#else
    (void)ctx;
    (void)opts;
    (void)state;
    (void)now_m;
    (void)dt_tune;
#endif
}

static void
p25_sm_tick_tuned_try_cqpsk_retry(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    if (!ctx || ctx->t_tune_m <= 0.0 || ctx->slots[0].voice_active || ctx->slots[1].voice_active) {
        return;
    }
    if (ctx->t_voice_m > 0.0 && !p25_sm_has_pending_voice_grant(ctx, state) && !p25_sm_has_pending_data_grant(ctx)) {
        return;
    }
    const double dt_tune = now_m - ctx->t_tune_m;
    p25_sm_tick_try_cqpsk_retry(ctx, opts, state, now_m, dt_tune);
}

static void
p25_sm_tick_tuned_wait_voice(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m, double grant_timeout) {
    double timeout_start_m = 0.0;
    if (!ctx) {
        return;
    }

    timeout_start_m = p25_sm_pending_voice_grant_timeout_start_m(ctx, state);
    if (ctx->t_tune_m > timeout_start_m) {
        timeout_start_m = ctx->t_tune_m;
    }
    if (timeout_start_m <= 0.0) {
        return;
    }
    // Deliberately no companion hold here: the carrier's stay is the shorter
    // of the companion's hangtime bridge and a pending assignment's own
    // acquisition window. When that window closes with nothing followed, the
    // visit ends even inside the companion's gap -- pinned by the
    // pending-companion and lockout-reprobe grant-timeout tests. The
    // crypto-classification tick differs: classification is evidence a call
    // may still resolve clear, so its timeout defers to the companion.
    if ((now_m - timeout_start_m) >= grant_timeout) {
        do_release(ctx, opts, state, "grant-timeout", 0);
    }
}

static int
p25_sm_crypto_slot_expired(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot, double now_m,
                           double grant_timeout) {
    if (ctx->slots[slot].data_call || state->p25_crypto_state[slot] != DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
        return 0;
    }
    if (ctx->vc_is_tdma && !ctx->slots[slot].grant_active) {
        return 0;
    }
    const double started_m = ctx->slots[slot].crypto_attempt_m;
    return started_m > 0.0 && (now_m - started_m) >= grant_timeout;
}

// Whether any slot is still inside its crypto-classification budget. Such a
// slot owns the release: the call may yet resolve clear and become followed
// traffic, and p25_sm_tick_crypto_classification() releases the carrier the
// moment the budget lapses. The hangtime countdown keeps running underneath and
// takes over then, so a call whose companion armed the countdown is not torn
// down mid-classification with the countdown's remainder as its whole budget.
static int
p25_sm_crypto_classification_in_flight(const p25_sm_ctx_t* ctx, const dsd_state* state, double now_m,
                                       double grant_timeout) {
    if (!ctx || !state || grant_timeout <= 0.0) {
        return 0;
    }
    const int slot_count = ctx->vc_is_tdma ? 2 : 1;
    for (int slot = 0; slot < slot_count; slot++) {
        if (p25_slot_crypto_classification_in_flight(ctx, state, slot, now_m, grant_timeout)) {
            return 1;
        }
    }
    return 0;
}

/* Whether logical slot @p slot's crypto classification is still inside its budget (@p grant_timeout from its start). */
static int
p25_slot_crypto_classification_in_flight(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot, double now_m,
                                         double grant_timeout) {
    if (!ctx || !state || slot < 0 || slot > 1 || grant_timeout <= 0.0) {
        return 0;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    if (slot_ctx->data_call || state->p25_crypto_state[slot] != DSD_P25_CRYPTO_ENCRYPTED_PENDING
        || (ctx->vc_is_tdma && !slot_ctx->grant_active)) {
        return 0;
    }
    const double started_m = slot_ctx->crypto_attempt_m;
    return started_m > 0.0 && now_m >= started_m && (now_m - started_m) < grant_timeout;
}

/* A slot's crypto classification holds the carrier while it is in flight for a transmission that was not closed since:
 * its call may still resolve followable. A classification that began before the slot's last stop belongs to a
 * transmission that ended (a MAC_IDLE that kept the grant closed it), so it holds nothing, in follow mode as under
 * encryption lockout. */
static int
p25_slot_classification_holds_carrier(const p25_sm_ctx_t* ctx, const dsd_state* state, int slot) {
    if (!ctx || slot < 0 || slot > 1) {
        return 0;
    }
    return p25_slot_crypto_attempt_current(&ctx->slots[slot])
           && p25_slot_crypto_classification_in_flight(ctx, state, slot, dsd_decode_now_mono_s(),
                                                       ctx->config.grant_timeout_s);
}

static int
p25_sm_block_expired_crypto_slot(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot) {
    if (!ctx->vc_is_tdma && slot == 0 && state->p25_p1_crypto_conflict.active) {
        ctx->slots[slot].voice_active = 0;
        p25_sm_diagf(opts, state, ctx, "crypto_conflict_timeout", "slot=0 algid=0x%02X keyid=0x%04X freq=%ld tg=%d",
                     state->payload_algid, state->payload_keyid, ctx->vc_freq_hz, ctx->vc_tg);
        sm_log(opts, state, "crypto-conflict-timeout");
        return 1;
    }
    // The window lapsing means no FEC-accepted ESS arrived, not that the call
    // is encrypted. Return the slot to unclassified before releasing so the
    // canonical call and UI never claim encryption nothing observed.
    p25_crypto_expire_pending(state, slot);
    ctx->slots[slot].voice_active = 0;
    if (ctx->vc_is_tdma) {
        p25_voice_clear_slot_grant(ctx, opts, state, slot);
    }
    p25_sm_diagf(opts, state, ctx, "crypto_classification_timeout", "slot=%d freq=%ld tg=%d", slot, ctx->vc_freq_hz,
                 ctx->vc_tg);
    sm_log(opts, state, "crypto-classify-timeout");
    return 0;
}

// The companion holds the carrier while it is active *or* while its own
// conversation gap is still inside the hangtime window -- the same bridge the
// enc-lockout release honors. The expired slot's classification is dismantled
// either way; only the whole-carrier release is deferred to the hangtime tick.
static int
p25_sm_expired_slot_has_active_companion(const p25_sm_ctx_t* ctx, const dsd_state* state, const int expired[2],
                                         double now_m) {
    if (!ctx->vc_is_tdma) {
        return 0;
    }
    for (int slot = 0; slot < 2; slot++) {
        if (!expired[slot]) {
            continue;
        }
        const int other = slot ^ 1;
        if (p25_voice_other_slot_active(ctx, state, other)
            || p25_voice_companion_gap_within_hangtime(ctx, state, other, now_m)) {
            return 1;
        }
    }
    return 0;
}

static int
p25_sm_recover_expired_followed_p1_conflict(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m,
                                            double grant_timeout) {
    // Applies under encryption lockout as well: the quarantined tuple never
    // corroborated against a call whose service options are explicit clear, so
    // the presumption of clear resumes the call instead of releasing it.
    if (!ctx || !opts || !state || ctx->vc_is_tdma || !state->p25_p1_crypto_conflict.active
        || !p25_grant_service_options_are_explicit_clear(ctx->slots[0].svc_bits)
        || !p25_sm_crypto_slot_expired(ctx, state, 0, now_m, grant_timeout)) {
        return 0;
    }

    const int algid = state->payload_algid;
    const int keyid = state->payload_keyid;
    const int resume_voice = ctx->slots[0].grant_active && ctx->t_voice_m > 0.0;
    p25_crypto_begin_voice_call(state, DSD_P25_CRYPTO_PHASE1, 0, ctx->slots[0].svc_bits, 1);
    ctx->slots[0].crypto_attempt_m = 0.0;
    if (resume_voice) {
        ctx->slots[0].voice_active = 1;
        ctx->slots[0].last_active_m = now_m;
        ctx->t_voice_m = now_m;
    }
    p25_sm_diagf(opts, state, ctx, "crypto_conflict_timeout",
                 "slot=0 algid=0x%02X keyid=0x%04X freq=%ld tg=%d action=resume-clear", algid, keyid, ctx->vc_freq_hz,
                 ctx->vc_tg);
    sm_log(opts, state, "crypto-conflict-timeout-clear");
    return 1;
}

static int
p25_sm_tick_crypto_classification(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m,
                                  double grant_timeout) {
    if (!ctx || !opts || !state) {
        return 0;
    }
    if (p25_sm_recover_expired_followed_p1_conflict(ctx, opts, state, now_m, grant_timeout)) {
        return 0;
    }
    if (opts->trunk_tune_enc_calls != 0) {
        return 0;
    }

    int expired[2] = {0, 0};
    int expired_any = 0;
    int conflict_expired = 0;
    const int slot_count = ctx->vc_is_tdma ? 2 : 1;
    for (int slot = 0; slot < slot_count; slot++) {
        if (!p25_sm_crypto_slot_expired(ctx, state, slot, now_m, grant_timeout)) {
            continue;
        }

        expired[slot] = 1;
        expired_any = 1;
        conflict_expired |= p25_sm_block_expired_crypto_slot(ctx, opts, state, slot);
    }

    if (!expired_any) {
        return 0;
    }
    if (p25_sm_expired_slot_has_active_companion(ctx, state, expired, now_m)) {
        p25_sm_diagf(opts, state, ctx, "crypto_timeout_companion_hold", "expired=%d/%d", expired[0], expired[1]);
        sm_log(opts, state, "crypto-timeout-companion-hold");
        return 0;
    }

    do_release(ctx, opts, state, conflict_expired ? "crypto-conflict-timeout" : "grant-timeout", 0);
    return 1;
}

/* Remember the code this voice channel holds, when it is its own: its tune forgot the control channel's
   (dsd_engine_update_vc_tune_state() does, issue #637). */
static void
p25_sm_receive_note_carrier(p25_sm_ctx_t* ctx, const dsd_state* state) {
    if (ctx->vc_freq_hz != ctx->receive_check_freq_hz) {
        ctx->receive_check_freq_hz = ctx->vc_freq_hz;
        /* Decided at the tune, not now: a carrier tuned another way still holds what the control channel left. */
        ctx->receive_codes_fresh = ctx->vc_freq_hz != 0 && state->receive_codes_fresh_freq == ctx->vc_freq_hz;
    }
    if (ctx->receive_codes_fresh) {
        dsd_receive_carriers_note(&ctx->receive_carriers, state,
                                  ctx->vc_is_tdma ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS, ctx->vc_freq_hz);
    }
}

/* Whether the receive policy admits @p slot's traffic. A followed slot it rejects (a live edit, or its code proven) is
   retired as an ended call is, so its grant and audio no longer hold the carrier and the hangtime counts from now while
   the other slot carries nothing admitted (issue #637). */
static int
p25_sm_receive_slot(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot, double now_m) {
    const dsd_receive_verdict verdict =
        dsd_receive_status(opts, state, ctx->vc_is_tdma ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS, slot);
    if (verdict == DSD_RECEIVE_OFF || verdict == DSD_RECEIVE_ALLOWED) {
        return 1;
    }
    if (verdict == DSD_RECEIVE_REJECTED && ctx->vc_is_tdma
        && (ctx->slots[slot].grant_active || ctx->slots[slot].voice_active)) {
        p25_sm_note_followed_until(ctx, slot, now_m);
        p25_voice_clear_slot_grant(ctx, opts, state, slot);
        state->p25_p2_audio_allowed[slot] = 0;
    }
    ctx->slots[slot].voice_active = 0;
    return 0;
}

static int
p25_sm_receive_check(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m, double grant_timeout) {
    p25_sm_receive_note_carrier(ctx, state);
    int admitted = 0;
    for (int slot = 0; slot < (ctx->vc_is_tdma ? 2 : 1); slot++) {
        admitted |= p25_sm_receive_slot(ctx, opts, state, slot, now_m);
    }
    if (!admitted) {
        if (ctx->receive_check_started_m <= 0.0) {
            ctx->receive_check_started_m = now_m;
        }
        if (now_m - ctx->receive_check_started_m >= grant_timeout) {
            ctx->receive_check_started_m = 0.0;
            do_release(ctx, opts, state, "receive-filter", 0);
        }
        return 1;
    }
    ctx->receive_check_started_m = 0.0;
    return 0;
}

static void
p25_sm_tick_tuned(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m, double hangtime,
                  double grant_timeout) {
    if (!ctx) {
        return;
    }
    /* The CQPSK retry comes first: a Phase 2 voice channel that only decodes on the CQPSK path cannot prove its NAC,
       so the receive check would otherwise hold it in Checking until it times out (issue #637). */
    p25_sm_tick_tuned_try_cqpsk_retry(ctx, opts, state, now_m);
    if (p25_sm_receive_check(ctx, opts, state, now_m, grant_timeout)) {
        return;
    }
    if (p25_sm_tick_crypto_classification(ctx, opts, state, now_m, grant_timeout)) {
        return;
    }
    if (ctx->slots[0].voice_active || ctx->slots[1].voice_active) {
        ctx->t_voice_m = now_m;
        p25_sm_update_ui_mode(ctx, state);
        return;
    }
    p25_sm_update_ui_mode(ctx, state);
    // Two deadlines, both always live. The hangtime countdown is derived, so
    // there is no longer an "armed" state that could hide the acquisition
    // watchdog from a carrier that is in hangtime and acquiring at once -- which
    // is exactly what a lockout reprobe on a retained carrier looks like.
    if (p25_sm_tick_tuned_check_hangtime(ctx, opts, state, now_m, hangtime, grant_timeout)) {
        return;
    }
    if (!ctx->vc_activity_seen || p25_sm_has_pending_voice_grant(ctx, state) || p25_sm_has_pending_data_grant(ctx)) {
        p25_sm_tick_tuned_wait_voice(ctx, opts, state, now_m, grant_timeout);
    }
}

static void
p25_sm_tick_hunting(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    if (!ctx) {
        return;
    }
    int tune_status = p25_sm_resolve_pending_cc_tune(ctx, opts, state);
    if (tune_status == 0 || (tune_status > 0 && ctx->state == P25_SM_ON_CC)) {
        return;
    }
    if (tune_status < 0) {
        if (state && state->p25_cc_eval_freq != 0) {
            dsd_trunk_cc_candidates_set_cooldown(state, state->p25_cc_eval_freq, now_m + 10.0);
            state->p25_cc_eval_freq = 0;
            state->p25_cc_eval_start_m = 0.0;
        }
        ctx->t_hunt_try_m = now_m;
        try_next_cc(ctx, opts, state, now_m);
        return;
    }
    const double decoded_after_m = ctx->cc_sync_pending ? ctx->t_cc_tune_m : ctx->t_cc_sync_m;
    if (state && state->p25_last_cc_msg_time_m > decoded_after_m
        && p25_sm_refresh_cc_sync_from_state(ctx, opts, state, "hunt-tick")) {
        set_state(ctx, opts, state, P25_SM_ON_CC, "cc-activity");
        return;
    }
    if (ctx->t_hunt_try_m <= 0.0 || (now_m - ctx->t_hunt_try_m) >= CC_HUNT_INTERVAL_S) {
        ctx->t_hunt_try_m = now_m;
        try_next_cc(ctx, opts, state, now_m);
    }
}

/* Every followed patched call is re-resolved on the tick (p25_slot_refresh_patch()). */
static void
p25_sm_tick_refresh_patches(p25_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, double now_m) {
    if (!state) {
        return;
    }
    const int slots = ctx->vc_is_tdma ? 2 : 1;
    for (int s = 0; s < slots; s++) {
        p25_slot_refresh_patch(ctx, opts, state, s, now_m);
    }
}

static void
p25_sm_tick_age_tables(dsd_state* state) {
    if (!state) {
        return;
    }
    p25_aff_tick(state);
    p25_ga_tick(state);
    p25_nb_tick(state);
    p25_pending_tick(state);
}

void
p25_sm_event(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    p25_sm_event_handler_fn handler = NULL;
    if (!ctx || !ev) {
        return;
    }

    // Auto-initialize if needed
    if (!ctx->initialized) {
        p25_sm_init_ctx(ctx, opts, state);
    }

    if ((unsigned)ev->type > (unsigned)P25_SM_EV_CRYPTO_PENDING) {
        return;
    }
    handler = g_p25_sm_event_handlers[(unsigned)ev->type];
    if (handler) {
        handler(ctx, opts, state, ev);
    }
}

void
p25_sm_tick_ctx(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    if (!ctx) {
        return;
    }

    // Auto-initialize if needed
    if (!ctx->initialized) {
        p25_sm_init_ctx(ctx, opts, state);
    }

    if (p25_sm_tick_handle_forced_release(ctx, opts, state)) {
        /* The tables age on this tick too: a release that keeps being deferred would otherwise hold them. */
        p25_sm_tick_age_tables(state);
        return;
    }

    const double now_m = dsd_decode_now_mono_s();

    switch (ctx->state) {
        case P25_SM_IDLE:
            /* Control blocks can establish a CC before the first voice grant.
             * Use their actual decode time so sync loss still expires normally. */
            if (state && state->trunk_recovery_protocol == DSD_TRUNK_RECOVERY_P25 && state->p25_cc_freq > 0
                && state->p25_last_cc_msg_time_m > 0.0) {
                ctx->t_cc_sync_m = state->p25_last_cc_msg_time_m;
                p25_sm_set_expected_cc_nac(ctx, state, 0);
                set_state(ctx, opts, state, P25_SM_ON_CC, "decoded-cc");
                p25_sm_tick_on_cc(ctx, opts, state, now_m, ctx->config.cc_grace_s);
            }
            break;

        case P25_SM_ON_CC: p25_sm_tick_on_cc(ctx, opts, state, now_m, ctx->config.cc_grace_s); break;
        case P25_SM_TUNED:
            p25_sm_tick_refresh_patches(ctx, opts, state, now_m);
            p25_sm_tick_tuned(ctx, opts, state, now_m, ctx->config.hangtime_s, ctx->config.grant_timeout_s);
            break;
        case P25_SM_HUNTING: p25_sm_tick_hunting(ctx, opts, state, now_m); break;
    }

    p25_sm_tick_age_tables(state);
}

/* ============================================================================
 * Global Singleton
 * ============================================================================ */

static p25_sm_ctx_t g_sm_ctx;
static int g_sm_initialized = 0;

p25_sm_ctx_t*
p25_sm_get_ctx(void) {
    p25_sm_ctx_t* scan_ctx = (p25_sm_ctx_t*)dsd_trunk_scan_hook_p25_ctx();
    if (scan_ctx) {
        return scan_ctx;
    }
    if (!g_sm_initialized) {
        p25_sm_init_ctx(&g_sm_ctx, NULL, NULL);
        g_sm_initialized = 1;
    }
    return &g_sm_ctx;
}

void
p25_sm_clear_rejected_slot(const dsd_state* state, int slot) {
    // Keep state for call-site symmetry with the other slot helpers.
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    p25_sm_get_ctx()->slots[slot].rejected_target_id = 0;
}

void
p25_sm_touch_rejected_slot_skip(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts; // Kept for call-site symmetry with the other slot helpers.
    if (!state || slot < 0 || slot > 1 || !state->p25_p2_media_rejected[slot]) {
        return;
    }
    const uint32_t target = p25_sm_get_ctx()->slots[slot].rejected_target_id;
    if (target != 0) {
        dsd_tg_policy_call_skip_touch(state, target, dsd_decode_now_mono_s());
    }
}

static int
p25_sm_published_identity_names_call(const p25_sm_published_identity* published, const dsd_call_snapshot* call) {
    return call->phase == DSD_CALL_PHASE_ACTIVE && call->epoch == published->epoch
           && call->ota_source_id == (uint64_t)published->source && call->ota_target_id == (uint64_t)published->target
           && (uint8_t)call->kind == published->kind;
}

void
p25_sm_note_call_identity(dsd_state* state, int slot, uint32_t source, uint32_t target, int is_group, uint8_t checked,
                          uint8_t source_nonlocal) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    p25_sm_event_t ev = {0};
    ev.src = (int)source;
    ev.identity_checked = checked;
    ev.source_nonlocal = (uint8_t)(source_nonlocal != 0U);
    const p25_sm_identity_claim claim = {
        .source = (source != 0U && p25_source_id_is_subscriber(source)) ? source : 0U,
        .target = target,
        .kind = (uint8_t)(is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE),
        .checked = p25_sm_event_verdicts(&ev),
        .source_placeholder = (uint8_t)(p25_source_id_is_placeholder(ev.src) || ev.source_nonlocal),
        .home_alone = (uint8_t)(ev.source_nonlocal && source == 0U),
    };
    p25_sm_slot_ctx_t* slot_ctx = &p25_sm_get_ctx()->slots[slot];
    p25_sm_merge_published_identity(&slot_ctx->published, state, slot, &claim);
    p25_slot_note_voice_user(slot_ctx, state, &claim);
}

void
p25_sm_withdraw_call_source(dsd_state* state, int slot, uint32_t target, int is_group) {
    if (!state || slot < 0 || slot > 1 || target == 0U) {
        return;
    }
    const p25_sm_identity_claim claim = {
        .target = target,
        .kind = (uint8_t)(is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE),
        .source_placeholder = 1U,
    };
    p25_sm_slot_ctx_t* slot_ctx = &p25_sm_get_ctx()->slots[slot];
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.ota_target_id == (uint64_t)target
        && (uint8_t)call.kind == claim.kind) {
        p25_sm_merge_published_identity(&slot_ctx->published, state, slot, &claim);
    }
    const p25_sm_identity_claim held = p25_sm_slot_claim(slot_ctx, state);
    const uint8_t same_call = (uint8_t)(P25_SM_IDENTITY_CHECKED_TARGET | P25_SM_IDENTITY_CHECKED_KIND);
    if (held.target != 0U
        && (p25_sm_claim_names(&claim, held.source, held.target, held.kind) & same_call) == same_call) {
        p25_slot_promote_identity(slot_ctx, state, &claim);
    }
}

int
p25_sm_call_source_withdrawn(const dsd_state* state, int slot, uint64_t epoch, uint32_t source) {
    if (!state || slot < 0 || slot > 1 || epoch == 0U) {
        return 0;
    }
    const p25_sm_published_identity* published = &p25_sm_get_ctx()->slots[slot].published;
    if (published->epoch != epoch) {
        return 0;
    }
    return published->source != source
           || (p25_published_verdicts_now(published, state) & (uint8_t)P25_SM_IDENTITY_CHECKED_SOURCE) == 0U;
}

int
p25_sm_checked_call_identity(const dsd_state* state, int slot, int report_protocol, p25_sm_published_identity* out) {
    if (out) {
        DSD_MEMSET(out, 0, sizeof(*out));
    }
    if (!state || !out || slot < 0 || slot > 1) {
        return 0;
    }
    const p25_sm_published_identity* published = &p25_sm_get_ctx()->slots[slot].published;
    if (published->epoch == 0U || published->source == 0U
        || published->checked != (uint8_t)P25_SM_IDENTITY_CHECKED_ALL) {
        return 0;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0
        || !p25_sm_published_identity_names_call(published, &call)) {
        return 0;
    }
    // The attribution rule: the report's protocol class, the call's epoch, the reception the flags were earned under.
    dsd_position_attribution evidence;
    DSD_MEMSET(&evidence, 0, sizeof(evidence));
    evidence.call_epoch = published->epoch;
    evidence.source = published->source;
    evidence.target = published->target;
    evidence.group = published->is_group;
    evidence.rx_gen = published->rx_gen;
    evidence.protocol = published->protocol;
    dsd_position_attribution_call view;
    dsd_position_attribution granted;
    if (!dsd_position_attribution_call_from_slot(state, (uint8_t)slot, &view)
        || !dsd_position_attribution_grant(state, &evidence, &view, report_protocol, &granted)
        || granted.target != published->target) {
        return 0;
    }
    *out = *published;
    return 1;
}

int
p25_sm_slot_holds_carrier(const dsd_state* state, int slot) {
    const p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    if (slot < 0 || slot > 1 || ctx->state != P25_SM_TUNED || !ctx->vc_is_tdma) {
        return 0;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    /* A grant that never carried voice and whose wait something ended (its own MAC Release, an IDLE) is no call the
       receiver waits on, as the teardown's companion check rules (p25_facch_slot_call_pending()): only its open gate or
       a classification begun since still holds the carrier. */
    if (!slot_ctx->voice_active && slot_ctx->last_start_m <= 0.0 && slot_ctx->acquire_ended) {
        return (state && state->p25_p2_audio_allowed[slot]) || p25_slot_classification_holds_carrier(ctx, state, slot);
    }
    return p25_voice_slot_retains_carrier(ctx, state, slot);
}

int
p25_sm_slot_classification_holds_carrier(const dsd_state* state, int slot) {
    const p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    if (slot < 0 || slot > 1 || ctx->state != P25_SM_TUNED || !ctx->vc_is_tdma) {
        return 0;
    }
    return p25_slot_classification_holds_carrier(ctx, state, slot);
}

uint32_t
p25_sm_slot_grant_seq(int slot) {
    if (slot < 0 || slot > 1) {
        return 0U;
    }
    return p25_sm_get_ctx()->slots[slot].grant_seq;
}

int
p25_sm_slot_grant_since(int slot, uint32_t grant_seq) {
    if (slot < 0 || slot > 1) {
        return 0;
    }

    const p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot];
    return (slot_ctx->grant_active && slot_ctx->grant_seq != grant_seq) ? 1 : 0;
}

/* ============================================================================
 * Convenience Emit Functions
 * ============================================================================ */

static int
p25_sm_conventional_slot(const p25_sm_event_t* ev) {
    if (ev->slot < 0 || ev->slot > 1) {
        return 0;
    }
    return ev->slot;
}

static int
p25_sm_conventional_is_group(const dsd_state* state, const p25_sm_event_t* ev, int slot) {
    if (ev->identity_valid) {
        return ev->is_group ? 1 : 0;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE) {
        return call.kind != DSD_CALL_KIND_PRIVATE_VOICE;
    }
    return 1;
}

static uint32_t
p25_sm_conventional_target(const dsd_state* state, const p25_sm_event_t* ev, int slot, int is_group) {
    if (ev->identity_valid) {
        return p25_call_positive_id(is_group ? ev->tg : ev->dst);
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.ota_target_id > UINT32_MAX) {
        return 0U;
    }
    return (uint32_t)call.ota_target_id;
}

/* The source a conventional call is published with: the message's own when it named one, read as a subscriber or 0
 * (p25_source_id_subscriber_or_zero(): a special address names no radio, issue #1041; inside a radio's call it leaves
 * that radio, whose checked verdict the claim, which keeps the raw value, takes away); otherwise the call's own. */
static int
p25_sm_conventional_source(const dsd_state* state, const p25_sm_event_t* ev, int slot) {
    if (ev->identity_valid) {
        return ev->src > 0 ? (int)p25_source_id_subscriber_or_zero((uint32_t)ev->src) : 0;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.ota_source_id > (uint64_t)INT_MAX) {
        return 0;
    }
    return (int)call.ota_source_id;
}

static int
p25_sm_conventional_protocol(const dsd_state* state) {
    if (DSD_SYNC_IS_P25(state->lastsynctype)) {
        return state->lastsynctype;
    }
    return DSD_SYNC_IS_P25P2(state->synctype) ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS;
}

static int
p25_sm_conventional_active_voice(const dsd_state* state, int slot, dsd_call_snapshot* call) {
    if (!state || !call || slot < 0 || slot > 1 || dsd_call_state_get(state, (uint8_t)slot, call) <= 0) {
        return 0;
    }
    return call->phase == DSD_CALL_PHASE_ACTIVE && DSD_SYNC_IS_P25(call->protocol)
           && (call->kind == DSD_CALL_KIND_GROUP_VOICE || call->kind == DSD_CALL_KIND_PRIVATE_VOICE);
}

static uint32_t
p25_sm_conventional_snapshot_target(const dsd_call_snapshot* call) {
    if (call->ota_target_id != 0U) {
        return (uint32_t)call->ota_target_id;
    }
    return (uint32_t)call->policy_target_id;
}

typedef struct {
    int protocol;
    int is_group;
    uint32_t target;
    uint32_t source;
    uint32_t group_id;
    uint32_t private_id;
    int64_t frequency_hz;
} p25_sm_conventional_call_t;

void
p25_conventional_grant_note(dsd_state* state, uint32_t target, long int freq) {
    if (!state || target == 0U || freq == 0) {
        return;
    }
    for (int slot = 0; slot < 2; slot++) {
        dsd_call_snapshot call;
        if (dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
            && call.ota_target_id == (uint64_t)target) {
            state->p25_conventional_grant_freq[slot] = freq;
            state->p25_conventional_grant_target[slot] = target;
        }
    }
}

int64_t
p25_conventional_grant_frequency(const dsd_state* state, int slot, uint32_t target) {
    if (!state || slot < 0 || slot > 1 || target == 0U || state->p25_conventional_grant_target[slot] != target) {
        return 0;
    }
    return (int64_t)state->p25_conventional_grant_freq[slot];
}

/* The voice message carries no frequency (issue #575). This path runs only with trunking off
 * (p25_sm_emit_voice_start_event() drops voice with trunking on and no assignment, and an assignment publishes through
 * the SM's slot observation instead), where nothing is followed, so the call takes only the frequency a grant update
 * naming its own target wrote (p25_conventional_grant_note(), from the trunking-off writers in p25p2_vpdu.c and
 * p25p1_pdu_trunking.c; noCarrier() and the carrier boundary clear it with trunking off): never another call's, which
 * p25_vc_freq[] may hold for either slot. Never trunk_vc_freq[]: with trunking off only a DMR grant writes it, for
 * display, naming another channel. */
static int64_t
p25_sm_conventional_frequency(const dsd_state* state, int slot, uint32_t target, int64_t fallback_hz) {
    const int64_t own = p25_conventional_grant_frequency(state, slot, target);
    return own != 0 ? own : fallback_hz;
}

static int
p25_sm_conventional_identified_call(const dsd_state* state, const p25_sm_event_t* ev, int slot,
                                    p25_sm_conventional_call_t* call) {
    call->is_group = p25_sm_conventional_is_group(state, ev, slot);
    call->target = p25_sm_conventional_target(state, ev, slot, call->is_group);
    if (call->target == 0U) {
        return 0;
    }
    call->source = p25_call_positive_id(p25_sm_conventional_source(state, ev, slot));
    call->protocol = p25_sm_conventional_protocol(state);
    call->frequency_hz = p25_sm_conventional_frequency(state, slot, call->target, 0);
    if (call->is_group) {
        call->group_id = call->target;
    } else {
        call->private_id = call->target;
    }
    return 1;
}

static int
p25_sm_conventional_anonymous_call(const dsd_state* state, int slot, p25_sm_conventional_call_t* call) {
    dsd_call_snapshot active_call;
    if (!p25_sm_conventional_active_voice(state, slot, &active_call)) {
        return 0;
    }
    call->target = p25_sm_conventional_snapshot_target(&active_call);
    if (call->target == 0U) {
        return 0;
    }
    call->is_group = active_call.kind == DSD_CALL_KIND_GROUP_VOICE;
    call->source = active_call.ota_source_id <= UINT32_MAX ? (uint32_t)active_call.ota_source_id : 0U;
    call->protocol = active_call.protocol;
    call->frequency_hz = p25_sm_conventional_frequency(state, slot, call->target, active_call.frequency_hz);
    if (call->is_group) {
        call->group_id = call->target;
    } else {
        call->private_id = call->target;
    }
    return 1;
}

static int
p25_sm_conventional_resolve_call(const dsd_state* state, const p25_sm_event_t* ev, int slot,
                                 p25_sm_conventional_call_t* call) {
    if (ev->identity_valid) {
        return p25_sm_conventional_identified_call(state, ev, slot, call);
    }
    return p25_sm_conventional_anonymous_call(state, slot, call);
}

static int
p25_sm_conventional_call_encrypted(const dsd_call_snapshot* call) {
    switch (call->crypto) {
        case DSD_CALL_CRYPTO_ENCRYPTED:
        case DSD_CALL_CRYPTO_ENCRYPTED_PENDING: return 1;
        case DSD_CALL_CRYPTO_UNKNOWN:
            /* A late-join LCW can precede HDU/LDU2 classification. Its service bit
             * is evidence; absent service metadata is not proof of clear voice. */
            return !call->has_service_metadata || (call->service_options & 0x40U) != 0U;
        default: return 0;
    }
}

void
p25_sm_note_conventional_activity(const dsd_opts* opts, const dsd_state* state, int slot, uint32_t target) {
    if (!opts || opts->trunk_enable == 1 || !state || slot < 0 || slot > 1 || target == 0U) {
        return;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || !DSD_SYNC_IS_P25(call.protocol) || call.ota_target_id != target || call.ota_source_id > UINT32_MAX
        || (call.kind != DSD_CALL_KIND_GROUP_VOICE && call.kind != DSD_CALL_KIND_PRIVATE_VOICE)) {
        return;
    }
    const int encrypted = p25_sm_conventional_call_encrypted(&call);
    dsd_trunk_scan_hook_p25_conventional_activity(opts, state, call.protocol, slot, target,
                                                  (uint32_t)call.ota_source_id,
                                                  call.kind == DSD_CALL_KIND_PRIVATE_VOICE, encrypted, 0,
                                                  call.source_zero_checked != 0U && call.ota_source_id == 0U);
}

/* The talkgroup a conventional call on @p slot is judged on. No grant chose a member here, so a group call on a live
 * patch's supergroup takes the patch's keep-or-resolve media target (a member Hold, or a member listed under the
 * allow-list, plays it), keeping the target the slot's ACTIVE call of the same supergroup already names while it may
 * play; every other call is its own target, evaluating nothing. */
static uint32_t
p25_sm_conventional_policy_target(const dsd_opts* opts, const dsd_state* state, int slot,
                                  const p25_sm_conventional_call_t* call) {
    if (!call->is_group) {
        return call->target;
    }
    uint32_t stored = 0U;
    dsd_call_snapshot current;
    if (dsd_call_state_get(state, (uint8_t)slot, &current) > 0 && current.phase == DSD_CALL_PHASE_ACTIVE
        && current.ota_target_id == (uint64_t)call->target && current.policy_target_id <= UINT32_MAX) {
        stored = (uint32_t)current.policy_target_id;
    }
    return dsd_p25_patch_media_target(opts, state, call->target, stored, call->source);
}

/* With trunking off only a message that named the call publishes an identity (spec 2.19): the fields it named, with
 * its verdicts, merged into the call's record; an anonymous one took the call's own and leaves the record as it was. */
static void
p25_sm_conventional_note_identity(dsd_state* state, const p25_sm_event_t* ev, int slot, int observed) {
    if (observed < 0 || !ev->identity_valid) {
        return;
    }
    const p25_sm_identity_claim claim = p25_sm_event_claim(ev);
    p25_sm_merge_published_identity(&p25_sm_get_ctx()->slots[slot].published, state, slot, &claim);
}

/* A voice user whose checked source field is the literal 0 (issue #1036) marks the call before anything reads it: the
 * observe, the crypto update, the activity report and the event sync of p25_sm_publish_conventional_voice(). A Phase 1
 * call published with trunking off only. */
static uint8_t
p25_sm_conventional_source_zero_checked(const dsd_opts* opts, const p25_sm_event_t* ev,
                                        const p25_sm_conventional_call_t* call) {
    if (!opts || opts->trunk_enable == 1 || !ev->identity_valid || ev->source_zero_checked == 0U) {
        return 0U;
    }
    return (uint8_t)(call->source == 0U && DSD_SYNC_IS_P25P1(call->protocol));
}

/* A telephone interconnect voice user carries no source field (issue #1041): its call is not a radio's. */
static uint8_t
p25_sm_conventional_source_absent(const p25_sm_event_t* ev, const p25_sm_conventional_call_t* call) {
    return (uint8_t)(ev->identity_valid && ev->source_absent && call->source == 0U);
}

static int
p25_sm_publish_conventional_voice(dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev, int ptt_retransmit) {
    if (!state || !ev) {
        return 0;
    }
    const int slot = p25_sm_conventional_slot(ev);
    p25_sm_conventional_call_t call = {0};
    if (!p25_sm_conventional_resolve_call(state, ev, slot, &call)) {
        return 0;
    }
    const int has_service_metadata = p25_sm_svc_bits_valid(ev->svc_bits);
    const int service_options = has_service_metadata ? ev->svc_bits : 0;
    dsd_call_observation observation = {
        .protocol = call.protocol,
        .slot = (uint8_t)slot,
        .kind = call.is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE,
        .ota_target_id = call.target,
        .policy_target_id = p25_sm_conventional_policy_target(opts, state, slot, &call),
        .ota_source_id = call.source,
        .frequency_hz = call.frequency_hz,
        .service_options = (uint16_t)service_options,
        .emergency = (uint8_t)((service_options & 0x80) != 0),
        .priority = (uint8_t)(service_options & 0x07),
        .has_service_metadata = (uint8_t)has_service_metadata,
        .source_zero_checked = p25_sm_conventional_source_zero_checked(opts, ev, &call),
        .source_absent = p25_sm_conventional_source_absent(ev, &call),
    };
    dsd_call_boundary boundary = DSD_CALL_BOUNDARY_CONTINUE;
    if (ev->identity_valid && ev->type == P25_SM_EV_PTT && !ptt_retransmit) {
        boundary = DSD_CALL_BOUNDARY_BEGIN;
    }
    dsd_call_snapshot previous;
    const int replaces_active =
        dsd_call_state_get(state, (uint8_t)slot, &previous) > 0 && previous.phase == DSD_CALL_PHASE_ACTIVE;
    const int observed = dsd_call_state_observe(state, &observation, boundary);
    p25_sm_conventional_note_identity(state, ev, slot, observed);
    dsd_call_snapshot current;
    if (replaces_active && dsd_call_state_get(state, (uint8_t)slot, &current) > 0 && current.epoch != previous.epoch) {
        // A conventional call replaced the slot's call, whose terminator was missed: the live crypto is still that
        // call's. Decryption keeps it, as it always has; the new call does not publish it as its own.
        p25_crypto_note_inherited(state, slot);
    }
    p25_call_publish_crypto_update(opts, state, slot, 0.0, 0, p25_call_svc_says_encrypted(state, &observation));
    dsd_signal_search_note_call(state, (uint8_t)slot);
    /* Raw MAC_PTT still has to resolve its ALGID/KID after publishing identity.
     * XCCH reports the hold once that classification is complete. */
    if (!ev->ptt_signature_valid) {
        p25_sm_note_conventional_activity(opts, state, slot, call.target);
    }
    if (dsd_receive_allows(opts, state, call.protocol, slot)) {
        (void)dsd_call_state_update_media(state, (uint8_t)slot, 1, 0.0);
    }
    dsd_event_sync_slot(opts, state, (uint8_t)slot);
    return 1;
}

static int
p25_sm_conventional_ptt_is_retransmission(const p25_sm_ctx_t* ctx, const dsd_state* state, const p25_sm_event_t* ev,
                                          double observed_m, double* out_elapsed_s) {
    if (!ctx || !state || !ev || ev->type != P25_SM_EV_PTT || !ev->ptt_signature_valid || ev->slot < 0
        || ev->slot > 1) {
        return 0;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)ev->slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || !DSD_SYNC_IS_P25P2(call.protocol)) {
        return 0;
    }
    return p25_ptt_marker_matches(ctx, ev->slot, ev, observed_m, out_elapsed_s);
}

static void
p25_sm_note_conventional_ptt(p25_sm_ctx_t* ctx, dsd_opts* opts, const dsd_state* state, const p25_sm_event_t* ev,
                             int slot, double observed_m, int ptt_retransmit, double ptt_elapsed_s) {
    p25_voice_accept_ptt_marker(ctx, slot, ev, observed_m);
    if (ptt_retransmit) {
        p25_sm_diagf(opts, state, ctx, "ptt_retransmit", "slot=%d tg=%d src=%d elapsed=%.3f provenance=%s", slot,
                     ev->tg, ev->src, ptt_elapsed_s, ev->facch ? "facch" : "sacch");
    }
}

static void
p25_sm_invalidate_conventional_replacement(p25_sm_ctx_t* ctx, const dsd_state* state, int slot,
                                           const dsd_call_snapshot* call_before, int had_call_before) {
    dsd_call_snapshot call_after;
    if (had_call_before && dsd_call_state_get(state, (uint8_t)slot, &call_after) > 0
        && call_after.epoch != call_before->epoch) {
        p25_ptt_marker_invalidate(ctx, slot);
    }
}

static void
p25_sm_finish_conventional_voice(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev,
                                 int slot, double observed_m, int ptt_retransmit, double ptt_elapsed_s,
                                 const dsd_call_snapshot* call_before, int had_call_before) {
    if (!p25_sm_publish_conventional_voice(opts, state, ev, ptt_retransmit)) {
        return;
    }
    if (ev->type == P25_SM_EV_PTT) {
        p25_sm_note_conventional_ptt(ctx, opts, state, ev, slot, observed_m, ptt_retransmit, ptt_elapsed_s);
        return;
    }
    p25_sm_invalidate_conventional_replacement(ctx, state, slot, call_before, had_call_before);
}

static int
p25_sm_voice_start_lacks_trunk_assignment(const p25_sm_ctx_t* ctx, const dsd_opts* opts) {
    return ctx && opts && opts->trunk_enable == 1 && ctx->state != P25_SM_TUNED;
}

static int
p25_sm_emit_voice_start_event(dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev, const char* why) {
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    if (!ctx->initialized) {
        p25_sm_init_ctx(ctx, opts, state);
    }
    if (p25_sm_voice_start_lacks_trunk_assignment(ctx, opts)) {
        p25_sm_diagf(opts, state, ctx, "voice_start_ignored", "reason=no-trunk-assignment kind=%s slot=%d tg=%d src=%d",
                     why, ev->slot, ev->tg, ev->src);
        return 0;
    }
    const int trunk_assignment_active = ctx->state == P25_SM_TUNED;
    const double observed_m = ev->observed_m > 0.0 ? ev->observed_m : dsd_decode_now_mono_s();
    double ptt_elapsed_s = 0.0;
    const int ptt_retransmit = !trunk_assignment_active
                               && p25_sm_conventional_ptt_is_retransmission(ctx, state, ev, observed_m, &ptt_elapsed_s);
    dsd_call_snapshot call_before = {0};
    const int conventional_slot = p25_sm_conventional_slot(ev);
    const int had_call_before =
        !trunk_assignment_active && state && dsd_call_state_get(state, (uint8_t)conventional_slot, &call_before) > 0;
    const int accepted = handle_voice_start(ctx, opts, state, ev, why);
    if (accepted && !trunk_assignment_active) {
        p25_sm_finish_conventional_voice(ctx, opts, state, ev, conventional_slot, observed_m, ptt_retransmit,
                                         ptt_elapsed_s, &call_before, had_call_before);
    }
    return accepted;
}

int
p25_sm_emit_ptt(dsd_opts* opts, dsd_state* state, int slot) {
    p25_sm_event_t ev = p25_sm_ev_ptt(slot);
    return p25_sm_emit_voice_start_event(opts, state, &ev, "ptt");
}

int
p25_sm_emit_ptt_call(dsd_opts* opts, dsd_state* state, int slot, int tg, int dst, int src, int is_group, int svc_bits) {
    p25_sm_event_t ev = p25_sm_ev_ptt_call(slot, tg, dst, src, is_group, svc_bits);
    return p25_sm_emit_voice_start_event(opts, state, &ev, "ptt");
}

int
p25_sm_emit_ptt_call_metadata(dsd_opts* opts, dsd_state* state, int slot, int tg, int dst, int src, int is_group,
                              int svc_bits, const uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES], double observed_m,
                              int facch) {
    p25_sm_event_t ev = p25_sm_ev_ptt_call(slot, tg, dst, src, is_group, svc_bits);
    if (signature && observed_m > 0.0) {
        DSD_MEMCPY(ev.ptt_signature, signature, sizeof(ev.ptt_signature));
        ev.ptt_signature_valid = 1;
    }
    ev.observed_m = observed_m;
    ev.facch = facch ? 1 : 0;
    return p25_sm_emit_voice_start_event(opts, state, &ev, "ptt");
}

int
p25_sm_emit_voice_start(dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    if (!ev || (ev->type != P25_SM_EV_PTT && ev->type != P25_SM_EV_ACTIVE)) {
        return 0;
    }
    return p25_sm_emit_voice_start_event(opts, state, ev, ev->type == P25_SM_EV_PTT ? "ptt" : "active");
}

int
p25_sm_emit_active(dsd_opts* opts, dsd_state* state, int slot) {
    p25_sm_event_t ev = p25_sm_ev_active(slot);
    return p25_sm_emit_voice_start_event(opts, state, &ev, "active");
}

int
p25_sm_emit_active_call(dsd_opts* opts, dsd_state* state, int slot, int tg, int dst, int src, int is_group,
                        int svc_bits) {
    p25_sm_event_t ev = p25_sm_ev_active_call(slot, tg, dst, src, is_group, svc_bits);
    return p25_sm_emit_voice_start_event(opts, state, &ev, "active");
}

int
p25_sm_emit_active_call_source_absent(dsd_opts* opts, dsd_state* state, int slot, int tg, int dst, int is_group,
                                      int svc_bits) {
    p25_sm_event_t ev = p25_sm_ev_active_call_source_absent(slot, tg, dst, is_group, svc_bits);
    return p25_sm_emit_voice_start_event(opts, state, &ev, "active");
}

void
p25_sm_emit_end(dsd_opts* opts, dsd_state* state, int slot) {
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    const int trunk_assignment_active = ctx->state == P25_SM_TUNED;
    p25_sm_event_t ev = p25_sm_ev_end(slot);
    p25_sm_event(ctx, opts, state, &ev);
    if (!trunk_assignment_active) {
        p25_ptt_marker_invalidate(ctx, slot);
        p25_call_end_slot_ex(opts, state, slot, 0.0, DSD_CALL_END_TERMINATOR);
    }
}

int
p25_sm_emit_end_call_at(dsd_opts* opts, dsd_state* state, int slot, int tg, int src, double observed_m) {
    if (slot < 0 || slot > 1) {
        return 0;
    }
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    if (!ctx->initialized) {
        p25_sm_init_ctx(ctx, opts, state);
    }
    p25_sm_event_t ev = p25_sm_ev_end_call_at(slot, tg, src, observed_m);
    const int trunk_assignment_active = ctx->state == P25_SM_TUNED;
    const int accepted = handle_voice_end(ctx, opts, state, slot, "end", 1, 1, &ev, DSD_CALL_END_TERMINATOR);
    if (!trunk_assignment_active && accepted) {
        p25_ptt_marker_invalidate(ctx, slot);
        p25_call_end_slot_ex(opts, state, slot, observed_m, DSD_CALL_END_TERMINATOR);
    }
    return accepted;
}

void
p25_sm_emit_mac_release(dsd_opts* opts, dsd_state* state, int slot, double observed_m) {
    if (slot < 0 || slot > 1) {
        return;
    }
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    if (!ctx->initialized) {
        p25_sm_init_ctx(ctx, opts, state);
    }

    const double ended_m = observed_m > 0.0 ? observed_m : dsd_decode_now_mono_s();
    p25_ptt_marker_invalidate(ctx, slot);
    // A MAC_RELEASE ends a transmission the SM was following just as a
    // MAC_END_PTT does, so it owes the countdown the same stamp. Without it the
    // derived origin falls back to whatever an earlier over left behind and the
    // carrier is dropped the instant this one stops, with no hangtime at all.
    if (ctx->slots[slot].voice_active) {
        p25_sm_note_followed_until(ctx, slot,
                                   ctx->slots[slot].last_active_m > 0.0 ? ctx->slots[slot].last_active_m : ended_m);
    } else if (!ctx->slots[slot ^ 1].voice_active && p25_sm_hangtime_started_m(ctx) <= 0.0) {
        // A transmission the SM did not follow (its start held for its crypto classification under lockout): the
        // Release's crypto reset ends that classification and its budget, and the PDU reopens nothing, so with no slot
        // active and no countdown running the carrier would keep no release deadline. The countdown starts here, once,
        // as the held start's does (p25_voice_start_wait_for_classification()).
        p25_sm_note_followed_until(ctx, slot, ended_m);
    }
    ctx->slots[slot].voice_active = 0;
    ctx->slots[slot].last_active_m = 0.0;
    p25_slot_note_stop(&ctx->slots[slot], ended_m);
    ctx->slots[slot].acquire_ended = 1;
    p25_closed_tx_clear(&ctx->slots[slot]);
    if (state) {
        (void)dsd_tg_policy_clear_active_call(state, ctx->vc_is_tdma ? slot : -1);
    }
    p25_call_end_slot_ex(opts, state, slot, ended_m, DSD_CALL_END_TERMINATOR);
    p25_sm_update_ui_mode(ctx, state);
}

int
p25_sm_emit_facch_end_call_at(dsd_opts* opts, dsd_state* state, int slot, int tg, int src, double observed_m) {
    return p25_sm_emit_facch_end_call_cc_at(opts, state, slot, tg, src, 0, observed_m);
}

int
p25_sm_emit_facch_end_call_cc_at(dsd_opts* opts, dsd_state* state, int slot, int tg, int src, int color_code,
                                 double observed_m) {
    if (slot < 0 || slot > 1) {
        return P25_SM_END_IGNORED;
    }
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    if (!ctx->initialized) {
        p25_sm_init_ctx(ctx, opts, state);
    }
    p25_sm_event_t ev = p25_sm_ev_facch_end_call_at(slot, tg, src, observed_m);
    ev.color_code = color_code;
    const int trunk_assignment_active = ctx->state == P25_SM_TUNED;
    const int result = handle_facch_voice_end(ctx, opts, state, &ev);
    if (!trunk_assignment_active && result != P25_SM_END_IGNORED) {
        p25_ptt_marker_invalidate(ctx, slot);
        p25_call_end_slot_ex(opts, state, slot, observed_m, DSD_CALL_END_TERMINATOR);
    }
    return result;
}

void
p25_sm_emit_idle(dsd_opts* opts, dsd_state* state, int slot) {
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    const int trunk_assignment_active = ctx->state == P25_SM_TUNED;
    p25_sm_event_t ev = p25_sm_ev_idle(slot);
    p25_sm_event(ctx, opts, state, &ev);
    if (!trunk_assignment_active) {
        p25_ptt_marker_invalidate(ctx, slot);
        p25_call_end_slot(opts, state, slot, 0.0);
    }
}

void
p25_sm_emit_idle_at(dsd_opts* opts, dsd_state* state, int slot, double observed_m, uint32_t grant_seq) {
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    const int trunk_assignment_active = ctx->state == P25_SM_TUNED;
    p25_sm_event_t ev = p25_sm_ev_idle_observed(slot, observed_m, grant_seq);
    p25_sm_event(ctx, opts, state, &ev);
    if (!trunk_assignment_active) {
        p25_ptt_marker_invalidate(ctx, slot);
        p25_call_end_slot(opts, state, slot, observed_m);
    }
}

void
p25_sm_emit_hangtime(dsd_opts* opts, dsd_state* state, int slot) {
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    const int trunk_assignment_active = ctx->state == P25_SM_TUNED;
    p25_sm_event_t ev = p25_sm_ev_hangtime(slot);
    p25_sm_event(ctx, opts, state, &ev);
    if (!trunk_assignment_active) {
        p25_ptt_marker_invalidate(ctx, slot);
        p25_call_end_slot(opts, state, slot, 0.0);
    }
}

void
p25_sm_emit_tdu(dsd_opts* opts, dsd_state* state) {
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    const int trunk_assignment_active = ctx->state == P25_SM_TUNED;
    p25_sm_event_t ev = p25_sm_ev_tdu();
    p25_sm_event(ctx, opts, state, &ev);
    if (!trunk_assignment_active) {
        p25_ptt_marker_invalidate(ctx, 0);
        p25_call_end_slot_ex(opts, state, 0, 0.0, DSD_CALL_END_TERMINATOR);
    }
}

void
p25_sm_emit_enc(dsd_opts* opts, dsd_state* state, int slot, int algid, int keyid, int tg) {
    p25_sm_event_t ev = p25_sm_ev_enc(slot, algid, keyid, tg);
    p25_sm_event(p25_sm_get_ctx(), opts, state, &ev);
}

void
p25_sm_note_enc_suppressed(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    if (slot < 0 || slot > 1) {
        return;
    }
    // The gate close matches what the per-repeat lockout action used to
    // re-assert; it holds even when no suppression context exists.
    if (state) {
        state->p25_p2_audio_allowed[slot] = 0;
    }
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    if (!ctx->initialized || ctx->slots[slot].last_enc_suppress_m <= 0.0) {
        return;
    }
    ctx->slots[slot].last_enc_suppress_m = dsd_decode_now_mono_s();
}

void
p25_sm_emit_crypto_pending(dsd_opts* opts, dsd_state* state, int slot) {
    p25_sm_event_t ev = p25_sm_ev_crypto_pending(slot);
    p25_sm_event(p25_sm_get_ctx(), opts, state, &ev);
}

void
p25_sm_emit_crypto_pending_epoch(dsd_opts* opts, dsd_state* state, int slot) {
    p25_sm_event_t ev = p25_sm_ev_crypto_pending_epoch(slot);
    p25_sm_event(p25_sm_get_ctx(), opts, state, &ev);
}

void
p25_sm_release(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason) {
    if (!ctx) {
        ctx = p25_sm_get_ctx();
    }
    do_release(ctx, opts, state, reason ? reason : "explicit-release", 1);
}

void
p25_sm_release_for_slot(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason, int slot) {
    if (!ctx) {
        ctx = p25_sm_get_ctx();
    }
    do_release_for_slot(ctx, opts, state, reason ? reason : "explicit-release", 1,
                        (slot == 0 || slot == 1) ? slot : -1);
}

int
p25_sm_release_on_call_termination(dsd_opts* opts, dsd_state* state, uint64_t ended_target, int ended_group) {
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[0];
    if (ctx->state != P25_SM_TUNED || ctx->vc_is_tdma || slot_ctx->voice_active || p25_voice_slot_epoch_active(slot_ctx)
        || p25_voice_slot_assignment_pending(slot_ctx)) {
        return 0;
    }
    // A repeat accepted since may have moved the assignment to another call while keeping it (a patch re-resolved on a
    // held member, say): the channel is then that call's.
    const int assigned =
        ended_group ? slot_ctx->is_group && slot_ctx->ota_tg > 0 : !slot_ctx->is_group && slot_ctx->dst > 0;
    const uint64_t assigned_target = (uint64_t)(ended_group ? slot_ctx->ota_tg : slot_ctx->dst);
    if (!assigned || ended_target == 0U || assigned_target != ended_target) {
        return 0;
    }
    return do_release(ctx, opts, state, "lcw-call-termination", 1);
}

void
p25_sm_abandon_carrier(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason) {
    if (!ctx) {
        ctx = p25_sm_get_ctx();
    }
    const char* safe_reason = reason ? reason : "abandon-carrier";

    // The same guard do_release() takes. Two teardowns of one carrier would double-count the
    // release and race each other's slot clears, so the loser leaves the work to the winner --
    // which performs an equivalent teardown under its own reason.
    int expected = 0;
    if (!atomic_compare_exchange_strong(&g_p25_sm_release_lock, &expected, 1)) {
        p25_sm_diagf(opts, state, ctx, "release_contended", "reason=%s", safe_reason);
        return;
    }
    const int had_carrier = p25_release_should_return_to_cc(ctx, opts);
    if (had_carrier && ctx->vc_is_tdma && opts && state) {
        /* Deliver the partial superframe while the outgoing call and audio gates still exist. */
        dsd_p25_optional_hook_p25p2_flush_partial_audio(opts, state);
    }

    // The teardown the force-release latch asks for is happening right here. Leaving it armed
    // would have the next SM tick attempt its own release, and that one does tune back to a
    // control channel -- against a caller that is already moving the tuner.
    const int had_force_release = p25_release_take_force_request(state);
    p25_sm_diagf(opts, state, ctx, "abandon_carrier", "reason=%s force=%d", safe_reason, had_force_release);
    sm_log(opts, state, safe_reason);
    p25_release_log_channel(ctx, opts, state, safe_reason, p25_release_diag_slot(ctx, state));

    const double ended_m = dsd_decode_now_mono_s();
    p25_call_end_slot(opts, state, 0, ended_m);
    p25_call_end_slot(opts, state, 1, ended_m);

    // An abandoned voice carrier counts as a release, but no CC return occurred. Idle
    // target evictions only clear retained state and must not invent either event.
    p25_release_clear_context(ctx, 0);
    p25_release_clear_decoder_state(ctx, opts, state, 0);
    if (had_carrier) {
        ctx->release_count++;
        if (state) {
            state->p25_sm_release_count++;
        }
    }
    set_state(ctx, opts, state, P25_SM_ON_CC, safe_reason);

    atomic_store(&g_p25_sm_release_lock, 0);
}

/* ============================================================================
 * Encryption Lockout Helper
 * ============================================================================ */

static uint32_t
p25_lockout_call_target(const dsd_call_snapshot* call) {
    if (call->ota_target_id != 0U && call->ota_target_id <= UINT32_MAX) {
        return (uint32_t)call->ota_target_id;
    }
    if (call->policy_target_id != 0U && call->policy_target_id <= UINT32_MAX) {
        return (uint32_t)call->policy_target_id;
    }
    return 0U;
}

static uint64_t
p25_lockout_next_epoch(uint64_t epoch) {
    epoch++;
    return epoch == 0U ? 1U : epoch;
}

/* The frequency of the grant the SM tuned this slot to, when that grant names the locked-out target: the call's own
 * frequency, which the SM's call publication stamps the same way (p25_call_publish_observation()). 0 otherwise, and the
 * notice then reads the live tuner, which off a radio input (an audio input with a rigctl peer) reads nothing
 * (issue #575). */
static long
p25_lockout_grant_frequency(const p25_sm_ctx_t* ctx, uint8_t slot, int target, int is_group) {
    if (!ctx || ctx->state != P25_SM_TUNED) {
        return 0;
    }
    const p25_sm_slot_ctx_t* slot_ctx = &ctx->slots[slot & 1U];
    if (!slot_ctx->grant_active || slot_ctx->freq_hz <= 0) {
        return 0;
    }
    int grant_is_group = 1;
    if (p25_enc_lockout_target(slot_ctx, 0, &grant_is_group) != target || grant_is_group != (is_group ? 1 : 0)) {
        return 0;
    }
    return slot_ctx->freq_hz;
}

static void
p25_lockout_snapshot_from_observation(const p25_sm_ctx_t* ctx, const dsd_state* state, uint8_t slot, int target,
                                      int svc_bits, int is_group, uint64_t epoch, dsd_call_snapshot* call) {
    DSD_MEMSET(call, 0, sizeof(*call));
    call->epoch = epoch;
    call->phase = DSD_CALL_PHASE_ACTIVE;
    call->protocol = DSD_SYNC_IS_P25(state->lastsynctype) ? state->lastsynctype
                                                          : (slot == 0U ? DSD_SYNC_P25P1_POS : DSD_SYNC_P25P2_POS);
    call->slot = slot;
    call->kind = is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE;
    call->ota_target_id = (uint32_t)target;
    call->policy_target_id = (uint32_t)target;
    call->frequency_hz = p25_lockout_grant_frequency(ctx, slot, target, is_group);
    call->service_options = (uint16_t)svc_bits;
    call->crypto = DSD_CALL_CRYPTO_ENCRYPTED;
    /* The grant was heard on this carrier: its row names the system the record received here, as a canonical call's
       does (dsd_call_snapshot::rx_id_epoch, rx_gen). */
    call->rx_id_epoch = state->rx_id.epoch;
    call->rx_gen = dsd_state_reception_generation(state);
}

static int
p25_lockout_get_call_context(const p25_sm_ctx_t* ctx, const dsd_state* state, uint8_t slot, int target, int svc_bits,
                             int is_group, dsd_call_snapshot* call) {
    uint64_t epoch = 1U;
    if (dsd_call_state_get(state, slot, call) > 0) {
        const dsd_call_kind kind = is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE;
        if (call->phase == DSD_CALL_PHASE_ACTIVE && DSD_SYNC_IS_P25(call->protocol) && call->kind == kind
            && p25_lockout_call_target(call) == (uint32_t)target) {
            return 1;
        }
        epoch = p25_lockout_next_epoch(call->epoch);
    }
    p25_lockout_snapshot_from_observation(ctx, state, slot, target, svc_bits, is_group, epoch, call);
    return 0;
}

static int
p25_lockout_end_matching_call(dsd_state* state, uint8_t slot, dsd_call_snapshot* call) {
    const uint64_t epoch = call->epoch;
    if (dsd_call_state_end(state, slot, dsd_decode_now_mono_s()) <= 0) {
        return 0;
    }

    dsd_call_snapshot ended;
    if (dsd_call_state_get(state, slot, &ended) <= 0 || ended.epoch != epoch || ended.phase != DSD_CALL_PHASE_ENDED) {
        return 0;
    }
    *call = ended;
    return 1;
}

/* The lockout for the SM context `ctx`, whose slot holds the grant the locked-out call was followed to. */
static void
p25_emit_enc_lockout_with_ctx(const p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, uint8_t slot, int target,
                              int svc_bits, int is_group, int algid, int keyid) {
    if (!opts || !state || target <= 0) {
        return;
    }
    is_group = is_group ? 1 : 0;

    p25_sm_note_encrypted_call_typed(opts, state, target, is_group, algid, keyid);
    slot &= 1U;
    if (state->event_history_s) {
        dsd_call_snapshot call;
        const int finalizes_call = p25_lockout_get_call_context(ctx, state, slot, target, svc_bits, is_group, &call);
        char detail[160];
        DSD_SNPRINTF(detail, sizeof(detail), "Target: %d; has been locked out; Encryption Lock Out Enabled.", target);
        if (finalizes_call && p25_lockout_end_matching_call(state, slot, &call)) {
            p25_lockout_note_phase1_epoch(state, (int)slot);
            (void)dsd_event_emit_call_notice(opts, state, slot, &call, detail);
        } else {
            (void)dsd_event_emit_call_notice_nonfinalizing(opts, state, slot, &call, detail);
        }
    } else if (opts->verbose > 1) {
        p25_sm_log_status(opts, state, "enc-lo-skip-nohist");
    }
}

void
p25_emit_enc_lockout_once_typed(dsd_opts* opts, dsd_state* state, uint8_t slot, int target, int svc_bits, int is_group,
                                int algid, int keyid) {
    p25_emit_enc_lockout_with_ctx(p25_sm_get_ctx(), opts, state, slot, target, svc_bits, is_group, algid, keyid);
}

/* ============================================================================
 * Affiliation (RID) Table Helpers
 * ============================================================================ */

#define P25_AFF_TTL_SEC ((time_t)15 * 60)

static int
p25_aff_find_idx(const dsd_state* state, uint32_t rid) {
    if (!state || rid == 0) {
        return -1;
    }
    for (int i = 0; i < P25_AFF_MAX; i++) {
        if (state->p25_aff_rid[i] == rid) {
            return i;
        }
    }
    return -1;
}

static int
p25_aff_find_free(const dsd_state* state) {
    if (!state) {
        return -1;
    }
    for (int i = 0; i < P25_AFF_MAX; i++) {
        if (state->p25_aff_rid[i] == 0) {
            return i;
        }
    }
    return -1;
}

static void
p25_aff_clear_entry(dsd_state* state, int idx) {
    state->p25_aff_rid[idx] = 0;
    state->p25_aff_last_seen[idx] = 0;
    DSD_MEMSET(&state->p25_aff_assoc[idx], 0, sizeof(state->p25_aff_assoc[idx]));
    if (state->p25_aff_count > 0) {
        state->p25_aff_count--;
    }
}

/* The entry holding @p rid, refreshed; a new one (the oldest evicted when full) has no owner. */
static int
p25_aff_touch(dsd_state* state, uint32_t rid) {
    int idx = p25_aff_find_idx(state, rid);
    if (idx < 0) {
        idx = p25_aff_find_free(state);
        if (idx < 0) {
            time_t oldest = state->p25_aff_last_seen[0];
            int old_idx = 0;
            for (int i = 1; i < P25_AFF_MAX; i++) {
                if (state->p25_aff_last_seen[i] < oldest) {
                    oldest = state->p25_aff_last_seen[i];
                    old_idx = i;
                }
            }
            idx = old_idx;
        } else {
            state->p25_aff_count++;
        }
        state->p25_aff_rid[idx] = rid;
        DSD_MEMSET(&state->p25_aff_assoc[idx], 0, sizeof(state->p25_aff_assoc[idx]));
    }
    state->p25_aff_last_seen[idx] = dsd_decode_time();
    return idx;
}

/* The registration and affiliation tables hold radios: a special address ($FFFFFC-$FFFFFF) names none (issue #1041). */
void
p25_aff_register(dsd_state* state, uint32_t rid) {
    if (!state || !p25_source_id_is_subscriber(rid)) {
        return;
    }
    (void)p25_aff_touch(state, rid);
}

void
p25_aff_deregister(dsd_state* state, uint32_t rid) {
    if (!state || rid == 0) {
        return;
    }
    int idx = p25_aff_find_idx(state, rid);
    if (idx >= 0) {
        p25_aff_clear_entry(state, idx);
    }
}

static int
p25_aff_serving_known(uint32_t serving_wacn, uint16_t serving_sys) {
    return serving_wacn != 0U || serving_sys != 0U;
}

static int
p25_aff_home_usable(const p25_home_id* home) {
    return home != NULL && home->valid != 0U && p25_source_id_is_subscriber(home->id);
}

/* A home that names a unit ID no radio can hold (a special address): malformed ownership evidence (issue #1041). */
static int
p25_aff_home_malformed(const p25_home_id* home) {
    return home != NULL && home->valid != 0U && home->id != 0U && !p25_source_id_is_subscriber(home->id);
}

/* Whether entry @p idx is owned by @p home, learned on the serving system @p serving_wacn / @p serving_sys. */
static int
p25_aff_owned_by(const dsd_state* state, int idx, const p25_home_id* home, uint32_t serving_wacn,
                 uint16_t serving_sys) {
    const p25_aff_assoc_t* assoc = &state->p25_aff_assoc[idx];
    return state->p25_aff_rid[idx] != 0U && assoc->home_id != 0U && assoc->home_id == home->id
           && assoc->home_wacn == home->wacn && assoc->home_sys == home->sys && assoc->serving_wacn == serving_wacn
           && assoc->serving_sys == serving_sys;
}

void
p25_aff_register_assigned(dsd_state* state, uint32_t assigned, const p25_home_id* home, uint32_t serving_wacn,
                          uint16_t serving_sys) {
    /* A special address as the assigned address or the home unit is malformed: the table is left as it was, so it can
       neither take an entry (evicting a radio's) nor clear an existing owner (issue #1041). */
    if (!state || !p25_source_id_is_subscriber(assigned) || p25_aff_home_malformed(home)) {
        return;
    }
    const int owned = p25_aff_home_usable(home) && p25_aff_serving_known(serving_wacn, serving_sys);
    if (owned) {
        /* A unit holds one registration on a system: the address it held before is no longer its own. Freed before
           the new address takes a slot, so a full table reuses that slot rather than evicting another unit. */
        for (int i = 0; i < P25_AFF_MAX; i++) {
            if (state->p25_aff_rid[i] != assigned && p25_aff_owned_by(state, i, home, serving_wacn, serving_sys)) {
                p25_aff_clear_entry(state, i);
            }
        }
    }
    const int idx = p25_aff_touch(state, assigned);
    p25_aff_assoc_t* assoc = &state->p25_aff_assoc[idx];
    if (!owned) {
        /* Nothing says who holds the address now: no owner, never the previous one. */
        DSD_MEMSET(assoc, 0, sizeof(*assoc));
        return;
    }
    assoc->home_wacn = home->wacn;
    assoc->home_sys = home->sys;
    assoc->home_id = home->id;
    assoc->serving_wacn = serving_wacn;
    assoc->serving_sys = serving_sys;
}

int
p25_aff_deregister_home(dsd_state* state, const p25_home_id* home, uint32_t serving_wacn, uint16_t serving_sys) {
    if (!state || !p25_aff_home_usable(home)) {
        return 0;
    }
    /* An address equal to the unit ID is the unit's own at home. With no serving system known no owner was kept, so
       that address is all the table has to go on. */
    const int at_home =
        !p25_aff_serving_known(serving_wacn, serving_sys) || (home->wacn == serving_wacn && home->sys == serving_sys);
    int removed = 0;
    for (int i = 0; i < P25_AFF_MAX; i++) {
        const int unowned_home_address =
            at_home && state->p25_aff_rid[i] == home->id && state->p25_aff_assoc[i].home_id == 0U;
        if (unowned_home_address || p25_aff_owned_by(state, i, home, serving_wacn, serving_sys)) {
            p25_aff_clear_entry(state, i);
            removed++;
        }
    }
    return removed;
}

int
p25_aff_assigned_for_home(const dsd_state* state, const p25_home_id* home, uint32_t serving_wacn, uint16_t serving_sys,
                          uint32_t* assigned) {
    if (!state || !p25_aff_home_usable(home)) {
        return 0;
    }
    for (int i = 0; i < P25_AFF_MAX; i++) {
        if (p25_aff_owned_by(state, i, home, serving_wacn, serving_sys)) {
            if (assigned) {
                *assigned = state->p25_aff_rid[i];
            }
            return 1;
        }
    }
    return 0;
}

void
p25_aff_drop_foreign_owners(dsd_state* state) {
    if (!state) {
        return;
    }
    const uint32_t wacn = (uint32_t)state->p2_wacn;
    const uint16_t sys = (uint16_t)state->p2_sysid;
    for (int i = 0; i < P25_AFF_MAX; i++) {
        p25_aff_assoc_t* assoc = &state->p25_aff_assoc[i];
        if (assoc->home_id != 0U && (assoc->serving_wacn != wacn || assoc->serving_sys != sys)) {
            DSD_MEMSET(assoc, 0, sizeof(*assoc));
        }
    }
}

void
p25_aff_tick(dsd_state* state) {
    if (!state) {
        return;
    }
    time_t now = dsd_decode_time();
    for (int i = 0; i < P25_AFF_MAX; i++) {
        if (state->p25_aff_rid[i] != 0) {
            time_t last = state->p25_aff_last_seen[i];
            if (last != 0 && (now - last) > P25_AFF_TTL_SEC) {
                p25_aff_clear_entry(state, i);
            }
        }
    }
}

/* ============================================================================
 * Group Affiliation (RID↔TG) Table Helpers
 * ============================================================================ */

#define P25_GA_TTL_SEC ((time_t)30 * 60)

static int
p25_ga_find_idx(const dsd_state* state, uint32_t rid, uint16_t tg) {
    if (!state || rid == 0 || tg == 0) {
        return -1;
    }
    for (int i = 0; i < 512; i++) {
        if (state->p25_ga_rid[i] == rid && state->p25_ga_tg[i] == tg) {
            return i;
        }
    }
    return -1;
}

static int
p25_ga_find_free(const dsd_state* state) {
    if (!state) {
        return -1;
    }
    for (int i = 0; i < 512; i++) {
        if (state->p25_ga_rid[i] == 0 || state->p25_ga_tg[i] == 0) {
            return i;
        }
    }
    return -1;
}

void
p25_ga_add(dsd_state* state, uint32_t rid, uint16_t tg) {
    if (!state || !p25_source_id_is_subscriber(rid) || tg == 0) {
        return;
    }
    int idx = p25_ga_find_idx(state, rid, tg);
    if (idx < 0) {
        idx = p25_ga_find_free(state);
        if (idx < 0) {
            time_t oldest = state->p25_ga_last_seen[0];
            int old_idx = 0;
            for (int i = 1; i < 512; i++) {
                if (state->p25_ga_last_seen[i] < oldest) {
                    oldest = state->p25_ga_last_seen[i];
                    old_idx = i;
                }
            }
            idx = old_idx;
        } else {
            state->p25_ga_count++;
        }
        state->p25_ga_rid[idx] = rid;
        state->p25_ga_tg[idx] = tg;
    }
    state->p25_ga_last_seen[idx] = dsd_decode_time();
}

void
p25_ga_tick(dsd_state* state) {
    if (!state) {
        return;
    }
    time_t now = dsd_decode_time();
    for (int i = 0; i < 512; i++) {
        if (state->p25_ga_rid[i] != 0 && state->p25_ga_tg[i] != 0) {
            time_t last = state->p25_ga_last_seen[i];
            if (last != 0 && (now - last) > P25_GA_TTL_SEC) {
                state->p25_ga_rid[i] = 0;
                state->p25_ga_tg[i] = 0;
                state->p25_ga_last_seen[i] = 0;
                if (state->p25_ga_count > 0) {
                    state->p25_ga_count--;
                }
            }
        }
    }
}
