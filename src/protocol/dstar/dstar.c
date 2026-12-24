// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/protocol/dstar/dstar.h>
#include <dsd-neo/protocol/dstar/dstar_const.h>
#include <dsd-neo/protocol/dstar/dstar_header.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/telemetry.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dstar_confirm.h"
#include "dstar_sd_state.h"

/*
 * The voice stream behind a sync (JARL STD 6.0 section 4.1.2): frames of 72 voice symbols and 24 data symbols, one bit
 * a symbol, the bits as the slicer reads them under the sync's polarity (digitize()). Every 21st data frame carries the
 * resynchronization word; after an RF header the stream is voice frame 0 and then that word. The 48-bit end pattern
 * closes the transmission.
 */
enum {
    DSTAR_VOICE_SYMBOLS = 72,
    DSTAR_DATA_SYMBOLS = 24,
    DSTAR_SUPERFRAME_FRAMES = 21, /* voice frames 1-20, each with its data frame, then voice frame 0 of the next */
    DSTAR_END_BITS = 48,
    DSTAR_HEADER_SYMBOLS = 660,
    /* The symbols before the data frame that go back to the hunt with the ones read of it (issue #1124): with them a
       resynchronization word that arrives up to this many symbols early is in the hunt's window where it ends, and is
       matched exactly there, before the place it was expected at can be coasted. */
    DSTAR_SLOT_LEAD_SYMBOLS = DSTAR_DATA_SYMBOLS - 1,
};

/* JARL STD 6.0 section 4.1.2 (d): 10 bits of bit synchronization and the 7-bit M-sequence "1101000" twice. */
#define DSTAR_RESYNC_WORD        0xAAB468U
/* JARL STD 6.0 section 4.1.2 (g)-(h): 32 bits of bit synchronization, "000100110101111" and a 0. DSDcc's termination
   sequence and MMDVM's END_SYNC_DATA are the same 48 bits (55 55 55 55 C8 7A in the bit order of the air). */
#define DSTAR_END_PATTERN        UINT64_C(0xAAAAAAAA135E)
#define DSTAR_END_MASK           UINT64_C(0xFFFFFFFFFFFF)
/* Wrong bits (of its 48) the end pattern may have and still end the transmission (issue #1124). No code protects the
   pattern, and it is sent once: at 3 % bit errors three ends in four arrive with a bit wrong, and the call then goes on
   into whatever follows. JARL STD 6.0 defines no tolerance; MMDVM takes its last 32 bits within 1, MMDVM_HS all 48
   within 1, DStarRepeater's sound-card modem 32 within 3, each at any bit. Here on the 24-symbol grid only, where 48
   fair bits pass at 18473 / 2^48, about 6.6e-11 a step; bit synchronization, the slow-data filler, the scrambler
   sequence and the silence frame of section 6.6 are 10 bits or more away. */
#define DSTAR_END_MAX_BIT_ERRORS 3

/*
 * The last bits read of the transmission's frames, for the end pattern: newest in bit 0, @c count of them (at most
 * 48) read since the header or the sync the frames follow; @c max_errors, the wrong bits a match may have
 * (DSTAR_END_MAX_BIT_ERRORS; 0 for a symbol capture, which is matched exactly as before: dstar_end_window_init()).
 * @c clock and @c read: the symbol clock when the frames' read began and the symbols read since, for the reads that
 * committed none (dstar_read_lost()).
 *
 * The pattern is matched within that many bits, on the 48 bits that end on a boundary of the frames' 24-symbol grid (a
 * voice frame is three such steps, a data frame one). Transmitters do not agree on where in the grid it starts: JARL
 * puts it on the last data frame (section 4.1.2 (g)), as the capture behind DECODE_IQ_DSTAR has it; MMDVM sends it
 * after the last data frame, where a voice frame would start (DStarTX.cpp); MMDVMHost's end frame ends it with a data
 * frame (DSTAR_END_PATTERN_BYTES). MMDVM's receiver (DStarRX.cpp) and DSDcc (dstar.cpp) look for it at any symbol.
 * Matching it only on the grid, and only whole, keeps the chance of reading voice or slow data as an end at
 * DSTAR_END_MAX_BIT_ERRORS's figure per step.
 *
 * A limit: in MMDVMHost's placement the pattern's first half is the last 24 symbols of a voice frame, which is read
 * whole and played before the data frame after it completes the match, so that frame (20 ms of bit synchronization
 * decoded as voice) reaches the vocoder. Every other placement is matched before its voice frame plays.
 */
typedef struct {
    uint64_t bits;
    int count;
    int max_errors;
    uint64_t clock;
    uint64_t read;
} dstar_end_window;

/* Whether the input replays symbols a capture stored. What its hunt read it stored as signs, which an in-frame reader
   takes back as its dibits (apply_symbol_replay_fixup()), and a superframe that hunt searched through cannot be read
   from them: a capture is decoded as captures were before, with the exact end pattern, the slot read as it was and no
   expected word (issue #1124). One written by a run that took a tolerant word, a coast or a damaged end can
   therefore play other frames than that run did: usually fewer, and more where an end that run took is read
   through. */
static int
dstar_input_is_symbol_capture(const dsd_opts* opts) {
    return opts->audio_in_type == AUDIO_IN_SYMBOL_BIN || opts->audio_in_type == AUDIO_IN_SYMBOL_FLT;
}

static void
dstar_end_window_init(const dsd_opts* opts, const dsd_state* state, dstar_end_window* w) {
    DSD_MEMSET(w, 0, sizeof(*w));
    w->max_errors = dstar_input_is_symbol_capture(opts) ? 0 : DSTAR_END_MAX_BIT_ERRORS;
    w->clock = state->symbol_clock;
}

static void
dstar_end_window_push(dstar_end_window* w, int dibit) {
    w->bits = ((w->bits << 1) | (uint64_t)(dibit & 1)) & DSTAR_END_MASK;
    if (w->count < DSTAR_END_BITS) {
        w->count++;
    }
    w->read++;
}

/* Whether the last @p len bits read are the end pattern's first @p len (0 < len <= 48) within the window's wrong
   bits: with a tolerance, any 1 to 3 bits are. */
static int
dstar_end_window_starts_pattern(const dstar_end_window* w, int len) {
    if (len <= 0 || len > DSTAR_END_BITS || w->count < len) {
        return 0;
    }
    const uint64_t mask = (UINT64_C(1) << (unsigned)len) - 1U;
    const uint64_t wrong = (w->bits ^ (DSTAR_END_PATTERN >> (unsigned)(DSTAR_END_BITS - len))) & mask;
    return dsd_popcount64(wrong) <= w->max_errors;
}

static int
dstar_end_window_is_end(const dstar_end_window* w) {
    return dstar_end_window_starts_pattern(w, DSTAR_END_BITS);
}

/* How a run of frames ended. */
typedef enum {
    DSTAR_READ_ON = 0, /* read whole: the stream goes on */
    DSTAR_READ_LOST,   /* a carrier boundary, an input interruption or a break in the stream cut it: dropped, as on a
                          sync loss */
    DSTAR_READ_END,    /* the end pattern ended it, and the transmission */
} dstar_read_outcome;

/* The stream a D-STAR read began on: the carrier count (issue #575), and the symbol clock's epoch and input (issue
 * #1124). The epoch moves when the stream a read is taking symbols from skips with no carrier boundary and no
 * interruption to say so (a TCP PCM input that reconnected, an I/Q replay loop that restarted on the same centre, an
 * RTL stream flush inside a read); the input, when another one took over. What is read after either is no
 * continuation of the frames before it. */
typedef struct {
    uint32_t carrier_seq;
    uint32_t epoch;
    uint32_t input;
} dstar_read_start;

static dstar_read_start
dstar_read_begin(const dsd_state* state) {
    const dstar_read_start start = {state->carrier_seq, state->symbol_clock_epoch, state->symbol_clock_input};
    return start;
}

/* The stream skipped or was replaced since the read began, with the carrier count unmoved. */
static int
dstar_read_stream_broke(const dsd_state* state, const dstar_read_start* start) {
    return state->symbol_clock_epoch != start->epoch || state->symbol_clock_input != start->input;
}

/* The input ended under the frames' reads (@p w, NULL before any): a fallback is pending, a read committed no symbol,
 * or the reader asked the run to stop (a symbol file commits the erasure it stands in for its missing last symbol
 * and raises the exit flag, as dsd_state_note_input_end() takes it for other decoders). A frame's read stops on the
 * first such symbol: nothing more is asked of an input that is over, and the symbol capture (-c) records no more of
 * what the reader stands in. */
static int
dstar_input_is_over(const dsd_state* state, const dstar_end_window* w) {
    return state->input_fallback_pending || dsd_exitflag_load() == 1
           || (w != NULL && state->symbol_clock - w->clock != w->read);
}

/* A frame's read goes no further (dstar_read_lost() holds for its caller): the input is over, or the stream changed
 * under it. What a changed stream sends next is the new stream's, and reading the frame out would take an exact word
 * of it from the hunt. */
static int
dstar_frame_read_stops(const dsd_state* state, const dstar_read_start* start, const dstar_end_window* w) {
    return dstar_input_is_over(state, w) || dstar_read_stream_broke(state, start);
}

/* A carrier boundary, an input interruption (dsd_state_frame_read_lost()) or a break in the stream cut the read; or
 * the input ended under it, and what the reader stands in is no part of the transmission (issue #1124: a coasted
 * superframe would otherwise be decoded whole from an input that is over). An ended input shows in one of two ways,
 * neither an interruption: a file or TCP input that falls back to another (dsd_state::input_fallback_pending) goes on
 * committing zeros until the frame ends; a headless one returns with no symbol committed, so the clock falls behind
 * the frames' reads (@p w, NULL before any). */
static int
dstar_read_lost(const dsd_state* state, const dstar_read_start* start, const dstar_end_window* w) {
    return dsd_state_frame_read_lost(state, start->carrier_seq) || dstar_read_stream_broke(state, start)
           || dstar_input_is_over(state, w);
}

/* The transmission ends on a stream that broke under it, where no carrier boundary follows to end it (the engine's
 * boundary pass does that for a carrier change). What it had confirmed, its weak streak and what slow data it was
 * assembling are the stream left's: a word of the new stream completes no streak the old one began and plays nothing
 * on its confirmation. Its call ends as on a teardown (not as on a sync loss, which the next call on the slot may
 * resume) and its capture closes, so what the new stream plays is put on neither. */
static void
dstar_retire_transmission(dsd_opts* opts, dsd_state* state) {
    dsd_mbe_out_close_protocol(opts, state, DSD_MBE_OUT_SLOT1, DSD_SYNC_DSTAR_HD_POS);
    dsd_mbe_end_voice(state, 0, DSD_VOICE_PROTOCOL_DSTAR);
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) > 0 && DSD_SYNC_IS_DSTAR(call.protocol)
        && dsd_call_state_end_ex(state, 0U, 0.0, DSD_CALL_END_EXPLICIT) > 0) {
        dsd_event_sync_slot(opts, state, 0U);
    }
    dstar_confirm_reset(state);
}

/* A break in the stream alone cut a read (dstar_retire_transmission()): not one that came with a carrier boundary or
 * an interruption, which the engine acts on first (a stream gap ends the calls as on a sync loss, which the same call
 * may resume); what the engine then leaves standing, the next D-STAR read retires (dstar_read_ended_on_stream()).
 * 1 when it did. */
static int
dstar_retire_on_stream_break(dsd_opts* opts, dsd_state* state, const dstar_read_start* start) {
    if (!dstar_read_stream_broke(state, start) || dsd_state_frame_read_lost(state, start->carrier_seq)) {
        return 0;
    }
    dstar_retire_transmission(opts, state);
    return 1;
}

/* A D-STAR read begins: the stream it begins on, after the transmission was retired if that is not the stream the
 * last D-STAR read ended on (the break came while the hunt read: a TCP input that reconnected or a replay loop that
 * restarted between two superframes), so nothing the old stream confirmed plays, places or coasts anything on the
 * new one. Only a transmission that still stands as that read left it: one the engine ended meanwhile (a carrier
 * boundary, a stream gap, a no-carrier pass: each moves dsd_state::dstar_tx_seq) is the engine's, and its call ends
 * as the engine ended it. The mark lives in the D-STAR state extension (dstar_stream_mark); a state that could not
 * create it marks no stream, and only a break under a read ends a transmission there. */
static dstar_read_start
dstar_read_begin_on_stream(dsd_opts* opts, dsd_state* state) {
    dstar_sd_state* sd = dstar_sd_st(state);
    if (sd == NULL) {
        return dstar_read_begin(state);
    }
    dstar_stream_mark* mark = &sd->stream;
    const int other_stream = mark->epoch != state->symbol_clock_epoch || mark->input != state->symbol_clock_input;
    if (mark->seen && other_stream && mark->tx_seq == state->dstar_tx_seq) {
        dstar_retire_transmission(opts, state);
    }
    mark->seen = 1U;
    mark->epoch = state->symbol_clock_epoch;
    mark->input = state->symbol_clock_input;
    mark->tx_seq = state->dstar_tx_seq;
    return dstar_read_begin(state);
}

/* A D-STAR read ended: the stream it ended on and the transmission it ended in (dstar_read_begin_on_stream()). A
 * read the stream broke under whose transmission was not retired there (@p retired 0: a carrier boundary or an
 * interruption came with the break) leaves the stream it began on, so the next read sees the break and retires the
 * transmission if the engine has not ended it by then. */
static void
dstar_read_ended_on_stream(dsd_state* state, const dstar_read_start* start, int retired) {
    dstar_sd_state* sd = dstar_sd_st(state);
    if (sd == NULL) {
        return;
    }
    /* The extension could not be created when the read began and can be now: the mark is the stream the read began
       on, as dstar_read_begin_on_stream() would have left it. */
    if (!sd->stream.seen) {
        sd->stream.seen = 1U;
        sd->stream.epoch = start->epoch;
        sd->stream.input = start->input;
    }
    sd->stream.tx_seq = state->dstar_tx_seq;
    if (!retired && dstar_read_stream_broke(state, start)) {
        return;
    }
    sd->stream.epoch = state->symbol_clock_epoch;
    sd->stream.input = state->symbol_clock_input;
}

/* What a frame's read returns besides the end pattern's place: the read stopped on an exact sync word
   (dstar_coast_meets_sync_word()), which the caller hands back to the hunt. */
enum { DSTAR_FRAME_MEETS_WORD = -1 };

/* Whether the frames are read at inverted polarity (the sync's, voice or header). */
static int
dstar_reads_inverted(const dsd_state* state) {
    return state->synctype == DSD_SYNC_DSTAR_VOICE_NEG || state->synctype == DSD_SYNC_DSTAR_HD_NEG;
}

/* Whether the last 24 symbols, as the hunt reads them (the sign of each: dsd_frame_sync_symbol_sign_back()), are an
   exact D-STAR sync word: the resynchronization word or a header's, in either polarity; with @p own_word_only, only
   the resynchronization word in the polarity the frames are read in. */
static int
dstar_hunt_reads_sync_word(const dsd_state* state, int own_word_only) {
    static const char* const words[] = {DSTAR_SYNC, INV_DSTAR_SYNC, DSTAR_HD, INV_DSTAR_HD};
    char window[DSTAR_DATA_SYMBOLS];
    for (int i = 0; i < DSTAR_DATA_SYMBOLS; i++) {
        window[i] = dsd_frame_sync_symbol_sign_back(state, DSTAR_DATA_SYMBOLS - 1 - i);
    }
    if (own_word_only) {
        return memcmp(window, words[dstar_reads_inverted(state) ? 1 : 0], DSTAR_DATA_SYMBOLS) == 0;
    }
    for (size_t k = 0U; k < sizeof(words) / sizeof(words[0]); k++) {
        if (memcmp(window, words[k], DSTAR_DATA_SYMBOLS) == 0) {
            return 1;
        }
    }
    return 0;
}

/* A coasted superframe (@p coasted) is read where an exact hunt would be hunting, so every symbol of it is looked at
 * as that hunt would look at it: an exact D-STAR sync word that ends on the symbol just read stops the read. It is
 * the header of a transmission that began behind a lost end, or a resynchronization word off the grid the coast
 * assumed (a slip of more symbols than the slot's read sees), and reading on would play it as voice and lose it to
 * the hunt (issue #1124). A coast is never taken on a symbol capture. */
static int
dstar_coast_meets_sync_word(const dsd_state* state, int coasted) {
    return coasted && dstar_hunt_reads_sync_word(state, 0);
}

/* One voice frame, 24 symbols at a time: its 72 symbols land on the interleave schedule, each cell with its symbol's
 * bit and the confidence in it (issue #599); the 24 cells the schedule never reaches stay bit 0 at reliability 0,
 * which the decoder never reads. Returns the step (1-3, each 24 symbols) at whose end the 48 bits read are the end
 * pattern, as soon as they are, or 0: the rest of the frame is not read, it is no part of this transmission. A match on
 * step 1 holds the data frame before the voice frame; one on step 2 or 3 holds none. The read also stops, with 0, on
 * the first symbol an ended input did not supply or a changed stream sent (dstar_frame_read_stops(), @p start the
 * stream the read began on: the caller's dstar_read_lost() holds), and, in a coasted superframe (@p coasted), with
 * DSTAR_FRAME_MEETS_WORD on an exact sync word. */
static int
dstar_read_voice_frame(dsd_opts* opts, dsd_state* state, dsd_vocoder_soft_bit ambe_fr[4][24], dstar_end_window* w,
                       const dstar_read_start* start, int coasted) {
    DSD_MEMSET(ambe_fr, 0, sizeof(dsd_vocoder_soft_bit) * 4U * 24U);
    for (int i = 0; i < DSTAR_VOICE_SYMBOLS; i++) {
        float symbol = 0.0f;
        const int dibit = getDibitAndSoftSymbol(opts, state, &symbol);
        dsd_vocoder_soft_bit* cell = &ambe_fr[dstar_interleave_w[i]][dstar_interleave_x[i]];
        cell->bit = (uint8_t)(dibit & 1);
        cell->reliability = dsd_two_level_symbol_reliability(opts, state, symbol);
        dstar_end_window_push(w, dibit);
        if (dstar_frame_read_stops(state, start, w)) {
            return 0;
        }
        if ((i % DSTAR_DATA_SYMBOLS) == DSTAR_DATA_SYMBOLS - 1 && dstar_end_window_is_end(w)) {
            return (i / DSTAR_DATA_SYMBOLS) + 1;
        }
        if (dstar_coast_meets_sync_word(state, coasted)) {
            return DSTAR_FRAME_MEETS_WORD;
        }
    }
    return 0;
}

/* One data frame's 24 hard symbols into @p out; 1 when the 48 bits ending with it are the end pattern. The read
 * stops as a voice frame's does: with 0 on the first symbol an ended input did not supply or a changed stream sent,
 * and in a coasted superframe with DSTAR_FRAME_MEETS_WORD on an exact sync word. */
static int
dstar_read_data_frame(dsd_opts* opts, dsd_state* state, uint8_t* out, dstar_end_window* w,
                      const dstar_read_start* start, int coasted) {
    for (int i = 0; i < DSTAR_DATA_SYMBOLS; i++) {
        const int dibit = get_dibit_and_analog_signal(opts, state, NULL);
        out[i] = (uint8_t)dibit;
        dstar_end_window_push(w, dibit);
        if (dstar_frame_read_stops(state, start, w)) {
            return 0;
        }
        if (i < DSTAR_DATA_SYMBOLS - 1 && dstar_coast_meets_sync_word(state, coasted)) {
            return DSTAR_FRAME_MEETS_WORD;
        }
    }
    if (dstar_end_window_is_end(w)) {
        return 1;
    }
    return dstar_coast_meets_sync_word(state, coasted) ? DSTAR_FRAME_MEETS_WORD : 0;
}

/* The bits of a data frame as read that differ from the resynchronization word's (0 to 24). */
static int
dstar_resync_word_errors(const uint8_t* data) {
    uint32_t word = 0U;
    for (int i = 0; i < DSTAR_DATA_SYMBOLS; i++) {
        word = (word << 1) | (uint32_t)(data[i] & 1U);
    }
    return dsd_popcount64((uint64_t)(word ^ DSTAR_RESYNC_WORD));
}

/* An end read whole on the stream it began on ends the transmission; one the read lost is no end. */
static dstar_read_outcome
dstar_end_or_lost(const dsd_state* state, const dstar_read_start* start, const dstar_end_window* w) {
    return dstar_read_lost(state, start, w) ? DSTAR_READ_LOST : DSTAR_READ_END;
}

/* What the superframe being read is, for the data frame that follows it (dstar_read_resync_slot()) and its slow
   data. */
typedef struct {
    dstar_read_start start; /* the stream the read began on, the header's behind an RF header */
    int plays_voice;        /* the transmission stood confirmed when the superframe began */
    int behind_exact_word;  /* the frames follow an exact resynchronization word */
    int coasted;            /* the frames follow a word too damaged to count (issue #1124) */
} dstar_superframe;

static void
dstar_frame_done(dsd_opts* opts, dsd_state* state) {
    // since we are in a long loop, use this to improve response time in ncurses
    if (dsd_telemetry_is_active()) {
        dsd_telemetry_publish_both_and_redraw(opts, state);
    }
    // slot 1
    dsd_event_sync_slot(opts, state, 0);
}

/*
 * The data frame after the superframe's last voice frame: the next resynchronization word, which the hunt matches, or
 * the end pattern, which only the decoder can read. The 48 bits that could make an end there end on that frame
 * (the last voice frame's last 24 bits and it) or 24 symbols after it (it and the next voice frame's first 24). Read
 * one symbol at a time while either can still be the pattern, within the window's wrong bits: what was read when
 * neither can goes back to the hunt, so a resynchronization word, whose bits part from the pattern's within its
 * first 23 (15 for an exact word, 12 to 23 with one to three wrong), is matched where it ends, and the symbols
 * after a 24-bit prefix that the rest does not complete are the hunt's too.
 *
 * Issue #1124. With them goes where the word is due (dsd_frame_sync_hand_back_dstar_slot()): the place is known once
 * the superframe was read whole behind an exact word, or on a transmission that stands confirmed, and the hunt then
 * takes a word within a few wrong bits there. A transmission that stands confirmed may also be read on behind a word
 * that is not there at all, once: not when the superframe just read stood behind a missed word itself
 * (dsd_state::dstar_resync_missed: a coasted one, or the one behind an RF header whose frame-zero word was not
 * there), so a second missed word in a row ends the reading as before. Not on a symbol capture.
 *
 * A slot that reads as the pattern's start through its 24th symbol is read on, and expects nothing if no end comes
 * of it. No symbol read here may cost a sync word the hunt would have matched where it ends: a resynchronization word
 * that arrived early and ends inside the symbols read (its last bits can pass for the pattern's start), a new
 * transmission's header behind its bit synchronization, or a word the two-level slicer and the hunt's signs read
 * differently. So the read stops at once, at any symbol, when the hunt's reading of the last 24 symbols is an exact
 * D-STAR sync word, and hands it back to be scored where it ends (dsd_frame_sync_hand_back_word()). A word that ends
 * after the read stopped is the hunt's to find, in the symbols handed back before the data frame
 * (DSTAR_SLOT_LEAD_SYMBOLS).
 */
/* The @p n symbols read of the data frame go back to the hunt, with where the word is due when its place is known and
   still ahead (the comment above dstar_read_resync_slot()). */
static void
dstar_hand_slot_back(const dsd_opts* opts, dsd_state* state, int n, const dstar_superframe* sf) {
    /* A symbol capture is decoded as captures were before, and a read past the data frame has no word left ahead of
       it: the symbols read, as before. */
    if (n >= DSTAR_DATA_SYMBOLS || dstar_input_is_symbol_capture(opts)) {
        dsd_frame_sync_hand_back_symbols(state, n);
        return;
    }
    /* The confirmation counts when this transmission earned it (dstar_confirm_holds_for_tx()): one a header whose CRC
       failed left standing places no word and coasts none. */
    const int confirmed = dstar_confirm_holds_for_tx(state);
    const int place_known = confirmed || sf->behind_exact_word;
    if (!place_known) {
        dsd_frame_sync_hand_back_symbols(state, n + DSTAR_SLOT_LEAD_SYMBOLS);
        return;
    }
    dsd_frame_sync_hand_back_dstar_slot(state, n + DSTAR_SLOT_LEAD_SYMBOLS, DSTAR_DATA_SYMBOLS - n,
                                        dstar_reads_inverted(state), confirmed && state->dstar_resync_missed == 0U);
}

static dstar_read_outcome
dstar_read_resync_slot(dsd_opts* opts, dsd_state* state, dstar_end_window* w, const dstar_superframe* sf) {
    const int capture = dstar_input_is_symbol_capture(opts);
    for (int n = 1; n <= DSTAR_END_BITS; n++) {
        dstar_end_window_push(w, get_dibit_and_analog_signal(opts, state, NULL));
        if (dstar_read_lost(state, &sf->start, w)) {
            return DSTAR_READ_LOST;
        }
        const int ends_on_slot = n <= DSTAR_DATA_SYMBOLS && dstar_end_window_starts_pattern(w, DSTAR_DATA_SYMBOLS + n);
        const int ends_after_slot = dstar_end_window_starts_pattern(w, n);
        if ((n == DSTAR_DATA_SYMBOLS && ends_on_slot) || (n == DSTAR_END_BITS && ends_after_slot)) {
            return DSTAR_READ_END;
        }
        /* A word that ends inside the data frame began in the voice frame before it, where the exact hunt before
           never looked: only this transmission's own word slipped early is taken there, in the polarity it is read
           in. Any other match (a header's sync, the other polarity) would be the voice frame's last bits and the
           frame's first by chance, and would cost a clean signal two superframes. Behind a coasted superframe the
           exact hunt would have been reading that voice frame, so any D-STAR sync word is taken there as it is
           through the superframe (dstar_coast_meets_sync_word()): the header of a transmission that began behind a
           lost end can end on the data frame's first symbols. From the 24th symbol on, the 24
           symbols are the data frame's and what follows it, where the hunt always looked: any D-STAR sync word.
           And not while an end that began before the data frame can still complete on it, unless the superframe
           was coasted, where the exact word wins as it did for the exact hunt (a header's sync word 13 symbols
           early, behind its bit synchronization, is within that end's three bits). Where the slicer and the hunt's
           signs read the symbols alike, no resynchronization word at any shift leaves such an end within its three
           bits; where they differ, the end is read out and a word passed, which the hunt before never saw. */
        const int own_word_only = n < DSTAR_DATA_SYMBOLS && !sf->coasted;
        const int end_pending = ends_on_slot && !sf->coasted;
        if (!capture && !end_pending && dstar_hunt_reads_sync_word(state, own_word_only)) {
            dsd_frame_sync_hand_back_word(state, DSTAR_DATA_SYMBOLS);
            return DSTAR_READ_ON;
        }
        if (!ends_on_slot && !ends_after_slot) {
            dstar_hand_slot_back(opts, state, n, sf);
            return DSTAR_READ_ON;
        }
    }
    return DSTAR_READ_ON; /* not reached: at n == 48 one of the returns above holds */
}

/* A coasted superframe's read stopped on an exact sync word (dstar_coast_meets_sync_word()): the coast ends there,
 * the frame the word ended in is not played, and the hunt scores the word where it ends. The transmission is the
 * hunt's to go on with or to begin anew. */
static dstar_read_outcome
dstar_coast_hands_word_back(dsd_state* state) {
    dsd_frame_sync_hand_back_word(state, DSTAR_DATA_SYMBOLS);
    return DSTAR_READ_ON;
}

/* The superframe behind its resynchronization word: voice frames 1-20, each followed by its data frame, then voice frame
 * 0 of the next superframe and its data frame, the next word. @p sf: what the superframe is (dstar_superframe). */
static dstar_read_outcome
dstar_read_superframe(dsd_opts* opts, dsd_state* state, dstar_end_window* w, const dstar_superframe* sf) {
    uint8_t sd[480];
    DSD_MEMSET(sd, 0, sizeof(sd));
    dsd_vocoder_soft_bit ambe_fr[4][24];
    /* The superframe belongs to one carrier (issue #575): its slow data decodes only after the last voice frame, so a
       header, text or position message read whole before the carrier boundary moved the carrier count (a replay read
       adopting a recorded retune) would publish the carrier left's station after the boundary ended its call. From the
       voice frame read across or after the move, the superframe is dropped, slow data and all, as on a sync loss. So it
       is from the voice frame an input interruption cut (a Signal search leaving the superframe): the rest is erasures
       getSymbol() stood in, which the vocoder must not play. And from the one a break in the stream cut
       (dstar_read_start).
       A coasted superframe's slow data is not decoded at all (issue #1124): no word placed its grid, a slow-data text
       block has no check of its own, and what a lost end is followed by must not reach the call's record. */
    for (int j = 0; j < DSTAR_SUPERFRAME_FRAMES; j++) {
        const int end = dstar_read_voice_frame(opts, state, ambe_fr, w, &sf->start, sf->coasted);
        if (dstar_read_lost(state, &sf->start, w)) {
            return DSTAR_READ_LOST;
        }
        if (end == DSTAR_FRAME_MEETS_WORD) {
            return dstar_coast_hands_word_back(state);
        }
        if (end) {
            /* The end began in voice frame 0 of the next superframe, after the last data frame (MMDVM's placement):
               the slow data is whole, read on this carrier, and decodes (a header, message or position in it is the
               transmission's last). An end that holds a data frame leaves it partial, and it is dropped. */
            if (j == DSTAR_SUPERFRAME_FRAMES - 1 && end >= 2 && !sf->coasted) {
                processDSTAR_SD(opts, state, sd);
            }
            return DSTAR_READ_END;
        }
        if (sf->plays_voice) {
            processMbeFrameSoft(opts, state, DSD_VOICE_PROTOCOL_DSTAR, NULL, ambe_fr, NULL);
            dsd_play_synthesized_voice(opts, state);
        }
        if (j == DSTAR_SUPERFRAME_FRAMES - 1) {
            if (!sf->coasted) {
                processDSTAR_SD(opts, state, sd);
            }
            dstar_frame_done(opts, state);
            break;
        }
        const int data_end =
            dstar_read_data_frame(opts, state, sd + ((size_t)j * DSTAR_DATA_SYMBOLS), w, &sf->start, sf->coasted);
        if (data_end > 0) {
            return dstar_end_or_lost(state, &sf->start, w);
        }
        /* A cut inside the data frame drops the superframe here: the next voice frame would be read from the new
           carrier (or from erasures), and a sync in it would be lost to the hunt. */
        if (dstar_read_lost(state, &sf->start, w)) {
            return DSTAR_READ_LOST;
        }
        if (data_end == DSTAR_FRAME_MEETS_WORD) {
            return dstar_coast_hands_word_back(state);
        }
        dstar_frame_done(opts, state);
    }
    return dstar_read_resync_slot(opts, state, w, sf);
}

/* The end pattern closed the transmission (JARL STD 6.0 section 4.1.2 (g)-(h)): its D-STAR call ends on it, as on a
 * terminator, its capture ends (issue #661), and what slow data it left unfinished goes with it. No CRC covers the
 * pattern, so it is no evidence the transmission was real; the confirmation the transmission earned ends with it
 * (dstar_confirm_reset(), which begins a new transmission): the next must earn its own, so a lone resynchronization word
 * before the carrier drops plays nothing and opens no call. Nothing after it was read: the next transmission's preamble
 * and header are the hunt's. */
static void
dstar_transmission_ended(dsd_opts* opts, dsd_state* state) {
    DSD_FPRINTF(stderr, " END");
    dsd_mbe_out_close_protocol(opts, state, DSD_MBE_OUT_SLOT1, DSD_SYNC_DSTAR_HD_POS);
    dsd_mbe_end_voice(state, 0, DSD_VOICE_PROTOCOL_DSTAR);
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) > 0 && DSD_SYNC_IS_DSTAR(call.protocol)
        && dsd_call_state_end_ex(state, 0U, 0.0, DSD_CALL_END_TERMINATOR) > 0) {
        dsd_event_sync_slot(opts, state, 0U);
    }
    dstar_confirm_reset(state);
}

/* A superframe and its accounting (dstar_confirm.h). @p behind_resync: the frames follow a resynchronization word
 * the hunt matched, exactly or within its tolerance at the expected place, the only thing about them that can be
 * checked from here; @p behind_exact_word, an exact one; @p coasted, a word too damaged to count
 * (then neither of the other two). @p start: the stream the read began on, the header's behind an RF header (one for the
 * whole read the header leads). @p checked (may be NULL): 1 when a CRC in this superframe's slow data proved the
 * transmission (strong evidence: a header rebroadcast or a D-PRS record), never for its resynchronization words
 * alone. Returns whether the transmission stands confirmed as the superframe ends. */
static int
dstar_voice_superframe(dsd_opts* opts, dsd_state* state, dstar_end_window* w, int behind_resync, int behind_exact_word,
                       int coasted, const dstar_read_start* start, int* checked) {
    /* A CRC-16 in the slow data below may yet prove the transmission outright. The word on its own is weak, so it has
     * to repeat -- see dstar_confirm.h. */
    dstar_confirm_begin_frame(state);
    if (behind_resync) {
        dstar_confirm_note_evidence(opts, state, DSTAR_EVIDENCE_WEAK);
    }
    if (coasted) {
        /* What slow data was being assembled ends at the gap: a text message or a D-PRS record is not joined across
           frames that were not decoded. */
        dstar_sd_state_clear(state);
    }
    /* Its voice reaches the vocoder, the speaker and the call record only from a confirmed transmission: a header whose
       CRC passed, or the superframe before this one (dstar_confirm.h). One sync word on its own is no call: under Auto
       the 4800/2 hunt matched one on receiver noise three times in four hours, and the superframe behind it played
       noise as a call with no callsigns. A late-entry call loses its first superframe (420 ms), as the hunt's credit
       already did. */
    const dstar_superframe sf = {*start, dstar_confirm_is_confirmed(state), behind_exact_word, coasted};
    const dstar_read_outcome outcome = dstar_read_superframe(opts, state, w, &sf);

    DSD_FPRINTF(stderr, "\n");

    /* A coasted superframe is no evidence and no lack of it (issue #1124): the weak streak stands as the last word
       left it, and nothing of it is reported, so the next word counts as it would have without the gap. */
    if (!coasted) {
        dstar_confirm_end_frame(opts, state);
    }
    /* The superframe's verdict is the transmission's as it was read, whatever its end clears after. */
    int confirmed = dstar_confirm_is_confirmed(state);
    if (checked != NULL) {
        *checked = state->dstar_confirm_frame_evidence == (uint8_t)DSTAR_EVIDENCE_STRONG;
    }
    int retired = 0;
    if (outcome == DSTAR_READ_END) {
        dstar_transmission_ended(opts, state);
    } else if (outcome == DSTAR_READ_LOST && dstar_read_stream_broke(state, start)) {
        /* Frames of two streams are no verdict on either, whoever ends the transmission. */
        retired = dstar_retire_on_stream_break(opts, state, start);
        confirmed = 0;
        if (checked != NULL) {
            *checked = 0;
        }
    }
    dstar_read_ended_on_stream(state, start, retired);
    return confirmed;
}

//simplified DSTAR
int
processDSTAR(dsd_opts* opts, dsd_state* state) {
    const dstar_read_start start = dstar_read_begin_on_stream(opts, state);
    dstar_end_window w;
    dstar_end_window_init(opts, state, &w);
    /* How the hunt entered the frame (dsd_state::dstar_resync_kind): behind the resynchronization word, exact
       (strcmp, no error budget) or within its tolerance where the superframe before expected it, or at that place with
       no word there. */
    const int coasted = state->dstar_resync_kind == (uint8_t)DSD_DSTAR_RESYNC_MISSED;
    const int exact = state->dstar_resync_kind == (uint8_t)DSD_DSTAR_RESYNC_EXACT;
    state->dstar_resync_missed = coasted ? 1U : 0U;
    return dstar_voice_superframe(opts, state, &w, !coasted, exact, coasted, &start, NULL);
}

/* Voice frame 0 behind an RF header and its data frame, which is the resynchronization word (JARL STD 6.0 section 4.1.2
 * (c)), then the superframe behind it. Returns DSTAR_READ_ON once the word's frame is read whole on the header's stream
 * (@p start, as it stood when the header's read began), with the wrong bits of the word as read in @p word_errors. */
static dstar_read_outcome
dstar_read_frame_zero(dsd_opts* opts, dsd_state* state, dstar_end_window* w, const dstar_read_start* start,
                      int* word_errors) {
    dsd_vocoder_soft_bit ambe_fr[4][24];
    const int end = dstar_read_voice_frame(opts, state, ambe_fr, w, start, 0);
    if (dstar_read_lost(state, start, w)) {
        return DSTAR_READ_LOST;
    }
    if (end) {
        return DSTAR_READ_END;
    }
    /* A header whose CRC passed confirmed the transmission: its first 20 ms play. */
    if (dstar_confirm_is_confirmed(state)) {
        processMbeFrameSoft(opts, state, DSD_VOICE_PROTOCOL_DSTAR, NULL, ambe_fr, NULL);
        dsd_play_synthesized_voice(opts, state);
    }
    uint8_t resync[DSTAR_DATA_SYMBOLS] = {0};
    if (dstar_read_data_frame(opts, state, resync, w, start, 0)) {
        return dstar_end_or_lost(state, start, w);
    }
    /* A carrier boundary, an input interruption or a break in the stream inside the word's frame: what follows is not
       the header's transmission, and its confirmation must not play or publish it. */
    if (dstar_read_lost(state, start, w)) {
        return DSTAR_READ_LOST;
    }
    dstar_frame_done(opts, state);
    *word_errors = dstar_resync_word_errors(resync);
    return DSTAR_READ_ON;
}

int
processDSTAR_HD(dsd_opts* opts, dsd_state* state) {

    int i;
    float soft_symbols[DSTAR_HEADER_SYMBOLS];
    const dstar_read_start start = dstar_read_begin_on_stream(opts, state);
    const uint64_t header_clock = state->symbol_clock;

    // Capture soft symbols for soft-decision decoding
    for (i = 0; i < DSTAR_HEADER_SYMBOLS; i++) {
        getDibitAndSoftSymbol(opts, state, &soft_symbols[i]);
    }
    /* A header opens another transmission, whether or not it decodes: what slow data the one before it left unfinished
       is not this one's, and whose transmission it is stays unknown (the call it leaves ACTIVE, its terminator missed,
       may be another radio's) until a checked header names a callsign (dstar_header_observe()). */
    dstar_tx_begin(state);
    /* The header's own word was exact, and no word is missed yet behind it. */
    state->dstar_resync_missed = 0U;
    /* A carrier boundary split the header (issue #575), an input interruption cut it (a Signal search left it), the
       stream broke inside it or the input ended inside it (issue #1124: some of its reads committed no symbol): the
       rest of it belongs to another carrier or stream, or is what the reader stood in, which the soft Viterbi decode
       reads as confident symbols. It decodes nothing, and the superframe behind it is not read. */
    if (dstar_read_lost(state, &start, NULL) || state->symbol_clock - header_clock != (uint64_t)DSTAR_HEADER_SYMBOLS) {
        dstar_read_ended_on_stream(state, &start, dstar_retire_on_stream_break(opts, state, &start));
        return 0;
    }

    int header_data = 0;
    const int header_ok = dstar_header_decode_soft_data(state, soft_symbols, &header_data);
    if (header_ok) {
        /* A CRC-16/X.25 over 39 octets: proof on its own, and it opens the transmission the
         * voice superframe below belongs to. */
        dstar_confirm_note_evidence(opts, state, DSTAR_EVIDENCE_STRONG);
        /* And a scan hold (issue #890, D4), its kind the checked header's own DATA flag. */
        dstar_report_scan_activity(opts, state, 1, header_data);
        /* The capture of the transmission before it ends here (issue #661). */
        dsd_mbe_out_close_protocol(opts, state, DSD_MBE_OUT_SLOT1, DSD_SYNC_DSTAR_HD_POS);
        dsd_mbe_end_voice(state, 0, DSD_VOICE_PROTOCOL_DSTAR);
    }
    /* The voice frame and the word behind the header are read here, so the superframe that follows starts at voice
       frame 1 with its slow data aligned, as behind a resynchronization word the hunt matched: its first data frame is
       slow data, not the word (a header rebroadcast or a message in it is read whole). */
    dstar_end_window w;
    dstar_end_window_init(opts, state, &w);
    int word_errors = 0;
    const dstar_read_outcome outcome = dstar_read_frame_zero(opts, state, &w, &start, &word_errors);
    if (outcome == DSTAR_READ_ON) {
        /* The superframe behind it counts the word only when it was there, exactly: the header's own sync proves the
           header was seen, not the word. A word that is not there even within the hunt's tolerance is the one missed
           word a transmission is read on behind (issue #1124): the next missed one is not coasted. */
        const int behind_resync = word_errors == 0;
        state->dstar_resync_missed = word_errors > DSD_DSTAR_RESYNC_MAX_BIT_ERRORS ? 1U : 0U;
        /* A header that failed its CRC is no verdict on the read when the superframe behind it proved itself: a header
           rebroadcast or D-PRS record whose CRC passed makes it productive, as it would behind a resynchronization word
           the hunt matched. The word alone, or a weak streak, never does. */
        int checked = 0;
        (void)dstar_voice_superframe(opts, state, &w, behind_resync, behind_resync, 0, &start, &checked);
        /* A read the stream broke in validated nothing on either stream, whatever its header's CRC said before the
           break (as the dispatcher settles a frame a carrier boundary split). */
        if (dstar_read_stream_broke(state, &start)) {
            return 0;
        }
        return header_ok || checked;
    }
    DSD_FPRINTF(stderr, "\n");
    int verdict = header_ok;
    int retired = 0;
    if (outcome == DSTAR_READ_END) {
        dstar_transmission_ended(opts, state);
    } else if (dstar_retire_on_stream_break(opts, state, &start)) {
        retired = 1;
        verdict = 0;
    }
    dstar_read_ended_on_stream(state, &start, retired);
    /* A read the stream broke in validated nothing on either stream, whoever ends the transmission. */
    return dstar_read_stream_broke(state, &start) ? 0 : verdict;
}
