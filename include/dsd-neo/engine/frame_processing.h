// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Engine-owned frame processing entrypoints.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_ENGINE_FRAME_PROCESSING_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_ENGINE_FRAME_PROCESSING_H_H

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void processFrame(dsd_opts* opts, dsd_state* state);
void noCarrier(dsd_opts* opts, dsd_state* state);
/** Caller holds the P25 SM tick guard; ticks the DMR owner without acquiring it.
 * The P25 CC-return helper still defers under the held guard. */
void dsd_engine_no_carrier_locked(dsd_opts* opts, dsd_state* state);
/** One tick of the TETRA trunking state machine (tetra_sm_tick()) in a TETRA session (-fT) outside trunk scan, which
 * has no TETRA target type. The decode loop runs it at every pass and after every frame, withheld ones included, so a
 * tune in flight settles and the hangtime runs while a TETRA carrier syncs on every burst. Caller holds the P25 SM tick
 * guard. */
void dsd_engine_tetra_trunk_tick_locked(dsd_opts* opts, dsd_state* state);
/** Reset decoder buffers and protocol state after calls have been finalized.
 * Performs no scanner step or return-to-control-channel tuning. */
void dsd_engine_reset_no_carrier_state(dsd_opts* opts, dsd_state* state);
/** The no-carrier pass's step for the received identity (dsd_state::rx_id): a trunking retune's drop still pending is
 * applied and the record goes stale, under the P25 SM tick guard, which the watchdog's call ends read the record under:
 * taken here unless @p guard_held, and when another holder has it the step is left to the next pass. noCarrier() runs
 * it last. */
void dsd_engine_no_carrier_identity_stale(dsd_state* state, int guard_held);
/** Forget the codes the carrier on air decoded (issue #575): the DMR colour code with the confidence lock it pairs with,
 * the NXDN RAN with its stand-in mark, the dPMR colour code, the Phase 1 NAC and the proof of the Phase 2 seed, never
 * `p2_cc` itself. The no-carrier reset runs it outside trunk scan, whose per-target snapshots keep these, and the
 * carrier boundary runs it (dsd_engine_carrier_boundary()), since the next carrier can sync before any no-carrier pass. */
void dsd_engine_forget_carrier_codes(dsd_state* state);
/** Forget the codes dsd_engine_forget_carrier_codes() forgets, but keep the DMR confidence lock: a trunk voice-channel
 * tune with every receive filter off (issue #637). The voice channel's first decoded code replaces them, and the lock,
 * the control channel's, still gates its bursts as before (a locked gate republishes the colour code at the first
 * matching burst), so call start is not delayed. */
void dsd_engine_forget_carrier_code_values(dsd_state* state);
/** With trunking off, forget what the carrier on air left beyond its codes (issue #575): what the trunking-off
 * no-carrier pass forgets of it (the P25 voice frequencies a grant update wrote, the DMR rest channel and branding, the
 * NXDN site and channel plan) and the DMR grants' voice frequencies (`trunk_vc_freq[]`). The carrier boundary runs it
 * after the outgoing calls are committed, since the next carrier can sync a call before that pass. With trunking on
 * these belong to the system the receiver follows, and nothing changes. */
void dsd_engine_forget_untrunked_carrier_state(const dsd_opts* opts, dsd_state* state);

/** Forget what the decoders gathered on the carrier on air (issue #575): every confirmation gate's evidence, which
 * vouched for that carrier's transmissions, and every multi-frame assembly that could publish an identity or a code
 * (the NXDN SACCH superframe and alias, the DMR short LC, embedded LC, late-entry MI, talker alias and data blocks, the
 * P25 MAC fragments, talker aliases, Phase 2 ESS_B, partial voice superframe and staged rekey, and the ended calls' P25
 * crypto, the dPMR superframe part, the M17 LSF chunks, packet and signature, the YSF text): the next carrier's pieces
 * could otherwise complete or reuse them. The carrier boundary runs it, and so does a trunk-scan target switch, which
 * moves the tuner without the boundary: the target snapshots carry the codes, never these. */
void dsd_engine_forget_carrier_decoding(dsd_opts* opts, dsd_state* state);

/** What changed the carrier a carrier boundary leaves (issue #575). */
typedef enum {
    /* An accepted tune to another carrier that no operator mark covers: a channel cycle over a list no followed system
       owns, an import's tune, a config's new frequency, a Signal search tune. It moves the tuning generation unless
       the operator holds the tuner (issue #903). */
    DSD_CARRIER_BOUNDARY_TUNE = 0,
    /* A radio stream started on another source than the one before it (dsd_engine_note_stream_source()). */
    DSD_CARRIER_BOUNDARY_SOURCE,
    /* The input in force was replaced (state->input_boundary). */
    DSD_CARRIER_BOUNDARY_INPUT_SWITCH,
    /* A conventional scan stepped to its next row: a -Y row commit or the untyped step. */
    DSD_CARRIER_BOUNDARY_SCAN_STEP,
    /* An I/Q replay read adopted a retune its capture recorded, with trunking off. */
    DSD_CARRIER_BOUNDARY_REPLAY_RETUNE,
    /* The radio stream had a gap on the same carrier (issue #518 D5): a USB recovery, an rtl_tcp reconnect, or one a
       capture recorded. Not a move to another carrier: the boundary resets the decoding the gap cut and keeps the
       carrier (see dsd_engine_carrier_boundary()). */
    DSD_CARRIER_BOUNDARY_STREAM_GAP,
    /* A tune (DSD_CARRIER_BOUNDARY_TUNE) the operator asked for that marks the calls heard after it as the operator's
       (dsd_state::operator_tuned, set once the boundary has ended the calls left): a frequency entry or a tap. It keeps
       the tuning generation (issue #903, DSD_TUNING_MOVE_OPERATOR). */
    DSD_CARRIER_BOUNDARY_OPERATOR_TUNE,
} dsd_carrier_boundary_kind;

/** The one carrier boundary (issue #575): every place the receiver leaves a carrier for another runs it, in one order.
 *  1. The voice channel a trunking state machine followed, if one is held, is released while its calls are still
 *     active, so the release's audio flush plays under the call's talkgroup: the P25 or DMR state machine comes to rest
 *     on its control channel without tuning (the caller's change is the move) and the shared release drops
 *     trunk_is_tuned and the voice channel frequencies (dsd_engine_release_tuned_call_state()).
 *  2. The calls heard on the carrier left end, as a hop, and commit, while the live codes are still that carrier's;
 *     then the per-call recordings no call owns close (dsd_event_flush_orphan_recordings(), issue #809 B4), so the
 *     next carrier's audio never joins one.
 *  3. The carrier's codes go (dsd_engine_forget_carrier_codes(): p2_cc_verified and the NAC with them, never p2_cc),
 *     with the evidence that vouched for its transmissions: every confirmation gate restarts, as the no-carrier pass
 *     restarts them, so the next carrier proves itself again; and with every multi-frame assembly that can publish an
 *     identity or a code (an NXDN SACCH superframe, a DMR short LC or talker alias, an M17 LSF...), which the next
 *     carrier's next piece could otherwise complete. So does how the ended DMR calls were encrypted
 *     (dmr_forget_call_privacy()), so the next carrier's frames before their own LC decrypt with no privacy bit and no
 *     talkgroup key of theirs; a key set directly stays loaded.
 *  4. With trunking off, what the trunking-off no-carrier pass forgets of it goes too
 *     (dsd_engine_forget_untrunked_carrier_state()).
 *  5. state->carrier_seq moves, so a decoder that buffered the left carrier's bursts drops them.
 * A stream gap (DSD_CARRIER_BOUNDARY_STREAM_GAP) leaves no carrier, so it runs only what the gap cut: the calls end as
 * on a sync loss (after the P25 Phase 2 playout takes their verdicts), the DMR confirmation restarts
 * (dmr_confidence_reset(): candidate, lock, voice gate), the carrier's decoding is forgotten
 * (dsd_engine_forget_carrier_decoding()), and the carrier count moves. The carrier's codes (the colour code, RAN, NAC,
 * the Phase 2 seed's proof), the received identity, the followed voice channel, trunk-scan ownership and a recording no
 * call owns stay: the hangtime and scan visit timers decide what follows, as after a fade.
 * @p guard_held is 1 exactly when the calling thread holds the P25 SM tick guard and 0 when it does not; the guard is not
 * re-entrant, so the value must be exact. A tune, a source change or an input switch can run beside the watchdog's
 * ticks, which write the state machines, the followed assignment and the call state under that guard: the boundary then
 * holds it from its first inspection through its last step, taking it when the caller does not hold it. A scan step and
 * a replay retune run where no P25 or DMR recovery tick runs (conventional scanning, trunking off), inspect no state
 * machine and take no guard: a replay retune runs inside a sample read, whose caller may hold it (processFrame()). A
 * stream gap takes it as a tune does: the engine loop runs it outside any frame, once the sticky interruption that
 * ended the frame is consumed.
 * Callers: the operator tunes (svc_operator_tune_carrier_boundary(): 0, or 1 under the guard), the stream start
 * (dsd_engine_note_stream_source(): svc_rtl_start_locked() 1, the engine's own start 0), the channel cycles (1 when
 * run_manual_retune_guarded() took the guard), a config apply and a RadioReference import (1, guarded commands), the
 * engine's input switch and stream gap (0), the scan steps and the replay hook. Exempt, and never routed here: retunes
 * within a system under trunking, trunk-scan target switches, and retunes an external controller makes over the RTL
 * UDP port. The first two close the recordings no call owns themselves (every accepted trunk tune that moves the
 * receiver, the direct control-channel return and trunk_scan_switch_to()); the last is invisible to the decoder, so a
 * recording can span it. Decoder thread. */
void dsd_engine_carrier_boundary(dsd_opts* opts, dsd_state* state, dsd_carrier_boundary_kind kind, int guard_held);

/** The stream the decoder read was replaced (an input switch, a radio row's stream taking over, a config reopen, the
 *  engine's fallback to Pulse): the engine ends the reception before it decodes the new stream (state->input_boundary,
 *  issue #634), and the replaced device's tune requests go now, with the replacement (dsd_trunk_tuning_requests_reset()),
 *  so none can gate the new input's frames while a tune the new device is given afterwards is kept (issue #703). The
 *  caller holds the P25 SM tick guard, so no watchdog tick runs between the replacement and the reset. */
void dsd_engine_note_input_replaced(dsd_state* state);

/** A failed switch put the input it stopped back on its own endpoint (DSD_AUDIO_INPUT_RESTARTED): the stream was still
 *  cut, so the engine ends the reception and the tune requests go as at a replacement, but the tuning stays the one in
 *  force before the switch (issue #903, DSD_TUNING_MOVE_RESTORED). The caller holds the P25 SM tick guard. */
void dsd_engine_note_input_restored(dsd_state* state);

/** Note the source a radio stream just started on (issue #575): its kind of device and which one, never its settings
 *  or tuning (an RTL-SDR index, an rtl_tcp host and port, an Airspy serial, a SoapySDR device, a replay capture). A start
 *  on another source than the stream before it, or of a replay, which plays its capture again from the start, is a
 *  carrier boundary (dsd_engine_carrier_boundary(), DSD_CARRIER_BOUNDARY_SOURCE); the first start of a session is not.
 *  A reopen of the same live source (a restart for a gain, PPM, bandwidth or mode change, or a recovery's start)
 *  stays on the carrier but lost the samples between the stop and the start, so it is a stream gap
 *  (DSD_CARRIER_BOUNDARY_STREAM_GAP, issue #743 B19). A replay that resumes at its checkpoint (issue #701) is not noted
 *  at all. Every stream start runs it, so a new command that changes the source and restarts the stream needs nothing
 *  of its own. @p guard_held as for the boundary. */
void dsd_engine_note_stream_source(dsd_opts* opts, dsd_state* state, int guard_held);

/** The source the radio input of @p opts names, as dsd_engine_note_stream_source() keys it
 *  (dsd_state::carrier_source_key): the kind of device and which one, never a receiver's settings or tuning. A fixed live
 *  stream (raw I/Q, IF audio) is keyed by its whole spec, its frequency included. An RTL-SDR's is the dongle the options
 *  hold from the last open, not one a new spec names. */
uint64_t dsd_engine_stream_source_key(const dsd_opts* opts);

/** A raw I/Q stream switched to TETRA with no restart, its plan unchanged (issue #743): say what a start under TETRA
 *  says, once per stream start, a rate under TETRA's and, with no FREQ in its spec, that trunked calls cannot be tied
 *  to their allocations. Nothing when TETRA is off, the input is no stream, or the start in force said them already.
 *  Decoder thread. */
void dsd_engine_note_iq_stream_tetra(const dsd_opts* opts);

/** A run's start: no DMR slot's voice is held for a move an earlier run on this state made (dmr_enc_class_hold()), and
 *  the run has landed already (its first stream opens on the carrier it decodes, dsd_state::run_landed) unless a trunk
 *  scan configured for it (--trunk-scan) is to make its first landing, which it does by parking before anything
 *  decodes. A -Y scan decodes the start frequency its stream opens on until its first step, so that start is the run's
 *  first landing and the step holds. A scan started later in the run, from the menu, lands after the run did, so its
 *  first landing holds as any carrier move does. */
void dsd_engine_note_run_start(const dsd_opts* opts, dsd_state* state);

/** The run's first radio stream start (the engine's own, before the frontends start): dsd_engine_note_stream_source(),
 *  whose source boundary forgets what a stream an earlier run on this state opened left (another device, or any I/Q
 *  replay start), then the run's first landing is not held (dmr_enc_class_hold()): no move of this run has happened. */
void dsd_engine_note_run_stream_source(dsd_opts* opts, dsd_state* state);

/** An I/Q replay's retune the capture recorded, which the read path adopted (dsd_frame_sync_note_replay_center()),
 * before it returns the first sample the new carrier carries (issue #575). With trunking off it is another
 * conventional carrier, the boundary an accepted live retune is (dsd_engine_carrier_boundary(),
 * DSD_CARRIER_BOUNDARY_REPLAY_RETUNE): the outgoing calls end and commit as a hop, while the live codes are still the
 * carrier's they were heard on, then the codes and the untrunked state go, and the carrier count moves. With
 * trunking on it is the system following itself, and under trunk scan a target switch whose snapshots carry the codes:
 * nothing changes. The frame-sync hook runs it on the decoder thread from inside a sample read, where no call-state
 * lock is held: the read paths run in protocol and frame-sync code, never under the call-state or event-layer lock. */
void dsd_engine_leave_replay_carrier(dsd_opts* opts, dsd_state* state);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_ENGINE_FRAME_PROCESSING_H_H */
