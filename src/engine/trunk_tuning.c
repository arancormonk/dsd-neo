// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/nxdn_session.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/engine/analog_call.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/io/rigctl_client.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/input_backlog.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_block.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25p2_frame.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/rigctl_passband.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/tetra_rate.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/runtime/trunk_scan_hooks.h"
#include "dsd-neo/runtime/trunk_tuning_hooks.h"
#include "manual_tune_pending.h"
#include "scan_analog_internal.h"

static int DSD_ATTR_USED
dsd_engine_current_demod_rate(const dsd_opts* opts, const dsd_state* state) {
    int demod_rate = dsd_opts_current_input_timing_rate(opts);
#ifdef USE_RADIO
    if (opts && opts->audio_in_type == AUDIO_IN_RTL && state && state->rtl_ctx) {
        int rtl_rate = (int)rtl_stream_output_rate(state->rtl_ctx);
        if (rtl_rate > 0) {
            demod_rate = rtl_rate;
        }
    }
#else
    (void)state;
#endif
    return demod_rate;
}

static long int DSD_ATTR_USED
dsd_engine_resolve_cc_freq(const dsd_state* state) {
    if (!state) {
        return 0;
    }
    return (state->p25_cc_freq != 0) ? state->p25_cc_freq : state->trunk_cc_freq;
}

int
dsd_engine_cc_tune_is_tdma(const dsd_state* state) {
    const int phase = dsd_trunk_tuning_p25_cc_phase();
    if (phase != DSD_P25_CC_PHASE_NONE) {
        return phase == DSD_P25_CC_PHASE_TDMA;
    }
    return state && state->p25_cc_is_tdma == 1;
}

/* Whether the control channel being returned to carries a P25 rate: a P25 control channel is known, or the caller
   picked a P25 rate for the control channel the alias names (the P25 machine's return before its control channel is
   established). A generic alias-only return stays profile-neutral. */
static int
dsd_engine_cc_return_has_p25_rate(const dsd_state* state) {
    return state->p25_cc_freq != 0 || dsd_trunk_tuning_p25_cc_phase() != DSD_P25_CC_PHASE_NONE;
}

static int DSD_ATTR_USED
dsd_engine_compute_cc_sps(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || !dsd_engine_cc_return_has_p25_rate(state)) {
        return 0;
    }
    const int sym_rate = dsd_trunk_tuning_p25_cc_lands_tdma(opts, state) ? 6000 : 4800;
    return dsd_opts_compute_sps_rate(opts, sym_rate, dsd_engine_current_demod_rate(opts, state));
}

static void DSD_ATTR_USED
dsd_engine_select_p25_sps_profile(dsd_state* state, int is_tdma) {
    if (!state) {
        return;
    }
    state->sps_hunt_idx = is_tdma ? DSD_FRAME_SYNC_SPS_PROFILE_6000_4 : DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    state->sps_hunt_counter = 0;
}

/*
 * Whether the control channel currently being followed is a P25 one.
 *
 * p25_cc_freq is not the answer: NXDN and EDACS trunking anchor that same field, so the
 * frequency being set proves only that some protocol has a control channel. Everything derived
 * from a P25 control channel -- the 4800/6000 symbol rate, the C4FM/QPSK choice, the P25 SPS
 * hunt profile -- is wrong for those protocols, which run GFSK at their own rates, and for TETRA,
 * which runs pi/4-DQPSK at 18000 sym/s. TETRA is decided by its sync before the modulation is
 * looked at: its rf_mod is the QPSK family's, which on its own would read as P25 CQPSK.
 *
 * Past TETRA, a session P25 drives -- recovery under a validated P25 owner, or the startup hunt of
 * a set that presumes P25 (dsd_trunk_p25_cold_start_presumed()) while its probe is in flight -- is
 * P25 from that evidence, never from sync history or modulation: under Auto a dead frequency yields
 * noise NXDN syncs, and the frame-sync hunt forces the GFSK rf_mod on its 2400/4 and 9600/2 dwells,
 * either of which would send a probe to the wrong chain. Other sessions (a DMR or NXDN owner, EDACS)
 * and the presumption's other tunes (another protocol's grant, the engine's no-carrier return to a
 * control channel no protocol has proven) keep the sync rule below. A TETRA sync only arises with
 * the TETRA decoder on, which no frame set runs beside P25.
 */
/* Whether the P25 machine hunts a control channel now (p25_sm_hunt_probe_in_flight()), read under the tick guard: the
   caller's hold, or one taken for the read. */
static int
dsd_engine_p25_hunt_in_flight(void) {
    const int take_guard = !p25_sm_tick_guard_held_by_caller();
    if (take_guard) {
        p25_sm_tick_guard_enter();
    }
    const int in_flight = p25_sm_hunt_probe_in_flight(p25_sm_get_ctx());
    if (take_guard) {
        p25_sm_tick_guard_leave();
    }
    return in_flight;
}

/* Whether the current or last sync is a DMR, NXDN or EDACS one. */
static int
dsd_engine_sync_is_dmr_nxdn_or_edacs(const dsd_state* state) {
    return DSD_SYNC_IS_DMR(state->synctype) || DSD_SYNC_IS_DMR(state->lastsynctype) || DSD_SYNC_IS_NXDN(state->synctype)
           || DSD_SYNC_IS_NXDN(state->lastsynctype) || DSD_SYNC_IS_EDACS(state->synctype)
           || DSD_SYNC_IS_EDACS(state->lastsynctype);
}

static int
dsd_engine_cc_is_p25(const dsd_opts* opts, const dsd_state* state) {
    if (dsd_engine_trunk_scan_active_is_p25_class(state)) {
        return 1;
    }
    // Under trunk scan the coordinator knows the parked target's protocol, and that beats sync
    // history: a target that has not synced yet reads as P25 by synctype alone, because
    // DSD_SYNC_P25P1_POS is 0. A paused scan parks no target: the session's own evidence decides.
    if (dsd_trunk_scan_owns_tuner(opts, state) && dsd_engine_trunk_scan_target_count(state) > 0) {
        return 0;
    }
    if (DSD_SYNC_IS_TETRA(state->synctype) || DSD_SYNC_IS_TETRA(state->lastsynctype)) {
        return 0;
    }
    if (dsd_trunk_p25_recovery_allowed(opts, state)
        || (dsd_trunk_p25_cold_start_presumed(opts, state) && dsd_engine_p25_hunt_in_flight())) {
        return 1;
    }
    if (state->rf_mod == 2) {
        return 0;
    }
    if (dsd_engine_sync_is_dmr_nxdn_or_edacs(state)) {
        return 0;
    }
    return 1;
}

static int
dsd_engine_is_p25_profile_retune(const dsd_opts* opts, const dsd_state* state, int ted_sps) {
    if (!opts || !state || ted_sps <= 0
        || (opts->trunk_enable != 1 && !dsd_engine_trunk_scan_active_is_p25_class(state))) {
        return 0;
    }
    return dsd_engine_cc_is_p25(opts, state);
}

#if defined(_MSC_VER)
#define DSD_ENGINE_THREAD_LOCAL __declspec(thread)
#else
#define DSD_ENGINE_THREAD_LOCAL _Thread_local
#endif
/* Set on the thread a run decodes on (dsd_engine_set_decoder_thread()). */
static DSD_ENGINE_THREAD_LOCAL int s_decoder_thread = 0;
/* Whether the rigctl leg of the last backend tune on this thread moved the radio (dsd_engine_tune_with_backend()), and
   whether the last scanner tune's did (dsd_engine_scan_tune_moved()). */
static DSD_ENGINE_THREAD_LOCAL int s_backend_rigctl_moved = 0;
static DSD_ENGINE_THREAD_LOCAL int s_scan_tune_moved = 0;

void
dsd_engine_set_decoder_thread(int is_decoder) {
    s_decoder_thread = is_decoder ? 1 : 0;
}

uint32_t
dsd_engine_rigctl_peer_before_tune(const dsd_opts* opts) {
    if (!opts || opts->rigctl_sent_freq_hz == 0U) {
        return 0U;
    }
    return RigctlConfirmedFreq(opts->rigctl_sockfd) == opts->rigctl_sent_freq_hz ? opts->rigctl_sent_freq_hz : 0U;
}

void
dsd_engine_note_rigctl_retune(const dsd_opts* opts, dsd_state* state, uint32_t sent_before_hz, long int freq_hz,
                              const dsd_input_cut* mark) {
    if (!opts || !state || !mark || opts->use_rigctl != 1
        || (sent_before_hz != 0U && (long int)sent_before_hz == freq_hz)) {
        return;
    }
    if (!s_decoder_thread) {
        /* The decoder thread moves the epoch and asks for the drop at its next input read, or at this tune's notice
           if no read comes first. */
        dsd_frame_sync_note_off_thread_unflushed_retune(mark);
        return;
    }
    dsd_state_begin_symbol_epoch(state);
    /* The input still holds the frequency left's samples: the decoder thread drops them at its next input read
       (dsd_symbol_apply_input_drop()), outside this tune, up to where the input stood before the leg asked the peer
       to move. This thread took no other mark since (a take of a watchdog post runs before a leg, never inside one),
       so it is the newest the thread asks for; a post marked after it replaces it. */
    (void)dsd_frame_sync_request_input_drop(opts, state, mark);
}

/* Off the decoder thread, a tune request's one read of the P25p1 decision the decoder publishes
   (dsd_frame_sync_p25p1_read_decision()): taken when the outermost request on this thread begins, and used for every
   read the request makes, and the requests it makes (a return's control-channel tune): the chain it tunes and the
   notice it posts (dsd_engine_rxid_trunk_tune()). One read for both is the invariant that keeps the decoder's
   reconciliation coherent with the front end (frame_sync_p25p1_compare.c). */
static DSD_ENGINE_THREAD_LOCAL int s_tune_depth = 0;
static DSD_ENGINE_THREAD_LOCAL dsd_p25p1_decision s_tune_decision;

static void
dsd_engine_tune_decision_begin(void) {
    if (s_tune_depth++ == 0 && !s_decoder_thread) {
        dsd_frame_sync_p25p1_read_decision(&s_tune_decision);
    }
}

static void
dsd_engine_tune_decision_end(void) {
    if (s_tune_depth > 0) {
        s_tune_depth--;
    }
}

/* The read the request in progress took; outside one, a read of its own. */
static const dsd_p25p1_decision*
dsd_engine_tune_decision(void) {
    if (s_tune_depth == 0) {
        dsd_frame_sync_p25p1_read_decision(&s_tune_decision);
    }
    return &s_tune_decision;
}

/**
 * @brief Whether an FDMA P25 control channel should come up on CQPSK.
 *
 * A P25p1 FDMA control channel carries no modulation hint of its own, so without this the
 * front end is pinned to C4FM on every tune and an LSM site can never hold the CQPSK chain
 * it just decoded on. dsd_state::p25_p1_cqpsk_learned only says 1 once a 63-bit NID BCH
 * decoded through the CQPSK path, and an explicit -mq/-mc lock still wins.
 */
static int
dsd_engine_p25_fdma_cc_wants_cqpsk(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state) {
        return 0;
    }
    /* -ma and -m4 switch every modulation on and name none, so the learned one decides. */
    if (opts->mod_qpsk == 1 && !(opts->mod_c4fm == 1 && opts->mod_gfsk == 1)) {
        return 1;
    }
    /* The decoder thread owns the learned modulation, and a tune on it has ended a chain comparison in flight by now. A
       tune off it (the P25 watchdog's) reads what the decoder published: during a comparison, the chain it leads on,
       since the other chain's frames overwrite the learned modulation in its pass. */
    const int learned = s_decoder_thread ? state->p25_p1_validated_rf_mod : dsd_engine_tune_decision()->learned;
    return (!opts->mod_cli_lock && learned == 1) ? 1 : 0;
}

/* The chain DSD_NEO_CQPSK names for a radio input: 1 for CQPSK, 0 for the FSK discriminator, -1 when it is unset or the
   input is audio, which has no such chain. The stream opens and switches families by it whatever a -m lock says. */
static int
dsd_engine_radio_cqpsk_override(const dsd_opts* opts) {
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return -1;
    }
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (!cfg) {
        dsd_neo_config_init();
        cfg = dsd_neo_get_config();
    }
    if (!cfg || !cfg->cqpsk_is_set) {
        return -1;
    }
    return cfg->cqpsk_enable ? 1 : 0;
}

/* The demodulator of a P25 control-channel tune at @p is_tdma's rate, where no scan target names one: DSD_NEO_CQPSK on a
   radio, then the operator's -m lock at either rate, then CQPSK for TDMA; for FDMA QPSK picked alone without a lock (the
   modulation control's), else the learned modulation. */
static int
dsd_engine_p25_cc_wants_cqpsk(const dsd_opts* opts, const dsd_state* state, int is_tdma) {
    const int override = dsd_engine_radio_cqpsk_override(opts);
    if (override >= 0) {
        return override;
    }
    if (is_tdma && !opts->mod_cli_lock) {
        return 1;
    }
    return dsd_engine_p25_fdma_cc_wants_cqpsk(opts, state);
}

/* The demodulator a P25 control-channel tune at @p is_tdma's rate lands: a parked trunk-scan target's own modulation
   where it names one (@p out_scan_request set), else dsd_engine_p25_cc_wants_cqpsk(). The RTL chain's request, its channel
   filter and the decoder's rf_mod on every input take this one answer, for every landing (issue #967). */
static int
dsd_engine_p25_cc_tune_cqpsk(const dsd_opts* opts, const dsd_state* state, int is_tdma, int* out_scan_request) {
    int trunk_scan_cqpsk_request = 0;
    *out_scan_request = dsd_engine_trunk_scan_active_p25_cqpsk_request(state, &trunk_scan_cqpsk_request);
    if (*out_scan_request) {
        return trunk_scan_cqpsk_request ? 1 : 0;
    }
    return dsd_engine_p25_cc_wants_cqpsk(opts, state, is_tdma);
}

/* The decoder's rf_mod for a P25 landing whose chain is CQPSK or not (@p cqpsk): an explicit -mg lock keeps the GFSK
   slicer the operator chose (2), as frame sync does; the boolean picks the RTL chain only. */
static int
dsd_engine_p25_cc_decoder_rf_mod(const dsd_opts* opts, int cqpsk) {
    if (opts->mod_cli_lock && opts->mod_gfsk && !opts->mod_c4fm && !opts->mod_qpsk) {
        return 2;
    }
    return cqpsk ? 1 : 0;
}

int
dsd_engine_p25_override_rf_mod(const dsd_opts* opts, int* out_cqpsk) {
    const int override = dsd_engine_radio_cqpsk_override(opts);
    if (out_cqpsk) {
        *out_cqpsk = override;
    }
    return override >= 0 ? dsd_engine_p25_cc_decoder_rf_mod(opts, override) : -1;
}

/* The output rate a P25 control-channel tune's decoder timing is for. An RTL retune still in flight (PENDING)
   lands later on the demod thread, and its output rate with it (the CQPSK chain and the FSK discriminator can run
   different rates): the rate the digital family lands at for the chain this tune asks (@p cqpsk) is the one, not the
   rate the previous chain runs now. A completed tune, and other inputs, run the rate in force. */
static int
dsd_engine_p25_cc_landing_rate(const dsd_opts* opts, const dsd_state* state, dsd_trunk_tune_result result, int sym_rate,
                               int cqpsk, int cqpsk_explicit) {
#ifdef USE_RADIO
    if (result == DSD_TRUNK_TUNE_RESULT_PENDING && opts->audio_in_type == AUDIO_IN_RTL) {
        const unsigned int landing_hz =
            rtl_stream_output_rate_for_family(DSD_RX_FAMILY_DIGITAL, cqpsk ? 1 : 0, sym_rate, cqpsk_explicit ? 1 : 0);
        if (landing_hz > 0U) {
            return (int)landing_hz;
        }
    }
#else
    (void)result;
    (void)sym_rate;
    (void)cqpsk;
    (void)cqpsk_explicit;
#endif
    return dsd_engine_current_demod_rate(opts, state);
}

static void DSD_ATTR_USED
dsd_engine_apply_cc_symbol_timing(const dsd_opts* opts, dsd_state* state, dsd_trunk_tune_result tune_result) {
    // Skipping is safe for the other protocols rather than merely harmless: DMR and NXDN96 are
    // already parked at 4800 sym/s with the four-level profile, and NXDN48/EDACS carry rates
    // this function cannot express at all. The nxdn48-conventional and nxdn48-trunk scan targets
    // rely on that skip: the coordinator seeds their 2400 sym/s timing, and the front end gets the matching
    // 6.25 kHz chain from dsd_engine_gfsk_cc_symbol_rate().
    if (!opts || !state || !dsd_engine_cc_return_has_p25_rate(state) || !dsd_engine_cc_is_p25(opts, state)) {
        return;
    }
    const int is_tdma = dsd_trunk_tuning_p25_cc_lands_tdma(opts, state);
    const int sym_rate = is_tdma ? 6000 : 4800;
    /* A return that retuned nothing keeps the carrier, and only a chain this moves withdraws its P25 proof. */
    const dsd_frame_sync_chain before = {state->rf_mod, state->sps_hunt_idx, -1};
    /* A return is timed and demodulated as its nested tune was: for the output rate an RTL retune still in flight lands
       on (not the voice channel's chain still running), and with the chain that tune asked, so the decoder and the RTL
       chain agree. */
    int has_scan_request = 0;
    const int landing_cqpsk = dsd_engine_p25_cc_tune_cqpsk(opts, state, is_tdma, &has_scan_request);
    const int demod_rate =
        dsd_engine_p25_cc_landing_rate(opts, state, tune_result, sym_rate, landing_cqpsk, has_scan_request);
    const int sps = dsd_opts_compute_sps_rate(opts, sym_rate, demod_rate);
    dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), sym_rate);
    state->rf_mod = dsd_engine_p25_cc_decoder_rf_mod(opts, landing_cqpsk);
    dsd_engine_select_p25_sps_profile(state, is_tdma);
    const dsd_frame_sync_chain after = {state->rf_mod, state->sps_hunt_idx, -1};
    dsd_frame_sync_note_chain_change(before, after);
}

/* The DMR calls of a carrier the receiver left: their decryption (DSD_DMR_LEAVE_DECRYPTION) or privacy
   (DSD_DMR_LEAVE_PRIVACY) goes, and each slot's voice is held until its next call says whether it is encrypted. */
static void
dsd_engine_dmr_leave_now(dsd_state* state, unsigned int what) {
    if (what & DSD_DMR_LEAVE_PRIVACY) {
        dmr_forget_call_privacy(state);
    } else {
        dmr_forget_call_decryption(state);
    }
    dmr_enc_class_hold(state);
}

/* The decoder thread writes those fields in its frames and in the no-carrier pass, outside the P25 SM tick guard, so a
   tune off it (the P25 watchdog's, which holds the guard) only asks for them (dsd_state::dmr_leave_pending), and the
   decoder thread applies the request before its next frame (dsd_engine_apply_dmr_leave()), as it applies the received
   identity's drop. A tune a frame's handler makes runs inside that frame, on the decoder thread, and leaves at once. */
static void
dsd_engine_dmr_leave(dsd_state* state, unsigned int what) {
    if (!s_decoder_thread && !state->frame_dispatch_active) {
        state->dmr_leave_pending = (uint8_t)(state->dmr_leave_pending | what);
        return;
    }
    dsd_engine_dmr_leave_now(state, what);
}

/* A move a tune still in flight would make (issue #834): the DMR leave waits for its request
   (dsd_state::dmr_leave_request), so a tune that fails, and leaves the receiver where it was, takes nothing from the
   calls there. One with no request ID to follow, or while another such leave still waits (either may land), leaves
   now. */
static void
dsd_engine_dmr_leave_after(dsd_state* state, uint64_t request_id) {
    if (request_id == 0U || state->dmr_leave_request != 0U) {
        dsd_engine_dmr_leave(state, DSD_DMR_LEAVE_DECRYPTION);
    }
    state->dmr_leave_request = request_id;
}

int
dsd_engine_apply_dmr_leave(dsd_state* state) {
    if (!state) {
        return 0;
    }
    unsigned int what = state->dmr_leave_pending;
    if (state->dmr_leave_request != 0U) {
        const dsd_trunk_tune_result result = dsd_trunk_tuning_request_status(state->dmr_leave_request, NULL);
        if (result != DSD_TRUNK_TUNE_RESULT_PENDING) {
            state->dmr_leave_request = 0U;
            what |= result == DSD_TRUNK_TUNE_RESULT_OK ? DSD_DMR_LEAVE_DECRYPTION : 0U;
        }
    }
    if (what == 0U) {
        return 0;
    }
    state->dmr_leave_pending = 0U;
    dsd_engine_dmr_leave_now(state, what);
    return 1;
}

void
dsd_engine_release_tuned_call_state(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    // A conventional NFM call ends first (dsd_engine_end_calls(), issue #637), before the release commits its row and
    // the next target's state replaces it. The state machine is leaving this voice channel by decision, not because
    // the carrier went away, so nothing that follows on the control channel may be read as this transmission
    // resuming. Spelled out rather than left to the default: the counterpart cleanup in
    // no_carrier_clear_voice_tune_state() is reached only from noCarrier() and does classify its ends as sync loss,
    // and the two must differ deliberately.
    dsd_engine_end_calls(opts, state, dsd_decode_now_mono_s(), DSD_CALL_END_EXPLICIT, 0);
    (void)dsd_recent_activity_clear_all(state);
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc));

    dmr_reset_blocks(opts, state);

    // The DMR heal stash mirrors the payload crypto being cleared below; hopping back to the
    // control channel leaves nothing the stash could legitimately be restored onto. The live
    // service options and the classification they establish belong to the channel being left;
    // a stale privacy bit here would mute the opening bursts of the next tuned call until its
    // first LC decodes. Nor does the next call key from the left calls' talkgroups. Until each slot's next call says
    // whether it is encrypted, by its LC or PI header, its voice is held (dmr_enc_class_hold()). A release whose caller
    // judges the move itself (dsd_trunk_tuning_caller_judges(): a trunk-scan forced advance, whose park judges it, and
    // a carrier boundary) leaves both to that caller, so the move is judged once. Off the decoder thread (the P25
    // watchdog's return) both wait for the decoder thread's next frame (dsd_engine_dmr_leave()).
    if (!dsd_trunk_tuning_caller_judges()) {
        dsd_engine_dmr_leave(state, DSD_DMR_LEAVE_PRIVACY);
    }
    state->payload_algid = 0;
    state->payload_algidR = 0;
    state->payload_keyid = 0;
    state->payload_keyidR = 0;
    state->payload_mi = 0;
    state->payload_miR = 0;
    state->payload_miP = 0;
    state->payload_miN = 0;
    dsd_nxdn_session_end(state);
    state->nxdn_payload_mi = 0;
    state->nxdn_iv_on_air = 0U;
    state->p25_vc_freq[0] = 0;
    state->p25_vc_freq[1] = 0;
    DSD_MEMSET(state->p25_conventional_grant_freq, 0, sizeof(state->p25_conventional_grant_freq));
    DSD_MEMSET(state->p25_conventional_grant_target, 0, sizeof(state->p25_conventional_grant_target));
    state->trunk_vc_freq[0] = 0;
    state->trunk_vc_freq[1] = 0;
    state->p25_p2_audio_allowed[0] = 0;
    state->p25_p2_audio_allowed[1] = 0;
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_UNKNOWN;
    state->p25_crypto_state[1] = DSD_P25_CRYPTO_UNKNOWN;
    DSD_MEMSET(&state->p25_p1_crypto_conflict, 0, sizeof(state->p25_p1_crypto_conflict));
    DSD_MEMSET(state->p25_p2_rekey, 0, sizeof(state->p25_p2_rekey));
    state->p25_p2_active_slot = -1;
    state->last_vc_sync_time = 0;
    state->last_vc_sync_time_m = 0.0;
    opts->trunk_is_tuned = 0;
}

#ifdef USE_RADIO
typedef struct {
    int active;
    /* The front end runs the analog monitor output (rtl_stream_get_analog_profile()). */
    int analog_monitor;
    int rf_mod;
    int p25_vc_cqpsk_override;
    int rtl_cqpsk_enable;
    int rtl_symbol_rate_hz;
    int rtl_symbol_levels;
    int rtl_channel_profile;
    int rtl_ted_sps;
} dsd_engine_rtl_profile_snapshot;

/* The tenths of a dB a manual gain (@p gain_db above 0, in whole dB) asks the tuner for, held at INT_MAX (the tuner's
   top step) past what int tenths hold. */
static int
dsd_engine_trunk_scan_manual_gain_tenth_db(int gain_db) {
    return gain_db > INT_MAX / 10 ? INT_MAX : gain_db * 10;
}

static rtl_stream_retune_gain_profile
dsd_engine_trunk_scan_gain_profile(const dsd_opts* opts, const dsd_state* state) {
    rtl_stream_retune_gain_profile profile;
    DSD_MEMSET(&profile, 0, sizeof(profile));
    /* A paused scan sets no gain per retune: the configured gain is in force, as outside a scan (issue #671). */
    if (!dsd_trunk_scan_owns_tuner(opts, state) || dsd_engine_trunk_scan_target_count(state) == 0) {
        return profile;
    }

    profile.tuner_gain_is_set = 1;
    if (opts->rtl_gain_value > 0) {
        profile.tuner_gain_tenth_db = dsd_engine_trunk_scan_manual_gain_tenth_db(opts->rtl_gain_value);
        profile.tuner_gain_is_auto = 0;
        profile.tuner_autogain_is_set = 1;
        profile.tuner_autogain_on = 0;
        return profile;
    }

    profile.tuner_gain_tenth_db = 0;
    profile.tuner_gain_is_auto = 1;
    int saved_autogain = 0;
    if (dsd_engine_trunk_scan_saved_tuner_autogain(state, &saved_autogain)) {
        profile.tuner_autogain_is_set = 1;
        profile.tuner_autogain_on = saved_autogain ? 1 : 0;
    }
    return profile;
}

static void
dsd_engine_prepare_retune_profile_for_target(const dsd_opts* opts, const dsd_state* state, uint32_t target_freq_hz,
                                             int cqpsk_enable, int symbol_rate_hz, int levels, int channel_profile,
                                             int ted_sps) {
    rtl_stream_retune_gain_profile gain_profile = dsd_engine_trunk_scan_gain_profile(opts, state);
    rtl_stream_prepare_retune_profile_for_target_with_gain(target_freq_hz, cqpsk_enable, symbol_rate_hz, levels,
                                                           channel_profile, ted_sps, &gain_profile);
    if (symbol_rate_hz > 0 || cqpsk_enable >= 0) {
        /* The engine retunes with a symbol profile only for a digital channel (a typed digital row or target, a
           trunked control or voice channel): one that may take an analog family's monitor away (issue #899). An analog
           row queues none, and attaches the analog family. */
        rtl_stream_prepare_retune_digital_decode_for_target(target_freq_hz);
    }
}

static void
dsd_engine_rtl_profile_snapshot_capture(const dsd_opts* opts, const dsd_state* state,
                                        dsd_engine_rtl_profile_snapshot* snapshot) {
    if (!snapshot) {
        return;
    }
    DSD_MEMSET(snapshot, 0, sizeof(*snapshot));
    if (!opts || !state || opts->audio_in_type != AUDIO_IN_RTL) {
        return;
    }
    snapshot->active = 1;
    snapshot->analog_monitor = rtl_stream_get_analog_profile(NULL, NULL, NULL) ? 1 : 0;
    snapshot->rf_mod = state->rf_mod;
    snapshot->p25_vc_cqpsk_override = state->p25_vc_cqpsk_override;
    (void)rtl_stream_get_cqpsk_status(&snapshot->rtl_cqpsk_enable, NULL);
    (void)rtl_stream_get_symbol_profile_full(&snapshot->rtl_symbol_rate_hz, &snapshot->rtl_symbol_levels,
                                             &snapshot->rtl_channel_profile);
    snapshot->rtl_ted_sps = rtl_stream_get_ted_sps();
}

static void
dsd_engine_rtl_profile_snapshot_restore(dsd_state* state, const dsd_engine_rtl_profile_snapshot* snapshot) {
    if (!state || !snapshot || !snapshot->active) {
        return;
    }
    rtl_stream_clear_pending_retune_profile();
    state->rf_mod = snapshot->rf_mod;
    state->p25_vc_cqpsk_override = snapshot->p25_vc_cqpsk_override;
    if (snapshot->analog_monitor) {
        /* The front end was on the analog monitor (an analog scan row, issue #526) and the retune that
         * would have moved it never landed. It still runs that profile, and a symbol profile applied on
         * top of it would take the monitor output away. */
        return;
    }
    /* Queue the restore for the demod thread instead of mutating demod state
     * from this thread. */
    const int profile_valid =
        snapshot->rtl_symbol_rate_hz > 0 && (snapshot->rtl_symbol_levels == 2 || snapshot->rtl_symbol_levels == 4);
    (void)rtl_stream_request_demod_profile(
        snapshot->rtl_cqpsk_enable ? 1 : 0, profile_valid ? snapshot->rtl_symbol_rate_hz : 0,
        profile_valid ? snapshot->rtl_symbol_levels : 0, snapshot->rtl_channel_profile, snapshot->rtl_ted_sps);
}

static void
dsd_engine_prepare_p25_cc_rtl_chain(const dsd_opts* opts, dsd_state* state, long int target_freq_hz, int ted_sps) {
    const int is_tdma = dsd_trunk_tuning_p25_cc_lands_tdma(opts, state);
    int has_trunk_scan_cqpsk_request = 0;
    const int want_cqpsk = dsd_engine_p25_cc_tune_cqpsk(opts, state, is_tdma, &has_trunk_scan_cqpsk_request);
    state->rf_mod = dsd_engine_p25_cc_decoder_rf_mod(opts, want_cqpsk);
    const int sym_rate = is_tdma ? 6000 : 4800;
    const int profile = want_cqpsk ? RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK : RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
    /* Asked for outright, under DSD_NEO_CQPSK too: a request that left the chain alone would keep one an earlier target's
       own modulation put on the stream. */
    dsd_engine_prepare_retune_profile_for_target(opts, state, (uint32_t)target_freq_hz, want_cqpsk, sym_rate, 4,
                                                 profile, ted_sps);
}

/* Whether a digital retune carries the digital family, which lands it where the digital family's prediction says
 * (rtl_stream_output_rate_for_family()), after an analog scan row or target (issues #526, #583). A retune preparation
 * decides it once, and the digital family it attaches follows that one answer. Only when the
 * settings in force are no analog monitor's (a typed digital row's or target's, whatever mode the session is
 * configured for, issue #1195), and when the scan row the retune is for was timed for the digital family's landing
 * (dsd_scan_mode_take_timed_digital_family(); with @p spend the decision is taken, so a later retune no timing of the
 * row preceded decides afresh), or the front end runs the analog family now, or the work already outstanding lands a
 * family (rtl_stream_family_landing_after_pending()). The retune queued here lands after that work: an analog target's
 * retune still in flight when the operator moves on, or a width edit for it still queued, would otherwise leave its
 * symbol profile on the analog monitor, and a retune that carries the digital family still outstanding moves the
 * output rate to that family's landing, which this retune then has to land on too, as the decoder is timed for it.
 * Without a scan row (a plain -T retune, a control channel outside a scan) the stream's answer decides alone.
 *
 * The row's timing asked the stream the same question first (dsd_scan_mode_symbol_timing_rate_hz()). Only the decoder
 * thread queues receive requests and retunes, while the controller and demod threads only resolve them, so between
 * the two reads the answer can only fall from 1 to 0 (an analog retune that fails, or is refused where it lands, a
 * request retired or replaced), which the row's own decision absorbs: its retune still carries the family the decoder
 * and its TED were timed for. It cannot rise from 0 to 1 for a row's retune: the scanners prepare it straight after
 * timing the row (trunk_scan_switch_to(), channel_scan_start_row()), queueing no receive work in between, the decoder
 * thread queues analog work only for an analog row or target (its retune, and the width
 * trunk_scan_reapply_analog_width() asks again once that lands), with no row on air or at a scan's leave (app-control
 * asks for the analog monitor only when the options in force run it, and not while a command holds the scope
 * suspended), and it queues a retune that carries the digital family only as a row's or a control channel's own retune,
 * here, none of which leaves a digital row's timing behind it. */
static int
dsd_engine_retune_lands_digital_family(const dsd_opts* opts, const dsd_state* state, int spend) {
    const int timed_digital_family =
        spend ? dsd_scan_mode_take_timed_digital_family(state) : dsd_scan_mode_timed_digital_family(state);
    return !dsd_opts_is_analog_family(opts) && (timed_digital_family || rtl_stream_family_landing_after_pending());
}

/* The class part of the parked trunk-scan target's landing when the tuning layer builds its chain from it: every
 * digital target but a P25 one, whose chain follows its learned modulation (dsd_engine_prepare_p25_cc_rtl_chain()).
 * 0 with @p out zeroed otherwise, a -Y row and a plain -T retune (no coordinator) included. The class part only: it is
 * read from the target's type, which a park never rewrites, so the P25 watchdog's tunes off the decoder thread read
 * it as safely as the decoder's own (the resolved landing, rewritten at every park, is the decoder thread's). */
static int
dsd_engine_trunk_scan_symbol_landing(const dsd_state* state, dsd_trunk_scan_landing* out) {
    if (dsd_engine_trunk_scan_active_class_landing(state, out) && out->mode != DSD_SCAN_MODE_P25) {
        return 1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    return 0;
}

/* Whether the CQPSK state of the symbol profile queued for the parked trunk-scan target is the target's own choice,
 * which stands over DSD_NEO_CQPSK where a retune out of the analog family lands (issue #583), as it does on a retune
 * that stays on the digital family: a P25 target with a modulation value (c4fm, cqpsk or auto:
 * dsd_engine_trunk_scan_active_p25_cqpsk_request() answers), or any other digital target, whose landing profile
 * queues its class's CQPSK state (off for DMR, NXDN, dPMR, D-STAR, YSF and M17, on for TETRA DMO, issue #890). A P25
 * target with no modulation, a -Y row and a plain -T retune (no coordinator) land where an open of the mode would. The
 * decoder's timing decides the same from the scan scope (dsd_scan_mode_symbol_timing_rate_hz()). */
static int
dsd_engine_trunk_scan_cqpsk_explicit(const dsd_state* state) {
    int requested_cqpsk = 0;
    dsd_trunk_scan_landing landing;
    return (dsd_engine_trunk_scan_active_p25_cqpsk_request(state, &requested_cqpsk)
            || dsd_engine_trunk_scan_symbol_landing(state, &landing))
               ? 1
               : 0;
}

/*
 * A parked target's own chain (issue #890: the landing profile, dsd_trunk_scan_landing), or a plain -T GFSK control
 * channel's: its symbol rate, levels, CQPSK state and channel filter. DMR and NXDN96 run 4800 sym/s on the FSK
 * discriminator in a 12.5 kHz channel, NXDN48 and dPMR 2400 sym/s in a 6.25 kHz one, D-STAR 4800 sym/s over two levels
 * in 6.25 kHz, YSF and M17 4800 sym/s in 12.5 kHz, and TETRA DMO 18000 sym/s on the CQPSK chain with its own filter.
 * dsd_rtl_channel_profile_for() owns the rate-to-filter mapping, so the front end and the SPS hunt cannot drift apart
 * on which filter a rate wants.
 *
 * The TED is the front end's own timing, at the complex rate the discriminator runs at (issue #806), not at the
 * decoder's output rate: the digital family a retune lands, or digital_resample, resamples only the output, and a TED
 * for that rate would pair the wrong samples per symbol with the complex rate. The value is advisory: the stream
 * times every profile for the complex rate it lands at (rtl_stream_landing_ted_sps()). It is kept
 * so the queued request names the timing the landing runs, which the engine's retune tests check without a stream.
 */
static void
dsd_engine_prepare_landing_rtl_chain(const dsd_opts* opts, const dsd_state* state, long int target_freq_hz, int ted_sps,
                                     const dsd_trunk_scan_landing* landing) {
    int retune_ted_sps = ted_sps;
    const int complex_rate_hz = rtl_stream_get_complex_rate_hz();
    if (state->rtl_ctx && complex_rate_hz > 0) {
        retune_ted_sps = dsd_opts_compute_sps_rate(opts, landing->symbol_rate_hz, complex_rate_hz);
    }
    dsd_engine_prepare_retune_profile_for_target(opts, state, (uint32_t)target_freq_hz, landing->cqpsk ? 1 : 0,
                                                 landing->symbol_rate_hz, landing->levels, landing->channel_profile,
                                                 retune_ted_sps);
}

/*
 * The chain a symbol retune lands that is no P25 one, or 0 when this is not one.
 *
 * Under trunk scan the coordinator's landing profile for its parked target is authoritative (issue #890). The symbol
 * rate, levels, CQPSK state and channel filter belong to the target's class, not to the modulation lock, which keeps
 * owning symbol slicing through rf_mod and is left alone here. Deriving the chain from rf_mod == 2 instead loses every
 * GFSK target whose modulation column is empty under a global -mc/-mq lock, because the coordinator then leaves rf_mod
 * at the locked value: the retune falls through to re-queuing whatever chain the previous target left on the front end
 * -- after an nxdn48-conventional dwell, a 2400 sym/s 6.25 kHz chain on a 12.5 kHz channel -- and a locked SPS hunt
 * never re-applies over it, since it only rotates among equal-timing profiles. It loses every class with no GFSK too
 * (YSF, M17, dPMR on C4FM, TETRA on QPSK), which would otherwise keep the previous target's chain. Outside trunk scan
 * the coordinator answers nothing and the rf_mod gate keeps plain -T GFSK retunes on the 4800 sym/s four-level chain.
 */
static int
dsd_engine_symbol_cc_landing(const dsd_opts* opts, const dsd_state* state, dsd_trunk_scan_landing* out) {
    if (dsd_engine_trunk_scan_symbol_landing(state, out)) {
        return 1;
    }
    if (!state || state->rf_mod != 2) {
        return 0;
    }
    out->symbol_rate_hz = 4800;
    out->levels = 4;
    out->rf_mod = 2;
    out->channel_profile = dsd_rtl_channel_profile_for(opts, 4800, 4, 2);
    return 1;
}

static void
dsd_engine_prepare_current_cc_rtl_chain(const dsd_opts* opts, const dsd_state* state, long int target_freq_hz,
                                        int ted_sps) {
    if (ted_sps > 0) {
        int symbol_rate_hz = 0;
        int levels = 0;
        int channel_profile = RTL_STREAM_CHANNEL_PROFILE_WIDE;
        (void)rtl_stream_get_symbol_profile_full(&symbol_rate_hz, &levels, &channel_profile);
        dsd_engine_prepare_retune_profile_for_target(opts, state, (uint32_t)target_freq_hz, -1, symbol_rate_hz, levels,
                                                     channel_profile, ted_sps);
    } else {
        rtl_stream_clear_pending_retune_profile();
    }
}

/* An analog scan row (issue #526): the analog monitor, the row's demodulator and its width (0 = the
 * kind's default), bound to the target with the scan's gain profile and no symbol profile. Returns -1
 * when the front end refuses the width at the rate it runs.
 *
 * A width the published DSP rate cannot fit -- the row's own, or the configured width of its kind a row without one
 * runs, the AM default included (dsd_engine_scan_held_width_hz()) -- was named when the scan started, or when that rate
 * or the configured width last changed (dsd_engine_scan_warn_analog_width() checks it against the same rate), together
 * with the fact that the row is skipped at every visit, so it is refused here without calling into the stream, whose
 * refusal log a valid row's request would re-arm and repeat at every rotation; the trunk-scan coordinator stays quiet
 * about the failed visit for the same reason. So is any held width while DSD_NEO_CHANNEL_LPF=0 turns the channel filter
 * off, which the stream refuses at every rate and the same warning names. Any other refusal is the stream's to log. */
static int
dsd_engine_prepare_scan_analog_profile(const dsd_opts* opts, const dsd_state* state, long int freq) {
    const int width_hz = dsd_opts_analog_width_hz(opts);
    const int held_hz = dsd_engine_scan_held_width_hz(opts->analog_demod, width_hz);
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    if (held_hz > 0 && rate_hz > 0
        && (dsd_engine_scan_channel_lpf_forced_off()
            || dsd_analog_width_check(opts->analog_demod, held_hz, rate_hz, NULL, 0U) != 0)) {
        return -1;
    }
    dsd_engine_prepare_retune_profile_for_target(opts, state, (uint32_t)freq, -1, 0, 4, RTL_STREAM_CHANNEL_PROFILE_WIDE,
                                                 0);
    const rtl_stream_retune_analog_profile analog = {DSD_RX_FAMILY_ANALOG, opts->analog_demod, width_hz, 0};
    return rtl_stream_prepare_retune_analog_profile_for_target((uint32_t)freq, &analog);
}

/* A digital tune after an analog scan row (a -Y row, a conventional or trunked target, a return to a control
 * channel): the symbol profile already queued for the target lands on the digital family, which also retires any live
 * request queued before it (a width edit for the analog target). It is attached when the retune carries that family
 * (@p lands_digital_family, the preparation's dsd_engine_retune_lands_digital_family(): the row was timed for that
 * landing, or the front end runs the analog family or outstanding work lands a family); a digital-only session never
 * does, so it retunes as it always has. It says whether the profile's CQPSK state is the target's own choice, which
 * the stream then lands over DSD_NEO_CQPSK (issue #583): a trunk-scan target's (dsd_engine_trunk_scan_cqpsk_explicit())
 * or, with @p row_cqpsk_explicit, the -Y row's its timing recorded (dsd_scan_mode_timed_cqpsk(): a tetra-dmo row's
 * CQPSK chain, issue #890), so a tetra-dmo row after an nfm row lands its chain whatever DSD_NEO_CQPSK says. The stream
 * ignores that for a profile that leaves the CQPSK state alone. */
static void
dsd_engine_prepare_digital_family(const dsd_state* state, long int freq, int lands_digital_family,
                                  int row_cqpsk_explicit) {
    if (!lands_digital_family) {
        return;
    }
    const int cqpsk_explicit = row_cqpsk_explicit || dsd_engine_trunk_scan_cqpsk_explicit(state);
    const rtl_stream_retune_analog_profile digital = {DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0, cqpsk_explicit};
    (void)rtl_stream_prepare_retune_analog_profile_for_target((uint32_t)freq, &digital);
}

static void
dsd_engine_prepare_cc_rtl_chain(const dsd_opts* opts, dsd_state* state, long int target_freq_hz, int ted_sps) {
    if (!opts || !state || opts->audio_in_type != AUDIO_IN_RTL) {
        return;
    }
    if (dsd_engine_is_p25_profile_retune(opts, state, ted_sps)) {
        dsd_engine_prepare_p25_cc_rtl_chain(opts, state, target_freq_hz, ted_sps);
        return;
    }
    if (ted_sps > 0) {
        dsd_trunk_scan_landing landing;
        if (dsd_engine_symbol_cc_landing(opts, state, &landing)) {
            dsd_engine_prepare_landing_rtl_chain(opts, state, target_freq_hz, ted_sps, &landing);
            return;
        }
    }
    dsd_engine_prepare_current_cc_rtl_chain(opts, state, target_freq_hz, ted_sps);
}
#endif

static void
dsd_engine_maybe_drain_audio(dsd_opts* opts, const dsd_state* state) {
#ifdef USE_RADIO
    if (opts && state && opts->audio_in_type == AUDIO_IN_RTL && opts->use_rigctl != 1 && state->rtl_ctx) {
        return;
    }
#else
    (void)state;
#endif

    /* Avoid blocking drain when invoked from SM tick context. */
    if (!p25_sm_in_tick()) {
        dsd_drain_audio_output(opts);
    }
}

/* An accepted retune: the received identity drops the access code of the carrier left (dsd_rxid_trunk_tune()). The
   record is the decoder thread's, which reads it without the guard (frontend publication), so any other thread (the P25
   watchdog's tick runs this) only requests the drop, which the decoder thread applies later. A retune the decoder
   thread makes, in a frame, a tick between frames, a frame sync release, the no-carrier pass or a command, applies
   it at once under the guard (its own hold, or one taken here): nothing the decoder publishes or notes next reads
   the carrier left's code. */
static void
dsd_engine_rxid_trunk_tune(dsd_state* state) {
    /* The carrier left's RAS evidence (dmr_ras_reset()) goes wherever the drop is applied: here when it is applied now,
       and where the decoder thread applies a request that waits. So do the frame sync's join histories, the NXDN96 lock
       and the M17 words, which the hunt reads outside the guard: off the decoder thread the tune only notes itself, and
       the frame sync forgets them at its next step (dsd_frame_sync_apply_off_thread_tunes()). */
    if (!s_decoder_thread) {
        if (dsd_rxid_request_trunk_tune(state)) {
            dmr_ras_reset(state);
        }
        dsd_frame_sync_note_off_thread_tune(dsd_engine_tune_decision());
        return;
    }
    const int take_guard = !p25_sm_tick_guard_held_by_caller();
    if (take_guard) {
        p25_sm_tick_guard_enter();
    }
    (void)dsd_rxid_request_trunk_tune(state);
    (void)dsd_rxid_apply_trunk_tune(state);
    dmr_ras_reset(state);
    dsd_state_forget_sync_join_histories(state);
    if (take_guard) {
        p25_sm_tick_guard_leave();
    }
}

static void
dsd_engine_update_vc_tune_state(dsd_opts* opts, dsd_state* state, long int freq) {
    state->p25_vc_freq[0] = state->p25_vc_freq[1] = freq;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = freq;
    opts->trunk_is_tuned = 1;
    /* The voice channel starts its symbol profile's dwell over. Without this it inherits
     * whatever the control channel had already spent hunting, so a grant can land on a
     * budget that is already at its dwell and be rotated off within symbols of the tune.
     * dsd_engine_select_p25_sps_profile() does this for the P25 retunes it handles; every
     * other system's grants -- DMR, NXDN, EDACS -- reach here and nothing else pays it
     * (#392). Voice channels only: a control-channel tune is the hunt's business, and
     * handing it a fresh dwell would keep it on a profile that is finding nothing. */
    dsd_frame_sync_sps_hunt_restart_dwell(state);
    /* Reset activity timers so noCarrier() does not immediately force a return
     * to CC before we have a chance to acquire sync on the new VC. */
    state->last_vc_sync_time = dsd_decode_time();
    state->last_vc_sync_time_m = dsd_decode_now_mono_s();
    state->last_cc_sync_time = state->last_vc_sync_time;
    state->last_cc_sync_time_m = state->last_vc_sync_time_m;
    state->p25_last_vc_tune_time = state->last_vc_sync_time;
    state->p25_last_vc_tune_time_m = state->last_vc_sync_time_m;
    /* The voice channel proves its own access code (issue #637): the control channel's, still held until the channel's
       first decode replaces it, must neither admit its traffic, nor name or split its calls, nor be remembered as its
       code (dsd_receive_carriers_note()). Under a receive filter the confirmation gates restart with it; without one
       only the published codes go, so decoding carries on as before. */
    if (dsd_receive_filters_enabled(opts)) {
        dsd_engine_forget_carrier_codes(state);
    } else {
        dsd_engine_forget_carrier_code_values(state);
    }
    state->receive_codes_fresh_freq = freq;
    /* The voice channel belongs to the control channel's system: the received identity keeps the system and drops the
       control channel's access code. */
    dsd_engine_rxid_trunk_tune(state);
}

/* Send the demodulator and passband a rigctl peer is asked for under the settings in force (issues #526, #621), which
 * one rule decides: dsd_rigctl_passband_of(), keyed on the analog demodulator in force. On audio input (a PCM, UDP or
 * TCP source) the peer demodulates what DSD-neo hears, so while the analog monitor runs it is asked for that monitor's
 * demodulator at the row's own width (in the options of the row being tuned, dsd_engine_scan_tuning_row_options(), or
 * of the row on air for a live edit, dsd_scan_mode_row_options()), else at the configured width of that kind -- the
 * in-force width, which a scan installs per row -- else for AM at the 6 kHz default and for FM at -B, else at the
 * peer's own passband (0). A width (own, configured or the AM default) is a strict request: a peer that refuses it
 * fails the tune, and the scanner moves on as for any row it cannot tune. A width or -B on the monitor is a passband
 * this client sets, sent through SetScanRowModulation(), which reads the peer's own passband first so a later return to
 * it sends the passband read (dsd_rigctl_passband_sets_passband()). Anything else -- a digital mode, a symbol or null
 * input -- asks for FM at -B and stays best-effort, as -B always has been, unless a refusal leaves the peer on an am
 * row's AM, or on a demodulator not known; without -B that is the peer's own passband (0), sent only to undo an AM row
 * or a passband this client set, which returns the peer to FM at the passband it had before (SetModulationKind()). On
 * an RTL-family input DSD-neo demodulates the I/Q itself and the peer only follows the frequency, so it is asked for FM
 * at -B, best-effort, whatever the row runs and whatever the peer runs. A passband this client sets goes through the
 * capturing call, and so does -B on a digital mode of audio input, which the peer's FM passband is heard through
 * (dsd_rigctl_passband_captures()); anything else as a plain request. With @p session
 * (dsd_channel_modes_rigctl_request_is_session()) the passband is the session's, not a scan row's, and so is the
 * reading of the peer's own taken for it: a return to the peer's own retires it (RigctlMarkSessionPassband()), where a
 * scan row's lasts the scan. */
static bool
dsd_engine_rigctl_send_passband(const dsd_opts* opts, const dsd_rigctl_passband* passband, int session) {
    if (!dsd_rigctl_passband_captures(opts, passband)) {
        return SetModulationKind(opts->rigctl_sockfd, passband->kind, passband->bandwidth_hz);
    }
    const bool ok = SetScanRowModulation(opts->rigctl_sockfd, passband->kind, passband->bandwidth_hz);
    if (session) {
        RigctlMarkSessionPassband(opts->rigctl_sockfd, passband->kind);
    }
    return ok;
}

static void
dsd_engine_rigctl_note_refusal(const dsd_rigctl_passband* passband) {
    DSD_DIAG_FPRINTF(stderr, "Rigctl %s modulation update failed for bandwidth %d.\n",
                     dsd_analog_demod_label(passband->kind), passband->bandwidth_hz);
}

/* A passband this client sets goes through SetScanRowModulation(), which first reads the peer's own passband so that
 * the FM undo and the scan's leave can send it back. A refused width fails the tune. Any other request, -B on the FM
 * monitor included, is best-effort, as -B always was, unless the peer demodulates audio input and is not known to run
 * the demodulator asked for (still on the AM an am row put it on, or on either after a lost reply,
 * CachedModulationKind()): the row would then be heard through the wrong one, so that tune fails too. On an RTL-family
 * input DSD-neo demodulates the I/Q, and what the peer runs is never heard, so no refusal fails the tune there. A tune
 * that sets a passband is a scan row's (a trunk grant runs a digital mode and sets none), whose reading lasts the scan.
 * One that follows with -B on audio input is captured too (issue #621): a scan row's under a trunk scan or a typed -Y
 * list, else a trunk grant's on a plain session, the session's, whose reading a return to the peer's own retires
 * (dsd_channel_modes_rigctl_request_is_session(), which tells a typed list's first row, tuned before its scope is
 * entered, from the configuration). */
static int
dsd_engine_tune_rigctl_modulation(const dsd_opts* opts, const dsd_state* state) {
    const dsd_rigctl_passband passband = dsd_rigctl_passband_of(opts, dsd_engine_scan_tuning_row_options(opts, state));
    const int session =
        dsd_rigctl_passband_sets_passband(&passband) ? 0 : dsd_channel_modes_rigctl_request_is_session(opts, state);
    if (dsd_engine_rigctl_send_passband(opts, &passband, session)) {
        return 1;
    }
    dsd_engine_rigctl_note_refusal(&passband);
    if (dsd_rigctl_passband_is_width(&passband)) {
        return 0;
    }
    return opts->audio_in_type == AUDIO_IN_RTL || CachedModulationKind(opts->rigctl_sockfd) == passband.kind;
}

int
dsd_engine_scan_rigctl_apply_modulation(const dsd_opts* opts, const dsd_state* state) {
    if (!state || !dsd_opts_rigctl_peer_demodulates(opts)) {
        return -1;
    }
    /* Unlike a tune's best-effort -B (dsd_engine_tune_rigctl_modulation()), a live edit names what the peer is to run
       now, the -B or peer's own passband a row goes back to included: a refusal of any request fails it, so the edit
       goes back rather than read as applied while the peer keeps the passband it had. The row is the one whose scope
       is in force, the edit's, not a -Y tune staged since, which a failed tune can leave naming another row. Whether
       the request is the session's is told as at every rigctl leg (issue #621): off a trunk scan with no scan scope,
       unless a typed -Y list is configured, whose first row is tuned before its scope is entered. */
    const dsd_rigctl_passband passband = dsd_rigctl_passband_of(opts, dsd_scan_mode_row_options(state));
    const bool ok =
        dsd_engine_rigctl_send_passband(opts, &passband, dsd_channel_modes_rigctl_request_is_session(opts, state));
    if (!ok) {
        dsd_engine_rigctl_note_refusal(&passband);
    }
    return ok ? 1 : 0;
}

void
dsd_engine_scan_rigctl_restore(const dsd_opts* opts, const dsd_state* state) {
    if (!dsd_opts_rigctl_live(opts)) {
        return;
    }
    const dsd_rigctl_passband passband = dsd_rigctl_passband_of(opts, dsd_engine_scan_tuning_row_options(opts, state));
    /* A passband this client sets, or -B on a digital mode of audio input (issue #621): the restore keeps the reading
       of the peer's own taken for it, so the session's later return sends that back. */
    if (!RestoreScanModulation(opts->rigctl_sockfd, passband.kind, passband.bandwidth_hz,
                               dsd_rigctl_passband_captures(opts, &passband) != 0)) {
        DSD_DIAG_FPRINTF(stderr, "Rigctl %s modulation restore failed for bandwidth %d.\n",
                         dsd_analog_demod_label(passband.kind), passband.bandwidth_hz);
    }
}

void
dsd_engine_rigctl_ask_session_passband(const dsd_opts* opts, const dsd_state* state) {
    if (!dsd_opts_rigctl_peer_demodulates(opts)) {
        return;
    }
    /* Only a width: -B and the peer's own passband are what a session asked nothing of always ran, and a tune asks for
       them as before. */
    const dsd_rigctl_passband passband = dsd_rigctl_passband_of(opts, NULL);
    if (!dsd_rigctl_passband_is_width(&passband)) {
        return;
    }
    /* The session's unless a trunk scan or a typed -Y list is configured, whose rows ask for their own: at start no
       scan holds a scope yet, so the typed list is told from its configuration; the untyped list's requests are the
       session's, as the legacy leg's are. */
    if (!dsd_engine_rigctl_send_passband(opts, &passband, dsd_channel_modes_rigctl_request_is_session(opts, state))) {
        dsd_engine_rigctl_note_refusal(&passband);
    }
}

/* The rigctl leg of a tune: the modulation request, then the input's mark into @p mark (issue #834), then the
 * frequency. A tune that fails leaves the row on air where it was, so what the modulation request changed on the peer
 * is put back (RevertModulation()): an am row's AM accepted before its frequency was refused, or the switch to AM that
 * read the peer's own AM passband before the am row's width was refused, would otherwise have the row still on air
 * heard through AM, and an nfm row's own passband accepted before its frequency was refused, through that passband
 * (issue #526). */
static int
dsd_engine_tune_rigctl(const dsd_opts* opts, const dsd_state* state, long int freq, dsd_input_cut* mark) {
    const dsd_rigctl_modulation before = CachedModulation(opts->rigctl_sockfd);
    if (dsd_engine_tune_rigctl_modulation(opts, state)) {
        /* Immediately before the frequency is sent: the peer may move and send new audio before it answers, and was on
           the old frequency while it answered the modulation request. */
        dsd_input_backlog_mark(mark);
        if (SetFreq(opts->rigctl_sockfd, freq)) {
            return 1;
        }
        DSD_DIAG_FPRINTF(stderr, "Rigctl frequency update failed for %ld Hz.\n", freq);
    }
    if (!RevertModulation(opts->rigctl_sockfd, before)) {
        DSD_DIAG_FPRINTF(stderr, "Rigctl modulation could not be put back after the failed tune.\n");
    }
    return 0;
}

static int
dsd_engine_conventional_scan_active(const dsd_opts* opts) {
    return opts->scanner_mode == 1 && opts->trunk_scan_enabled != 1;
}

#ifdef USE_RADIO
static dsd_trunk_tune_result
dsd_engine_tune_rtl(dsd_opts* opts, dsd_state* state, long int freq, uint64_t request_id) {
    if (!state->rtl_ctx) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    const int rc = request_id != 0U ? rtl_stream_tune_tagged(state->rtl_ctx, (uint32_t)freq, request_id)
                                    : rtl_stream_tune(state->rtl_ctx, (uint32_t)freq);
    if (rc == RTL_STREAM_TUNE_OK || rc == RTL_STREAM_TUNE_TIMEOUT || s_backend_rigctl_moved) {
        /* This tune now decides where the receiver goes, not a manual tune still pending (issue #671). It is an owner's
           own: after a RadioReference import that turned trunking on, its continuation (issue #803). A refusal or a
           deferral with no rigctl leg having moved decides nothing about where the receiver goes, so a tune still
           pending stands (issue #644); once the rigctl leg moved, it no longer does. */
        dsd_engine_manual_tune_owner_takes_over();
        dsd_engine_manual_tune_supersede(state);
    }
    if (rc == RTL_STREAM_TUNE_OK) {
        uint32_t applied = 0U;
        opts->rtlsdr_center_freq =
            (rtl_stream_get_last_applied_freq(&applied) == 0 && applied != 0U) ? applied : (uint32_t)freq;
        return DSD_TRUNK_TUNE_RESULT_OK;
    }
    if (rc == RTL_STREAM_TUNE_DEFERRED) {
        return DSD_TRUNK_TUNE_RESULT_DEFERRED;
    }
    if (rc == RTL_STREAM_TUNE_TIMEOUT) {
        /* The controller still owns the request after the bounded wait.
         * Tagged calls publish their terminal result asynchronously. */
        opts->rtlsdr_center_freq = (uint32_t)freq;
        return DSD_TRUNK_TUNE_RESULT_PENDING;
    }
    /* The receiver stays where the controller last applied: a target a timed-out tune cached, which this request may
       have coalesced over, was never reached (issue #671). */
    uint32_t applied = 0U;
    if (rtl_stream_get_last_applied_freq(&applied) == 0 && applied != 0U) {
        opts->rtlsdr_center_freq = applied;
    }
    return DSD_TRUNK_TUNE_RESULT_FAILED;
}
#endif

/* What a tune of an input with fixed tuning (dsd_opts_input_has_fixed_tuning()) comes to: an I/Q replay plays the
   tuning its capture recorded and defers every other retune, as its stream always has, so the trunking machines retry
   it as any deferral (issue #575); the program sending an I/Q stream picks the channel, so a tune of it fails, since
   none will ever land (issue #743). */
static dsd_trunk_tune_result
engine_fixed_tuning_result(const dsd_opts* opts) {
    return dsd_opts_input_is_iq_replay(opts) ? DSD_TRUNK_TUNE_RESULT_DEFERRED : DSD_TRUNK_TUNE_RESULT_FAILED;
}

/* When the last fixed-tuning refusal was logged, on the real-time clock: the machines retry at their own pace. The
   decoder thread and the P25 watchdog both refuse, so the stamp is claimed by compare-exchange and one of them logs. */
static dsd_atomic_u64 s_fixed_tuning_notice_ms;

/* Each public tune entry refuses an input with fixed tuning before anything changes: no request is begun, nothing is
   snapshotted, prepared or drained, and no backend is asked. A rigctl peer beside the replay or stream would otherwise
   take the tune and move a radio the session does not hear (issue #743 B12). Logged at most once a second. */
static dsd_trunk_tune_result
engine_fixed_tuning_refusal(const dsd_opts* opts) {
    const uint64_t now_ms = dsd_realtime_mono_ms();
    uint64_t last_ms = dsd_atomic_u64_load_relaxed(&s_fixed_tuning_notice_ms);
    if ((last_ms == 0U || now_ms - last_ms >= 1000U)
        && dsd_atomic_u64_compare_exchange_relaxed(&s_fixed_tuning_notice_ms, &last_ms, now_ms)) {
        if (dsd_opts_input_is_iq_replay(opts)) {
            DSD_DIAG_FPRINTF(stderr, "%s", "NOTICE: Retune ignored during IQ replay.\n");
        } else {
            const dsd_fixed_stream_words* words = dsd_opts_fixed_stream_words(opts);
            DSD_DIAG_FPRINTF(stderr, "NOTICE: Retune ignored on the %s: %s picks the channel.\n", words->name,
                             words->picker);
        }
    }
    return engine_fixed_tuning_result(opts);
}

#ifdef USE_RADIO
/* RigctlFrequencyMoves() as the last RTL landing of a rigctl tune read it (dsd_engine_rtl_landing_peer_moved()). */
static dsd_atomic_u64 s_rtl_landing_peer_moves;

/* Whether the rigctl peer may have moved since the last RTL landing of a rigctl tune: this tune's request went out
 * (the peer was last confirmed elsewhere, @p sent_before_hz), or any leg sent one since the last landing (a manual
 * tune, the legacy direct return to the control channel, a scan step), which RigctlFrequencyMoves() counts even when
 * it went away and came back to this frequency. The landing then flushes the stream's output and starts its filters
 * over, whatever the stream's own records say. */
static int
dsd_engine_rtl_landing_peer_moved(uint32_t sent_before_hz, uint32_t freq_hz) {
    const uint64_t moves = RigctlFrequencyMoves();
    const uint64_t at_last_landing = dsd_atomic_u64_load_relaxed(&s_rtl_landing_peer_moves);
    dsd_atomic_u64_store_relaxed(&s_rtl_landing_peer_moves, moves);
    return sent_before_hz == 0U || sent_before_hz != freq_hz || moves != at_last_landing;
}
#endif

static dsd_trunk_tune_result
dsd_engine_tune_with_backend(dsd_opts* opts, dsd_state* state, long int freq, uint64_t request_id) {
    /* Nothing has moved yet: a refusal below must not report the last tune's rigctl move as this one's. */
    s_backend_rigctl_moved = 0;
    /* The entries refuse it first; no later entry may reach a rigctl peer beside a replay or stream either. */
    if (dsd_opts_input_has_fixed_tuning(opts)) {
        return engine_fixed_tuning_result(opts);
    }
    /* Every backend below carries the frequency as uint32_t; one past it (possible where long is 64-bit) would wrap to
       an unrelated channel, so the tune fails instead. The callers have already refused freq <= 0. */
#if LONG_MAX > UINT32_MAX
    if (freq > (long)UINT32_MAX) {
        DSD_DIAG_FPRINTF(stderr, "Trunk tune to %ld Hz refused: past the tuner limit of 4294967295 Hz.\n", freq);
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
#endif
    const int conventional_scan = dsd_engine_conventional_scan_active(opts);
    if (opts->use_rigctl == 1) {
        const uint32_t sent_before_hz = dsd_engine_rigctl_peer_before_tune(opts);
        dsd_input_cut mark;
        if (!dsd_engine_tune_rigctl(opts, state, freq, &mark)) {
            /* Unknown (0) when the peer may have moved: the next tune counts as a move. */
            opts->rigctl_sent_freq_hz = RigctlConfirmedFreq(opts->rigctl_sockfd);
            return DSD_TRUNK_TUNE_RESULT_FAILED;
        }
        s_backend_rigctl_moved = 1;
        opts->rtlsdr_center_freq = (uint32_t)freq;
        opts->rigctl_sent_freq_hz = (uint32_t)freq;
#ifdef USE_RADIO
        if (opts->audio_in_type == AUDIO_IN_RTL && !conventional_scan) {
            rtl_stream_apply_pending_retune_profile_for_target(
                (uint32_t)freq, dsd_engine_rtl_landing_peer_moved(sent_before_hz, (uint32_t)freq));
        }
#endif
        if (!conventional_scan || opts->audio_in_type != AUDIO_IN_RTL) {
            /* No RTL leg follows, so no stream flush says the radio moved. */
            dsd_engine_note_rigctl_retune(opts, state, sent_before_hz, freq, &mark);
            return DSD_TRUNK_TUNE_RESULT_OK;
        }
    }
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
#ifdef USE_RADIO
    return dsd_engine_tune_rtl(opts, state, freq, request_id);
#else
    (void)state;
    (void)request_id;
    return DSD_TRUNK_TUNE_RESULT_FAILED;
#endif
}

/* A P25p1 chain comparison as a tune found it (dsd_frame_sync_p25p1_mod_compare_end_for_tune() ends it on the leading
 * chain before the tune reads the modulation). A tune that fails or is deferred moves nothing, so it puts the
 * comparison back as it was, on the chain its pass was reading, together with the front end's profile.
 *
 * The comparison is the decoder thread's, which runs it in the hunt outside the tick guard. A tune off that thread (the
 * P25 watchdog's) leaves it alone: it puts the decoder's modulation on the chain its one read of the published decision
 * leads on (dsd_engine_tune_decision()), as the end would, and an accepted tune notes that read for the decoder thread,
 * which reconciles it (dsd_frame_sync_apply_off_thread_tunes()). A tune on the decoder thread reconciles the notices
 * still pending before it reads anything. */
typedef struct {
    dsd_p25p1_mod_compare compare;
    int probe_active;
    int validated_rf_mod;
    uint32_t validated_symbolcnt;
    int rf_mod;
    int off_thread; /* the tune runs off the decoder thread: the comparison was left alone */
    int set_rf_mod; /* off it, the tune put the decoder's modulation on the leading chain */
} dsd_engine_p25p1_compare_snapshot;

static void
dsd_engine_end_p25p1_compare_for_tune(const dsd_opts* opts, dsd_state* state,
                                      dsd_engine_p25p1_compare_snapshot* snapshot) {
    snapshot->off_thread = !s_decoder_thread;
    snapshot->set_rf_mod = 0;
    if (snapshot->off_thread) {
        snapshot->compare.phase = 0;
        const dsd_p25p1_decision* decision = dsd_engine_tune_decision();
        const int leading = decision->running ? decision->learned : -1;
        if (leading >= 0 && state->p25_p2_active_slot == -1 && state->rf_mod != leading) {
            snapshot->rf_mod = state->rf_mod;
            snapshot->set_rf_mod = 1;
            state->rf_mod = leading;
        }
        return;
    }
    /* Notices an earlier off-thread tune posted are reconciled first: this tune decides on the state they leave. */
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
    snapshot->compare = state->p25_p1_mod_compare;
    snapshot->probe_active = state->p25_p1_mod_probe_active;
    snapshot->validated_rf_mod = state->p25_p1_validated_rf_mod;
    snapshot->validated_symbolcnt = state->p25_p1_validated_symbolcnt;
    snapshot->rf_mod = state->rf_mod;
    dsd_frame_sync_p25p1_mod_compare_end_for_tune(state);
}

static void
dsd_engine_restore_p25p1_compare(dsd_state* state, const dsd_engine_p25p1_compare_snapshot* snapshot) {
    if (snapshot->off_thread) {
        if (snapshot->set_rf_mod) {
            state->rf_mod = snapshot->rf_mod;
        }
        return;
    }
    if (snapshot->compare.phase == 0) {
        /* A probe the tune retired comes back with a tune that moved nothing. */
        state->p25_p1_mod_probe_active = snapshot->probe_active;
        return;
    }
    state->p25_p1_mod_compare = snapshot->compare;
    state->p25_p1_mod_probe_active = snapshot->probe_active;
    state->p25_p1_validated_rf_mod = snapshot->validated_rf_mod;
    state->p25_p1_validated_symbolcnt = snapshot->validated_symbolcnt;
    state->rf_mod = snapshot->rf_mod;
    dsd_frame_sync_p25p1_mod_compare_publish(state);
}

#ifdef USE_RADIO
static int
dsd_engine_resolve_vc_cqpsk(const dsd_state* state, int rf_mod) {
    int want_cqpsk = (rf_mod == 1) ? 1 : 0;
    if (!state || state->rf_mod != 1 || state->p25_p2_active_slot == -1) {
        return want_cqpsk;
    }
    if (state->p25_vc_cqpsk_override == 0 || state->p25_vc_cqpsk_override == 1) {
        return state->p25_vc_cqpsk_override;
    }
    if (state->p25_vc_cqpsk_pref == 1) {
        return 1;
    }
    return want_cqpsk;
}

static void
dsd_engine_prepare_vc_rtl_chain(const dsd_opts* opts, dsd_state* state, long int target_freq_hz, int ted_sps) {
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return;
    }
    if (!dsd_engine_is_p25_profile_retune(opts, state, ted_sps)) {
        rtl_stream_clear_pending_retune_profile();
        return;
    }

    int trunk_scan_cqpsk_request = 0;
    const int has_trunk_scan_cqpsk_request =
        dsd_engine_trunk_scan_active_p25_cqpsk_request(state, &trunk_scan_cqpsk_request);
    /* The target request only stands over DSD_NEO_CQPSK; VC modulation still follows the grant/profile state. */
    int want_cqpsk = dsd_engine_resolve_vc_cqpsk(state, state->rf_mod);
    const int override = has_trunk_scan_cqpsk_request ? -1 : dsd_engine_radio_cqpsk_override(opts);
    if (override >= 0) {
        /* The stream runs the chain the override names, whatever modulation the grant carries (issue #967). */
        want_cqpsk = override;
        state->rf_mod = dsd_engine_p25_override_rf_mod(opts, NULL);
    }
    const int sym_rate = (state->p25_p2_active_slot != -1) ? 6000 : 4800;
    const int profile = want_cqpsk ? RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK : RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
    /* The grant's TED is for the output rate of the channel being left, which digital_resample can run at another rate
       than the voice channel's chain. The stream times the profile for the rate it lands at
       (rtl_stream_landing_ted_sps()), as a control channel's. */
    dsd_engine_prepare_retune_profile_for_target(opts, state, (uint32_t)target_freq_hz, want_cqpsk, sym_rate, 4,
                                                 profile, ted_sps);

    /* One-shot override is consumed by this tune attempt. */
    state->p25_vc_cqpsk_override = -1;
}

static void
dsd_engine_log_queued_vc_timing(const dsd_opts* opts, const dsd_state* state, long int freq, int ted_sps) {
    if (opts->audio_in_type != AUDIO_IN_RTL || ted_sps <= 0) {
        return;
    }
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (!cfg) {
        dsd_neo_config_init();
        cfg = dsd_neo_get_config();
    }
    if (cfg && cfg->debug_cqpsk_enable) {
        DSD_FPRINTF(stderr, "[TUNE] VC freq=%ld Hz rf_mod=%d sps=%d center=%d ted_sps=%d\n", freq, state->rf_mod,
                    state->samplesPerSymbol, state->symbolCenter, ted_sps);
    }
}
#endif

/* Where the receiver is before a tune (issue #809 B4), with no rigctl round trip. On a rigctl peer, the frequency it
   last confirmed on this connection (opts->rigctl_sent_freq_hz, which every rigctl tune leg sets on success, while the
   client still confirms it: dsd_engine_rigctl_peer_before_tune()); 0, unknown, after a connect or reconnect before
   anything was sent, or after a readback contradicted it, which every judge counts as a leave. Never the
   decoder's tuner frequency there: a reconnect keeps it at what the old peer was last sent, and the untyped -Y step's
   rigctl leg does not set it. On an RTL stream tuned directly, the frequency the stream last applied, since a timed-out
   tune names its target in opts->rtlsdr_center_freq before it lands and a later failure leaves the radio where it was;
   otherwise the decoder's tuner frequency. */
static uint32_t
dsd_engine_receiver_hz(const dsd_opts* opts, const dsd_state* state) {
    if (opts->use_rigctl == 1) {
        /* Unknown (0) once a readback contradicted it: the tune back to it then leaves the carrier the rig was on. */
        return dsd_engine_rigctl_peer_before_tune(opts);
    }
#ifdef USE_RADIO
    uint32_t applied = 0U;
    if (opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx && rtl_stream_get_last_applied_freq(&applied) == 0
        && applied != 0U) {
        return applied;
    }
#else
    (void)state;
#endif
    return opts->rtlsdr_center_freq;
}

uint32_t
dsd_engine_receiver_frequency(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state) {
        return 0U;
    }
    return dsd_engine_receiver_hz(opts, state);
}

/* After an accepted tune from @p from_hz (dsd_engine_receiver_hz() before it, the one reading of the receiver every
   judge of a move uses, on a rigctl peer the frequency it last confirmed) to @p freq: when the tune moved the receiver
   off its carrier, the per-call audio no call owns closes, so the next carrier's never joins it (issue #809 B4), and
   the P25 patch table's listening clock breaks continuity, so the time away from the control channel, however short,
   never counts as listening to it. Only that: a call the move carries over as one (a TETRA reallocation) is active,
   and its recording closes at its own commit; the patch table is the system's, which a trunk move keeps. A tune to the
   carrier the receiver is on (a grant on a DMR composite control channel) moves nothing and closes nothing. A tune
   another trunk machine made (P25, NXDN) also leaves behind what DMR calls said of their encryption, judged by this
   reading of the receiver: their privacy bit and talkgroup keys go, the FID staying for the rows
   (dmr_forget_call_decryption()), and the next carrier's voice is held until its calls say (dmr_enc_class_hold()). A
   tune its caller judges (dsd_trunk_tuning_caller_judges(): the DMR machine's own, which this reading can disagree
   with on a composite control channel, a trunk-scan park, a return to the control channel, an operator's manual move)
   is left to that caller, so every move is judged once. Off the decoder thread (the P25 watchdog's tunes) the DMR part
   waits for the decoder thread's next frame (dsd_engine_dmr_leave()). */
static void
dsd_engine_tune_leaves_carrier(dsd_opts* opts, dsd_state* state, uint32_t from_hz, long int freq,
                               uint64_t pending_request) {
    if ((long int)from_hz != freq) {
        dsd_event_flush_orphan_recordings(opts, state);
        dsd_p25_patch_listen_break(state);
        if (!dsd_trunk_tuning_caller_judges()) {
            dsd_engine_dmr_leave_after(state, pending_request);
        }
    }
}

/* The request a tune's DMR leave waits for (dsd_engine_dmr_leave_after()): an RTL tune still in flight that no rigctl
   leg moved first, else 0, a move made. */
static uint64_t
dsd_engine_tune_pending_request(dsd_trunk_tune_result result, uint64_t request_id) {
    return result == DSD_TRUNK_TUNE_RESULT_PENDING && !s_backend_rigctl_moved ? request_id : 0U;
}

/**
 * @brief Return to the P25 control channel, draining audio and resetting state.
 *
 * Handles both rigctl- and RTL-backed pipelines and refreshes internal timers,
 * last-tuned frequencies, and channel tracking metadata.
 *
 * @param opts Decoder options (tuning targets and sockets).
 * @param state Decoder state to reset.
 */
static dsd_trunk_tune_result
engine_return_to_cc_request_once(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    dsd_trunk_tune_result tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    if (!opts || !state) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    /* A P25p1 chain comparison in flight is ended by the control-channel tune below, and only if there is one: with
       no control channel known, or trunking off, nothing is retuned and the comparison goes on. */
    // Audio drain is handled by dsd_engine_trunk_tune_to_cc_request() before the hardware retune.

    // Tune back to the control channel when known (best-effort). Prefer the
    // explicit CC when available; otherwise fall back to any tracked CC.
    // Avoid sending a zero/unknown frequency to the tuner which can wedge the
    // pipeline at DC and delay CC hunting.
    const uint32_t from_hz = dsd_engine_receiver_hz(opts, state);
    const long int cc = dsd_engine_resolve_cc_freq(state);
    const int trunk_enabled = (opts->trunk_enable == 1);
    const int retunes = trunk_enabled && cc != 0;
    /* The release below judges the return: it ends the left calls, then forgets their privacy and holds the next
       carrier's voice once (dsd_engine_release_tuned_call_state()). The control-channel tune and the audio close after
       the release leave that to it (dsd_trunk_tuning_caller_judges()). */
    if (retunes) {
        const int cc_sps = dsd_engine_compute_cc_sps(opts, state);
        dsd_trunk_tuning_caller_judges_begin();
        tune_result = dsd_engine_trunk_tune_to_cc_request(opts, state, cc, cc_sps, request_id);
        dsd_trunk_tuning_caller_judges_end();
        if (!dsd_trunk_tune_result_is_ok(tune_result)) {
            return tune_result;
        }
    }

    dsd_engine_release_tuned_call_state(opts, state);
    if (retunes) {
        /* The release ended the voice channel's calls before the receiver's audio of it closes. */
        dsd_trunk_tuning_caller_judges_begin();
        dsd_engine_tune_leaves_carrier(opts, state, from_hz, cc, 0U);
        dsd_trunk_tuning_caller_judges_end();
    }

    /* Keep symbol timing aligned with the current control-channel mode. A return that retuned nothing leaves a chain
       comparison going on the carrier it is on, and the comparison owns the chain and the dwell there: the control
       channel's timing would set rf_mod without the front end and restart the dwell the comparison refunds. */
    const int comparing = s_decoder_thread ? state->p25_p1_mod_compare.phase != 0 : dsd_engine_tune_decision()->running;
    if (retunes || !comparing) {
        dsd_engine_apply_cc_symbol_timing(opts, state, tune_result);
    }
    return tune_result;
}

void
dsd_engine_land_direct_p25_cc(const dsd_opts* opts, dsd_state* state) {
    const int is_tdma = dsd_trunk_tuning_p25_cc_lands_tdma(opts, state);
    int has_scan_request = 0;
    const int cqpsk = dsd_engine_p25_cc_tune_cqpsk(opts, state, is_tdma, &has_scan_request);
    state->rf_mod = dsd_engine_p25_cc_decoder_rf_mod(opts, cqpsk);
#ifdef USE_RADIO
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        const int sym_rate = is_tdma ? 6000 : 4800;
        const int ted_sps = dsd_opts_compute_sps_rate(opts, sym_rate, dsd_engine_current_demod_rate(opts, state));
        (void)rtl_stream_request_demod_profile(
            cqpsk, sym_rate, 4, cqpsk ? RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK : RTL_STREAM_CHANNEL_PROFILE_P25_C4FM,
            ted_sps);
    }
#endif
}

/* A trunking state machine's tune while the operator's walk off any scan waits on its own (issue #644): the walk owns the
   tuner until it settles, so the machine's recovery, return or grant waits (each treats a deferral as one to retry), and
   the walk's landing hands the machine over. */
static int
engine_operator_walk_owns_tuner(void) {
    return dsd_engine_manual_tune_operator_walk_noted();
}

int
dsd_engine_tuner_free_for_protocol(const dsd_opts* opts, const dsd_state* state) {
    return !dsd_engine_manual_tune_noted() && dsd_trunk_tuning_pending_request() == 0U
           && !dsd_trunk_scan_owns_tuner(opts, state) && !dsd_channel_scan_owns_tuner(opts, state);
}

dsd_trunk_tune_result
dsd_engine_return_to_cc_request(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    if (dsd_opts_input_has_fixed_tuning(opts)) {
        return engine_fixed_tuning_refusal(opts);
    }
    if (engine_operator_walk_owns_tuner()) {
        return DSD_TRUNK_TUNE_RESULT_DEFERRED;
    }
    dsd_engine_tune_decision_begin();
    const dsd_trunk_tune_result result = engine_return_to_cc_request_once(opts, state, request_id);
    dsd_engine_tune_decision_end();
    return result;
}

/**
 * @brief Tune to a specific voice/control channel and mark the trunking state.
 *
 * Drains queued audio, tunes via rigctl or RTL stream, and updates timers and
 * bookkeeping fields so the SM can track the new voice channel.
 *
 * @param opts Decoder options with tuning configuration.
 * @param state Decoder state to update.
 * @param freq Target frequency in Hz.
 * @param ted_sps TED samples-per-symbol of a P25 grant (0 = not a P25 one); the stream times the landing itself.
 */
static dsd_trunk_tune_result
engine_trunk_tune_to_freq_request_once(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps,
                                       uint64_t request_id) {
    dsd_trunk_tune_result result = DSD_TRUNK_TUNE_RESULT_OK;
#ifdef USE_RADIO
    dsd_engine_rtl_profile_snapshot rtl_snapshot;
#endif
    dsd_engine_p25p1_compare_snapshot compare_snapshot;
    if (!opts || !state || freq <= 0) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    const uint32_t from_hz = dsd_engine_receiver_hz(opts, state);
#ifdef USE_RADIO
    /* Captured before the comparison below ends, so a failed tune puts the front end back with the comparison. */
    dsd_engine_rtl_profile_snapshot_capture(opts, state, &rtl_snapshot);
#endif
    /* A P25p1 chain comparison in flight hands the tune the chain leading so far, not the one its pass is trying. */
    dsd_engine_end_p25p1_compare_for_tune(opts, state, &compare_snapshot);
    /* Asked before the chain is prepared, which can put the decoder on -mg's GFSK slicer. */
    const int p25_retune = dsd_engine_is_p25_profile_retune(opts, state, ted_sps);

    /* Trunking (P25): the SM sets state->rf_mod based on the grant (0=C4FM FDMA,
     * 1=QPSK family for TDMA/CQPSK). For mixed P25P1 C4FM CC + P25P2 TDMA voice,
     * we must also switch the RTL demod chain. Otherwise we end up slicing a
     * C4FM discriminator stream as if it were CQPSK symbols (or vice versa),
     * which manifests as choppy/garbled P25P2 audio on non-simulcast systems.
     *
     * Respect explicit CQPSK forcing via runtime config/env (DSD_NEO_CQPSK). */
#ifdef USE_RADIO
    dsd_engine_prepare_vc_rtl_chain(opts, state, freq, ted_sps);
#endif

    // The Costas/TED state reset must happen AFTER the hardware retune completes,
    // which is handled by demod_reset_on_retune() in the controller thread.
    //
    // Resetting here (before the hardware retune) would make the DSP thread:
    //   1. See the reset Costas state (phase=0, freq=0)
    //   2. Continue processing samples from the OLD frequency
    //   3. Try to lock on the wrong signal, corrupting the loop state
    //   4. When the retune completes, the loop is in a bad state
    //
    // By deferring the reset to the controller thread, the DSP continues with
    // the current (correct for current signal) state until the hardware retune
    // completes, then resets and acquires on the new signal.
    //
    // This matches OP25's architecture where configure_tdma/set_omega are called
    // synchronously with the frequency change, not asynchronously before it.

    // TED samples-per-symbol, CQPSK mode, and symbol profile changes were queued
    // with the RTL controller above. They are applied after the hardware retune
    // completes so old-frequency samples are never processed with new-channel timing.
#ifdef USE_RADIO
    dsd_engine_log_queued_vc_timing(opts, state, freq, ted_sps);
#endif

    dsd_engine_maybe_drain_audio(opts, state);
    result = dsd_engine_tune_with_backend(opts, state, freq, request_id);
    if (!dsd_trunk_tune_result_is_ok(result)) {
#ifdef USE_RADIO
        dsd_engine_rtl_profile_snapshot_restore(state, &rtl_snapshot);
#endif
        dsd_engine_restore_p25p1_compare(state, &compare_snapshot);
        return result;
    }

    // Reset modulation auto-detect state (ham tracking, vote counters) after a
    // confirmed tune so the decoder and tuner state do not diverge on failure.
    const int p25p2_retune = p25_retune && state->p25_p2_active_slot != -1;
    if (p25_retune) {
        dsd_engine_select_p25_sps_profile(state, p25p2_retune);
    }
    dsd_frame_sync_reset_mod_state();

    // Reset P25P2 frame processing state when tuning to a voice channel.
    // This is critical: without resetting the global bit buffers (p2bit, p2xbit),
    // ESS buffers (ess_a, ess_b), and counters (vc_counter, ts_counter), the
    // decoder will process new channel data using stale buffers from the previous
    // channel, causing decode failures. The symptom is: first P25P2 tune works,
    // but subsequent voice channel grants fail to lock with tanking EVM/SNR.
    // Only for a P25P2 grant, told by its slot, not P25P1 or other modes: samples per symbol do not tell the
    // two phases apart at every rate, nor across a landing on another output rate.
    if (p25p2_retune) {
        p25_p2_frame_reset();
    }

    dsd_engine_update_vc_tune_state(opts, state, freq);
    dsd_engine_tune_leaves_carrier(opts, state, from_hz, freq, dsd_engine_tune_pending_request(result, request_id));
    return result;
}

dsd_trunk_tune_result
dsd_engine_trunk_tune_to_freq_request(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps,
                                      uint64_t request_id) {
    if (dsd_opts_input_has_fixed_tuning(opts)) {
        return engine_fixed_tuning_refusal(opts);
    }
    if (engine_operator_walk_owns_tuner()) {
        return DSD_TRUNK_TUNE_RESULT_DEFERRED;
    }
    dsd_engine_tune_decision_begin();
    const dsd_trunk_tune_result result = engine_trunk_tune_to_freq_request_once(opts, state, freq, ted_sps, request_id);
    dsd_engine_tune_decision_end();
    return result;
}

#ifdef USE_RADIO
/* Mark the retune a scan tune queued as a new channel (issue #899, @p new_channel; @p mark 1), attached last, since a
   store replaces the whole profile; once the tune returned (@p mark 0), a profile it never took is marked no more. */
static void
dsd_engine_mark_scan_new_channel(const dsd_opts* opts, long int freq, int new_channel, int mark) {
    if (new_channel && opts->audio_in_type == AUDIO_IN_RTL) {
        rtl_stream_prepare_retune_new_channel_for_target((uint32_t)freq, mark);
    }
}
#endif

/**
 * @brief Tune to a P25 control channel candidate without marking as tuned.
 *
 * Avoids setting voice-tuned flags and only updates CC tracking metadata so
 * the state machine can continue its hunt.
 *
 * @param opts Decoder options with tuning configuration.
 * @param state Decoder state to update.
 * @param freq Target control channel frequency in Hz.
 * @param ted_sps TED samples-per-symbol to set (0 = no change). Caller should
 *        pass the CC SPS (4 for P25P2 TDMA CC, 5 for P25P1 CC).
 */
static dsd_trunk_tune_result
engine_trunk_tune_to_cc_request_once(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps,
                                     uint64_t request_id) {
    dsd_trunk_tune_result result = DSD_TRUNK_TUNE_RESULT_OK;
#ifdef USE_RADIO
    dsd_engine_rtl_profile_snapshot rtl_snapshot;
#endif
    dsd_engine_p25p1_compare_snapshot compare_snapshot;
    if (!opts || !state || freq <= 0) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    const uint32_t from_hz = dsd_engine_receiver_hz(opts, state);
#ifdef USE_RADIO
    /* Captured before the comparison below ends, so a failed tune puts the front end back with the comparison. */
    dsd_engine_rtl_profile_snapshot_capture(opts, state, &rtl_snapshot);
#endif
    /* As a grant's tune: a P25p1 chain comparison in flight hands the control channel the chain leading so far. */
    dsd_engine_end_p25p1_compare_for_tune(opts, state, &compare_snapshot);
    /* Asked before the chain is prepared, which can put the decoder on -mg's GFSK slicer. */
    const int p25_retune = dsd_engine_is_p25_profile_retune(opts, state, ted_sps);

    // NOTE: Costas/TED reset is deferred to the controller thread after the hardware
    // retune completes. See dsd_engine_trunk_tune_to_freq_request for the full rationale.

    dsd_engine_maybe_drain_audio(opts, state);
    if (opts->audio_in_type == AUDIO_IN_RTL) {
#ifdef USE_RADIO
        const int lands_digital_family = dsd_engine_retune_lands_digital_family(opts, state, 1);
        dsd_engine_prepare_cc_rtl_chain(opts, state, freq, ted_sps);
        dsd_engine_prepare_digital_family(state, freq, lands_digital_family, 0);
#endif
    }
#ifdef USE_RADIO
    /* A trunk-scan park, which switches targets, lands on a new channel (dsd_trunk_tuning_new_channel()). */
    const int new_channel = dsd_trunk_tuning_new_channel();
    dsd_engine_mark_scan_new_channel(opts, freq, new_channel, 1);
#endif
    result = dsd_engine_tune_with_backend(opts, state, freq, request_id);
#ifdef USE_RADIO
    dsd_engine_mark_scan_new_channel(opts, freq, new_channel, 0);
#endif
    if (!dsd_trunk_tune_result_is_ok(result)) {
#ifdef USE_RADIO
        dsd_engine_rtl_profile_snapshot_restore(state, &rtl_snapshot);
#endif
        dsd_engine_restore_p25p1_compare(state, &compare_snapshot);
        return result;
    }
    // Reset modulation auto-detect state for fresh acquisition after a confirmed tune.
    if (p25_retune) {
        const int is_tdma = dsd_trunk_tuning_p25_cc_lands_tdma(opts, state);
        dsd_engine_select_p25_sps_profile(state, is_tdma);
        /* Every tune gives the decoder the demodulator it lands (the RTL chain's own answer), a control channel known or
           not: on rigctl or PCM input nothing else would, and frame sync would enter the next search with the modulation
           the voice channel or the previous probe left. */
        int has_scan_request = 0;
        const int cqpsk = dsd_engine_p25_cc_tune_cqpsk(opts, state, is_tdma, &has_scan_request);
        state->rf_mod = dsd_engine_p25_cc_decoder_rf_mod(opts, cqpsk);
        /* A tune at a rate the P25 machine picked (a hunt or startup probe, a parked trunk-scan target's own machine
           hunting in place included) times the decoder for it here too. A trunk-scan park
           (trunk_scan_apply_target_demod()), a return and the manual commands time it themselves; a probe under -m2, -m3
           or DSD_NEO_CQPSK, which names no rate, keeps the timing in force. */
        if (dsd_trunk_tuning_p25_cc_phase() != DSD_P25_CC_PHASE_NONE) {
            const int sym_rate = is_tdma ? 6000 : 4800;
            const int sps = dsd_opts_compute_sps_rate(
                opts, sym_rate, dsd_engine_p25_cc_landing_rate(opts, state, result, sym_rate, cqpsk, has_scan_request));
            dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), sym_rate);
        }
    }
    dsd_frame_sync_reset_mod_state();
    // Do not set trunk_is_tuned here; this is a CC hunt action.
    state->trunk_cc_freq = (long int)freq;
    /* Back to (or on to) the system's control channel: the received identity keeps the system, and the voice channel's
       access code goes with the voice channel. */
    dsd_engine_rxid_trunk_tune(state);
    state->last_cc_sync_time = dsd_decode_time();
    state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    /* A hunt's probe, a settle, a protocol's own return: each leaves its carrier, which may carry voice (a DMR XPT or
       Capacity Plus control channel is a voice repeater). */
    dsd_engine_tune_leaves_carrier(opts, state, from_hz, freq, dsd_engine_tune_pending_request(result, request_id));
    return result;
}

dsd_trunk_tune_result
dsd_engine_trunk_tune_to_cc_request(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    if (dsd_opts_input_has_fixed_tuning(opts)) {
        return engine_fixed_tuning_refusal(opts);
    }
    if (engine_operator_walk_owns_tuner()) {
        return DSD_TRUNK_TUNE_RESULT_DEFERRED;
    }
    dsd_engine_tune_decision_begin();
    const dsd_trunk_tune_result result = engine_trunk_tune_to_cc_request_once(opts, state, freq, ted_sps, request_id);
    dsd_engine_tune_decision_end();
    return result;
}

#ifdef USE_RADIO
/* Queue the receive profile a scanner row runs on. Returns -1 when the front end refuses it. */
static int
dsd_engine_prepare_scan_profile(const dsd_opts* opts, dsd_state* state, long int freq, int ted_sps) {
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return 0;
    }
    if (dsd_opts_is_analog_family(opts)) {
        return dsd_engine_prepare_scan_analog_profile(opts, state, freq);
    }
    if (ted_sps > 0) {
        const int lands_digital_family = dsd_engine_retune_lands_digital_family(opts, state, 1);
        int row_explicit = 0;
        if (dsd_engine_conventional_scan_active(opts)) {
            const int rate = dsd_frame_sync_active_profile_symbol_rate_hz(state);
            const int levels = dsd_frame_sync_active_profile_levels(state);
            /* The row's chain: its class's own where it has one (a tetra-dmo row runs only the CQPSK chain with the
               TETRA filter, issue #890, whatever a global -m lock left on rf_mod), as the row's timing assumed it, else
               the decoder's. The row is staged here, not yet the scope's, so its timing's record answers for it; the
               family switch out of an analog row carries the same choice. */
            int class_cqpsk = 0;
            row_explicit = dsd_scan_mode_timed_cqpsk(state, &class_cqpsk);
            const int rf_mod = row_explicit ? (class_cqpsk ? 1 : 0) : state->rf_mod;
            dsd_engine_prepare_retune_profile_for_target(opts, state, (uint32_t)freq, rf_mod == 1, rate, levels,
                                                         dsd_rtl_channel_profile_for(opts, rate, levels, rf_mod),
                                                         ted_sps);
        } else {
            dsd_engine_prepare_cc_rtl_chain(opts, state, freq, ted_sps);
        }
        dsd_engine_prepare_digital_family(state, freq, lands_digital_family, row_explicit);
    }
    return 0;
}
#endif

int
dsd_engine_scan_dsp_rate_hz(const dsd_opts* opts, const dsd_state* state) {
#ifdef USE_RADIO
    if (opts && state && opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx) {
        /* The rate the stream holds an analog request to, published from its start; not the CFO metrics rate, which
           stays 0 until the demod thread has processed a block. */
        const int rate_hz = rtl_stream_get_request_rate_hz();
        return rate_hz > 0 ? rate_hz : 0;
    }
#else
    (void)opts;
    (void)state;
#endif
    return 0;
}

int
dsd_engine_scan_tetra_ted_sps(const dsd_opts* opts, const dsd_state* state) {
#ifdef USE_RADIO
    if (!opts || !state || opts->audio_in_type != AUDIO_IN_RTL || !state->rtl_ctx) {
        return 0;
    }
    int symbol_rate_hz = 0;
    int channel_profile = 0;
    int cqpsk = 0;
    (void)rtl_stream_get_symbol_profile_full(&symbol_rate_hz, NULL, &channel_profile);
    (void)rtl_stream_get_cqpsk_status(&cqpsk, NULL);
    /* The TED timing is the TETRA landing's only once the stream publishes the TETRA profile it came with, which sets
       the TED; before that it is the last profile's, which says nothing about this landing. */
    if (!cqpsk || symbol_rate_hz != DSD_TETRA_SYMBOL_RATE_HZ || channel_profile != RTL_STREAM_CHANNEL_PROFILE_TETRA) {
        return 0;
    }
    const int applied = rtl_stream_get_ted_sps();
    return applied > 0 ? applied : 0;
#else
    (void)opts;
    (void)state;
    return 0;
#endif
}

int
dsd_engine_scan_tetra_chain_settled_other(const dsd_opts* opts, const dsd_state* state) {
#ifdef USE_RADIO
    if (!opts || !state || opts->audio_in_type != AUDIO_IN_RTL || !state->rtl_ctx) {
        return 0;
    }
    /* A receive request the demod thread has not taken yet may still bring the TETRA profile: what the stream
       publishes is the stream before it (rtl_stream_receive_request_outcome()). */
    const uint32_t seq = rtl_stream_receive_request_seq();
    if (seq != 0U && rtl_stream_receive_request_outcome(seq) == RTL_STREAM_RX_REQUEST_PENDING) {
        return 0;
    }
    int symbol_rate_hz = 0;
    int channel_profile = 0;
    int cqpsk = 0;
    (void)rtl_stream_get_symbol_profile_full(&symbol_rate_hz, NULL, &channel_profile);
    (void)rtl_stream_get_cqpsk_status(&cqpsk, NULL);
    return !cqpsk || symbol_rate_hz != DSD_TETRA_SYMBOL_RATE_HZ || channel_profile != RTL_STREAM_CHANNEL_PROFILE_TETRA;
#else
    (void)opts;
    (void)state;
    return 0;
#endif
}

double
dsd_engine_scan_input_listening_since_m(const dsd_opts* opts, const dsd_state* state) {
#ifdef USE_RADIO
    if (opts && state && opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx) {
        uint64_t since_ns = 0U;
        const int rc = rtl_stream_input_listening_since_ns(&since_ns);
        if (rc < 0) {
            return -1.0;
        }
        return rc > 0 ? (double)since_ns / 1e9 : 0.0;
    }
#else
    (void)opts;
    (void)state;
#endif
    return 0.0;
}

uint32_t
dsd_engine_scan_family_requests(const dsd_opts* opts) {
#ifdef USE_RADIO
    if (opts && opts->audio_in_type == AUDIO_IN_RTL) {
        return rtl_stream_live_family_request_count();
    }
#else
    (void)opts;
#endif
    return 0U;
}

void
dsd_engine_scan_supersede_familyless_retunes(const dsd_opts* opts) {
#ifdef USE_RADIO
    if (opts && opts->audio_in_type == AUDIO_IN_RTL) {
        rtl_stream_supersede_familyless_retunes();
    }
#else
    (void)opts;
#endif
}

uint32_t
dsd_engine_scan_familyless_retune_supersedes(const dsd_opts* opts) {
#ifdef USE_RADIO
    if (opts && opts->audio_in_type == AUDIO_IN_RTL) {
        return rtl_stream_familyless_retune_supersedes();
    }
#else
    (void)opts;
#endif
    return 0U;
}

int
dsd_engine_scan_retune_attaches_family(const dsd_opts* opts, const dsd_state* state, int ted_sps) {
#ifdef USE_RADIO
    if (!opts || !state || opts->audio_in_type != AUDIO_IN_RTL) {
        return 0;
    }
    /* As dsd_engine_prepare_scan_profile() queues them: the analog profile, or a symbol profile with the digital
       family (dsd_engine_prepare_digital_family()), by the decision the tune's preparation spends. */
    return dsd_opts_is_analog_family(opts) || (ted_sps > 0 && dsd_engine_retune_lands_digital_family(opts, state, 0));
#else
    (void)opts;
    (void)state;
    (void)ted_sps;
    return 0;
#endif
}

static void
dsd_engine_scan_tune_failed(const dsd_opts* opts, uint64_t request_id, dsd_trunk_tune_result result) {
    if (dsd_engine_conventional_scan_active(opts) && opts->use_rigctl == 1 && opts->audio_in_type == AUDIO_IN_RTL) {
        /* A rigctl leg may have moved before RTL failed. Completion disagreement
         * retains the frame gate until the scanner establishes a new boundary. */
        dsd_trunk_tuning_request_publish(request_id, DSD_TRUNK_TUNE_RESULT_OK);
    }
    dsd_trunk_tuning_request_complete(request_id, result);
}

int
dsd_engine_scan_tune_moved(void) {
    return s_scan_tune_moved;
}

/* dsd_engine_scan_tune_to_freq() once the backend took the tune: the hunt starts over on the new frequency, and the
   request completes, or becomes ready for its landing. */
static dsd_trunk_tune_result
dsd_engine_scan_tune_accepted(dsd_opts* opts, dsd_state* state, uint64_t tune_request_id,
                              dsd_trunk_tune_result result) {
    dsd_frame_sync_reset_mod_state();
    state->last_cc_sync_time = dsd_decode_time();
    state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    state->last_vc_sync_time = 0;
    state->last_vc_sync_time_m = 0.0;
    opts->trunk_is_tuned = 0;
    if (result == DSD_TRUNK_TUNE_RESULT_PENDING) {
        dsd_trunk_tuning_request_mark_ready(tune_request_id);
        if (dsd_trunk_tuning_request_status(tune_request_id, NULL) == DSD_TRUNK_TUNE_RESULT_OK) {
            result = DSD_TRUNK_TUNE_RESULT_OK;
        }
    } else {
        dsd_trunk_tuning_request_complete(tune_request_id, result);
    }
    return result;
}

dsd_trunk_tune_result
dsd_engine_scan_tune_to_freq(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, int new_channel,
                             uint64_t* out_request_id) {
    dsd_trunk_tune_result result = DSD_TRUNK_TUNE_RESULT_OK;
    uint64_t tune_request_id = 0U;
#ifdef USE_RADIO
    dsd_engine_rtl_profile_snapshot rtl_snapshot;
#endif
    if (out_request_id) {
        *out_request_id = 0U;
    }
    s_scan_tune_moved = 0;
    if (!opts || !state || freq <= 0) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    /* Before a request is begun: a refused scan tune leaves no ID for the scanner to follow. */
    if (dsd_opts_input_has_fixed_tuning(opts)) {
        return engine_fixed_tuning_refusal(opts);
    }

    tune_request_id = dsd_trunk_tuning_request_begin();
    if (tune_request_id == 0U) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    if (out_request_id) {
        *out_request_id = tune_request_id;
    }
#ifndef USE_RADIO
    (void)ted_sps;
    (void)new_channel;
#else
    dsd_engine_rtl_profile_snapshot_capture(opts, state, &rtl_snapshot);
    if (dsd_engine_prepare_scan_profile(opts, state, freq, ted_sps) != 0) {
        /* The row's analog width does not fit the DSP rate: the row cannot be received, so it is not tuned,
         * and no backend moved. The retune profile queued for it is all that changed, so only that is dropped:
         * requesting the profile the front end already runs again would re-apply it at every rotation past the
         * row. */
        rtl_stream_clear_pending_retune_profile();
        dsd_trunk_tuning_request_complete(tune_request_id, DSD_TRUNK_TUNE_RESULT_FAILED);
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    dsd_engine_mark_scan_new_channel(opts, freq, new_channel, 1);
#endif

    dsd_engine_maybe_drain_audio(opts, state);
    result = dsd_engine_tune_with_backend(opts, state, freq, tune_request_id);
    s_scan_tune_moved = s_backend_rigctl_moved;
#ifdef USE_RADIO
    dsd_engine_mark_scan_new_channel(opts, freq, new_channel, 0);
#endif
    if (!dsd_trunk_tune_result_is_ok(result)) {
#ifdef USE_RADIO
        dsd_engine_rtl_profile_snapshot_restore(state, &rtl_snapshot);
#endif
        dsd_engine_scan_tune_failed(opts, tune_request_id, result);
        return result;
    }

    return dsd_engine_scan_tune_accepted(opts, state, tune_request_id, result);
}
