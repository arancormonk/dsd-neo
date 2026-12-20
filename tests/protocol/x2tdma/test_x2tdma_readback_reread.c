// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * X2-TDMA bursts decoded back from the frame sync's accept, through the hunt's own writes, the real accept and the
 * real dibit reader.
 *
 * An X2-TDMA burst is decoded partly from before its sync word: a voice burst's first slot from the 120 dibits before
 * it (the other timeslot's half, the CACH, the first frame and half of the second), a data burst's CACH, payload half
 * and slot type from the 66 before it. The hunt writes only the sign of each symbol into dibit_buf (off the RTL CQPSK
 * path), so after a hunt longer than the sync word those dibits read with every low bit 1. At an accepted X2-TDMA sync
 * the newest of the dibits before the sync word, as many as the accepting call read itself and stored as signs, are
 * sliced again from the symbol history on the thresholds the sync word set, each with its two confidences, and the
 * decoders read them from there. Every other read-back dibit (older ones another reader wrote, a CQPSK hunt's
 * four-level decisions, the sync word itself) they read from dibit_buf, as it was written, at a hard decision's 255.
 *
 * The rig feeds symbols through a getSymbol() of its own (the soft symbol history, the symbol count and the symbol
 * clock, as dsd_symbol.c leaves them), slices hunted symbols with the hunt's writer
 * (dsd_frame_sync_test_process_dibit_and_payload()) and accepts with the real matchers
 * (dsd_frame_sync_test_try_protocol_matches()), or hunts through the real getFrameSync(); the decoders read the stream
 * through the real digitize(). The vocoder entry points are spies that log every frame, its bits and, for soft frames, each bit's confidence.
 */

#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/ambe_soft.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <dsd-neo/engine/protocol_dispatch.h>
#include <dsd-neo/protocol/x2tdma/x2tdma.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "frame_sync_state_buffers.h"
#include "frame_sync_test_support.h"
#include "test_env.h"

dsd_frame_verdict dsd_dispatch_handle_x2tdma(dsd_opts* opts, dsd_state* state);

enum {
    STREAM_MAX = 8192,
    SYNC = 24,
    VOICE_PREFIX = 120,
    DATA_PREFIX = 66,
    /* Symbols hunted before the read-back: the hunt ran longer than the sync word over all of it. */
    HUNT_LEAD = 40,
    LOG_MAX = 64,
};

/* ---- the symbols the decoder reads ---- */

static float g_symbols[STREAM_MAX];
static int g_dibits[STREAM_MAX];
/* Stream positions a float symbol file holds no usable amplitude for: its reader gives 0 there, marked. */
static unsigned char g_unusable[STREAM_MAX];
static int g_len;
static int g_pos;
/* The stream position whose read finds a stream flush, as dsd_symbol.c's readers note one before they count the
   symbol they read (dsd_state_begin_symbol_epoch()): that symbol is the new epoch's first. -1: none. */
static int g_flush_at;

/* The four nominal levels of a dibit (+3 01, +1 00, -1 10, -3 11). */
static float
nominal_level(int dibit) {
    switch (dibit & 3) {
        case 1: return 3.0f;
        case 0: return 1.0f;
        case 2: return -1.0f;
        default: return -3.0f;
    }
}

/* How the receiver sees the levels: gain and offset, and a spread per symbol that keeps every symbol on its own side
   of the thresholds the sync word sets but gives each a confidence of its own. */
static float g_gain = 1.0f;
static float g_offset = 0.0f;
static int g_spread = 1;

static void
push_dibit_at(int dibit, float scale) {
    if (g_len >= STREAM_MAX) {
        DSD_FPRINTF(stderr, "stream full\n");
        exit(1);
    }
    g_dibits[g_len] = dibit & 3;
    g_symbols[g_len] = g_offset + (g_gain * nominal_level(dibit) * scale);
    g_len++;
}

static void
push_dibit(int dibit) {
    float scale = 1.0f;
    if (g_spread) {
        static const float k_scale[5] = {0.8f, 1.15f, 0.9f, 1.05f, 0.7f};
        scale = k_scale[g_len % 5];
    }
    push_dibit_at(dibit, scale);
}

static void
push_word(const char* word) {
    for (int i = 0; i < SYNC; i++) {
        push_dibit_at(word[i] == '1' ? 1 : 3, 1.0f);
    }
}

static void
push_filler(int count) {
    for (int i = 0; i < count; i++) {
        push_dibit((g_len * 3 + 1) & 3);
    }
}

static void
push_zeros(int count) {
    for (int i = 0; i < count; i++) {
        push_dibit(0);
    }
}

/* The per-bit metric a soft-format capture records for the symbol at stream position @p pos: two magnitudes of their
   own, at the signs of its dibit. */
static dsd_dibit_soft_t
recorded_soft(int pos) {
    const int dibit = g_dibits[pos];
    const int high = 60 + ((pos * 7) % 150);
    const int low = 30 + ((pos * 11) % 200);
    dsd_dibit_soft_t soft;
    soft.reliability = (uint8_t)(high < low ? high : low);
    soft.llr[0] = (int16_t)((dibit & 2) ? high : -high);
    soft.llr[1] = (int16_t)((dibit & 1) ? low : -low);
    return soft;
}

/* What dsd_symbol.c's read leaves behind: the soft symbol history, the symbol count and the stream's symbol clock;
   under a float symbol file, an unusable symbol's stand-in and marks; under a symbol-capture replay, the capture's dibit, and for a soft-format capture its
   recorded metric (read_soft_symbol_record()). */
float
getSymbol(dsd_opts* opts, dsd_state* state, int have_sync) {
    (void)have_sync;
    float symbol = 0.0f;
    if (g_pos == g_flush_at) {
        dsd_state_begin_symbol_epoch(state);
    }
    if (g_pos < g_len) {
        symbol = g_symbols[g_pos];
        if (opts->audio_in_type == AUDIO_IN_SYMBOL_FLT) {
            /* The float symbol file reader: an unusable symbol reads as 0, marked for the readers' erasure. */
            state->symbol_replay_symbol_unusable = g_unusable[g_pos];
            state->symbol_replay_fixup = g_unusable[g_pos];
            if (g_unusable[g_pos]) {
                symbol = 0.0f;
            }
        }
        if (opts->audio_in_type == AUDIO_IN_SYMBOL_BIN) {
            state->symbol_replay_fixup = 1U;
            state->symbolc = g_dibits[g_pos];
            if (state->symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_SOFT) {
                state->symbol_replay_soft = recorded_soft(g_pos);
                state->symbol_replay_has_soft = 1;
            }
        }
    } else {
        DSD_FPRINTF(stderr, "read past the stream\n");
        exit(1);
    }
    g_pos++;
    dsd_symbol_history_push(state, symbol);
    state->symbolcnt++;
    state->symbol_clock++;
    return symbol;
}

/* One frame sync call over the next @p count symbols: each read and sliced as the hunt slices it, then the window of
   the last 24 tried against the matchers, with the newest of the symbols the call read (as many as a voice burst reads
   back) as its own reads. Returns the sync type accepted. */
static int
hunt(dsd_opts* opts, dsd_state* state, int count) {
    enum { OWN_MAX = VOICE_PREFIX + SYNC + 16 };

    char window[OWN_MAX + 1];
    DSD_MEMSET(window, 0, sizeof(window));
    int own = 0;
    for (int i = 0; i < count; i++) {
        const float symbol = getSymbol(opts, state, 0);
        const int ch = dsd_frame_sync_test_process_dibit_and_payload(opts, state, symbol);
        if (own == OWN_MAX) {
            DSD_MEMMOVE(window, window + 1, OWN_MAX - 1);
            own--;
        }
        window[own++] = (char)ch;
    }
    const int sync = dsd_frame_sync_test_try_protocol_matches(opts, state, window, own);
    if (sync != DSD_SYNC_NONE) {
        state->synctype = sync;
    }
    return sync;
}

/* ---- the vocoder and the outputs ---- */

typedef struct {
    int soft;
    /* The timeslot current when the frame was decoded. */
    int slot;
    char bits[4][24];
    uint8_t conf[4][24];
} logged_frame;

static logged_frame g_log[LOG_MAX];
static int g_log_count;
static int g_hard_calls;
static int g_soft_calls;

void
processMbeFrame(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, char imbe_fr[8][23], char ambe_fr[4][24],
                char imbe7100_fr[7][24]) {
    (void)opts;
    (void)protocol;
    (void)imbe_fr;
    (void)imbe7100_fr;
    g_hard_calls++;
    if (g_log_count < LOG_MAX && ambe_fr != NULL) {
        logged_frame* f = &g_log[g_log_count++];
        f->soft = 0;
        f->slot = state->currentslot;
        DSD_MEMCPY(f->bits, ambe_fr, sizeof(f->bits));
        DSD_MEMSET(f->conf, 0, sizeof(f->conf));
    }
}

void
processMbeFrameSoft(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, dsd_vocoder_soft_bit imbe_fr[8][23],
                    dsd_vocoder_soft_bit ambe_fr[4][24], dsd_vocoder_soft_bit imbe7100_fr[7][24]) {
    (void)opts;
    (void)imbe_fr;
    (void)imbe7100_fr;
    if (protocol != DSD_VOICE_PROTOCOL_X2TDMA) {
        DSD_FPRINTF(stderr, "soft frame of protocol %d\n", (int)protocol);
        exit(1);
    }
    g_soft_calls++;
    if (g_log_count < LOG_MAX && ambe_fr != NULL) {
        logged_frame* f = &g_log[g_log_count++];
        f->soft = 1;
        f->slot = state->currentslot;
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 24; c++) {
                f->bits[r][c] = (char)ambe_fr[r][c].bit;
                f->conf[r][c] = ambe_fr[r][c].reliability;
            }
        }
    }
}

void
dsd_play_synthesized_voice(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
dsd_mbe_out_close_protocol(dsd_opts* opts, dsd_state* state, int slot_mask, int synctype) {
    (void)opts;
    (void)state;
    (void)slot_mask;
    (void)synctype;
}

/* ---- a call state of two slots ---- */

static dsd_call_snapshot g_calls[2];
static int g_call_ends[2];

int
dsd_call_state_get(const dsd_state* state, uint8_t slot, dsd_call_snapshot* out) {
    (void)state;
    if (slot > 1U || out == NULL || g_calls[slot].phase != DSD_CALL_PHASE_ACTIVE) {
        return 0;
    }
    *out = g_calls[slot];
    return 1;
}

int
dsd_call_state_observe(dsd_state* state, const dsd_call_observation* observation, dsd_call_boundary boundary) {
    (void)state;
    (void)boundary;
    if (observation == NULL || observation->slot > 1U) {
        return 0;
    }
    dsd_call_snapshot* call = &g_calls[observation->slot];
    if (call->phase == DSD_CALL_PHASE_ACTIVE) {
        return 0;
    }
    DSD_MEMSET(call, 0, sizeof(*call));
    call->phase = DSD_CALL_PHASE_ACTIVE;
    call->protocol = observation->protocol;
    call->epoch = 1U;
    return 1;
}

int
dsd_call_state_end(dsd_state* state, uint8_t slot, double observed_m) {
    (void)state;
    (void)observed_m;
    if (slot > 1U || g_calls[slot].phase != DSD_CALL_PHASE_ACTIVE) {
        return 0;
    }
    g_calls[slot].phase = DSD_CALL_PHASE_IDLE;
    g_call_ends[slot]++;
    return 1;
}

int
dsd_call_state_update_crypto(dsd_state* state, uint8_t slot, int protocol, const dsd_call_crypto_update* update) {
    (void)state;
    (void)slot;
    (void)protocol;
    (void)update;
    return 0;
}

static void
open_call(uint8_t slot) {
    DSD_MEMSET(&g_calls[slot], 0, sizeof(g_calls[slot]));
    g_calls[slot].phase = DSD_CALL_PHASE_ACTIVE;
    g_calls[slot].protocol = DSD_SYNC_X2TDMA_VOICE_POS;
    g_calls[slot].epoch = 1U;
}

/* ---- the rig ---- */

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
} rig;

static int
rig_open(rig* r, int audio_in_type) {
    DSD_MEMSET(r, 0, sizeof(*r));
    r->opts = (dsd_opts*)calloc(1, sizeof(*r->opts));
    r->state = (dsd_state*)calloc(1, sizeof(*r->state));
    if (r->opts == NULL || r->state == NULL || !init_state_buffers(r->state)) {
        return 0;
    }
    dsd_opts* opts = r->opts;
    dsd_state* state = r->state;
    opts->audio_in_type = audio_in_type;
    opts->frame_x2tdma = 1;
    opts->msize = 0; /* no rolling min/max windows to prefill at the warm start */
    opts->ssize = 0;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    state->rf_mod = 0;
    /* Thresholds from before the transmission: the sync word's warm start moves them. */
    state->max = 2.0f;
    state->min = -2.0f;
    state->center = 0.0f;
    state->umid = 1.25f;
    state->lmid = -1.25f;
    state->maxref = 1.6f;
    state->minref = -1.6f;
    /* The same sync type as the burst before (no first-frame skip) on a transmission already corroborated. */
    state->lastsynctype = DSD_SYNC_X2TDMA_VOICE_POS;
    state->firstframe = 0;
    state->x2tdma_corroborated = 1U;
    state->x2tdma_corroborated_carrier_seq = state->carrier_seq;
    g_len = 0;
    g_pos = 0;
    g_flush_at = -1;
    DSD_MEMSET(g_unusable, 0, sizeof(g_unusable));
    g_gain = 1.0f;
    g_offset = 0.0f;
    g_spread = 1;
    g_log_count = 0;
    g_hard_calls = 0;
    g_soft_calls = 0;
    DSD_MEMSET(g_calls, 0, sizeof(g_calls));
    DSD_MEMSET(g_call_ends, 0, sizeof(g_call_ends));
    return 1;
}

static void
rig_close(rig* r) {
    if (r->state != NULL) {
        free_state_buffers(r->state);
    }
    free(r->state);
    free(r->opts);
    r->state = NULL;
    r->opts = NULL;
}

/* ---- a voice superframe and what its first burst must decode to ---- */

/* The dibits of one voice burst's three AMBE frames: all four levels, inner ones included. */
typedef struct {
    int f1[36];
    int f2[36];
    int f3[36];
} burst_frames;

static void
make_burst_frames(burst_frames* b, int seed) {
    for (int i = 0; i < 36; i++) {
        b->f1[i] = ((i * 5) + seed) & 3;
        b->f2[i] = ((i * 7) + 1 + seed) & 3;
        b->f3[i] = ((i * 3) + 2 + seed) & 3;
    }
}

/* The 120 dibits before a voice superframe's first sync word: the other timeslot's half, a CACH naming @p slot, the
   first frame and half of the second. */
static void
push_voice_prefix(const burst_frames* b, int slot) {
    push_filler(54);
    for (int i = 0; i < 12; i++) {
        push_dibit(i == 2 ? (slot ? 2 : 0) : ((i * 3) & 3));
    }
    for (int i = 0; i < 36; i++) {
        push_dibit(b->f1[i]);
    }
    for (int i = 0; i < 18; i++) {
        push_dibit(b->f2[i]);
    }
}

/* The read-back half of a voice superframe's first slot: its 120 dibits before the sync word (push_voice_prefix()),
   and the voice sync word. Returns where the first of them is in the stream. */
static int
push_voice_readback(const burst_frames* b, int slot, const char* sync) {
    const int at = g_len;
    push_voice_prefix(b, slot);
    push_word(sync);
    return at;
}

/* The other timeslot's sync word between two bursts: @p sync, or none (NULL: direct mode, whose other timeslot carries
   no sync word). */
static void
push_other_sync(const char* sync) {
    if (sync != NULL) {
        push_word(sync);
    } else {
        push_zeros(SYNC);
    }
}

/* The rest of the superframe, read from the stream: the first slot's live half, then five more slots on @p slot whose
   embedded signalling says clear, each with @p other_sync between (push_other_sync()), and the superframe's last 120
   dibits: the next superframe's read-back prefix when @p next is not NULL (push_voice_prefix(), on @p slot), else
   zeros. Returns where those 120 begin. */
static int
push_voice_rest_with(const burst_frames* b, int slot, const char* other_sync, const burst_frames* next) {
    for (int i = 18; i < 36; i++) {
        push_dibit(b->f2[i]);
    }
    for (int i = 0; i < 36; i++) {
        push_dibit(b->f3[i]);
    }
    push_zeros(12 + 54);
    push_other_sync(other_sync);
    for (int j = 1; j < 6; j++) {
        push_filler(54);
        for (int i = 0; i < 12; i++) {
            push_dibit(i == 2 ? (slot ? 2 : 0) : 0);
        }
        push_zeros(36 + 18 + 24 + 18 + 36);
        push_zeros(12 + 54);
        push_other_sync(other_sync);
    }
    const int tail = g_len;
    if (next != NULL) {
        push_voice_prefix(next, slot);
    } else {
        push_zeros(54 + 12 + 54);
    }
    return tail;
}

static void
push_voice_rest(const burst_frames* b, int slot) {
    (void)push_voice_rest_with(b, slot, X2TDMA_BS_DATA_SYNC, NULL);
}

static void
expect_frame_bits(const int dibits[36], char bits[4][24]) {
    uint8_t conf[4][24];
    DSD_MEMSET(bits, 0, sizeof(char) * 96U);
    for (int i = 0; i < 36; i++) {
        dsd_ambe_2450_put_dibit(bits, conf, i, dibits[i], 0U, 0U);
    }
}

/* The confidences the re-read cells must carry: for each of the @p count dibits before the sync word, oldest first
   (stream position @p at), its own symbol's on the thresholds the accept left, for its dibit at the polarity received,
   whatever the input (a symbol-capture replay's symbols are the replayed ones). Read right after the accept. */
static void
expect_readback_conf(const dsd_state* state, int at, int count, uint8_t conf[][2]) {
    for (int i = 0; i < count; i++) {
        dsd_dibit_soft_t soft;
        dsd_dibit_soft_from_symbol(state, g_symbols[at + i], g_dibits[at + i], DSD_DIBIT_SLICER_ADAPTIVE, &soft);
        dsd_dibit_bit_confidences(&soft, conf[i]);
    }
}

/* Read-back cells a frame reader wrote into dibit_buf: a hard decision's 255 in both bits. */
static void
expect_hard_conf(uint8_t conf[][2], int count) {
    for (int i = 0; i < count; i++) {
        conf[i][0] = 255U;
        conf[i][1] = 255U;
    }
}

/* Logged frame @p n has the bits of @p dibits, as soft decisions. Read-back dibits [0, @p readback) carry the
   confidences of @p conf (dibit i at conf[i]); the rest of the frame was read live and must carry a confidence. */
static int
check_frame(const char* what, int n, const int dibits[36], int readback, uint8_t conf[][2]) {
    if (n >= g_log_count) {
        DSD_FPRINTF(stderr, "%s: frame %d never reached the vocoder (%d did)\n", what, n + 1, g_log_count);
        return 1;
    }
    const logged_frame* f = &g_log[n];
    char want[4][24];
    expect_frame_bits(dibits, want);
    int rc = 0;
    for (int i = 0; i < 36; i++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
        const int got = (f->bits[map->high_row][map->high_col] << 1) | f->bits[map->low_row][map->low_col];
        if (got != dibits[i]) {
            DSD_FPRINTF(stderr, "%s: frame %d dibit %d decoded %d, sent %d\n", what, n + 1, i, got, dibits[i]);
            rc = 1;
        }
    }
    if (rc != 0) {
        return 1;
    }
    if (!f->soft) {
        DSD_FPRINTF(stderr, "%s: frame %d decoded from hard decisions\n", what, n + 1);
        return 1;
    }
    for (int i = 0; i < 36; i++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
        const uint8_t hi = f->conf[map->high_row][map->high_col];
        const uint8_t lo = f->conf[map->low_row][map->low_col];
        if (i < readback && (hi != conf[i][0] || lo != conf[i][1])) {
            DSD_FPRINTF(stderr, "%s: frame %d read-back dibit %d confidences %u/%u, want %u/%u\n", what, n + 1, i, hi,
                        lo, conf[i][0], conf[i][1]);
            rc = 1;
        } else if (i >= readback && (hi == 0U || lo == 0U)) {
            DSD_FPRINTF(stderr, "%s: frame %d live dibit %d without a confidence\n", what, n + 1, i);
            rc = 1;
        }
    }
    return rc;
}

/* The first burst's three frames, on timeslot @p slot: the first and half of the second read back, the rest live. */
static int
check_first_burst(const char* what, const burst_frames* b, int slot, uint8_t conf[][2], int want_uneven) {
    int rc = 0;
    for (int n = 0; n < 3 && n < g_log_count; n++) {
        if (g_log[n].slot != slot) {
            DSD_FPRINTF(stderr, "%s: frame %d decoded on slot %d, the CACH names %d\n", what, n + 1, g_log[n].slot,
                        slot);
            rc = 1;
        }
    }
    if (g_hard_calls != 0) {
        DSD_FPRINTF(stderr, "%s: %d frames reached the hard decoder\n", what, g_hard_calls);
        rc = 1;
    }
    /* A whole superframe: its six bursts' 18 frames, every one to the soft decoder. */
    if (g_soft_calls != 18 || g_log_count != 18) {
        DSD_FPRINTF(stderr, "%s: %d soft calls, %d frames decoded, want 18 of each\n", what, g_soft_calls, g_log_count);
        rc = 1;
    }
    rc |= check_frame(what, 0, b->f1, 36, conf + 66);
    rc |= check_frame(what, 1, b->f2, 18, conf + 102);
    rc |= check_frame(what, 2, b->f3, 0, NULL);
    if (want_uneven) {
        int uneven = 0;
        for (int i = 66; i < VOICE_PREFIX; i++) {
            uneven += conf[i][0] != conf[i][1];
        }
        if (uneven < 10) {
            DSD_FPRINTF(stderr, "%s: only %d read-back dibits with two different confidences\n", what, uneven);
            rc = 1;
        }
    }
    return rc;
}

/* A voice superframe hunted from @p lead symbols before its first slot's read-back. */
static int
run_voice(const char* what, rig* r, int lead, int slot, int want_uneven) {
    burst_frames b;
    make_burst_frames(&b, 1);
    push_filler(lead);
    const int at = push_voice_readback(&b, slot, X2TDMA_BS_VOICE_SYNC);
    push_voice_rest(&b, slot);
    const int sync = hunt(r->opts, r->state, at + VOICE_PREFIX + SYNC - g_pos);
    if (sync != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "%s: sync %d, want X2-TDMA voice\n", what, sync);
        return 1;
    }
    uint8_t conf[VOICE_PREFIX][2];
    expect_readback_conf(r->state, at, VOICE_PREFIX, conf);
    processX2TDMAvoice(r->opts, r->state);
    int rc = check_first_burst(what, &b, slot, conf, want_uneven);
    if (g_pos != g_len) {
        DSD_FPRINTF(stderr, "%s: read %d of %d symbols\n", what, g_pos, g_len);
        rc = 1;
    }
    return rc;
}

/* B1: a missed sync word mid-call, and the next one found 144 symbols on: the same sync type, the transmission
   corroborated, so the first burst's frames decode, from the dibits before the sync word as the stream sent them, with
   their own confidences, not from the hunt's sign-only dibits. */
static int
test_voice_after_a_hunt_decodes_the_stream(void) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    int rc = run_voice("voice after a hunt", &r, HUNT_LEAD, 0, 1);
    rig_close(&r);
    return rc;
}

/* Symbol-capture replay: the read-back the hunt read is re-sliced the same, each of its bits with the confidence of the
   replayed symbol on the sync word's thresholds, not a recorded metric. */
static int
test_replayed_voice_after_a_hunt_measures_the_replayed_symbols(void) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_SYMBOL_BIN)) {
        rig_close(&r);
        return 1;
    }
    r.state->symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_SOFT;
    r.state->symbol_replay_header_checked = 1;
    int rc = run_voice("replayed voice after a hunt", &r, HUNT_LEAD, 1, 1);
    rig_close(&r);
    return rc;
}

/* A receiver with a DC offset: the thresholds the sync word sets are centred on +0.8, so the CACH names the timeslot
   the stream names (its -1 symbol, +0.3 here, is below the centre) and the voice sync word is recognised as the hunt
   read it, against zero. */
static int
test_offset_centre_reads_the_streams_slot(void) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    g_offset = 0.8f;
    g_gain = 0.5f;
    g_spread = 0;
    int rc = run_voice("offset centre", &r, HUNT_LEAD, 1, 0);
    if (r.state->center < 0.7f || r.state->center > 0.9f) {
        DSD_FPRINTF(stderr, "offset centre: centre %.3f\n", (double)r.state->center);
        rc = 1;
    }
    rig_close(&r);
    return rc;
}

/* Steady state: superframes back to back. The last 120 dibits of the first superframe are the second one's read-back
   prefix, which the first superframe's decoder reads past as its end; the hunt then reads the second's sync word, 24
   symbols after the first superframe ended, and the second superframe follows it with no hunt gap. The second carries
   no other sync word (direct mode) and the transmission is not taken as corroborated before it: it plays only because
   it follows a whole superframe. Every frame of both first bursts decodes as sent, the second's read-back as the
   decoder itself read it. */
static int
test_back_to_back_superframes_decode_the_same(void) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    burst_frames first;
    burst_frames second;
    make_burst_frames(&first, 1);
    make_burst_frames(&second, 3);
    push_filler(HUNT_LEAD);
    const int first_at = push_voice_readback(&first, 0, X2TDMA_BS_VOICE_SYNC);
    const int at = push_voice_rest_with(&first, 0, X2TDMA_BS_DATA_SYNC, &second);
    push_word(X2TDMA_BS_VOICE_SYNC);
    (void)push_voice_rest_with(&second, 0, NULL, NULL);

    int rc = 0;
    if (hunt(r.opts, r.state, first_at + VOICE_PREFIX + SYNC - g_pos) != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "first superframe: no X2-TDMA voice sync\n");
        rig_close(&r);
        return 1;
    }
    uint8_t first_conf[VOICE_PREFIX][2];
    expect_readback_conf(r.state, first_at, VOICE_PREFIX, first_conf);
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst("first superframe", &first, 0, first_conf, 0);
    if (g_pos != at + VOICE_PREFIX) {
        DSD_FPRINTF(stderr, "first superframe: read to %d, the second's sync word begins at %d\n", g_pos,
                    at + VOICE_PREFIX);
        rc = 1;
    }

    g_log_count = 0;
    g_hard_calls = 0;
    g_soft_calls = 0;
    r.state->x2tdma_corroborated = 0U;
    const int sync = hunt(r.opts, r.state, SYNC);
    if (sync != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "second superframe: sync %d\n", sync);
        rig_close(&r);
        return 1;
    }
    if (r.state->x2tdma_superframe_valid == 0U
        || (uint32_t)(r.state->symbolcnt - r.state->x2tdma_superframe_end_symbol) != (uint32_t)SYNC) {
        DSD_FPRINTF(stderr, "second superframe: sync word not right after the first superframe's end (%u symbols)\n",
                    (unsigned)(r.state->symbolcnt - r.state->x2tdma_superframe_end_symbol));
        rc = 1;
    }
    /* The hunt read only the sync word: the 120 before it are dibit_buf's, as the first superframe's reader wrote them,
       each weighing a hard decision's 255. */
    uint8_t conf[VOICE_PREFIX][2];
    expect_hard_conf(conf, VOICE_PREFIX);
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst("second superframe", &second, 0, conf, 0);
    if (r.state->x2tdma_corroborated == 0U) {
        DSD_FPRINTF(stderr, "second superframe: following a whole superframe did not corroborate it\n");
        rc = 1;
    }
    if (g_pos != g_len) {
        DSD_FPRINTF(stderr, "second superframe: read %d of %d symbols\n", g_pos, g_len);
        rc = 1;
    }
    rig_close(&r);
    return rc;
}

/* The level halves from the second superframe's sync word on (a fade, an AGC step), its read-back prefix still at the
   level before: the first superframe's reader sliced that prefix on the thresholds that fitted it, and those decisions
   stand. Sliced again on the thresholds the half-level sync word sets, inner symbols would read as outer. */
static int
test_gain_change_at_the_sync_keeps_the_readers_decisions(void) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    burst_frames first;
    burst_frames second;
    make_burst_frames(&first, 1);
    make_burst_frames(&second, 3);
    push_filler(HUNT_LEAD);
    const int first_at = push_voice_readback(&first, 0, X2TDMA_BS_VOICE_SYNC);
    (void)push_voice_rest_with(&first, 0, X2TDMA_BS_DATA_SYNC, &second);
    g_gain = 0.5f;
    push_word(X2TDMA_BS_VOICE_SYNC);
    (void)push_voice_rest_with(&second, 0, NULL, NULL);

    int rc = 0;
    if (hunt(r.opts, r.state, first_at + VOICE_PREFIX + SYNC - g_pos) != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "gain change: no first X2-TDMA voice sync\n");
        rig_close(&r);
        return 1;
    }
    processX2TDMAvoice(r.opts, r.state);
    g_log_count = 0;
    g_hard_calls = 0;
    g_soft_calls = 0;
    if (hunt(r.opts, r.state, SYNC) != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "gain change: no second X2-TDMA voice sync\n");
        rig_close(&r);
        return 1;
    }
    uint8_t conf[VOICE_PREFIX][2];
    expect_hard_conf(conf, VOICE_PREFIX);
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst("gain change at the sync", &second, 0, conf, 0);
    rig_close(&r);
    return rc;
}

/* A frame reader (the burst before) read the oldest @p 120 - own of the 120 dibits before the sync word, on the
   thresholds of the moment, and the hunt the @p own after them and the sync word: only those @p own, which the hunt
   wrote as signs, are sliced again from the symbol history on the thresholds the sync word set, each with its own
   symbol's confidences; the older ones are dibit_buf's as the reader wrote them, at 255. */
static int
run_partial_hunt(const char* what, int own) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    burst_frames b;
    make_burst_frames(&b, 5);
    push_filler(HUNT_LEAD);
    const int at = push_voice_readback(&b, 0, X2TDMA_BS_VOICE_SYNC);
    push_voice_rest(&b, 0);
    int rc = 0;
    if (hunt(r.opts, r.state, at - g_pos) != DSD_SYNC_NONE) {
        DSD_FPRINTF(stderr, "%s: an early sync\n", what);
        rc = 1;
    }
    r.state->synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    for (int i = 0; i < VOICE_PREFIX - own; i++) {
        (void)get_dibit_and_analog_signal(r.opts, r.state, NULL);
    }
    r.state->synctype = DSD_SYNC_NONE;
    if (hunt(r.opts, r.state, own + SYNC) != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "%s: no X2-TDMA voice sync\n", what);
        rig_close(&r);
        return 1;
    }
    uint8_t conf[VOICE_PREFIX][2];
    expect_readback_conf(r.state, at, VOICE_PREFIX, conf);
    expect_hard_conf(conf, VOICE_PREFIX - own);
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst(what, &b, 0, conf, 0);
    rig_close(&r);
    return rc;
}

static int
test_hunt_rereads_only_the_symbols_it_read(void) {
    int rc = 0;
    /* The hunt read part of the second frame's half. */
    rc |= run_partial_hunt("hunt read 12 before the sync word", 12);
    /* The hunt read the second frame's half and most of the first. */
    rc |= run_partial_hunt("hunt read 45 before the sync word", 45);
    return rc;
}

/* How the symbols before the sync word were read: from a cold start, @p history of them (reception began there:
   dibit_buf and the history both hold just those), or after an acquisition reset @p history before the sync word
   (dsd_frame_sync_reset_acquisition() empties the history and leaves dibit_buf as the hunt wrote it). */
typedef enum { START_COLD = 0, START_HISTORY_RESET = 1 } start_kind;

static int
hunt_from_start(rig* r, start_kind start, int sync_end, int history) {
    const int first = sync_end - history;
    if (start == START_COLD) {
        g_pos = first;
    } else if (hunt(r->opts, r->state, first - g_pos) != DSD_SYNC_NONE) {
        DSD_FPRINTF(stderr, "an early sync\n");
        return DSD_SYNC_NONE;
    }
    if (start == START_HISTORY_RESET) {
        r->state->symbol_history_count = 0;
        r->state->symbol_history_head = 0;
    }
    return hunt(r->opts, r->state, history);
}

/* A cold start: what dibit_buf does not hold is not the stream's. With 90 symbols, the sync word and the 66 before it,
   the first slot's CACH and frames are all there and decode (only the other timeslot's half, which is read past, is
   missing); with 89 the CACH is not, and nothing of the first slot decodes (15 frames). After an acquisition reset
   dibit_buf still holds the stream: the dibits the history no longer holds are dibit_buf's, the rest re-read, and the
   first slot decodes either way (the oldest CACH dibit, which names nothing, from dibit_buf). */
static int
run_short_history(const char* what, start_kind start, int history, int want_frames) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    burst_frames b;
    make_burst_frames(&b, 4);
    push_filler(200);
    const int at = push_voice_readback(&b, 0, X2TDMA_BS_VOICE_SYNC);
    push_voice_rest(&b, 0);
    int rc = 0;
    const int sync = hunt_from_start(&r, start, at + VOICE_PREFIX + SYNC, history);
    if (sync != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "%s: sync %d\n", what, sync);
        rig_close(&r);
        return 1;
    }
    uint8_t conf[VOICE_PREFIX][2];
    expect_readback_conf(r.state, at, VOICE_PREFIX, conf);
    processX2TDMAvoice(r.opts, r.state);
    if (g_log_count != want_frames) {
        DSD_FPRINTF(stderr, "%s: %d frames decoded, want %d\n", what, g_log_count, want_frames);
        rc = 1;
    } else if (want_frames == 18) {
        rc |= check_first_burst(what, &b, 0, conf, 0);
    }
    if (g_pos != g_len) {
        DSD_FPRINTF(stderr, "%s: read %d of %d symbols\n", what, g_pos, g_len);
        rc = 1;
    }
    rig_close(&r);
    return rc;
}

static int
test_short_history_decodes_nothing_it_cannot_rebuild(void) {
    int rc = 0;
    rc |= run_short_history("cold start, CACH rebuilt", START_COLD, 90, 18);
    rc |= run_short_history("cold start, CACH not rebuilt", START_COLD, 89, 15);
    rc |= run_short_history("history reset, CACH rebuilt", START_HISTORY_RESET, 90, 18);
    rc |= run_short_history("history reset, CACH not re-read", START_HISTORY_RESET, 89, 18);
    return rc;
}

/* ---- data bursts ---- */

/* A data burst's 90 dibits read back: a CACH naming @p slot, 49 payload dibits, the slot type (colour code, then the
   burst type @p bursttype, inner levels for a 0000 PI header), the parity dibit and the data sync word. Then its live
   half. */
static void
push_data_burst(int slot, const char bursttype[5]) {
    for (int i = 0; i < 12; i++) {
        push_dibit(i == 2 ? (slot ? 2 : 0) : ((i * 3) & 3));
    }
    push_filler(49);
    push_dibit(1);
    push_dibit(2);
    push_dibit(((bursttype[0] - '0') << 1) | (bursttype[1] - '0'));
    push_dibit(((bursttype[2] - '0') << 1) | (bursttype[3] - '0'));
    push_dibit(0);
    push_word(X2TDMA_BS_DATA_SYNC);
    push_filler(120);
}

/* B2: a data burst after a hunt reads its own burst type: a PI header (0000) read back from the hunt's sign-only
   dibits read as 0101, an MBC. */
static int
test_data_after_a_hunt_reads_its_burst_type(void) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    r.state->lastsynctype = DSD_SYNC_X2TDMA_DATA_POS;
    push_filler(HUNT_LEAD);
    push_data_burst(1, "0000");
    int rc = 0;
    const int sync = hunt(r.opts, r.state, HUNT_LEAD + DATA_PREFIX + SYNC);
    if (sync != DSD_SYNC_X2TDMA_DATA_POS) {
        DSD_FPRINTF(stderr, "data after a hunt: sync %d\n", sync);
        rig_close(&r);
        return 1;
    }
    (void)dsd_dispatch_handle_x2tdma(r.opts, r.state);
    if (strcmp(r.state->fsubtype, " PI Header    ") != 0 || r.state->currentslot != 1) {
        DSD_FPRINTF(stderr, "data after a hunt: burst type '%s' on slot %d, sent a PI header on slot 1\n",
                    r.state->fsubtype, r.state->currentslot);
        rc = 1;
    }
    rig_close(&r);
    return rc;
}

#ifdef USE_RADIO
/* The RTL CQPSK timing (dsd_rtl_stream_metrics_hook_cqpsk_status()) runs for the symbols at stream positions before
   g_cqpsk_until: the hunt stores those as four-level decisions on its fixed +-2 boundaries
   (frame_sync_symbol_to_dibit()), the rest as signs. */
static int g_cqpsk_until;

static int
cqpsk_status_until(int* out_cqpsk_enable, int* out_cqpsk_timing_active) {
    /* Asked while the symbol at g_pos - 1, the one last read, is sliced. */
    const int on = g_pos <= g_cqpsk_until;
    if (out_cqpsk_enable != NULL) {
        *out_cqpsk_enable = on;
    }
    if (out_cqpsk_timing_active != NULL) {
        *out_cqpsk_timing_active = on;
    }
    return 0;
}

/* A data burst carrying a PI header (0000) on slot 1, hunted by getFrameSync() on an RTL QPSK session with P25p1 on
   (-fa -mq), the CQPSK timing on until @p sign_only symbols before the sync word's end and its burst type's two +1
   symbols read at @p bursttype_level. The re-read covers only the trailing run of the call's reads the hunt stored as
   signs, @p want_count of the 66; the rest the decoder takes from dibit_buf at the hunt's decisions. */
static int
run_cqpsk_data(const char* what, int sign_only, float bursttype_level, unsigned want_count) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_RTL)) {
        rig_close(&r);
        return 1;
    }
    r.opts->frame_p25p1 = 1;
    r.opts->mod_qpsk = 1;
    r.opts->mod_cli_lock = 1;
    r.opts->ssize = 128; /* the hunt's symbol ring (dsd_state::sbuf) */
    r.state->rf_mod = 1;
    r.state->lastsynctype = DSD_SYNC_X2TDMA_DATA_POS;
    dsd_rtl_stream_metrics_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    hooks.cqpsk_status = cqpsk_status_until;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    push_filler(HUNT_LEAD);
    const int at = g_len;
    push_data_burst(1, "0000");
    g_symbols[at + 63] = bursttype_level;
    g_symbols[at + 64] = bursttype_level;
    const int sync_end = at + DATA_PREFIX + SYNC;
    g_cqpsk_until = sync_end - sign_only;
    int rc = 0;
    int sync = DSD_SYNC_NONE;
    while (sync <= DSD_SYNC_NONE && g_pos < sync_end) {
        sync = getFrameSync(r.opts, r.state);
    }
    if (sync != DSD_SYNC_X2TDMA_DATA_POS || g_pos != sync_end) {
        DSD_FPRINTF(stderr, "%s: sync %d at %d, want X2-TDMA data at %d\n", what, sync, g_pos, sync_end);
        rc = 1;
    } else {
        if (r.state->x2tdma_reread.count != want_count) {
            DSD_FPRINTF(stderr, "%s: %u dibits re-read, want %u\n", what, (unsigned)r.state->x2tdma_reread.count,
                        want_count);
            rc = 1;
        }
        r.state->synctype = sync;
        (void)dsd_dispatch_handle_x2tdma(r.opts, r.state);
        if (strcmp(r.state->fsubtype, " PI Header    ") != 0 || r.state->currentslot != 1) {
            DSD_FPRINTF(stderr, "%s: burst type '%s' on slot %d, sent a PI header on slot 1\n", what, r.state->fsubtype,
                        r.state->currentslot);
            rc = 1;
        }
    }
    dsd_rtl_stream_metrics_hooks_set(NULL);
    rig_close(&r);
    return rc;
}

/* The CQPSK hunt's four-level decisions stand: two burst-type symbols at +1.90, below the hunt's +2 boundary and above
   the sync word's adaptive one (+1.875 from its +-3), stay the PI header's 0000. A hunt that switched to signs part
   way re-reads only what it read as signs; one that read signs throughout re-reads all 66 (B2). */
static int
test_cqpsk_hunt_keeps_its_four_level_decisions(void) {
    int rc = 0;
    rc |= run_cqpsk_data("CQPSK hunt", 0, 1.90f, 0U);
    rc |= run_cqpsk_data("CQPSK hunt, signs for the last 40", 40, 1.0f, 16U);
    rc |= run_cqpsk_data("sign-only hunt", HUNT_LEAD + DATA_PREFIX + SYNC, 1.0f, 66U);
    return rc;
}
#endif

/* B7: a data burst whose read-back is not the stream's (a cold start 60 symbols before its sync's end) names no
   timeslot, so the call active on the timeslot left current from before goes on; one read back whole (a cold start 90
   symbols before, or an acquisition reset that left the history 89 or 90, dibit_buf holding the rest) ends the call
   on the timeslot its CACH names, and only that one. */
static int
run_data_call_end(const char* what, start_kind start, int history, int want_end0, int want_end1) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    r.state->lastsynctype = DSD_SYNC_X2TDMA_DATA_POS;
    push_filler(200);
    push_data_burst(0, "0110");
    int rc = 0;
    if (hunt_from_start(&r, start, 200 + DATA_PREFIX + SYNC, history) != DSD_SYNC_X2TDMA_DATA_POS) {
        DSD_FPRINTF(stderr, "%s: no data sync\n", what);
        rig_close(&r);
        return 1;
    }
    open_call(0);
    open_call(1);
    r.state->currentslot = 1;
    (void)dsd_dispatch_handle_x2tdma(r.opts, r.state);
    if (g_call_ends[0] != want_end0 || g_call_ends[1] != want_end1) {
        DSD_FPRINTF(stderr, "%s: calls ended on slot 1 %d, slot 2 %d; want %d, %d\n", what, g_call_ends[0],
                    g_call_ends[1], want_end0, want_end1);
        rc = 1;
    }
    if (g_pos != g_len) {
        DSD_FPRINTF(stderr, "%s: read %d of %d symbols\n", what, g_pos, g_len);
        rc = 1;
    }
    rig_close(&r);
    return rc;
}

static int
test_data_burst_ends_only_the_call_on_its_slot(void) {
    int rc = 0;
    rc |= run_data_call_end("cold start, data burst not read back whole", START_COLD, 60, 0, 0);
    rc |= run_data_call_end("history reset, CACH not re-read", START_HISTORY_RESET, 89, 1, 0);
    rc |= run_data_call_end("cold start, data burst read back whole", START_COLD, 90, 1, 0);
    rc |= run_data_call_end("history reset, data burst read back whole", START_HISTORY_RESET, 90, 1, 0);
    return rc;
}

/* getFrameSync() calls, as the engine makes them, until a sync or @p sync_end: the sync accepted there, else none. */
static int
frame_sync_to(rig* r, int sync_end) {
    r->opts->ssize = 128; /* the hunt's symbol ring (dsd_state::sbuf) */
    int sync = DSD_SYNC_NONE;
    while (sync <= DSD_SYNC_NONE && g_pos < sync_end) {
        sync = getFrameSync(r->opts, r->state);
    }
    if (g_pos != sync_end) {
        return DSD_SYNC_NONE;
    }
    r->state->synctype = sync;
    return sync;
}

/* A stream flush whose read is @p in_epoch symbols before an X2-TDMA data sync word ends (-1: none), hunted by
   getFrameSync(). The flush leaves dibit_buf as it was, and the re-read takes only the call's reads in the epoch, so
   the oldest of the 90 read back are dibit_buf's from before it: not the stream's. A burst whose CACH is among them
   names no timeslot and ends no call, also when no clear left the buffer short; one read back whole in the epoch ends
   the call on the timeslot its CACH names. */
static int
run_data_flush(const char* what, int in_epoch, unsigned want_invalid, int want_reread, int want_end0) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    r.state->lastsynctype = DSD_SYNC_X2TDMA_DATA_POS;
    push_filler(200);
    push_data_burst(0, "0110");
    const int sync_end = 200 + DATA_PREFIX + SYNC;
    g_flush_at = in_epoch >= 0 ? sync_end - in_epoch : -1;
    int rc = 0;
    if (frame_sync_to(&r, sync_end) != DSD_SYNC_X2TDMA_DATA_POS) {
        DSD_FPRINTF(stderr, "%s: no X2-TDMA data sync at %d (read to %d)\n", what, sync_end, g_pos);
        rig_close(&r);
        return 1;
    }
    if (dsd_state_sync_readback_invalid(r.state) != want_invalid) {
        DSD_FPRINTF(stderr, "%s: %u read-back dibits not the stream's, want %u\n", what,
                    dsd_state_sync_readback_invalid(r.state), want_invalid);
        rc = 1;
    }
    if (want_reread >= 0 && r.state->x2tdma_reread.count != (unsigned)want_reread) {
        DSD_FPRINTF(stderr, "%s: %u dibits re-read, want %d\n", what, (unsigned)r.state->x2tdma_reread.count,
                    want_reread);
        rc = 1;
    }
    open_call(0);
    open_call(1);
    r.state->currentslot = 1;
    (void)dsd_dispatch_handle_x2tdma(r.opts, r.state);
    if (g_call_ends[0] != want_end0 || g_call_ends[1] != 0) {
        DSD_FPRINTF(stderr, "%s: calls ended on slot 1 %d, slot 2 %d; want %d, 0\n", what, g_call_ends[0],
                    g_call_ends[1], want_end0);
        rc = 1;
    }
    if (g_pos != g_len) {
        DSD_FPRINTF(stderr, "%s: read %d of %d symbols\n", what, g_pos, g_len);
        rc = 1;
    }
    rig_close(&r);
    return rc;
}

static int
test_data_burst_read_back_across_a_flush_names_no_slot(void) {
    int rc = 0;
    rc |= run_data_flush("data, no flush", -1, 0U, -1, 1);
    rc |= run_data_flush("data, flush 74 before the sync's end", 74, 16U, 50, 0);
    rc |= run_data_flush("data, flush 90 before the sync's end", 90, 0U, 66, 1);
    rc |= run_data_flush("data, flush 89 before the sync's end", 89, 1U, 65, 0);
    return rc;
}

/* The same for a voice superframe, whose first burst is read 144 back: the read-back's oldest @p want_invalid are from
   before the flush. Up to the 54 of the other timeslot's half (read past) the first slot decodes, its CACH and frames
   being the epoch's; one more and its CACH is not, so nothing of the first slot decodes (15 frames). */
static int
run_voice_flush(const char* what, int in_epoch, unsigned want_invalid, int want_frames) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    burst_frames b;
    make_burst_frames(&b, 2);
    push_filler(200);
    const int at = push_voice_readback(&b, 0, X2TDMA_BS_VOICE_SYNC);
    push_voice_rest(&b, 0);
    const int sync_end = at + VOICE_PREFIX + SYNC;
    g_flush_at = in_epoch >= 0 ? sync_end - in_epoch : -1;
    int rc = 0;
    if (frame_sync_to(&r, sync_end) != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "%s: no X2-TDMA voice sync at %d (read to %d)\n", what, sync_end, g_pos);
        rig_close(&r);
        return 1;
    }
    if (dsd_state_sync_readback_invalid(r.state) != want_invalid) {
        DSD_FPRINTF(stderr, "%s: %u read-back dibits not the stream's, want %u\n", what,
                    dsd_state_sync_readback_invalid(r.state), want_invalid);
        rc = 1;
    }
    processX2TDMAvoice(r.opts, r.state);
    if (g_log_count != want_frames) {
        DSD_FPRINTF(stderr, "%s: %d frames decoded, want %d\n", what, g_log_count, want_frames);
        rc = 1;
    }
    if (g_pos != g_len) {
        DSD_FPRINTF(stderr, "%s: read %d of %d symbols\n", what, g_pos, g_len);
        rc = 1;
    }
    rig_close(&r);
    return rc;
}

static int
test_voice_read_back_across_a_flush_decodes_only_the_epochs(void) {
    int rc = 0;
    rc |= run_voice_flush("voice, no flush", -1, 0U, 18);
    rc |= run_voice_flush("voice, flush 144 before the sync's end", 144, 0U, 18);
    rc |= run_voice_flush("voice, flush 143 before the sync's end", 143, 1U, 18);
    rc |= run_voice_flush("voice, flush 90 before the sync's end", 90, 54U, 18);
    rc |= run_voice_flush("voice, flush 89 before the sync's end", 89, 55U, 15);
    return rc;
}

/* Two data bursts on slot 1, hunted by getFrameSync(): the first centred at -0.5 at full level, which sets the
   thresholds around -0.5; the second centred at zero with outer levels of +-@p second_gain * 3 and @p lead symbols
   hunted before it. Outer levels closer together than DSD_WARM_START_MIN_SPAN set no thresholds, and the
   transmission before's would slice the second burst's CACH (its -1 symbol is above -0.5) as slot 0: nothing is
   re-read on them, and the burst names slot 1 from the hunt's signs, ending the call there and none on slot 0.
   Levels that calibrate re-read the call's sign-only reads (@p want_reread of them) on the thresholds they set. */
static int
run_data_after_a_level_drop(const char* what, float second_gain, int want_reread) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    r.state->lastsynctype = DSD_SYNC_X2TDMA_DATA_POS;
    g_offset = -0.5f;
    push_filler(200);
    push_data_burst(1, "0110");
    const int first_end = 200 + DATA_PREFIX + SYNC;
    g_offset = 0.0f;
    g_gain = second_gain;
    push_filler(HUNT_LEAD);
    push_data_burst(1, "0110");
    const int second_end = g_len - 120;
    int rc = 0;
    if (frame_sync_to(&r, first_end) != DSD_SYNC_X2TDMA_DATA_POS) {
        DSD_FPRINTF(stderr, "%s: no first X2-TDMA data sync at %d (read to %d)\n", what, first_end, g_pos);
        rig_close(&r);
        return 1;
    }
    (void)dsd_dispatch_handle_x2tdma(r.opts, r.state);
    if (r.state->currentslot != 1 || r.state->center > -0.4f || r.state->center < -0.6f) {
        DSD_FPRINTF(stderr, "%s: first burst on slot %d, centre %.3f; want slot 1, centre -0.5\n", what,
                    r.state->currentslot, (double)r.state->center);
        rc = 1;
    }
    if (frame_sync_to(&r, second_end) != DSD_SYNC_X2TDMA_DATA_POS) {
        DSD_FPRINTF(stderr, "%s: no second X2-TDMA data sync at %d (read to %d)\n", what, second_end, g_pos);
        rig_close(&r);
        return 1;
    }
    if (r.state->x2tdma_reread.count != (unsigned)want_reread
        || r.state->x2tdma_reread.clock != r.state->symbol_clock) {
        DSD_FPRINTF(stderr, "%s: %u dibits re-read at clock %llu, want %d at %llu\n", what,
                    (unsigned)r.state->x2tdma_reread.count, (unsigned long long)r.state->x2tdma_reread.clock,
                    want_reread, (unsigned long long)r.state->symbol_clock);
        rc = 1;
    }
    open_call(0);
    open_call(1);
    r.state->currentslot = 0;
    (void)dsd_dispatch_handle_x2tdma(r.opts, r.state);
    if (r.state->currentslot != 1 || g_call_ends[0] != 0 || g_call_ends[1] != 1) {
        DSD_FPRINTF(stderr, "%s: second burst on slot %d, calls ended on slot 1 %d, slot 2 %d; want slot 1, 0, 1\n",
                    what, r.state->currentslot, g_call_ends[0], g_call_ends[1]);
        rc = 1;
    }
    if (g_pos != g_len) {
        DSD_FPRINTF(stderr, "%s: read %d of %d symbols\n", what, g_pos, g_len);
        rc = 1;
    }
    rig_close(&r);
    return rc;
}

static int
test_data_after_a_level_drop_rereads_only_on_its_own_thresholds(void) {
    int rc = 0;
    /* Outer levels +-0.3: degenerate, the thresholds are the burst before's. */
    rc |= run_data_after_a_level_drop("level drop, degenerate sync word", 0.1f, 0);
    /* Outer levels +-1.5: the sync word sets the thresholds, and the hunt's 66 before it are re-read on them. */
    rc |= run_data_after_a_level_drop("level drop, calibrating sync word", 0.5f, DATA_PREFIX);
    return rc;
}

/* Warm start off by runtime policy (DSD_NEO_SYNC_WARMSTART=0): the sync word sets no thresholds, and the tracker's
   are refreshed only after the frame sync returns, so the ones in force are the transmission before's. Nothing is
   re-read on them: the burst is read from the hunt's signs, which name its slot. */
static int
test_data_with_warm_start_off_rereads_nothing(void) {
    if (dsd_test_setenv("DSD_NEO_SYNC_WARMSTART", "0", 1) != 0) {
        DSD_FPRINTF(stderr, "warm start off: setenv failed\n");
        return 1;
    }
    dsd_neo_config_init();
    int rc = 0;
    rig r;
    DSD_MEMSET(&r, 0, sizeof(r));
    if (dsd_sync_warm_start_enabled() || !rig_open(&r, AUDIO_IN_WAV)) {
        DSD_FPRINTF(stderr, "warm start off: no rig, or warm start still on\n");
        rc = 1;
    } else {
        r.state->lastsynctype = DSD_SYNC_X2TDMA_DATA_POS;
        push_filler(HUNT_LEAD);
        push_data_burst(1, "0000");
        const int sync_end = HUNT_LEAD + DATA_PREFIX + SYNC;
        if (frame_sync_to(&r, sync_end) != DSD_SYNC_X2TDMA_DATA_POS) {
            DSD_FPRINTF(stderr, "warm start off: no X2-TDMA data sync at %d (read to %d)\n", sync_end, g_pos);
            rc = 1;
        } else {
            if (r.state->x2tdma_reread.count != 0U || r.state->x2tdma_reread.clock != r.state->symbol_clock) {
                DSD_FPRINTF(stderr, "warm start off: %u dibits re-read at clock %llu, want 0 at %llu\n",
                            (unsigned)r.state->x2tdma_reread.count, (unsigned long long)r.state->x2tdma_reread.clock,
                            (unsigned long long)r.state->symbol_clock);
                rc = 1;
            }
            (void)dsd_dispatch_handle_x2tdma(r.opts, r.state);
            if (r.state->currentslot != 1) {
                DSD_FPRINTF(stderr, "warm start off: burst on slot %d, sent on slot 1\n", r.state->currentslot);
                rc = 1;
            }
        }
    }
    rig_close(&r);
    (void)dsd_test_unsetenv("DSD_NEO_SYNC_WARMSTART");
    dsd_neo_config_init();
    return rc;
}

/* The dibit of @p symbol on the thresholds @p state holds, at the polarity received (dmr_resample_before_sync()). */
static int
slice_adaptive(const dsd_state* state, float symbol) {
    if (symbol > state->center) {
        return symbol > state->umid ? 1 : 0;
    }
    return symbol < state->lmid ? 3 : 2;
}

/* A float symbol file holding no usable amplitude at read-back cell 100 (in the first frame): its reader gave 0 there,
   which the hunt read. The re-read slices that 0 and measures it like any other symbol; every other cell keeps its own
   symbol's confidences, none erased. */
static int
test_float_file_unusable_symbol_rereads_like_any_other(void) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_SYMBOL_FLT)) {
        rig_close(&r);
        return 1;
    }

    enum { UNUSABLE_CELL = 100 };

    burst_frames b;
    make_burst_frames(&b, 1);
    push_filler(HUNT_LEAD);
    const int at = push_voice_readback(&b, 0, X2TDMA_BS_VOICE_SYNC);
    push_voice_rest(&b, 0);
    g_unusable[at + UNUSABLE_CELL] = 1U;
    g_symbols[at + UNUSABLE_CELL] = 0.0f;
    int rc = 0;
    if (hunt(r.opts, r.state, at + VOICE_PREFIX + SYNC - g_pos) != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "float file unusable symbol: no X2-TDMA voice sync\n");
        rig_close(&r);
        return 1;
    }
    /* The cell decodes as its stand-in slices; its confidences are that symbol's on these thresholds. */
    g_dibits[at + UNUSABLE_CELL] = slice_adaptive(r.state, 0.0f);
    b.f1[UNUSABLE_CELL - 66] = g_dibits[at + UNUSABLE_CELL];
    uint8_t conf[VOICE_PREFIX][2];
    expect_readback_conf(r.state, at, VOICE_PREFIX, conf);
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst("float file unusable symbol", &b, 0, conf, 0);
    rig_close(&r);
    return rc;
}

/* A soft-format replay of superframes back to back: the first superframe's decoder reads the second's read-back
   prefix (its last 120 dibits) and writes them into dibit_buf, as live input does. The second's first burst decodes
   them from there at a hard decision's 255, not at the capture's recorded metrics, which the re-read does not look
   up; the first's, which the hunt read, at the replayed symbols' confidences. */
static int
test_soft_replay_chained_superframe_reads_the_readers_decisions(void) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_SYMBOL_BIN)) {
        rig_close(&r);
        return 1;
    }
    r.state->symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_SOFT;
    r.state->symbol_replay_header_checked = 1;
    burst_frames first;
    burst_frames second;
    make_burst_frames(&first, 1);
    make_burst_frames(&second, 3);
    push_filler(HUNT_LEAD);
    const int first_at = push_voice_readback(&first, 0, X2TDMA_BS_VOICE_SYNC);
    (void)push_voice_rest_with(&first, 0, X2TDMA_BS_DATA_SYNC, &second);
    push_word(X2TDMA_BS_VOICE_SYNC);
    (void)push_voice_rest_with(&second, 0, NULL, NULL);

    int rc = 0;
    if (hunt(r.opts, r.state, first_at + VOICE_PREFIX + SYNC - g_pos) != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "soft replay: no first X2-TDMA voice sync\n");
        rig_close(&r);
        return 1;
    }
    uint8_t first_conf[VOICE_PREFIX][2];
    expect_readback_conf(r.state, first_at, VOICE_PREFIX, first_conf);
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst("soft replay, first superframe", &first, 0, first_conf, 1);

    g_log_count = 0;
    g_hard_calls = 0;
    g_soft_calls = 0;
    if (hunt(r.opts, r.state, SYNC) != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "soft replay: no second X2-TDMA voice sync\n");
        rig_close(&r);
        return 1;
    }
    uint8_t conf[VOICE_PREFIX][2];
    expect_hard_conf(conf, VOICE_PREFIX);
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst("soft replay, second superframe", &second, 0, conf, 0);
    rig_close(&r);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_voice_after_a_hunt_decodes_the_stream();
    rc |= test_replayed_voice_after_a_hunt_measures_the_replayed_symbols();
    rc |= test_offset_centre_reads_the_streams_slot();
    rc |= test_back_to_back_superframes_decode_the_same();
    rc |= test_gain_change_at_the_sync_keeps_the_readers_decisions();
    rc |= test_hunt_rereads_only_the_symbols_it_read();
    rc |= test_short_history_decodes_nothing_it_cannot_rebuild();
    rc |= test_data_after_a_hunt_reads_its_burst_type();
#ifdef USE_RADIO
    rc |= test_cqpsk_hunt_keeps_its_four_level_decisions();
#endif
    rc |= test_data_burst_ends_only_the_call_on_its_slot();
    rc |= test_data_burst_read_back_across_a_flush_names_no_slot();
    rc |= test_voice_read_back_across_a_flush_decodes_only_the_epochs();
    rc |= test_data_after_a_level_drop_rereads_only_on_its_own_thresholds();
    rc |= test_data_with_warm_start_off_rereads_nothing();
    rc |= test_float_file_unusable_symbol_rereads_like_any_other();
    rc |= test_soft_replay_chained_superframe_reads_the_readers_decisions();
    if (rc == 0) {
        printf("X2TDMA_READBACK_REREAD: OK\n");
    }
    return rc;
}
