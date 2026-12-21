// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Sync-anchored correction of the open-loop FSK symbol grid inside a frame.
 *
 * The grid only slips on zero crossings while it hunts for a sync
 * (symbol_adjust_timing_index()). A decoder that reads burst after burst without
 * going back to the hunt -- DMR BS does for the length of a repeater call -- left
 * it open loop, so any offset between the transmitter's symbol clock and the
 * sample clock walked the sampling instant off the symbols until the burst
 * reader lost the next sync (issue #729).
 *
 * A protocol that reads a sync word it knows inside a frame names it here. One
 * symbol later, with room to look either side, the samples the grid decided
 * those symbols on are correlated against the sync word's levels at every
 * sub-symbol shift, and the grid moves one sample towards the best fit when that
 * fit is more than half a sample away. One sample per sync word bounds the
 * correction, and a sync word averages 24 symbols, so noise that makes the
 * per-crossing slip chatter does not move it.
 */

#ifndef DSD_NEO_DSP_SYMBOL_ANCHOR_H
#define DSD_NEO_DSP_SYMBOL_ANCHOR_H

#ifdef __cplusplus
extern "C" {
#endif

struct dsd_opts;
struct dsd_state;

/** Longest sync word an anchor takes, in symbols. */
#define DSD_SYMBOL_ANCHOR_MAX_SYMS          48

/** NXDN's frame sync word and the LICH behind it, in symbols (NXDN TS 1-A 4.4, 4.5.3). */
#define DSD_SYMBOL_ANCHOR_NXDN_FSW_SYMBOLS  10
#define DSD_SYMBOL_ANCHOR_NXDN_LICH_SYMBOLS 8

/**
 * @brief Start recording for a sync word that is about to be read.
 *
 * The grid records the samples a measurement needs only between this call and the measurement (or 64 symbols, if no
 * sync word is named), so a decoder pays for the anchor around its sync words, not on every sample. Call it at least
 * one symbol before the sync word's first symbol is read, so the measurement has samples to shift into.
 */
void dsd_symbol_arm_sync_anchor(struct dsd_state* state);

/**
 * @brief Start recording for a sync word the frame-sync hunt is about to read, and hold the grid for it.
 *
 * NXDN, YSF, DMR MS and P25 Phase 1 on C4FM read a frame or burst, then go back to the hunt for the next one's sync
 * word. The hunt's crossing loop slips the grid a sample at a time on that word's zero crossings, and a fixed word's
 * crossings pull it to a fixed place: the inner symbols in NXDN's and YSF's words (and an MS burst's first crossings
 * after the gap) sat clean frames one or two samples off their symbols, and the alternating crossings that end P25's
 * word, acted on a symbol late, a sample past them, a phase the frame then kept. Called where the frame or burst ends,
 * right ahead of the next word, this arms a recording as dsd_symbol_arm_sync_anchor() does and, once a measured word
 * has placed the grid, keeps the crossing loop off it until the word is measured or the recording lapses (64 symbols),
 * so the word is read on the grid the frame left and the measurement corrects that grid alone, as on a DMR BS call. A
 * grid no word placed (the first frame after acquisition, a recording that lapsed or could not be measured, a word
 * named with no recording armed, a reset) stays the crossing loop's. The hold is the arming protocol's (NXDN, YSF, DMR
 * or P25 Phase 1, from dsd_state::lastsynctype now): once lastsynctype names another protocol, the hunt having accepted
 * its sync, the hold ends. The decoder that accepts the word names it (dsd_symbol_note_sync_anchor()).
 */
void dsd_symbol_arm_hunt_sync_anchor(struct dsd_state* state);

/**
 * @brief Keep a recording going across a run that announces a sync word without saying when it comes.
 *
 * M17's preamble runs for up to 192 symbols ahead of its LSF or BERT sync word. Called once a symbol while the run
 * lasts, this arms a recording that is not running and keeps a running one from lapsing, without restarting it, so
 * the sync word's measurement has the run's last symbols to work with.
 */
void dsd_symbol_hold_sync_anchor(struct dsd_state* state);

/**
 * @brief Name the sync word the symbol grid just read.
 *
 * The last @p count symbols getSymbol() returned were @p sync_dibits ('0'..'3',
 * oldest first). A later symbol measures the grid against them and may move it
 * by up to two samples. Ignored on a grid without sub-symbol structure (one
 * sample per symbol), with a count outside 1..DSD_SYMBOL_ANCHOR_MAX_SYMS, without
 * a recording armed by dsd_symbol_arm_sync_anchor(), or before it holds that
 * many symbols. The measurement needs a symbol of samples before the first named
 * centre, so a word whose recording starts on its first symbol is named from its
 * second.
 */
void dsd_symbol_note_sync_anchor(const struct dsd_state* state, const char* sync_dibits, int count);

/**
 * @brief Name the YSF sync word the symbol grid just read, as dsd_symbol_note_sync_anchor() does, for a word that may
 * have been read while the hunt's crossing loop walked the grid.
 *
 * A word read into a recording is measured twice, on the recorded centres and on the grid without the slips (as
 * dsd_symbol_note_p25p1_sync_anchor() measures it), and the grid moves only as far as both readings agree: the smaller
 * of two moves the same way, none when they disagree or either reading declines. A word read on a held grid has no
 * slips inside it and the two readings are one. Issue #938: the recorded centres of a clean word asked for two samples
 * where it needed one, and the next word, held on that grid, lost an inner symbol and its frame; the walk-free reading
 * alone overshot in noise.
 *
 * A word read with no recording armed (the first after an acquisition, a lapse, a reset, a cut frame or one whose FICH
 * named no payload) is measured on the matched-filter seam's raw history as dsd_symbol_note_p25p1_sync_anchor()
 * measures P25's, so the frame behind it is read on a measured grid (issue #1034). The next word, read into the
 * recording that frame arms, is measured walk-free and against the crossing loop's walk since that arm undone, and the
 * grid moves only as far as those two agree: the loop walks a measured grid about two samples back inside a YSF word.
 */
void dsd_symbol_note_walked_sync_anchor(struct dsd_state* state, const char* sync_dibits, int count);

/** Issue #1035: a verified YSF terminator ended the transmission: the frame's sub-sample instant ends with it, so
    nothing after the terminator is read at it. */
void dsd_symbol_end_ysf_transmission(const struct dsd_state* state);

/** Issue #1035: the hunt accepted a YSF word through the #1056 tolerant match (@p tolerant) or exactly. Only an exact
    match places a sub-sample instant. */
void dsd_symbol_ysf_note_accept(const struct dsd_state* state, int tolerant);

/** The span dsd_symbol_reread_ysf_word() reads at: 10 samples a symbol, where the raw measurement of YSF's word was
    measured (48 kHz). */
#define DSD_YSF_REREAD_SPS 10

/** Which YSF word dsd_symbol_reread_ysf_word() read again (issue #1056). */
typedef enum {
    DSD_YSF_REREAD_NONE = 0,      /**< none: outside its domain, a stream changed, or not enough history */
    DSD_YSF_REREAD_ACQUIRING = 1, /**< a word read with no recording armed (the one that acquires a transmission) */
    DSD_YSF_REREAD_RECORDED = 2,  /**< the word read into the recording the YSF frame before it armed */
} dsd_ysf_reread_word;

/**
 * @brief Read the YSF frame sync the hunt has just read (its last symbol the newest) again, on the matched-filter
 * seam's raw history, where the grid should have read it (issue #1056).
 *
 * The 20 symbols on the grid without the crossing loop's walk, ending at the word's last centre, moved as far as the
 * raw measurement of a word read with no recording armed moves the grid (dsd_symbol_note_walked_sync_anchor(): dead
 * zone, rounding and cap), through the filter the hunt read the word with, each the mean of the C4FM slicer's window
 * (centre - 1 to centre + 2). Read-only: changes no anchor or seam state.
 *
 * Only on C4FM slicing (rf_mod 0) at 10 samples a symbol on a stream of exactly 48 kHz, every sample of the word taken
 * live at one span, and only for
 * a word read with no recording armed or for the first 20 symbols of the recording a YSF frame armed while the hunt
 * named YSF (@p named_sync). Declines when a stream change could lie inside its reach: any sample it reads from before the
 * stream last changed, a stamp a matcher moved since the last symbol, an interrupted read. A tune still to land (a trunk
 * request pending, an off-thread tune not reconciled) is the caller's to rule out first: the frame sync owns those.
 *
 * @param named_sync   dsd_state::lastsynctype as it stood before this symbol's matchers ran: a matcher may write it
 *                     without accepting anything (an uncorroborated NXDN hit).
 * @param sync_dibits  The word's 20 dibits, oldest first, in the polarity the hunt is testing.
 * @param stop_on_sign Nonzero to stop, with DSD_YSF_REREAD_NONE, at the first symbol whose sign (against 0) is not the
 *                     word's: a reading that is to be the word in full is no use past that, and noise stops early.
 * @param out_values   The 20 re-read symbols, oldest first.
 * @return A dsd_ysf_reread_word: which word was read, or DSD_YSF_REREAD_NONE.
 */
int dsd_symbol_reread_ysf_word(const struct dsd_opts* opts, const struct dsd_state* state, int named_sync,
                               const char* sync_dibits, int stop_on_sign, float* out_values);

/**
 * @brief Name the P25 Phase 1 sync word the symbol grid just read (C4FM), as dsd_symbol_note_sync_anchor() does.
 *
 * The word is measured against the grid its symbols would have had without the slips the hunt's crossing loop took
 * while reading it, ending at its last centre: the first word after acquisition, a lapse or a reset is read on a grid
 * nothing holds, and the frame behind it goes on from that last centre. Only the P25 Phase 1 frame sync calls it; YSF
 * measures its word both ways (dsd_symbol_note_walked_sync_anchor()), NXDN names its word through
 * dsd_symbol_note_nxdn_sync_anchor(), and every other caller's word is measured on the centres it was read on, whatever
 * dsd_state::lastsynctype says. YSF's word read with no recording armed, and NXDN48's, are measured on the raw history
 * the same way.
 *
 * With no recording armed (the word that acquires a transmission, or the first after a lapse or a reset), the word is
 * measured on the raw samples the matched-filter seam keeps (dsd_matched_filter_seam), at a whole number of samples a
 * symbol, and the grid moves at the next symbol when the word sits at least three quarters of a sample off it (a dead
 * zone on the offset).
 */
void dsd_symbol_note_p25p1_sync_anchor(struct dsd_state* state, const char* sync_dibits, int count);

/**
 * @brief Name the NXDN frame sync word the hunt just accepted (all ten symbols, @p fsw_dibits oldest first).
 *
 * A word read into a recording (the FSW after a frame read whole) is named from its second symbol, as
 * dsd_symbol_note_sync_anchor() names any word. A word read with no recording armed (the word that acquires a
 * transmission, or the first after a lapse) on NXDN48 sliced as GFSK at 20, 30 or 40 samples a symbol, where the
 * stream's rate is known and exactly that span times 2400, is measured on the matched-filter seam's raw history as P25 Phase 1's is (its
 * symbols 2-9, where the crossings beside its two inner symbols pair off), and the grid moves at the next symbol, up to
 * just under half a symbol, when the word sits an eighth of a symbol off it or more (issue #1055). NXDN48's crossing
 * loop leaves the grid up to six samples of 20 off, where a frame reads with errors from about three. The move is
 * stamped with the stream it was measured on, and the frame settles it once its LICH is read
 * (dsd_symbol_settle_nxdn_sync_anchor()).
 */
void dsd_symbol_note_nxdn_sync_anchor(const struct dsd_opts* opts, struct dsd_state* state, const char* fsw_dibits);

/**
 * @brief Settle the move dsd_symbol_note_nxdn_sync_anchor() queued for the frame whose LICH was just read.
 *
 * A move still queued is cancelled whatever @p lich_ok says: the frame was not read on it. With @p lich_ok zero (the
 * LICH failed its parity, direction or profile check, so the word was no FSW of the frame followed) a move taken on the
 * stream it was measured on is given back at the next symbol. With @p lich_ok set it returns 1 when the LICH's
 * DSD_SYMBOL_ANCHOR_NXDN_LICH_SYMBOLS symbols were all read on the moved grid: the move was taken at the first, on the
 * stream it was measured on, and exactly that many symbols were committed since, with no input fallback pending; the
 * frame then sets the slicer from them, only to widen its rails (dsd_sync_widen_thresholds_outer_only()), since the
 * FSW's warm start was measured on the hunt's grid. Returns 0 otherwise, and always clears the move.
 */
int dsd_symbol_settle_nxdn_sync_anchor(struct dsd_state* state, int lich_ok);

struct dsd_matched_filter_seam_mark;

/**
 * @brief Note where a P25 Phase 1 word the grid just read lies in the matched-filter seam's raw history, without
 * measuring it (C4FM).
 *
 * For a word that may be no word at all (one the hunt accepted within a tolerance, which its NID has yet to confirm):
 * nothing about the grid or the anchor changes, and @p out (the word's last @p count symbols) is all that is written.
 * dsd_symbol_note_p25p1_marked_sync_anchor() measures it later. @p out is left invalid when a recording is armed (the
 * word is the recording's, which a tolerant word is not named to) or when dsd_symbol_note_p25p1_sync_anchor() could not
 * have measured the word on the seam now.
 */
void dsd_symbol_mark_p25p1_sync_anchor(const struct dsd_state* state, int count,
                                       struct dsd_matched_filter_seam_mark* out);

/**
 * @brief Measure the P25 Phase 1 word @p mark noted, now that it is known to be one, as
 * dsd_symbol_note_p25p1_sync_anchor() measures a word read with no recording armed (C4FM).
 *
 * The grid read the samples since the mark at have_sync, where nothing moves it, so the word's offset is the frame
 * grid's still: the move it asks for is queued for the next symbol, with the same dead zone, and the grid is not
 * placed for a hold. The word is found again behind the samples the seam took since the mark; it measures nothing when
 * the seam has lost it (overwritten, or forgotten across a stream seam), when the grid's span changed, or when a
 * recording is armed. Returns 1 when the word was measured (moved or not).
 */
int dsd_symbol_note_p25p1_marked_sync_anchor(struct dsd_state* state, const struct dsd_matched_filter_seam_mark* mark,
                                             const char* sync_dibits, int count);

/**
 * @brief Where a known run of symbols sits against the grid that decided it.
 *
 * @param samples            Post-filter samples, oldest first.
 * @param sample_count       Number of samples.
 * @param centres            Index into @p samples of the sample the grid took as each symbol's centre.
 * @param dibits             The symbols' dibits ('0'..'3').
 * @param count              Number of symbols.
 * @param samples_per_symbol The grid's samples per symbol.
 * @param out_offset         Where the symbols' centres sit relative to the grid's, in samples (positive: later),
 *                           refined between samples. The levels' sign is taken from the data, so an inverted
 *                           signal measures the same.
 * @return 1 when @p out_offset was written; 0 when the samples cannot place the symbols (too few samples around
 *         them, a grid without sub-symbol structure, a flat trace).
 */
int dsd_symbol_anchor_measure_offset(const float* samples, int sample_count, const int* centres, const char* dibits,
                                     int count, int samples_per_symbol, double* out_offset);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_DSP_SYMBOL_ANCHOR_H */
