// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The frame sync's history across a no-sync exit (dsd_frame_sync_history_carry).
 *
 * getFrameSync() ends a call after a matchless pass of DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS symbols. The windows it
 * matches are built from a dibit history that used to live only as long as the call, so the next call started blind:
 * a burst that began before the exit was matched only if its training ended at least its window's length into the new
 * call. A TETRA control uplink burst is matched on a 79-symbol window that ends with its training, 59 symbols into the
 * burst, so one that began fewer than 20 symbols before the exit was never decoded. The uplink fixture lost burst 2009
 * that way: the exit came 7 symbols before it began (tetra_uplink_bursts_72k, DECODE_IQ_TETRA_UPLINK_CONTROL_BURSTS).
 *
 * These cases drive getFrameSync() as the engine does across such an exit, with a symbol source that holds a control
 * uplink burst straddling it: the next call goes on from the history the last one kept when the stream went on
 * unbroken, and starts blind when it did not: a carrier change, a trunk retune (in the exit's own no-sync hooks, as a
 * P25 release makes one, or between the calls, on the decoder thread or off it), a completed tune, a stream flush the
 * next read finds, a symbol read between the calls, another modulation, or another hunt profile.
 *
 * The raw levels of the window go with its dibits: an NXDN96 FSW straddling the exit is read on its four levels, so a
 * sign-only one is no clear hit and pairs with no clear FSW a frame later. DMR and X2-TDMA decode their burst back from
 * rolling buffers the no-carrier reset clears, so their syncs match only on a window the call read itself.
 */

#include <assert.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <dsd-neo/platform/input_backlog.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "frame_sync_internal.h"
#include "frame_sync_state_buffers.h"
#include "frame_sync_test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

enum {
    STREAM_LEN = 4000,
    /* Where the control uplink burst begins: 10 symbols before the first call's matchless pass ends. */
    BURST_AT = DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS - 10,
    CB_TAIL = 2,
    CB_HALF = 42,
    CB_ETS = 15,
};

static char g_stream[STREAM_LEN];
/* The level each symbol is read at. */
static float g_levels[STREAM_LEN];
static int g_pos = 0;
/* 1: the next read finds a stream flush, as an RTL reader does after a retune (dsd_symbol.c bumps the clock's
   epoch). */
static int g_flush_on_next_read = 0;
/* The stream position whose read finds a stream flush (-1: none). */
static int g_flush_at_pos = -1;
/* 1: a tune off the decoder thread (the watchdog's) is noted while the next read runs, after the call reconciled the
   ones pending at its start (dsd_frame_sync_apply_off_thread_tunes()). */
static int g_off_thread_tune_on_next_read = 0;
/* The stream position whose read is followed by a tune off the decoder thread (-1: none), noted while that read runs,
   and with it, when g_notice_moves_epoch is 1, its unflushed retune: one that moved a radio no retune flushes, which
   the decoder thread takes as a stream flush when it reconciles the tune (dsd_frame_sync_apply_off_thread_tunes()). */
static int g_notice_at_pos = -1;
static int g_notice_moves_epoch = 0;
static char g_block1[CB_HALF];

/* The CQPSK slicer's levels for each dibit (frame_sync_slice_cqpsk_dibit(): 1 at +3, 0 at +1, 2 at -1, 3 at -3). */
static float
dibit_level(char dibit) {
    switch (dibit) {
        case '1': return 3.0f;
        case '0': return 1.0f;
        case '2': return -1.0f;
        default: return -3.0f;
    }
}

/* Filler that runs 0, 1, 2, 3 over and over, which no training sequence matches in any rotation (each holds a dibit
   twice in a row, which a rotation keeps and the filler never has), at all four levels so the window's levels centre
   the slicer; and one control uplink burst at BURST_AT: tail, 42 dibits of block 1, the extended training sequence,
   block 2, tail. */
static void
stream_build(void) {
    for (int i = 0; i < STREAM_LEN; i++) {
        g_stream[i] = (char)('0' + (i & 3));
    }
    uint32_t seed = 0x2009u;
    int at = BURST_AT + CB_TAIL;
    for (int i = 0; i < CB_HALF; i++) {
        seed = (seed * 1103515245u) + 12345u;
        g_block1[i] = (char)('0' + ((seed >> 16) & 3u));
        g_stream[at + i] = g_block1[i];
    }
    at += CB_HALF;
    DSD_MEMCPY(g_stream + at, TETRA_CB_SYNC, CB_ETS);
    at += CB_ETS;
    for (int i = 0; i < CB_HALF; i++) {
        seed = (seed * 1103515245u) + 12345u;
        g_stream[at + i] = (char)('0' + ((seed >> 16) & 3u));
    }
    for (int i = 0; i < STREAM_LEN; i++) {
        g_levels[i] = dibit_level(g_stream[i]);
    }
    g_pos = 0;
}

/* What dsd_symbol.c's read leaves behind: the soft history, the symbol count and the stream's symbol clock. */
float
getSymbol(dsd_opts* opts, dsd_state* state, int have_sync) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)have_sync;
    const float symbol = g_pos < STREAM_LEN ? g_levels[g_pos] : dibit_level((char)('0' + (g_pos & 3)));
    if (g_pos == g_flush_at_pos) {
        g_flush_on_next_read = 1;
    }
    g_pos++;
    if (g_flush_on_next_read) {
        g_flush_on_next_read = 0;
        dsd_state_begin_symbol_epoch(state);
    }
    if (g_pos - 1 == g_notice_at_pos) {
        if (g_notice_moves_epoch) {
            dsd_input_cut cut;
            dsd_input_backlog_mark(&cut);
            dsd_frame_sync_note_off_thread_unflushed_retune(&cut);
        }
        g_off_thread_tune_on_next_read = 1;
    }
    if (g_off_thread_tune_on_next_read) {
        g_off_thread_tune_on_next_read = 0;
        dsd_p25p1_decision read;
        dsd_frame_sync_p25p1_read_decision(&read);
        dsd_frame_sync_note_off_thread_tune(&read);
    }
    dsd_symbol_history_push(state, symbol);
    state->symbolcnt++;
    state->symbol_clock++;
    return symbol;
}

/* A TETRA uplink session on the 18 ksym/s CQPSK profile, as -fT --tetra-uplink runs it. */
static void
init_uplink(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 72000;
    opts->wav_decimator = 72000;
    opts->mod_qpsk = 1;
    opts->mod_cli_lock = 1;
    opts->frame_tetra = 1;
    opts->tetra_uplink = 1;
    opts->msize = 1024; /* the default: the slicer centre averages over many windows */
    opts->ssize = 128;
    state->rf_mod = 1;
    state->p25_p2_active_slot = -1;
    state->min = -3.0f;
    state->max = 3.0f;
    state->lmid = -2.0f;
    state->umid = 2.0f;
    state->minref = -2.4f;
    state->maxref = 2.4f;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_18000_4;
    state->samplesPerSymbol = 4;
    state->symbolCenter = 2;
    assert(init_state_buffers(state));
    stream_build();
    dsd_frame_sync_reset_mod_state();
}

/* The first call: a matchless pass that ends before the burst's training does. */
static void
first_call_times_out(dsd_opts* opts, dsd_state* state) {
    const int rc = getFrameSync(opts, state);
    assert(rc == -1);
    assert(g_pos > BURST_AT && g_pos < BURST_AT + CB_TAIL + CB_HALF + CB_ETS);
    assert(state->frame_sync_carry.valid == 1);
}

/* Calls until a sync or the stream's end; returns the sync. */
static int
hunt_to_end(dsd_opts* opts, dsd_state* state) {
    while (g_pos < STREAM_LEN) {
        const int sync = getFrameSync(opts, state);
        if (sync > DSD_SYNC_NONE) {
            return sync;
        }
    }
    return DSD_SYNC_NONE;
}

/* The stream went on unbroken: the burst straddling the exit locks at the end of its training, block 1 whole. */
static void
test_burst_across_the_exit_locks(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    first_call_times_out(&opts, &state);
    const int sync = hunt_to_end(&opts, &state);
    assert(sync == DSD_SYNC_TETRA_NDB_POS);
    assert(state.tetra_sync.cb == 1 && state.tetra_sync.b1_valid == 1);
    assert(g_pos == BURST_AT + CB_TAIL + CB_HALF + CB_ETS);
    for (int i = 0; i < CB_HALF; i++) {
        assert(state.tetra_sync.b1_dibuf[i] == (uint8_t)(g_block1[i] - '0'));
    }
    /* A sync drops the history: the next call starts blind. */
    assert(state.frame_sync_carry.valid == 0);
    free_state_buffers(&state);
}

/* A trunk-scan dwell due at the first 300-symbol point after the burst began: the hunt hands back there, inside the
   pass (discussion #717). */
static int g_dwell_answers = 0;

static int
dwell_due_once_the_burst_began(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    if (g_dwell_answers > 0 || g_pos <= BURST_AT) {
        return 0;
    }
    g_dwell_answers++;
    return 1;
}

/* Issue #834: the tick a dwell hand-back runs may keep the target (a tone check holds it, nothing else can take the
   receiver, the tick guard was busy), and the stream then goes on unbroken. The hand-back keeps its history as a pass
   end does, so the burst straddling it still locks, block 1 whole. */
static void
test_burst_across_a_dwell_hand_back_locks(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    g_dwell_answers = 0;
    dsd_trunk_scan_hooks hooks = {0};
    hooks.dwell_due = dwell_due_once_the_burst_began;
    dsd_trunk_scan_hooks_set(&hooks);
    const int rc = getFrameSync(&opts, &state);
    dsd_trunk_scan_hooks_set(NULL);
    assert(rc == DSD_SYNC_NONE);
    assert(g_dwell_answers == 1);
    /* Handed back inside the burst's first half, before the pass would have ended. */
    assert(g_pos > BURST_AT && g_pos < DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS);
    const int sync = hunt_to_end(&opts, &state);
    if (sync != DSD_SYNC_TETRA_NDB_POS || g_pos != BURST_AT + CB_TAIL + CB_HALF + CB_ETS) {
        DSD_FPRINTF(stderr, "FAIL #834: burst across a dwell hand-back: sync %d at %d (want %d at %d)\n", sync, g_pos,
                    DSD_SYNC_TETRA_NDB_POS, BURST_AT + CB_TAIL + CB_HALF + CB_ETS);
    }
    assert(sync == DSD_SYNC_TETRA_NDB_POS);
    assert(g_pos == BURST_AT + CB_TAIL + CB_HALF + CB_ETS);
    assert(state.tetra_sync.cb == 1 && state.tetra_sync.b1_valid == 1);
    for (int i = 0; i < CB_HALF; i++) {
        assert(state.tetra_sync.b1_dibuf[i] == (uint8_t)(g_block1[i] - '0'));
    }
    free_state_buffers(&state);
}

/* Issue #834: a scan quiet check ready at the first 300-symbol point after the burst began. */
static int g_quiet_answers = 0;

static int
quiet_ready_once_the_burst_began(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    if (g_quiet_answers > 0 || g_pos <= BURST_AT) {
        return DSD_SCAN_QUIET_LIVE; /* a check under way hands nothing back */
    }
    g_quiet_answers++;
    return DSD_SCAN_QUIET_HAND_BACK;
}

/* Issue #834: a quiet check's hand-back keeps its history as the dwell's and a pass end's do: the tick may decline the
   skip (activity, a stay, a lost guard), and the stream then goes on unbroken, so the burst straddling the hand-back
   still locks, block 1 whole. */
static void
test_burst_across_a_quiet_hand_back_locks(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    opts.scan_skip_silent = 1;
    g_quiet_answers = 0;
    dsd_frame_sync_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.scan_quiet_service = quiet_ready_once_the_burst_began;
    dsd_frame_sync_hooks_set(&hooks);
    const int rc = getFrameSync(&opts, &state);
    assert(rc == DSD_SYNC_NONE);
    assert(g_quiet_answers == 1);
    assert(g_pos > BURST_AT && g_pos < DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS);
    assert(state.frame_sync_carry.valid == 1);
    const int sync = hunt_to_end(&opts, &state);
    dsd_frame_sync_hooks_set(NULL);
    if (sync != DSD_SYNC_TETRA_NDB_POS || g_pos != BURST_AT + CB_TAIL + CB_HALF + CB_ETS) {
        DSD_FPRINTF(stderr, "FAIL #834: burst across a quiet hand-back: sync %d at %d (want %d at %d)\n", sync, g_pos,
                    DSD_SYNC_TETRA_NDB_POS, BURST_AT + CB_TAIL + CB_HALF + CB_ETS);
    }
    assert(sync == DSD_SYNC_TETRA_NDB_POS);
    assert(g_pos == BURST_AT + CB_TAIL + CB_HALF + CB_ETS);
    assert(state.tetra_sync.cb == 1 && state.tetra_sync.b1_valid == 1);
    for (int i = 0; i < CB_HALF; i++) {
        assert(state.tetra_sync.b1_dibuf[i] == (uint8_t)(g_block1[i] - '0'));
    }
    free_state_buffers(&state);
}

/* The receiver left the carrier between the calls (dsd_engine_carrier_boundary() bumps carrier_seq): what the history
   holds is the carrier left's, so the next call starts blind and the burst, half of it before, is not matched. */
static void
test_carrier_change_starts_blind(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    first_call_times_out(&opts, &state);
    state.carrier_seq++;
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    free_state_buffers(&state);
}

/* A symbol read between the calls (a handler, a flush): the history no longer ends where the stream goes on. */
static void
test_symbol_between_calls_starts_blind(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    first_call_times_out(&opts, &state);
    (void)getSymbol(&opts, &state, 0);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    free_state_buffers(&state);
}

/* The stream's clock moved to another epoch (an RTL flush, an input switch, a scan target change). */
static void
test_new_epoch_starts_blind(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    first_call_times_out(&opts, &state);
    state.symbol_clock_epoch++;
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    free_state_buffers(&state);
}

/* A trunk retune in the exit's own no-sync hooks, as a P25 voice channel's release makes at hangtime (its return to the
   control channel forgets the sync histories, dsd_engine_rxid_trunk_tune()): the history read on the carrier left is
   not kept, though the exit comes after the retune. */
static void
retune_in_hooks(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    dsd_state_forget_sync_join_histories(state);
}

static void
test_retune_in_no_sync_hooks_starts_blind(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    dsd_frame_sync_hooks hooks = {0};
    hooks.no_carrier = retune_in_hooks;
    dsd_frame_sync_hooks_set(&hooks);
    assert(getFrameSync(&opts, &state) == -1);
    assert(state.frame_sync_carry.valid == 0);
    dsd_frame_sync_hooks_set(NULL);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    free_state_buffers(&state);
}

/* A tagged tune that completes in the hooks (the trunk tuning generation moves) is a retune too. */
static void
tune_completes_in_hooks(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    dsd_trunk_tuning_generation_advance();
}

static void
test_tune_completing_in_no_sync_hooks_starts_blind(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    dsd_frame_sync_hooks hooks = {0};
    hooks.no_carrier = tune_completes_in_hooks;
    dsd_frame_sync_hooks_set(&hooks);
    assert(getFrameSync(&opts, &state) == -1);
    assert(state.frame_sync_carry.valid == 0);
    dsd_frame_sync_hooks_set(NULL);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    free_state_buffers(&state);
}

/* A trunk retune on the decoder thread between the calls (the engine loop's ticks, noCarrier's return to the control
   channel): it forgets the sync histories, and the carried one with them. */
static void
test_retune_between_calls_starts_blind(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    first_call_times_out(&opts, &state);
    dsd_state_forget_sync_join_histories(&state);
    assert(state.frame_sync_carry.valid == 0);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    free_state_buffers(&state);
}

/* A tune off the decoder thread (the watchdog's) between the calls: the next call applies it at its start
   (dsd_frame_sync_apply_off_thread_tunes()), before it would take the history up. */
static void
test_off_thread_tune_between_calls_starts_blind(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    first_call_times_out(&opts, &state);
    const uint32_t drops = state.frame_sync_carry.drops;
    dsd_p25p1_decision read;
    dsd_frame_sync_p25p1_read_decision(&read);
    dsd_frame_sync_note_off_thread_tune(&read);
    assert(dsd_frame_sync_off_thread_tune_pending());
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    assert(state.frame_sync_carry.drops != drops);
    free_state_buffers(&state);
}

/* A tune that completed between the calls without forgetting anything on this thread (the generation moves). */
static void
test_completed_tune_between_calls_starts_blind(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    first_call_times_out(&opts, &state);
    dsd_trunk_tuning_generation_advance();
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    free_state_buffers(&state);
}

/* The next call's first read finds a stream flush (an RTL retune's, which the reader notes only when it reads): the
   history taken up at the call's start goes again. */
static void
test_flush_at_first_read_starts_blind(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    first_call_times_out(&opts, &state);
    g_flush_on_next_read = 1;
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    free_state_buffers(&state);
}

/* A watchdog tune noted after the next call reconciled the pending ones and before its first read was confirmed: the
   history taken up at the call's start goes again. */
static void
test_off_thread_tune_during_first_read_starts_blind(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    first_call_times_out(&opts, &state);
    g_off_thread_tune_on_next_read = 1;
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    assert(!dsd_frame_sync_off_thread_tune_pending());
    free_state_buffers(&state);
}

/* The modulation changed between the calls: a lock the next call applies at its start (frame_sync_apply_cli_mod_lock())
   moves rf_mod off the CQPSK the history was sliced on. */
static void
test_new_modulation_starts_blind(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    first_call_times_out(&opts, &state);
    opts.mod_qpsk = 0;
    opts.mod_c4fm = 1;
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    free_state_buffers(&state);
}

/* The hunt steps to another profile at a no-sync exit: the history is kept with the profile it was read under, which
   is not the one the next call runs, so the next call does not take it up. */
static void
test_profile_step_keeps_the_read_profile(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_uplink(&opts, &state);
    opts.mod_cli_lock = 0;
    opts.frame_dmr = 1;
    const int start = state.sps_hunt_idx;
    int calls = 0;
    while (state.sps_hunt_idx == start && calls < 40) {
        (void)getFrameSync(&opts, &state); /* the burst may lock on the way: what matters is the exit that steps */
        calls++;
    }
    assert(state.sps_hunt_idx != start);
    /* Kept under the profile it was read under, which frame_sync_history_resume() compares with the one running. */
    assert(state.frame_sync_carry.valid == 1 && state.frame_sync_carry.sps_hunt_idx == start);
    free_state_buffers(&state);
}

/* Where a sync word straddling the exit ends: 4 symbols into the next call, so its first symbols are carried. */
enum { WORD_END = DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS + 4, NXDN_FRAME = (int)DSD_FRAME_SYNC_NXDN_FRAME_SYMBOLS };

/* Filler at +3, +1, -1, -3 over and over (the signs 1 1 3 3), which none of the sign-sliced sync words below holds, and
   all four levels, so the window's levels span the slicer. */
static void
sign_stream_filler(void) {
    static const float filler[4] = {3.0f, 1.0f, -1.0f, -3.0f};
    for (int i = 0; i < STREAM_LEN; i++) {
        g_levels[i] = filler[i & 3];
        g_stream[i] = g_levels[i] > 0.0f ? '1' : '3';
    }
    g_pos = 0;
}

/* A sign-sliced word ('1' at +3, '3' at -3) whose last symbol is @p end - 1. */
static void
sign_stream_put_word(const char* word, int len, int end) {
    for (int i = 0; i < len; i++) {
        g_levels[end - len + i] = word[i] == '1' ? 3.0f : -3.0f;
        g_stream[end - len + i] = word[i];
    }
}

/* What noCarrier() resets after a no-sync exit that the frame sync reads: the rolling dibit buffers
   (no_carrier_reset_dibit_and_dmr_buffers()), the NXDN96 hits and lock, and the last sync type
   (no_carrier_reset_decode_state()). The carried history and the soft symbol history are not among them. */
static void
no_carrier_resets_sync_evidence(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    state->dibit_buf_p = state->dibit_buf + DSD_ROLLING_DIBIT_FLOOR;
    DSD_MEMSET(state->dibit_buf, 0, sizeof(int) * DSD_ROLLING_DIBIT_FLOOR);
    state->dmr_payload_p = state->dmr_payload_buf + DSD_ROLLING_DIBIT_FLOOR;
    DSD_MEMSET(state->dmr_payload_buf, 0, sizeof(int) * DSD_ROLLING_DIBIT_FLOOR);
    state->dmr_soft_p = state->dmr_soft_buf + DSD_ROLLING_DIBIT_FLOOR;
    DSD_MEMSET(state->dmr_soft_buf, 0, sizeof(dsd_dibit_soft_t) * DSD_ROLLING_DIBIT_FLOOR);
    dsd_nxdn96_sync_clear(&state->nxdn96_sync);
    state->lastsynctype = DSD_SYNC_NONE;
}

/* A session on the 4800/4 profile (or 6000/4) under a C4FM or GFSK lock, sign-sliced, with noCarrier()'s resets run in
   the exit's no-sync hooks. */
static void
init_sign_session(dsd_opts* opts, dsd_state* state, int profile, int gfsk) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->wav_decimator = 48000;
    opts->mod_c4fm = gfsk ? 0 : 1;
    opts->mod_gfsk = gfsk ? 1 : 0;
    opts->mod_cli_lock = 1;
    opts->msize = 1024;
    opts->ssize = 128;
    state->rf_mod = gfsk ? 2 : 0;
    state->p25_p2_active_slot = -1;
    state->min = -3.0f;
    state->max = 3.0f;
    state->lmid = -2.0f;
    state->umid = 2.0f;
    state->minref = -2.4f;
    state->maxref = 2.4f;
    state->sps_hunt_idx = profile;
    state->samplesPerSymbol = profile == DSD_FRAME_SYNC_SPS_PROFILE_6000_4 ? 8 : 10;
    state->symbolCenter = state->samplesPerSymbol / 2 - 1;
    assert(init_state_buffers(state));
    sign_stream_filler();
    dsd_frame_sync_reset_mod_state();
    static dsd_frame_sync_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    hooks.no_carrier = no_carrier_resets_sync_evidence;
    dsd_frame_sync_hooks_set(&hooks);
}

static void
first_sign_call_times_out(dsd_opts* opts, dsd_state* state) {
    assert(getFrameSync(opts, state) == -1);
    assert(g_pos == DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS);
    assert(state->frame_sync_carry.valid == 1);
}

/* The NXDN frame sync word, + polarity, at its four levels (TS 1-A 4.2): +3 01, +1 00, -1 10, -3 11. */
static const float k_nxdn_fsw[10] = {-3.0f, 1.0f, -3.0f, 3.0f, -3.0f, -3.0f, 3.0f, 3.0f, -1.0f, 3.0f};

/* An NXDN96 FSW whose last symbol is @p end - 1, at its levels, or with every magnitude wrong (+3 read +1 and so on):
   the same signs, so the same sign-sliced window, but all ten magnitude bits in error. */
static void
put_nxdn_fsw(int end, int magnitudes_wrong) {
    for (int i = 0; i < 10; i++) {
        float level = k_nxdn_fsw[i];
        if (magnitudes_wrong) {
            level = level > 0.0f ? (level > 2.0f ? 1.0f : 3.0f) : (level < -2.0f ? -1.0f : -3.0f);
        }
        g_levels[end - 10 + i] = level;
        g_stream[end - 10 + i] = level > 0.0f ? '1' : '3';
    }
}

static void
init_nxdn96(dsd_opts* opts, dsd_state* state) {
    init_sign_session(opts, state, DSD_FRAME_SYNC_SPS_PROFILE_4800_4, 1);
    opts->frame_nxdn96 = 1;
}

/* An NXDN96 FSW straddling the exit whose magnitudes are all wrong, then a clear one a frame later: the first is a
   sign-only hit, so the pair is no acquisition (TS 1-A 5.3: two FSWs within two bit errors each). The carried window's
   levels go with its dibits; without them the first hit's four-level reading had nothing to read and passed. */
static void
test_nxdn96_sign_only_fsw_across_the_exit_does_not_acquire(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_nxdn96(&opts, &state);
    put_nxdn_fsw(WORD_END, 1);
    put_nxdn_fsw(WORD_END + NXDN_FRAME, 0);
    first_sign_call_times_out(&opts, &state);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(&state);
}

/* Both FSWs clear: the one straddling the exit is read on its carried levels and counts, so the next acquires. */
static void
test_nxdn96_clear_fsw_across_the_exit_acquires(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_nxdn96(&opts, &state);
    put_nxdn_fsw(WORD_END, 0);
    put_nxdn_fsw(WORD_END + NXDN_FRAME, 0);
    first_sign_call_times_out(&opts, &state);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NXDN_POS);
    assert(g_pos == WORD_END + NXDN_FRAME);
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(&state);
}

/* The carried levels are re-ringed onto the next call's level window, which another sync type can size differently
   (YSF's 20 symbols against 24): a clear FSW straddling the exit still reads clear. */
static void
test_nxdn96_levels_follow_a_level_window_resize(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_nxdn96(&opts, &state);
    put_nxdn_fsw(WORD_END, 0);
    put_nxdn_fsw(WORD_END + NXDN_FRAME, 0);
    state.lastsynctype = DSD_SYNC_YSF_POS; /* a 20-symbol level window for the first call */
    dsd_frame_sync_hooks_set(NULL);        /* keep it: noCarrier would reset it */
    first_sign_call_times_out(&opts, &state);
    state.lastsynctype = DSD_SYNC_NONE; /* the next call's is 24 */
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NXDN_POS);
    assert(g_pos == WORD_END + NXDN_FRAME);
    free_state_buffers(&state);
}

/* DMR's decoder reads its burst's 66 dibits before the sync, and the sync, back from dmr_payload_p, a rolling buffer
   noCarrier() clears; a sync window that reaches into the carried history would decode those as the cleared buffer's
   zeros. So DMR matches only on what the call read itself, as before the carry: a sync straddling the exit is not
   matched, and one read whole in the call is. */
static void
test_dmr_sync_across_the_exit_is_not_matched(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_sign_session(&opts, &state, DSD_FRAME_SYNC_SPS_PROFILE_4800_4, 0);
    opts.frame_dmr = 1;
    sign_stream_put_word(DMR_BS_DATA_SYNC, 24, WORD_END);
    first_sign_call_times_out(&opts, &state);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(&state);
}

/* A DMR dibit at its four levels (+3 01, +1 00, -1 10, -3 11). */
static int
dmr_dibit_of_level(float level) {
    return level > 2.0f ? 1 : (level > 0.0f ? 0 : (level > -2.0f ? 2 : 3));
}

/* Read whole in the call, 28 dibits after noCarrier() cleared the payload buffer: the 66 dibits before the sync are
   re-read from the soft symbol history, which the clear leaves (dmr_resample_cach()), and each gets its soft metric
   from its own re-read symbol, those the clear zeroed included (live input), so the burst is decoded from the
   stream's dibits and their own reliabilities, all of them the stream's (dsd_state_sync_readback_invalid()). The
   values themselves are checked against the real slicer in FRAME_SYNC_DMR_REREAD_SOFT; this one links its stub. */
static void
test_dmr_sync_read_whole_in_the_call_is_matched(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_sign_session(&opts, &state, DSD_FRAME_SYNC_SPS_PROFILE_4800_4, 0);
    opts.frame_dmr = 1;
    sign_stream_put_word(DMR_BS_DATA_SYNC, 24, WORD_END + 24);
    first_sign_call_times_out(&opts, &state);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_DMR_BS_DATA_POS);
    assert(g_pos == WORD_END + 24);
    assert(dsd_state_sync_readback_invalid(&state) == 0U);
    const int* dibits = state.dmr_payload_p - 90;
    const dsd_dibit_soft_t* soft = state.dmr_soft_p - 90;
    for (int i = 0; i < 90; i++) {
        assert(dibits[i] == dmr_dibit_of_level(g_levels[g_pos - 90 + i]));
        assert(soft[i].reliability > 0U);
    }
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(&state);
}

/* A cold start (or an acquisition reset): no soft history to re-read, so a DMR sync 30 dibits in is accepted with the
   60 oldest of its 90 read back not the stream's, which its decoder takes no field from; the next burst's, 144 dibits
   on, reads back the stream's whole. */
static void
test_dmr_sync_on_a_cold_start_notes_what_it_cannot_read_back(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_sign_session(&opts, &state, DSD_FRAME_SYNC_SPS_PROFILE_4800_4, 0);
    opts.frame_dmr = 1;
    sign_stream_put_word(DMR_BS_DATA_SYNC, 24, 30);
    sign_stream_put_word(DMR_BS_DATA_SYNC, 24, 30 + 144);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_DMR_BS_DATA_POS);
    assert(g_pos == 30);
    assert(dsd_state_sync_readback_invalid(&state) == 60U);
    const dsd_dibit_soft_t* soft = state.dmr_soft_p - 90;
    for (int i = 0; i < 60; i++) {
        assert(soft[i].reliability == 0U);
    }
    /* A symbol read since the accept: no decoder further on takes it. */
    (void)getSymbol(&opts, &state, 0);
    assert(dsd_state_sync_readback_invalid(&state) == 0U);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_DMR_BS_DATA_POS);
    assert(g_pos == 30 + 144);
    assert(dsd_state_sync_readback_invalid(&state) == 0U);
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(&state);
}

/* X2-TDMA's decoder reads a data burst 90 dibits back from dibit_buf_p, which noCarrier() clears too. */
static void
test_x2tdma_sync_across_the_exit_is_not_matched(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_sign_session(&opts, &state, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 0);
    opts.frame_x2tdma = 1;
    sign_stream_put_word(X2TDMA_BS_DATA_SYNC, 24, WORD_END);
    first_sign_call_times_out(&opts, &state);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_NONE);
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(&state);
}

/* X2-TDMA has no soft re-read of what the call did not read: after noCarrier() cleared dibit_buf, a data sync read whole
   in the call 28 dibits on reads back 62 dibits that are not the stream's, and a voice sync 120 dibits into a cold
   start 24 of its 144. Of the dibits before the sync word, those the call read itself (the hunt wrote only their signs
   into dibit_buf) are sliced again from the symbol history (dsd_state::x2tdma_reread): 4 and 96 here. */
static void
test_x2tdma_sync_read_whole_in_the_call_is_matched(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_sign_session(&opts, &state, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 0);
    opts.frame_x2tdma = 1;
    sign_stream_put_word(X2TDMA_BS_DATA_SYNC, 24, WORD_END + 24);
    first_sign_call_times_out(&opts, &state);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_X2TDMA_DATA_POS);
    assert(g_pos == WORD_END + 24);
    assert(dsd_state_sync_readback_invalid(&state) == 62U);
    assert(state.x2tdma_reread.count == 4U);
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(&state);
}

static void
test_x2tdma_voice_sync_notes_what_it_cannot_read_back(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_sign_session(&opts, &state, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 0);
    opts.frame_x2tdma = 1;
    sign_stream_put_word(X2TDMA_BS_VOICE_SYNC, 24, 120);
    sign_stream_put_word(X2TDMA_BS_VOICE_SYNC, 24, 120 + 288);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_X2TDMA_VOICE_POS);
    assert(g_pos == 120);
    assert(dsd_state_sync_readback_invalid(&state) == 24U);
    assert(state.x2tdma_reread.count == 96U);
    (void)getSymbol(&opts, &state, 0);
    assert(hunt_to_end(&opts, &state) == DSD_SYNC_X2TDMA_VOICE_POS);
    assert(g_pos == 120 + 288);
    assert(dsd_state_sync_readback_invalid(&state) == 0U);
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(&state);
}

/* The dibits before an X2-TDMA sync word the call re-reads are the ones it read itself in the current epoch: after a
   stream flush the call's read found (an RTL reader's after a retune), only the symbols read since, 50 of them here,
   though the history and dibit_buf hold what was read before it too. That is not the stream's now: of the 144 dibits
   the voice decoder reads back, the 70 read before the flush are noted as such, and it decodes nothing from them. The
   record is the decoder's for that accept, in that epoch: a move of the epoch alone takes it away. */
static void
test_x2tdma_rereads_only_what_the_call_read_since_a_flush(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(opts != NULL && state != NULL);
    init_sign_session(opts, state, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 0);
    opts->frame_x2tdma = 1;
    sign_stream_put_word(X2TDMA_BS_VOICE_SYNC, 24, 400);
    g_flush_at_pos = 400 - 24 - 50;
    assert(hunt_to_end(opts, state) == DSD_SYNC_X2TDMA_VOICE_POS);
    g_flush_at_pos = -1;
    assert(g_pos == 400);
    assert(state->symbol_clock_epoch == 1U);
    assert(dsd_state_sync_readback_invalid(state) == 70U);
    assert(state->x2tdma_reread.count == 50U);
    assert(dsd_state_x2tdma_reread(state) == &state->x2tdma_reread);
    dsd_state_begin_symbol_epoch(state);
    assert(dsd_state_x2tdma_reread(state) == NULL);
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(state);
    free(state);
    free(opts);
}

/* A call that took up the history the last one kept re-reads none of it: the X2-TDMA data sync ends 30 symbols into
   the call, so 6 of the 66 before it are the call's own reads, though the history holds 130 symbols and the rolling
   buffers the hunt's dibits of all of them, so the carry is taken up with its 57. */
static void
test_x2tdma_rereads_none_of_a_taken_up_history(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(opts != NULL && state != NULL);
    init_sign_session(opts, state, DSD_FRAME_SYNC_SPS_PROFILE_4800_4, 0);
    opts->frame_x2tdma = 1;
    sign_stream_put_word(X2TDMA_BS_DATA_SYNC, 24, 130);
    for (int i = 0; i < 100; i++) {
        (void)dsd_frame_sync_test_process_dibit_and_payload(opts, state, getSymbol(opts, state, 1));
    }
    frame_sync_history_carry_symbols(state, 57, 0);
    assert(state->frame_sync_carry.valid == 1);
    assert(getFrameSync(opts, state) == DSD_SYNC_X2TDMA_DATA_POS);
    assert(g_pos == 130);
    if (state->x2tdma_reread.count != 6U) {
        DSD_FPRINTF(stderr, "FAIL: X2-TDMA re-read after a taken-up history: %u dibits, want 6\n",
                    (unsigned)state->x2tdma_reread.count);
    }
    assert(state->x2tdma_reread.count == 6U);
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(state);
    free(state);
    free(opts);
}

/* A CQPSK trial's handback at half its dwell (frame_sync_p25p1_cqpsk_trial_half_dwell()) after the call's 40th read
   rebuilds the window in place, the call going on. Tunes made off the decoder thread noted during that read are
   reconciled there; when one moved a radio no retune flushes, that is a stream flush and the epoch moves. The X2-TDMA
   voice sync then ends 90 symbols into the call: of the 66 before its sync word in the history, the call read all in
   the epoch the sync is in when the epoch stayed, and 26 when it moved at the handback. */
static void
run_x2tdma_reread_across_a_handback(int epoch_moves, unsigned want_count) {
    enum { HANDBACK_AT = 40, SYNC_END = 90 };

    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(opts != NULL && state != NULL);
    init_sign_session(opts, state, DSD_FRAME_SYNC_SPS_PROFILE_4800_4, 0);
    dsd_frame_sync_off_thread_tunes_reset(state);
    opts->frame_x2tdma = 1;
    opts->frame_p25p1 = 1; /* the CQPSK trial's: its votes hold the trial's modulation */
    opts->frame_dmr = 1;   /* a trial that hands back at half its dwell: another protocol on its profile */
    opts->mod_cli_lock = 0;
    state->rf_mod = 1;
    state->p25_p1_mod_probe_active = 1;
    const int dwell = 3 * DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS;
    state->sps_hunt_counter = dwell / 2 - HANDBACK_AT;
    sign_stream_put_word(X2TDMA_BS_VOICE_SYNC, 24, SYNC_END);
    g_notice_at_pos = HANDBACK_AT - 1;
    g_notice_moves_epoch = epoch_moves;
    const int sync = getFrameSync(opts, state);
    g_notice_at_pos = -1;
    g_notice_moves_epoch = 0;
    assert(sync == DSD_SYNC_X2TDMA_VOICE_POS);
    assert(g_pos == SYNC_END);
    assert(state->p25_p1_mod_probe_active == 0);
    assert(state->symbol_clock_epoch == (epoch_moves ? 1U : 0U));
    if (state->x2tdma_reread.count != want_count) {
        DSD_FPRINTF(stderr, "FAIL: X2-TDMA re-read across a handback (epoch %s): %u dibits, want %u\n",
                    epoch_moves ? "moved" : "kept", (unsigned)state->x2tdma_reread.count, want_count);
    }
    assert(state->x2tdma_reread.count == want_count);
    dsd_frame_sync_hooks_set(NULL);
    free_state_buffers(state);
    free(state);
    free(opts);
}

static void
test_x2tdma_reread_across_a_handback_counts_the_epochs_reads(void) {
    run_x2tdma_reread_across_a_handback(0, 66U);
    run_x2tdma_reread_across_a_handback(1, 26U);
}

/* A carried history resumes the pass it came from (dsd_frame_sync_history_carry::pass_symbols): a dropped P25p1
   candidate's carry goes on with the pass the candidate interrupted, here one symbol before its end, so the next call
   ends that pass after its first symbol. When that first read finds the stream broken (an RTL flush, which the reader
   notes only when it reads), the history goes and so does the pass position it carried: the call starts a pass of its
   own on the new stream, its whole DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS long, as it would had the break come before the
   call. */
static void
test_flush_at_first_read_restarts_the_carried_pass(void) {
    for (int flush = 0; flush <= 1; flush++) {
        static dsd_opts opts;
        static dsd_state state;
        init_sign_session(&opts, &state, DSD_FRAME_SYNC_SPS_PROFILE_4800_4, 0);
        for (int i = 0; i < 100; i++) {
            (void)getSymbol(&opts, &state, 1);
        }
        frame_sync_history_carry_symbols(&state, 57, DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS - 1);
        assert(state.frame_sync_carry.valid == 1);
        const int start = g_pos;
        g_flush_on_next_read = flush;
        assert(getFrameSync(&opts, &state) == -1);
        const int read = g_pos - start;
        const int want = flush ? DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS : 1;
        if (read != want) {
            DSD_FPRINTF(stderr, "FAIL: a carried pass with flush %d ended after %d symbols (want %d)\n", flush, read,
                        want);
        }
        assert(read == want);
        dsd_frame_sync_hooks_set(NULL);
        free_state_buffers(&state);
    }
}

/* Issue #890: D-STAR reads the first symbols of the data frame after a superframe's last voice frame, to tell the next
   resynchronization word from the end pattern, and hands them back (dsd_frame_sync_hand_back_symbols()): the hunt
   matches the word where it ends, as when it read the word itself. Without them it starts after the word and misses
   it. The decoder's slicer wrote no DMR payload for them, so none counts as the rolling buffers'. */
static void
test_dstar_word_handed_back_is_matched_where_it_ends(void) {
    enum { DSTAR_WORD_END = 300, DSTAR_READ_OF_WORD = 12 };

    for (int handed = 0; handed <= 1; handed++) {
        static dsd_opts opts;
        static dsd_state state;
        init_sign_session(&opts, &state, DSD_FRAME_SYNC_SPS_PROFILE_4800_2, 1);
        opts.frame_dstar = 1;
        sign_stream_put_word(DSTAR_SYNC, 24, DSTAR_WORD_END);
        while (g_pos < DSTAR_WORD_END - 24 + DSTAR_READ_OF_WORD) {
            (void)getSymbol(&opts, &state, 1);
        }
        if (handed) {
            dsd_frame_sync_hand_back_symbols(&state, DSTAR_READ_OF_WORD);
            assert(state.frame_sync_carry.valid == 1);
            assert(state.frame_sync_carry.own_symbols == 0);
        }
        const int sync = getFrameSync(&opts, &state);
        if (handed) {
            assert(sync == DSD_SYNC_DSTAR_VOICE_POS);
            assert(g_pos == DSTAR_WORD_END);
        } else {
            assert(sync != DSD_SYNC_DSTAR_VOICE_POS);
        }
        dsd_frame_sync_hooks_set(NULL);
        free_state_buffers(&state);
    }
}

/* Issue #890: the word hand-back keeps the symbol hand-back's guards. A hand-back of no symbols marks no window an
   earlier exit saved for rescoring, and a null state is nothing. */
static void
test_word_hand_back_guards_its_input(void) {
    /* On the heap for this case alone: a dsd_state is megabytes. */
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    state->frame_sync_carry.valid = 1; /* the window an earlier no-sync exit kept */
    dsd_frame_sync_hand_back_word(state, 0);
    assert(state->frame_sync_carry.score_on_resume == 0);
    dsd_frame_sync_hand_back_word(state, -8);
    assert(state->frame_sync_carry.score_on_resume == 0);
    assert(state->frame_sync_carry.valid == 1);
    dsd_frame_sync_hand_back_word(NULL, 8);
    free(state);
}

int
main(void) {
    test_burst_across_the_exit_locks();
    test_word_hand_back_guards_its_input();
    test_burst_across_a_dwell_hand_back_locks();
    test_burst_across_a_quiet_hand_back_locks();
    test_carrier_change_starts_blind();
    test_symbol_between_calls_starts_blind();
    test_new_epoch_starts_blind();
    test_retune_in_no_sync_hooks_starts_blind();
    test_tune_completing_in_no_sync_hooks_starts_blind();
    test_retune_between_calls_starts_blind();
    test_off_thread_tune_between_calls_starts_blind();
    test_completed_tune_between_calls_starts_blind();
    test_flush_at_first_read_starts_blind();
    test_off_thread_tune_during_first_read_starts_blind();
    test_flush_at_first_read_restarts_the_carried_pass();
    test_new_modulation_starts_blind();
    test_profile_step_keeps_the_read_profile();
    test_nxdn96_sign_only_fsw_across_the_exit_does_not_acquire();
    test_nxdn96_clear_fsw_across_the_exit_acquires();
    test_nxdn96_levels_follow_a_level_window_resize();
    test_dmr_sync_across_the_exit_is_not_matched();
    test_dmr_sync_read_whole_in_the_call_is_matched();
    test_dmr_sync_on_a_cold_start_notes_what_it_cannot_read_back();
    test_x2tdma_sync_across_the_exit_is_not_matched();
    test_x2tdma_sync_read_whole_in_the_call_is_matched();
    test_x2tdma_voice_sync_notes_what_it_cannot_read_back();
    test_x2tdma_rereads_only_what_the_call_read_since_a_flush();
    test_x2tdma_rereads_none_of_a_taken_up_history();
    test_x2tdma_reread_across_a_handback_counts_the_epochs_reads();
    test_dstar_word_handed_back_is_matched_where_it_ends();
    printf("FRAME_SYNC_HISTORY_CARRY: OK\n");
    return 0;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
