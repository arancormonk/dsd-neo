// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The symbol grid's side of the sync anchor (symbol_anchor.c): what dsd_symbol.c records and applies.
 */

#ifndef DSD_NEO_SRC_DSP_SYMBOL_ANCHOR_INTERNAL_H
#define DSD_NEO_SRC_DSP_SYMBOL_ANCHOR_INTERNAL_H

#include <dsd-neo/core/state_fwd.h>

#ifdef __cplusplus
extern "C" {
#endif

struct dsd_opts;

typedef struct dsd_symbol_anchor dsd_symbol_anchor;

/** The state's anchor, allocated on first use; NULL without a state or memory (the grid then runs as before). */
dsd_symbol_anchor* dsd_symbol_anchor_get(dsd_state* state);

/** Forget every sample and centre: the stream the grid read them from has ended. No-op before first use. */
void dsd_symbol_anchor_reset(dsd_state* state);

/**
 * The matched filter changed at the grid: everything the anchor recorded through the old filter is forgotten, as
 * dsd_symbol_anchor_reset() does. With @p content_kept (the seam took or handed back every sample the switch owed, so
 * the grid is where it was in the content) a YSF word's raw-history measurement still describes the grid, and its mark
 * stays for the frame's hunt arm (issue #1034).
 */
void dsd_symbol_anchor_filter_switched(dsd_state* state, int content_kept);

/** The grid's span changed (a fractional rate alternating it, or a new rate): a YSF word's raw-history mark and the
    walk bound to it are dropped; the recording itself goes on (issue #1034). */
void dsd_symbol_anchor_span_changed(const dsd_state* state);

/**
 * The move a named sync word asks for, measured now, at the matched filter's switch-on right behind it: the switch
 * discards the recording, and the seam takes the move as part of the samples it owes (dsd_symbol.c). Whole samples,
 * at most two either way; 0 when no sync word is pending or the recording cannot place it. Clears the pending word.
 */
int dsd_symbol_anchor_take_switch_offset(const dsd_state* state);

/** Whether the anchor still needs the grid: recording, or holding a move for it. Once not, the grid drops it from
    dsd_state::symbol_anchor_hot and touches nothing of it until the next dsd_symbol_arm_sync_anchor(). */
int dsd_symbol_anchor_hot(const dsd_symbol_anchor* anchor);

/** Whether the anchor is recording (armed for a sync word); only then do the two calls below apply. */
int dsd_symbol_anchor_recording(const dsd_symbol_anchor* anchor);

/** Whether the anchor is recording for a word the hunt reads (dsd_symbol_arm_hunt_sync_anchor()): the grid then takes
    no crossing slip, as inside a frame. A @p lastsynctype of another protocol than the one whose frame armed the hold
    (the hunt accepted its sync, or noCarrier forgot the last) ends the hold for the rest of the recording. */
int dsd_symbol_anchor_holds_grid(dsd_symbol_anchor* anchor, int lastsynctype);

/** One post-filter sample the grid consumed; @p is_centre marks the sample it took as the symbol's centre. */
void dsd_symbol_anchor_push_sample(dsd_symbol_anchor* anchor, float sample, int is_centre);

/** The symbol whose samples were just pushed is decided; measures a named sync word once it has look-ahead. */
void dsd_symbol_anchor_end_symbol(dsd_symbol_anchor* anchor, int samples_per_symbol);

/** The slip a measurement queued for the next symbol (+1 one sample more, -1 one fewer, 0 none), consumed. The NXDN48
    word's move, bound to the stream it was measured on, is dropped (0) when that stream has changed since (carrier,
    clock epoch, input interruptions, span, the seam's count of stream changes; issue #1055). */
int dsd_symbol_anchor_take_slip(dsd_symbol_anchor* anchor, const dsd_state* state);

/** Whether the slip queued now is bound to the stream it was measured on (the NXDN48 word's): the grid gives it back
    inside the symbol that takes it when that stream changes there. */
int dsd_symbol_anchor_slip_bound(const dsd_symbol_anchor* anchor);

/** Whether the stream the bound slip just taken was measured on is still the one being read. */
int dsd_symbol_anchor_bound_stamp_holds(const dsd_symbol_anchor* anchor, const dsd_state* state);

/** The grid gave back a move inside the symbol that took it, after reading @p samples past the symbol's span that it
    cannot hand back there (negative: that many fewer at the next symbol); queued as a plain move. */
void dsd_symbol_anchor_owe_samples(dsd_state* state, int samples);

/** The grid gave back a bound move inside the symbol that took it: the NXDN word's move is no longer taken. */
void dsd_symbol_anchor_raw_move_given_back(dsd_symbol_anchor* anchor);

/** Whether the slip queued now was measured on the matched-filter seam's raw history (a P25 Phase 1 or YSF word the
    hunt read with no recording armed): a filter switch keeps it, as the seam keeps the
    content position, where it discards a slip measured on the anchor's own samples. */
int dsd_symbol_anchor_slip_from_raw(const dsd_symbol_anchor* anchor);

/* Issue #1035, the YSF instant (symbol_anchor.c "The YSF instant"). */

/** Whether the grid reads YSF where the instant is measured for: C4FM at 10 samples a symbol on a stream of exactly
    48 kHz (the #1056 re-read's domain). */
int dsd_symbol_anchor_ysf_domain(const struct dsd_opts* opts, const dsd_state* state);

/** Every YSF symbol the grid may read at an instant, once its samples are in and its stream settled (after the
    symbol's last seam note), the matched filter's outputs around the instant refiltered from the seam's raw history:
    first takes a YSF measurement made at this symbol (its word's look-ahead), binding the
    tracker to it when @p may_bind and it places an instant, and expires any other; the tracker of the frame before ends
    at the look-ahead whatever the new word does. Then, with @p may_bind, reads the symbol at the tracker's offset into
    @p out_symbol, mapped onto the slicer's thresholds (and clipped to the rails when @p have_sync), and steps the
    loop. Returns 0, and ends the tracker, when it is not bound, not the symbol, span, centre or stream it was bound to,
    past its read window, the raw history does not hold the samples around the instant on the steady stream it was bound
    on, or the thresholds are not in order. */
int dsd_symbol_anchor_ysf_read(dsd_symbol_anchor* anchor, const dsd_state* state, int have_sync, int span, int may_bind,
                               float* out_symbol);
/** Ends the tracker (an unheld hunt, another filter or input, an interrupted or abandoned read, an ineligible span). */
void dsd_symbol_anchor_ysf_end(dsd_symbol_anchor* anchor);

#ifdef DSD_NEO_TEST_HOOKS
/** Tests: whether a YSF word read at 48 kHz with these crossing readings and level fit places its instant (the trust
    rule of symbol_anchor.c); -1 without memory. */
int dsd_symbol_anchor_test_instant_trusted(double recorded_offset, double nominal_offset, double instant);
/** Tests: whether the YSF instant's tracker is bound (issue #1035). */
int dsd_symbol_anchor_test_ysf_bound(const dsd_state* state);
/** Tests: whether the last YSF word the frame sync accepted came through the #1056 tolerant match. */
int dsd_symbol_anchor_test_ysf_tolerant(const dsd_state* state);
/** Tests: set the bound YSF tracker's offset to @p phase samples after the grid's centre. */
void dsd_symbol_anchor_test_ysf_set_phase(const dsd_state* state, double phase);
/** Tests: give the bound YSF tracker its whole read window again (no expiry by count before the next word). */
void dsd_symbol_anchor_test_ysf_refill(const dsd_state* state);
/** Tests: the YSF measurement the last measured word left for its look-ahead: 0 none, 1 placed (its instant, samples
    after the word's centres, in @p out_offset and the move queued with it in @p out_slip), 2 refused. */
int dsd_symbol_anchor_test_ysf_measurement(const dsd_state* state, double* out_offset, int* out_slip);
/** Tests: queue @p slip as a measurement would, on an armed anchor. */
void dsd_symbol_anchor_test_queue_slip(dsd_state* state, int slip);
/** Tests: queue @p slip as a raw-history measurement would: bound to the stream as it is now, as NXDN48's word's move
    is, or not, as P25's and YSF's are. */
void dsd_symbol_anchor_test_queue_raw_slip(dsd_state* state, int slip, int bound);
/** Tests: mark the grid placed, as a measured word does, so the next dsd_symbol_arm_hunt_sync_anchor() holds it. */
void dsd_symbol_anchor_test_place_grid(dsd_state* state);
/** Tests: whether the last named word was measured (the grid is where a sync word put it). */
int dsd_symbol_anchor_test_placed(const dsd_state* state);
/** Tests: mark a YSF word as measured on the raw history, on the stream as it is now (issue #1034). */
void dsd_symbol_anchor_test_mark_raw(dsd_state* state);
/** Tests: whether a YSF word's raw-history measurement is marked, not yet bound to a recording. */
int dsd_symbol_anchor_test_raw_mark(const dsd_state* state);
/** Tests: whether the recording is bound to a raw-measured YSF frame (its next YSF word is measured against the walk). */
int dsd_symbol_anchor_test_unwalk_bound(const dsd_state* state);
/** Tests: the NXDN word's move and where it stands (0 none, 1 queued, 2 taken); @p out_move may be NULL. */
int dsd_symbol_anchor_test_nxdn_move(const dsd_state* state, int* out_move);
#endif

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_DSP_SYMBOL_ANCHOR_INTERNAL_H */
