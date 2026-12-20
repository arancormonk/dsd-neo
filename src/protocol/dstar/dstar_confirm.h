// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Whether a D-STAR transmission has proved itself well enough to hold a hunt profile.
 *
 * processDSTAR() spends 1992 symbols on any voice sync and, before this module, could say
 * nothing about them: no return value, no error accumulator, no frame-count check. It
 * overwrites state->errs/errs2 twenty-one times and reads them never, and those are soft
 * AMBE correction counts in any case -- mbelib's Golay(23,12) maps every input to some
 * codeword, so there is no hard validity verdict hiding in them. On the 4800/2 hunt profile
 * D-STAR is the only candidate, so a false match held the profile for the largest block any
 * handler consumes (issues #391, #421).
 *
 * Two kinds of evidence answer that. A CRC-16/X.25 is proof on its own, and D-STAR offers
 * three of them: the RF header, the header rebroadcast that ICOM radios fold into slow
 * data through a transmission, and a whole D-PRS (GPS-A) record whose "$$CRCxxxx" matches
 * the CRC of its text. The "$$CRC" literal alone proves nothing (issue #800 2.10).
 *
 * A superframe that carries only filler proves none of that, so it counts as weak evidence
 * and has to repeat. That is a real check rather than a guess about quality: two counted
 * frames in a row mean a second 24-symbol sync word was matched. Either exactly -- strcmp, no
 * error budget -- within the matchless pass that would otherwise have torn the carrier down,
 * since getFrameSync() runs the no-carrier hook after DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS
 * symbols and that hook resets this module: against noise roughly 4 patterns x 1800 symbols
 * x 2^-24, about four in ten thousand per false match. Or, behind a superframe read whole
 * behind an exact word, within DSD_DSTAR_RESYNC_MAX_BIT_ERRORS bits at the one place that
 * superframe says the next word ends (issue #1124, dsd_frame_sync_hand_back_dstar_slot()):
 * 2323 of 2^24 windows of noise, about one in ten thousand more. A false confirmation still
 * dies at the next matchless pass, or one superframe later when its next word's place is
 * coasted. A real call pays at most one superframe of withheld credit, and none at all when
 * it opens with a decodable RF header.
 *
 * A superframe read on the grid behind a word too damaged to count (a coast: only on a
 * transmission this module has confirmed, and not twice in a row) is neither kind of
 * evidence nor a lack of it: its caller does not close the frame's accounting, so the weak
 * streak stands as the last word left it and nothing is reported for it.
 *
 * Sibling of src/protocol/provoice/provoice_confirm.{c,h}, src/protocol/nxdn/nxdn_confirm.{c,h},
 * src/protocol/m17/m17_confirm.{c,h} and src/protocol/dmr/dmr_confidence.{c,h}, which do the
 * same job for those protocols.
 */

#ifndef DSD_NEO_PROTOCOL_DSTAR_DSTAR_CONFIRM_H
#define DSD_NEO_PROTOCOL_DSTAR_DSTAR_CONFIRM_H

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief How much a passing check is worth. */
typedef enum {
    DSTAR_EVIDENCE_WEAK = 1,  /**< A superframe that decoded but checked nothing. */
    DSTAR_EVIDENCE_STRONG = 2 /**< A CRC-16/X.25: RF header, slow-data header or a whole D-PRS record. */
} dstar_evidence;

/** @brief Frames of weak evidence in a row that together confirm a transmission. */
#define DSTAR_CONFIRM_WEAK_OBSERVES   2U

/** @brief How long a scan quiet check waits for the superframe that completes a weak streak (issue #834): two
 * superframes (2016 symbols at 4800 symbols/s are 420 ms each). */
#define DSTAR_CONFIRM_PARTIAL_HOLD_MS 840U

/** @brief Forget everything learned about the current transmission (dstar_tx_begin() included): the carrier ended. */
void dstar_confirm_reset(dsd_state* state);

/**
 * @brief A transmission boundary (an RF header, decoded or not, or the carrier's end): the next transmission begins.
 * Advances dsd_state::dstar_tx_seq, so every slow-data assembly bound to the transmission before resets
 * (dstar_sd_state.h dstar_sd_binding); clears the call a header named (dsd_state::dstar_tx_call_epoch), the D-PRS
 * record and the text message being assembled. Confirmation is left to dstar_confirm_reset().
 */
void dstar_tx_begin(dsd_state* state);

/**
 * @brief The transmission names no call any more, within it (a checked header that names no voice call, issue #800):
 * clears dsd_state::dstar_tx_call_epoch and the reception it holds on. A D-PRS record or text message assembled under
 * that naming resets at its next use (its dstar_sd_binding names a call no longer named); one assembled while no call
 * was named goes on. The transmission and its confirmation stay.
 */
void dstar_tx_unname(dsd_state* state);

/** @brief Start a frame's evidence accounting; call once before decoding its contents. */
void dstar_confirm_begin_frame(dsd_state* state);

/**
 * @brief Report a check this frame passed.
 *
 * Strong evidence confirms immediately. Weak evidence counts once per frame however many
 * times it is reported, and confirms on the DSTAR_CONFIRM_WEAK_OBSERVES'th frame in a row. Where a
 * signal search hears the confirmation, the scan hears it too, through @p opts
 * (dsd_frame_sync_hook_content_evidence(), issue #834): PROVEN for strong evidence, the CRC-checked content;
 * SYNC_ONLY (DSTAR_CONFIRM_PARTIAL_HOLD_MS) for each frame of a weak streak that confirmed (issue #890), which plays the
 * audio but is no content or activity to any scan. @p opts may be NULL (no quiet check).
 */
void dstar_confirm_note_evidence(const dsd_opts* opts, dsd_state* state, dstar_evidence evidence);

/**
 * @brief Close a frame's accounting; a frame that proved nothing breaks the weak streak.
 *
 * A superframe that ends with only its weak evidence, its streak still short, is PARTIAL to a scan
 * quiet check through @p opts (DSTAR_CONFIRM_PARTIAL_HOLD_MS, issue #834): the next superframe
 * completes it. @p opts may be NULL (no quiet check).
 */
void dstar_confirm_end_frame(const dsd_opts* opts, dsd_state* state);

/** @brief Whether the current transmission has proved itself. */
int dstar_confirm_is_confirmed(const dsd_state* state);

/**
 * @brief Whether the confirmation was earned in the transmission being read (dsd_state::dstar_tx_seq as it stands): a
 * CRC of its own, or DSTAR_CONFIRM_WEAK_OBSERVES frames of weak evidence in a row of its own
 * (dsd_state::dstar_tx_weak_words: a streak the transmission before began, which runs on across an RF header, is not
 * counted for it).
 *
 * An RF header begins another transmission and leaves the confirmation standing (issue #890: the voice behind a
 * header whose CRC failed still plays on it). That is not this transmission's proof: on it alone the decoder tells
 * the hunt no place for the next resynchronization word and coasts no damaged one (issue #1124). An exact word tells
 * the place of the next on its own, confirmed or not; a coast always wants this transmission's own confirmation.
 */
int dstar_confirm_holds_for_tx(const dsd_state* state);

/**
 * @brief Report the transmission a D-STAR CRC proved to trunk scan's policy table (issue #890, D4): an RF header, a
 * slow-data header or a D-PRS record, the only D-STAR content a scan hold opens or renews on (the resynchronization
 * words carry no CRC, so their streak never reports). @p data_known and @p data: whether the transmission is known to
 * be a data one, from a header's DATA flag (JARL STD 6.0 section 6.4). D-STAR names stations by callsign and carries no
 * encryption, so that is the whole identity; the party is never known.
 */
void dstar_report_scan_activity(const dsd_opts* opts, const dsd_state* state, int data_known, int data);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_PROTOCOL_DSTAR_DSTAR_CONFIRM_H */
