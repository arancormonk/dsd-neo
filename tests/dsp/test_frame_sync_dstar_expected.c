// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The D-STAR resynchronization word the decoder expects (issue #1124, dsd_frame_sync_hand_back_dstar_slot()).
 *
 * A D-STAR decoder reads a superframe and the first symbols of the data frame behind it, hands those back to the hunt
 * and says where the next resynchronization word ends. The hunt matched that word exactly, like every other, so one
 * wrong bit in it lost the superframe behind it and, through the no-carrier pass that followed, the one after.
 *
 * These cases drive getFrameSync() as the engine does behind such a hand-back, on a sign-sliced 4800/2 session with
 * D-STAR alone: the one window that ends where the word is expected is the word within
 * DSD_DSTAR_RESYNC_MAX_BIT_ERRORS, in the polarity the decoder named, and with a coast allowed it returns the sync
 * with no word there; an exact word or header that arrives late is matched where it is; and the expectation ends
 * with the call that took the symbols up, whatever that call met, with nothing accepted on a window that is not the
 * 24 symbols the stream committed since the hand-back on the transmission that set it.
 */

#include <assert.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#ifdef USE_RADIO
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "frame_sync_internal.h"
#include "frame_sync_state_buffers.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

enum {
    STREAM_LEN = 4000,
    /* Where the data frame behind a superframe begins, and where its word ends. */
    SLOT = 300,
    PLACE = SLOT + 24,
    /* What dsd_state::dstar_resync_kind holds before a call, so an accept that wrote it shows. */
    KIND_UNSET = 9,
    /* The symbols before the data frame the decoder hands back with the ones it read of it (dstar.c), so that a word
       a few symbols early is in the hunt's window where it ends. */
    LEAD = 23,
};

static float g_levels[STREAM_LEN];
static int g_pos = 0;
/* The stream position whose read finds a stream flush (-1: none). */
static int g_flush_at_pos = -1;
/* The stream position whose read is cut by an input interruption (-1: none): no symbol is committed. */
static int g_interrupt_at_pos = -1;
/* The stream position at which one read returns with no symbol committed and no interruption raised, as a reader at
   its input's end does (-1: none): the clock and the stream stay where they were, and the read's value is 0. */
static int g_uncommitted_at_pos = -1;
/* The stream position whose read is followed by a tune off the decoder thread (-1: none). */
static int g_notice_at_pos = -1;
/* The stream position at which the scan quiet service hands back (-1: none), and how often it has. */
static int g_quiet_at_pos = -1;
static int g_quiet_answers = 0;
/* The stream position whose read finds the RTL power below the squelch (-1: none): the hunt's gate skips that
   symbol's evaluation. */
static int g_gate_closed_at_pos = -1;

float
getSymbol(dsd_opts* opts, dsd_state* state, int have_sync) { // NOLINT(misc-use-internal-linkage)
    (void)have_sync;
    if (g_pos == g_interrupt_at_pos) {
        g_interrupt_at_pos = -1;
        state->input_interrupted = 1;
        return 0.0f;
    }
    if (g_pos == g_uncommitted_at_pos) {
        g_uncommitted_at_pos = -1;
        return 0.0f;
    }
    const float symbol = g_pos < STREAM_LEN ? g_levels[g_pos] : ((g_pos & 2) ? -3.0f : 3.0f);
    if (g_pos == g_flush_at_pos) {
        dsd_state_begin_symbol_epoch(state);
    }
    if (g_gate_closed_at_pos >= 0) {
        opts->rtl_pwr = g_pos == g_gate_closed_at_pos ? 0.0 : 100.0;
    }
    g_pos++;
    if (g_pos - 1 == g_notice_at_pos) {
        dsd_p25p1_decision read;
        dsd_frame_sync_p25p1_read_decision(&read);
        dsd_frame_sync_note_off_thread_tune(&read);
    }
    dsd_symbol_history_push(state, symbol);
    state->symbolcnt++;
    state->symbol_clock++;
    return symbol;
}

static int
quiet_hands_back_once(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    if (g_quiet_answers > 0 || g_pos != g_quiet_at_pos) {
        return DSD_SCAN_QUIET_LIVE;
    }
    g_quiet_answers++;
    return DSD_SCAN_QUIET_HAND_BACK;
}

/* Filler at +3, +3, -3, -3 over and over (the signs 1 1 3 3): no D-STAR word, and never eight alternating signs. */
static void
stream_filler(void) {
    for (int i = 0; i < STREAM_LEN; i++) {
        g_levels[i] = (i & 2) ? -3.0f : 3.0f;
    }
    g_pos = 0;
    g_flush_at_pos = -1;
    g_interrupt_at_pos = -1;
    g_uncommitted_at_pos = -1;
    g_notice_at_pos = -1;
    g_quiet_at_pos = -1;
    g_quiet_answers = 0;
    g_gate_closed_at_pos = -1;
}

/* A slicer level the accept left as it was. */
static int
same_level(float now, float before) {
    return fabsf(now - before) < 1e-6f;
}

/* The signs of @p word ('1' at +3, '3' at -3) from stream position @p at. */
static void
stream_put(const char* word, int len, int at) {
    for (int i = 0; i < len; i++) {
        g_levels[at + i] = word[i] == '1' ? 3.0f : -3.0f;
    }
}

/* The sign at stream position @p at inverted. */
static void
stream_flip(int at) {
    g_levels[at] = -g_levels[at];
}

/* A D-STAR-only session on the 4800/2 profile under a GFSK lock, sign-sliced, as -fd runs it on demodulated input. */
static void
init_session(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->wav_decimator = 48000;
    opts->mod_gfsk = 1;
    opts->mod_cli_lock = 1;
    opts->frame_dstar = 1;
    opts->msize = 1024;
    opts->ssize = 128;
    state->rf_mod = 2;
    state->p25_p2_active_slot = -1;
    /* Not the stream's own +/-3: an accept that refits the levels, or blends the window's extremes in, moves them. */
    state->min = -2.0f;
    state->max = 2.5f;
    state->center = 0.25f;
    state->lmid = -1.25f;
    state->umid = 1.5f;
    state->minref = -1.6f;
    state->maxref = 2.0f;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_2;
    state->samplesPerSymbol = 10;
    state->symbolCenter = 4;
    state->dstar_tx_seq = 3U;
    state->dstar_resync_kind = KIND_UNSET;
    assert(init_state_buffers(state));
    stream_filler();
    dsd_frame_sync_reset_mod_state();
    dsd_frame_sync_hooks_set(NULL);
}

/* The decoder's part: the superframe's symbols and the first @p read of the data frame, read as a frame's are, then
   the hand-back (with @p lead symbols before the data frame) with the word expected to end where the data frame
   does. */
static void
decoder_hands_back_with_lead(dsd_opts* opts, dsd_state* state, int read, int lead, int inverted, int coast) {
    while (g_pos < SLOT + read) {
        (void)getSymbol(opts, state, 1);
    }
    dsd_frame_sync_hand_back_dstar_slot(state, read + lead, 24 - read, inverted, coast);
    assert(state->frame_sync_carry.valid == 1 && state->frame_sync_carry.dstar_expected == 1);
    assert(state->frame_sync_carry.count == read + lead);
}

static void
decoder_hands_back(dsd_opts* opts, dsd_state* state, int read, int inverted, int coast) {
    decoder_hands_back_with_lead(opts, state, read, LEAD, inverted, coast);
}

/* The hunt until a sync or the end of the matchless pass that began at the hand-back; returns the sync. Whatever a
   call kept, the expectation is the carry's no longer. */
static int
hunt(dsd_opts* opts, dsd_state* state) {
    while (g_pos < PLACE + DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS) {
        const int sync = getFrameSync(opts, state);
        assert(state->frame_sync_carry.dstar_expected == 0);
        if (sync > DSD_SYNC_NONE) {
            return sync;
        }
        state->input_interrupted = 0; /* the engine loop takes an interruption up */
    }
    return DSD_SYNC_NONE;
}

static void
end_session(dsd_state* state) {
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(state);
}

/* The decoder options and state every case runs on: megabytes each, so one pair on the heap for all of them
   (init_session() zeroes both). */
static dsd_opts* fixture_opts_mem;
static dsd_state* fixture_state_mem;

static dsd_opts*
fixture_opts(void) {
    if (fixture_opts_mem == NULL) {
        fixture_opts_mem = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        assert(fixture_opts_mem != NULL);
    }
    return fixture_opts_mem;
}

static dsd_state*
fixture_state(void) {
    if (fixture_state_mem == NULL) {
        fixture_state_mem = (dsd_state*)calloc(1, sizeof(dsd_state));
        assert(fixture_state_mem != NULL);
    }
    return fixture_state_mem;
}

static void
fixture_free(void) {
    free(fixture_state_mem);
    free(fixture_opts_mem);
    fixture_state_mem = NULL;
    fixture_opts_mem = NULL;
}

/* Wrong bits that leave the voice word's last eight symbols no bit synchronization (the one reading within three bits
   the late-word guard refuses flips 16, 17 and 22). */
static const int k_flips[4] = {3, 11, 19, 13};

/* The voice word at the place, in the polarity the decoder reads (@p inverted), with @p wrong of its bits wrong (0 to
   8): up to three it is the word, four to seven a damaged word that may be coasted, eight no word. */
static void
stream_put_damaged_word(int inverted, int wrong) {
    static const int flips[8] = {3, 11, 19, 13, 1, 6, 9, 14};
    stream_put(inverted ? INV_DSTAR_SYNC : DSTAR_SYNC, 24, SLOT);
    for (int i = 0; i < wrong; i++) {
        stream_flip(SLOT + flips[i]);
    }
}

/* The bits by which the 24 symbols at the place differ from the voice word. */
static int
place_errors(int inverted) {
    const char* word = inverted ? INV_DSTAR_SYNC : DSTAR_SYNC;
    int errors = 0;
    for (int i = 0; i < 24; i++) {
        errors += (g_levels[SLOT + i] > 0.0f) != (word[i] == '1');
    }
    return errors;
}

/* A word with one, two or three wrong bits at the expected place is the word, in either polarity; the frame's entry
   says so with the count; the slicer's levels stand as the hunt left them. With four it is no word. */
static void
test_word_within_three_bits_at_the_place_is_accepted(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    for (int inverted = 0; inverted <= 1; inverted++) {
        for (int wrong = 1; wrong <= 4; wrong++) {
            init_session(opts, state);
            stream_put(inverted ? INV_DSTAR_SYNC : DSTAR_SYNC, 24, SLOT);
            for (int i = 0; i < wrong; i++) {
                stream_flip(SLOT + k_flips[i]);
            }
            decoder_hands_back(opts, state, 15, inverted, 0);
            /* The count of tolerant accepts goes on from what it held. */
            state->dstar_resync_tolerant_syncs = 5U;
            const float max = state->max;
            const float min = state->min;
            const float center = state->center;
            const int sync = hunt(opts, state);
            if (wrong <= 3) {
                assert(sync == (inverted ? DSD_SYNC_DSTAR_VOICE_NEG : DSD_SYNC_DSTAR_VOICE_POS));
                assert(g_pos == PLACE);
                assert(state->dstar_resync_kind == DSD_DSTAR_RESYNC_TOLERANT);
                assert(state->dstar_resync_bit_errors == wrong);
                assert(state->dstar_resync_tolerant_syncs == 6U && state->dstar_resync_coasts == 0U);
                assert(state->lastsynctype == sync && state->carrier == 1);
                /* No warm start and no blend of the extremes: a word with wrong symbols is no level reference. */
                assert(same_level(state->max, max) && same_level(state->min, min) && same_level(state->center, center));
            } else {
                assert(sync == DSD_SYNC_NONE);
                assert(state->dstar_resync_kind == KIND_UNSET);
                assert(state->dstar_resync_tolerant_syncs == 5U);
            }
            end_session(state);
        }
    }
    /* The word of the other polarity at the place is not the word expected: exact, it is the exact hunt's. */
    init_session(opts, state);
    stream_put(INV_DSTAR_SYNC, 24, SLOT);
    stream_flip(SLOT + 3);
    decoder_hands_back(opts, state, 15, 0, 0);
    assert(hunt(opts, state) == DSD_SYNC_NONE);
    end_session(state);
}

/* However few or many of the data frame's symbols the decoder read (4 for a slot that is no pattern's start, 15 for an
   exact word, up to 23 for a damaged one), the window scored is the one that ends on the word's last symbol. */
static void
test_place_follows_the_symbols_handed_back(void) {
    static const int reads[5] = {1, 4, 12, 15, 23};
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    for (int r = 0; r < 5; r++) {
        init_session(opts, state);
        stream_put(DSTAR_SYNC, 24, SLOT);
        stream_flip(SLOT + 3);
        decoder_hands_back(opts, state, reads[r], 0, 0);
        assert(hunt(opts, state) == DSD_SYNC_DSTAR_VOICE_POS);
        assert(g_pos == PLACE);
        assert(state->dstar_resync_kind == DSD_DSTAR_RESYNC_TOLERANT && state->dstar_resync_bit_errors == 1);
        end_session(state);
    }
    /* An exact word is still the exact matcher's, with its warm start, and says so. */
    init_session(opts, state);
    stream_put(DSTAR_SYNC, 24, SLOT);
    decoder_hands_back(opts, state, 15, 0, 1);
    assert(hunt(opts, state) == DSD_SYNC_DSTAR_VOICE_POS);
    assert(g_pos == PLACE && state->dstar_resync_kind == DSD_DSTAR_RESYNC_EXACT);
    assert(state->dstar_resync_tolerant_syncs == 0U && state->dstar_resync_coasts == 0U);
    end_session(state);
    /* A word that would end on a symbol already read, or past its data frame, is no expectation; nor one handed back
       with nothing. */
    init_session(opts, state);
    while (g_pos < SLOT + 12) {
        (void)getSymbol(opts, state, 1);
    }
    dsd_frame_sync_hand_back_dstar_slot(state, 12, 0, 0, 1);
    assert(state->frame_sync_carry.valid == 1 && state->frame_sync_carry.dstar_expected == 0);
    dsd_frame_sync_hand_back_dstar_slot(state, 12, 24, 0, 1);
    assert(state->frame_sync_carry.dstar_expected == 0);
    dsd_frame_sync_hand_back_dstar_slot(state, 0, 12, 0, 1);
    assert(state->frame_sync_carry.dstar_expected == 0);
    dsd_frame_sync_hand_back_dstar_slot(NULL, 12, 12, 0, 1);
    end_session(state);
}

/* With a coast allowed, a place that holds a damaged word (four to seven of its bits wrong) returns the sync all the
   same, for a superframe read on the grid, and says how many; without one it does not. A place that holds no word
   (eight wrong bits, or the filler's twelve: what follows a transmission that has ended) is never coasted. */
static void
test_missed_word_is_coasted_only_where_allowed(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    for (int coast = 0; coast <= 1; coast++) {
        for (int inverted = 0; inverted <= 1; inverted++) {
            for (int wrong = 4; wrong <= 9; wrong++) {
                init_session(opts, state);
                if (wrong <= 8) {
                    stream_put_damaged_word(inverted, wrong);
                }
                const int errors = place_errors(inverted);
                assert(wrong <= 8 ? errors == wrong : errors > 8);
                decoder_hands_back(opts, state, 4, inverted, coast);
                const float max = state->max;
                const float min = state->min;
                /* The diagnostics count on from what they held. */
                state->dstar_resync_coasts = 9U;
                state->dstar_resync_tolerant_syncs = 5U;
                const int sync = hunt(opts, state);
                /* Seven wrong bits are coasted and eight are not, whatever the header's constant says. */
                if (coast && wrong <= 7) {
                    assert(sync == (inverted ? DSD_SYNC_DSTAR_VOICE_NEG : DSD_SYNC_DSTAR_VOICE_POS));
                    assert(g_pos == PLACE);
                    assert(state->dstar_resync_kind == DSD_DSTAR_RESYNC_MISSED);
                    assert(state->dstar_resync_bit_errors == errors);
                    assert(state->dstar_resync_coasts == 10U && state->dstar_resync_tolerant_syncs == 5U);
                    assert(same_level(state->max, max) && same_level(state->min, min));
                } else {
                    assert(sync == DSD_SYNC_NONE);
                    assert(state->dstar_resync_kind == KIND_UNSET);
                    assert(state->dstar_resync_coasts == 9U && state->dstar_resync_tolerant_syncs == 5U);
                }
                end_session(state);
            }
        }
    }
}

/* An exact word or header that starts 1 to 16 symbols after the word was due is matched where it is: the window at
   the place, which ends in its first 23 to 8 symbols, is neither a tolerant word nor a coast. From 17 symbols late the
   window holds seven of its symbols or fewer, and is coasted only if it is within seven bits of the word all the
   same; here it is not, and the word is matched where it is. */
static void
test_late_exact_word_is_not_pre_empted(void) {
    static const char* const words[4] = {DSTAR_SYNC, INV_DSTAR_SYNC, DSTAR_HD, INV_DSTAR_HD};
    static const int types[4] = {DSD_SYNC_DSTAR_VOICE_POS, DSD_SYNC_DSTAR_VOICE_NEG, DSD_SYNC_DSTAR_HD_POS,
                                 DSD_SYNC_DSTAR_HD_NEG};
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    for (int w = 0; w < 4; w++) {
        for (int late = 1; late <= 23; late++) {
            init_session(opts, state);
            stream_put(words[w], 24, SLOT + late);
            /* The symbol before the word repeats its first sign, so the bit synchronization it opens with is no longer
               than its own. */
            stream_put(words[w], 1, SLOT + late - 1);
            const int errors = place_errors(0);
            decoder_hands_back(opts, state, 1, 0, 1);
            /* An exact accept clears the wrong bits of the accept before it and leaves the two counts alone. */
            state->dstar_resync_bit_errors = 3U;
            state->dstar_resync_tolerant_syncs = 5U;
            state->dstar_resync_coasts = 9U;
            const int sync = hunt(opts, state);
            assert(state->dstar_resync_bit_errors == 0U);
            assert(state->dstar_resync_tolerant_syncs == 5U);
            /* Past the guard's 16 symbols only the coast's own limit keeps the place from being taken. */
            assert(late <= 16 || errors > DSD_DSTAR_RESYNC_COAST_MAX_BIT_ERRORS);
            if (sync != types[w] || g_pos != PLACE + late) {
                DSD_FPRINTF(stderr, "FAIL: word %d, %d symbols late: sync %d at %d\n", w, late, sync, g_pos);
            }
            assert(sync == types[w]);
            assert(g_pos == PLACE + late);
            assert(state->dstar_resync_kind == DSD_DSTAR_RESYNC_EXACT && state->dstar_resync_coasts == 9U);
            end_session(state);
        }
    }

    /* The guard at its last shift, where the coast's own limit would not refuse the place: the voice word's first 16
       symbols and then a header's word make a window five bits from the voice word, which ends in the header word's
       first eight symbols. The header is matched where it is. */
    init_session(opts, state);
    stream_put(DSTAR_SYNC, 16, SLOT);
    stream_put(DSTAR_HD, 24, SLOT + 16);
    assert(place_errors(0) > 3 && place_errors(0) <= 7);
    decoder_hands_back(opts, state, 1, 0, 1);
    assert(hunt(opts, state) == DSD_SYNC_DSTAR_HD_POS);
    assert(g_pos == PLACE + 16 && state->dstar_resync_kind == DSD_DSTAR_RESYNC_EXACT);
    assert(state->dstar_resync_tolerant_syncs == 0U && state->dstar_resync_coasts == 0U);
    end_session(state);

    /* The window three bits from the word that ends in the first nine symbols of a header's word, which completes 15
       symbols later: the header's. */
    init_session(opts, state);
    stream_put("313131313133131131313131", 24, SLOT);
    stream_put(DSTAR_HD, 24, SLOT + 15);
    decoder_hands_back(opts, state, 15, 0, 1);
    assert(hunt(opts, state) == DSD_SYNC_DSTAR_HD_POS);
    assert(g_pos == PLACE + 15 && state->dstar_resync_kind == DSD_DSTAR_RESYNC_EXACT);
    assert(state->dstar_resync_tolerant_syncs == 0U && state->dstar_resync_coasts == 0U);
    end_session(state);

    /* Bit synchronization at the place (a lost end, or the next transmission keying up): never coasted, in either
       phase. */
    for (int phase = 0; phase <= 1; phase++) {
        init_session(opts, state);
        stream_put(phase ? "131313131313131313131313" : "313131313131313131313131", 24, SLOT);
        /* What follows is no word: the filler. */
        decoder_hands_back(opts, state, 15, 0, 1);
        assert(hunt(opts, state) == DSD_SYNC_NONE);
        assert(state->dstar_resync_kind == KIND_UNSET && state->dstar_resync_coasts == 0U);
        end_session(state);
    }
}

/* A word that arrives a few symbols early is matched exactly where it ends, before the place it was expected at can
   be coasted: the decoder hands back the symbols before the data frame too, so the word's first symbols, which it read
   as the last of a voice frame, are in the hunt's window. Without them the hunt cannot see the word, and the coast
   would read a superframe off the grid. */
static void
test_early_exact_word_is_matched_before_the_place(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    /* Every shift whose word ends behind the four symbols read; one that ends within them the decoder stops on itself
       (DSTAR_PROCESS). */
    for (int early = 1; early <= 19; early++) {
        for (int lead = 0; lead <= LEAD; lead += LEAD) {
            init_session(opts, state);
            stream_put(DSTAR_SYNC, 24, SLOT - early);
            /* The decoder read four symbols of the data frame before none of them could begin an end pattern. */
            decoder_hands_back_with_lead(opts, state, 4, lead, 0, 1);
            const int sync = hunt(opts, state);
            if (lead) {
                assert(sync == DSD_SYNC_DSTAR_VOICE_POS && g_pos == PLACE - early);
                assert(state->dstar_resync_kind == DSD_DSTAR_RESYNC_EXACT && state->dstar_resync_coasts == 0U);
            } else {
                /* Never the word where it ends: a coast at the place if what stands there is within seven bits of
                   the word, nothing otherwise. */
                assert(state->dstar_resync_kind != DSD_DSTAR_RESYNC_EXACT);
                assert(sync == DSD_SYNC_NONE
                       || (g_pos == PLACE && state->dstar_resync_kind == DSD_DSTAR_RESYNC_MISSED));
            }
            end_session(state);
        }
    }
}

#ifdef USE_RADIO
static int g_cqpsk_active = 0;

static int
fake_cqpsk_status(int* out_cqpsk, int* out_timing) {
    if (out_cqpsk) {
        *out_cqpsk = g_cqpsk_active;
    }
    if (out_timing) {
        *out_timing = g_cqpsk_active;
    }
    return 0;
}

/* The expectation is for a hunt that stores signs. On the RTL path with the CQPSK timing loop running and a P25
   decoder on, the hunt stores four-level decisions, whose outer levels are the same two characters a sign is stored
   as: a symbol read that way ends the expectation, though the window at the place holds nothing else. */
static void
test_four_level_hunt_reads_end_the_expectation(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    for (int four_level = 0; four_level <= 1; four_level++) {
        for (int coast = 0; coast <= 1; coast++) {
            init_session(opts, state);
            opts->audio_in_type = AUDIO_IN_RTL;
            opts->rtl_pwr = 100.0;
            opts->frame_p25p1 = 1;
            opts->mod_gfsk = 0;
            opts->mod_qpsk = 1;
            state->rf_mod = 1;
            g_cqpsk_active = four_level;
            dsd_rtl_stream_metrics_hooks metrics_hooks = {
                .cqpsk_status = fake_cqpsk_status,
            };
            dsd_rtl_stream_metrics_hooks_set(&metrics_hooks);
            /* A word with one wrong bit, or with four and a coast allowed. */
            stream_put_damaged_word(0, coast ? 4 : 1);
            decoder_hands_back(opts, state, 15, 0, coast);
            const int sync = hunt(opts, state);
            dsd_rtl_stream_metrics_hooks_set(NULL);
            if (four_level) {
                assert(sync == DSD_SYNC_NONE);
                assert(state->dstar_resync_tolerant_syncs == 0U && state->dstar_resync_coasts == 0U);
            } else {
                assert(sync == DSD_SYNC_DSTAR_VOICE_POS && g_pos == PLACE);
            }
            end_session(state);
        }
    }
}
#endif

/* One expectation, one case of what can come between the hand-back and the place: 0 nothing (the control). */
enum {
    BETWEEN_NOTHING = 0,
    BETWEEN_TX_MOVED,             /* the transmission ended (dstar_confirm_reset(), a header): dstar_tx_seq moved */
    BETWEEN_SYMBOL_CAPTURE,       /* the input is a symbol capture */
    BETWEEN_DSTAR_OFF,            /* D-STAR is not being decoded any more */
    BETWEEN_HISTORY_DROPPED,      /* a retune or carrier boundary forgot the sync histories */
    BETWEEN_SYMBOL_READ,          /* a symbol was read between the hand-back and the call */
    BETWEEN_FLUSH_FIRST_READ,     /* the call's first read finds a stream flush */
    BETWEEN_FLUSH_MID,            /* a later read does */
    BETWEEN_INTERRUPT_FIRST_READ, /* the call's first read is interrupted */
    BETWEEN_INTERRUPT_MID,        /* a later read is */
    BETWEEN_INTERRUPT_AT_PLACE,   /* the read of the word's last symbol is */
    BETWEEN_UNCOMMITTED_AT_PLACE, /* that read returns with no symbol committed (the input's end) */
    BETWEEN_QUIET_HAND_BACK,      /* a scan quiet hand-back ends the call and keeps its history */
    BETWEEN_OFF_THREAD_TUNE,      /* a tune off the decoder thread is noted while a read runs */
    BETWEEN_INPUT_ENDED,          /* the input ended and awaits its fallback */
    BETWEEN_GATE_CLOSED_AT_PLACE, /* the squelch gate skips the evaluation at the place, and is open at the next */
    BETWEEN_COUNT,
};

static void
apply_between(int what, dsd_opts* opts, dsd_state* state) {
    switch (what) {
        case BETWEEN_TX_MOVED: state->dstar_tx_seq++; break;
        case BETWEEN_SYMBOL_CAPTURE: opts->audio_in_type = AUDIO_IN_SYMBOL_BIN; break;
        case BETWEEN_DSTAR_OFF: opts->frame_dstar = 0; break;
        case BETWEEN_HISTORY_DROPPED: dsd_state_forget_sync_join_histories(state); break;
        case BETWEEN_SYMBOL_READ: (void)getSymbol(opts, state, 1); break;
        case BETWEEN_FLUSH_FIRST_READ: g_flush_at_pos = g_pos; break;
        case BETWEEN_FLUSH_MID: g_flush_at_pos = g_pos + 4; break;
        case BETWEEN_INTERRUPT_FIRST_READ: g_interrupt_at_pos = g_pos; break;
        case BETWEEN_INTERRUPT_MID: g_interrupt_at_pos = g_pos + 4; break;
        case BETWEEN_INTERRUPT_AT_PLACE: g_interrupt_at_pos = PLACE - 1; break;
        case BETWEEN_UNCOMMITTED_AT_PLACE: g_uncommitted_at_pos = PLACE - 1; break;
        case BETWEEN_QUIET_HAND_BACK: {
            static dsd_frame_sync_hooks hooks;
            DSD_MEMSET(&hooks, 0, sizeof hooks);
            hooks.scan_quiet_event = quiet_hands_back_once;
            hooks.scan_quiet_service = quiet_hands_back_once;
            dsd_frame_sync_hooks_set(&hooks);
            opts->scan_skip_silent = 1;
            g_quiet_at_pos = g_pos + 4;
            break;
        }
        case BETWEEN_OFF_THREAD_TUNE: g_notice_at_pos = g_pos + 2; break;
        case BETWEEN_INPUT_ENDED: state->input_fallback_pending = 1; break;
        case BETWEEN_GATE_CLOSED_AT_PLACE:
            opts->audio_in_type = AUDIO_IN_RTL;
            opts->rtl_squelch_level = 50.0;
            opts->rtl_pwr = 100.0;
            g_gate_closed_at_pos = PLACE - 1;
            break;
        default: break;
    }
}

/* The expectation is the next call's alone, on the transmission and the unbroken stream it was set on, with D-STAR the
   only decoder at the symbol: after anything else, neither a word with a wrong bit nor a coast is taken, at the place
   or later. The exact hunt is what remains: where it still runs on the symbols handed back, an exact word at the place
   is matched as ever. */
static void
test_expectation_ends_with_anything_between(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    for (int what = BETWEEN_NOTHING; what < BETWEEN_COUNT; what++) {
        for (int coast = 0; coast <= 1; coast++) {
            init_session(opts, state);
            /* A word with one wrong bit, or with four and a coast allowed. */
            stream_put_damaged_word(0, coast ? 4 : 1);
            decoder_hands_back(opts, state, 15, 0, coast);
            apply_between(what, opts, state);
            const int sync = hunt(opts, state);
            if (what == BETWEEN_NOTHING) {
                assert(sync == DSD_SYNC_DSTAR_VOICE_POS && g_pos == PLACE);
            } else {
                if (sync != DSD_SYNC_NONE) {
                    DSD_FPRINTF(stderr, "FAIL: case %d, coast %d: sync %d at %d\n", what, coast, sync, g_pos);
                }
                assert(sync == DSD_SYNC_NONE);
                assert(state->dstar_resync_kind == KIND_UNSET);
                assert(state->dstar_resync_tolerant_syncs == 0U && state->dstar_resync_coasts == 0U);
            }
            end_session(state);
        }
    }

    /* The gate closed on an earlier symbol only skips that symbol: on RTL input with the squelch open at the place, the
       word is taken there. */
    init_session(opts, state);
    stream_put(DSTAR_SYNC, 24, SLOT);
    stream_flip(SLOT + 3);
    decoder_hands_back(opts, state, 15, 0, 0);
    apply_between(BETWEEN_GATE_CLOSED_AT_PLACE, opts, state);
    g_gate_closed_at_pos = PLACE - 4;
    assert(hunt(opts, state) == DSD_SYNC_DSTAR_VOICE_POS);
    assert(g_pos == PLACE && state->dstar_resync_kind == DSD_DSTAR_RESYNC_TOLERANT);
    end_session(state);

    /* A refusal leaves the hunt's history to the exact matchers: with the transmission moved, on a symbol capture and
       with the input ended, an exact word at the place is still matched there. */
    static const int exact_still[3] = {BETWEEN_TX_MOVED, BETWEEN_SYMBOL_CAPTURE, BETWEEN_INPUT_ENDED};
    for (int i = 0; i < 3; i++) {
        init_session(opts, state);
        stream_put(DSTAR_SYNC, 24, SLOT);
        decoder_hands_back(opts, state, 15, 0, 1);
        apply_between(exact_still[i], opts, state);
        assert(hunt(opts, state) == DSD_SYNC_DSTAR_VOICE_POS);
        assert(g_pos == PLACE && state->dstar_resync_kind == DSD_DSTAR_RESYNC_EXACT);
        end_session(state);
    }
}

/* D-STAR must be the only protocol whose matcher runs at the symbol. Under a C4FM lock with -m3 (P25 Phase 2 on C4FM
   timing) the Phase 2 matcher runs on every profile: the same session takes the word with a wrong bit and the coast
   without it, and neither with it; an exact word is matched either way. */
static void
test_another_matcher_at_the_symbol_leaves_the_window_exact(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    for (int phase2 = 0; phase2 <= 1; phase2++) {
        for (int kind = 0; kind <= 2; kind++) { /* a word with a wrong bit, with four and a coast, an exact word */
            init_session(opts, state);
            opts->mod_gfsk = 0;
            opts->mod_c4fm = 1;
            state->rf_mod = 0;
            if (phase2) {
                opts->frame_p25p2 = 1;
                opts->mod_p25p2_c4fm = 1;
            }
            stream_put_damaged_word(0, kind == 0 ? 1 : (kind == 1 ? 4 : 0));
            decoder_hands_back(opts, state, 15, 0, kind == 1);
            const int sync = hunt(opts, state);
            if (kind == 2 || !phase2) {
                assert(sync == DSD_SYNC_DSTAR_VOICE_POS && g_pos == PLACE);
            } else {
                assert(sync == DSD_SYNC_NONE);
                assert(state->dstar_resync_tolerant_syncs == 0U && state->dstar_resync_coasts == 0U);
            }
            end_session(state);
        }
    }
}

/* The bits that differ between the 24 - @p late last symbols of a window and the first of @p word, when the window is
   the voice word with the bits in @p wrong (bit i set: symbol i inverted). -1 when the window does not end in that
   head exactly is not needed: this returns whether it does. */
static int
window_ends_in_head(uint32_t wrong, const char* word, int late) {
    for (int i = late; i < 24; i++) {
        const int sign = (DSTAR_SYNC[i] == '3') ^ (int)((wrong >> i) & 1U);
        if (sign != (word[i - late] == '3')) {
            return 0;
        }
    }
    return 1;
}

static int
popcount24(uint32_t x) {
    int n = 0;
    for (; x != 0U; x &= x - 1U) {
        n++;
    }
    return n;
}

/* The arithmetic DSD_DSTAR_RESYNC_MAX_BIT_ERRORS and DSD_DSTAR_RESYNC_NO_STEAL_SHIFTS rest on (frame_sync.h). A
   window that ends in the head of an exact D-STAR word starting 1 to 14 symbols late is at least four bits from the
   voice word, whichever of the four words it is; from 15 it can be three, which is why the shorter heads, down to 8
   symbols, are refused by the guard. Of the voice word's readings with up to three wrong bits, the guard refuses one. */
static void
test_tolerance_and_guard_arithmetic(void) {
    static const char* const words[4] = {DSTAR_SYNC, INV_DSTAR_SYNC, DSTAR_HD, INV_DSTAR_HD};
    int refused = 0;
    int readings = 0;
    int within_three_before_15 = 0;
    for (uint32_t wrong = 0U; wrong < (1U << 24); wrong++) {
        const int errors = popcount24(wrong);
        if (errors > DSD_DSTAR_RESYNC_MAX_BIT_ERRORS) {
            continue;
        }
        readings++;
        int head = 0;
        for (int w = 0; w < 4; w++) {
            for (int late = 1; late <= DSD_DSTAR_RESYNC_NO_STEAL_SHIFTS; late++) {
                if (window_ends_in_head(wrong, words[w], late)) {
                    head = 1;
                    if (late <= 14) {
                        within_three_before_15++;
                    }
                }
            }
        }
        if (head) {
            refused++;
            /* The one: symbols 16, 17 and 22 inverted, the window of the header case above. */
            assert(wrong == ((1U << 16) | (1U << 17) | (1U << 22)));
        }
    }
    assert(readings == 2325);
    assert(within_three_before_15 == 0);
    assert(refused == 1);
}

int
main(void) {
    test_word_within_three_bits_at_the_place_is_accepted();
    test_place_follows_the_symbols_handed_back();
    test_missed_word_is_coasted_only_where_allowed();
    test_late_exact_word_is_not_pre_empted();
    test_early_exact_word_is_matched_before_the_place();
#ifdef USE_RADIO
    test_four_level_hunt_reads_end_the_expectation();
#endif
    test_expectation_ends_with_anything_between();
    test_another_matcher_at_the_symbol_leaves_the_window_exact();
    test_tolerance_and_guard_arithmetic();
    fixture_free();
    printf("FRAME_SYNC_DSTAR_EXPECTED: OK\n");
    return 0;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
