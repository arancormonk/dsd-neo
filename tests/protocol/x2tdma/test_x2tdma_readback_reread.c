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
 * and slot type from the 66 before it. The hunt writes only the sign of each symbol into dibit_buf, so after a hunt
 * longer than the sync word those dibits read with every low bit 1, and a two-level reader (D-STAR) leaves sign-only
 * dibits there too. At an accepted X2-TDMA sync the dibits before the sync word are sliced again from the symbol
 * history on the thresholds the sync word set, each with its two confidences, and the decoders read them from there
 * (the sync word itself from dibit_buf, as the hunt read it).
 *
 * The rig feeds symbols through a getSymbol() of its own (the soft symbol history, the symbol count and the symbol
 * clock, as dsd_symbol.c leaves them), slices hunted symbols with the hunt's writer
 * (dsd_frame_sync_test_process_dibit_and_payload()) and accepts with the real matchers
 * (dsd_frame_sync_test_try_protocol_matches()); the decoders read the stream through the real digitize(). The vocoder
 * entry points are spies that log every frame, its bits and, for soft frames, each bit's confidence.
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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "frame_sync_state_buffers.h"
#include "frame_sync_test_support.h"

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
static int g_len;
static int g_pos;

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

/* What dsd_symbol.c's read leaves behind: the soft symbol history, the symbol count and the stream's symbol clock
   with its epoch's start; under a symbol-capture replay, the capture's dibit, and for a soft-format capture its
   recorded metric (read_soft_symbol_record()). */
float
getSymbol(dsd_opts* opts, dsd_state* state, int have_sync) {
    (void)have_sync;
    float symbol = 0.0f;
    if (g_pos < g_len) {
        symbol = g_symbols[g_pos];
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
    dsd_state_note_symbol_epoch(state);
    return symbol;
}

/* The hunt over the next @p count symbols: each read and sliced as the hunt slices it, then the window of the last 24
   tried against the matchers. Returns the sync type accepted. */
static int
hunt(dsd_opts* opts, dsd_state* state, int count) {
    char window[SYNC + 1];
    DSD_MEMSET(window, 0, sizeof(window));
    for (int i = 0; i < count; i++) {
        const float symbol = getSymbol(opts, state, 0);
        const int ch = dsd_frame_sync_test_process_dibit_and_payload(opts, state, symbol);
        DSD_MEMMOVE(window, window + 1, SYNC - 1);
        window[SYNC - 1] = (char)ch;
    }
    const int sync = dsd_frame_sync_test_try_protocol_matches(opts, state, window, SYNC);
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

/* How a symbol-capture replay's read-back cells must weigh (expect_readback_conf()): 255 each, or for a soft-format
   capture the per-bit metric of the soft entry at the same distance back, which the history and the soft buffer must
   both still hold in step (an entry a frame reader wrote holds the capture's recorded metric). */
typedef enum { REPLAY_CONF_HARD = 0, REPLAY_CONF_ENTRIES = 1 } replay_conf;

static replay_conf g_replay_conf = REPLAY_CONF_HARD;

/* The confidences the read-back cells must carry: for each of the @p count dibits before the sync word, oldest first
   (stream position @p at), its own symbol's on the thresholds the accept left, for its dibit at the polarity received;
   under a symbol-capture replay as g_replay_conf says. Read right after the accept. */
static void
expect_readback_conf(const dsd_opts* opts, const dsd_state* state, int at, int count, uint8_t conf[][2]) {
    for (int i = 0; i < count; i++) {
        if (opts->audio_in_type == AUDIO_IN_SYMBOL_BIN) {
            const int back = g_pos - 1 - (at + i);
            if (g_replay_conf == REPLAY_CONF_ENTRIES) {
                dsd_dibit_bit_confidences(state->dmr_soft_p - 1 - back, conf[i]);
            } else {
                conf[i][0] = 255U;
                conf[i][1] = 255U;
            }
            continue;
        }
        dsd_dibit_soft_t soft;
        dsd_dibit_soft_from_symbol(state, g_symbols[at + i], g_dibits[at + i], DSD_DIBIT_SLICER_ADAPTIVE, &soft);
        dsd_dibit_bit_confidences(&soft, conf[i]);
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
    expect_readback_conf(r->opts, r->state, at, VOICE_PREFIX, conf);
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

/* Symbol-capture replay: the read-back is re-sliced the same, and each of its bits weighs a hard decision's 255. */
static int
test_replayed_voice_after_a_hunt_weighs_hard(void) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_SYMBOL_BIN)) {
        rig_close(&r);
        return 1;
    }
    int rc = run_voice("replayed voice after a hunt", &r, HUNT_LEAD, 1, 0);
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

/* A D-STAR frame read just before the X2-TDMA sync (auto mode decodes both): its two-level reader writes sign-only
   dibits into dibit_buf and nothing into the payload buffer, which still holds what the hunt wrote before it. Neither
   leaks into the read-back. */
static int
test_two_level_reader_before_the_sync_leaks_nothing(void) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_WAV)) {
        rig_close(&r);
        return 1;
    }
    burst_frames b;
    make_burst_frames(&b, 2);
    push_filler(HUNT_LEAD + 100);
    const int at = push_voice_readback(&b, 0, X2TDMA_BS_VOICE_SYNC);
    push_voice_rest(&b, 0);
    int rc = 0;
    /* The hunt writes both buffers up to the D-STAR frame. */
    if (hunt(r.opts, r.state, at - 20) != DSD_SYNC_NONE) {
        DSD_FPRINTF(stderr, "two-level reader: an early sync\n");
        rc = 1;
    }
    /* D-STAR's reader reads the next 140 symbols, the burst's 120 before the sync among them. */
    r.state->synctype = DSD_SYNC_DSTAR_VOICE_POS;
    for (int i = 0; i < 20 + VOICE_PREFIX; i++) {
        (void)get_dibit_and_analog_signal(r.opts, r.state, NULL);
    }
    r.state->synctype = DSD_SYNC_NONE;
    const int sync = hunt(r.opts, r.state, SYNC);
    if (sync != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "two-level reader: sync %d, want X2-TDMA voice\n", sync);
        rig_close(&r);
        return 1;
    }
    uint8_t conf[VOICE_PREFIX][2];
    expect_readback_conf(r.opts, r.state, at, VOICE_PREFIX, conf);
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst("two-level reader", &b, 0, conf, 0);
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
    expect_readback_conf(r.opts, r.state, first_at, VOICE_PREFIX, first_conf);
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
    uint8_t conf[VOICE_PREFIX][2];
    expect_readback_conf(r.opts, r.state, at, VOICE_PREFIX, conf);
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

/* How the symbols before the sync word were read: from a cold start, @p history of them (reception began there:
   dibit_buf and the history both hold just those), after an acquisition reset @p history before the sync word
   (dsd_frame_sync_reset_acquisition() empties the history and leaves dibit_buf as the hunt wrote it), or after an
   epoch change @p history before it (a flush, a looped replay starting over, an input switch: the history and
   dibit_buf keep what was read before it, here the stream's own symbols, which are still no part of the burst). */
typedef enum { START_COLD = 0, START_HISTORY_RESET = 1, START_EPOCH_CHANGE = 2 } start_kind;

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
    } else if (start == START_EPOCH_CHANGE) {
        r->state->symbol_clock_epoch++;
    }
    return hunt(r->opts, r->state, history);
}

/* A history shorter than the read-back: what it cannot rebuild is not the stream's. With 90 symbols, the sync word and
   the 66 before it, the first slot's CACH and frames are all rebuilt and decode (only the other timeslot's half, which
   is read past, is missing); with 89 the CACH is not, and nothing of the first slot decodes (15 frames). After an
   acquisition reset the same holds, whatever dibit_buf holds, and after an epoch change, counting only the symbols
   read since, whatever the history holds from before it. */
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
    expect_readback_conf(r.opts, r.state, at, VOICE_PREFIX, conf);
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
    rc |= run_short_history("history reset, CACH not rebuilt", START_HISTORY_RESET, 89, 15);
    rc |= run_short_history("epoch change, CACH rebuilt", START_EPOCH_CHANGE, 90, 18);
    rc |= run_short_history("epoch change, CACH not rebuilt", START_EPOCH_CHANGE, 89, 15);
    rc |= run_short_history("epoch change, sync word alone", START_EPOCH_CHANGE, SYNC, 15);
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

/* B7: a data burst whose read-back is not the stream's (a cold start 60 symbols before its sync's end, an acquisition
   reset that left 89 symbols of history, or an epoch change 89 symbols before it) names no timeslot, so the call active on the timeslot left
   current from before goes on; one read back whole ends the call on the timeslot its CACH names, and only that one. */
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
    rc |= run_data_call_end("history reset, data burst not read back whole", START_HISTORY_RESET, 89, 0, 0);
    rc |= run_data_call_end("cold start, data burst read back whole", START_COLD, 90, 1, 0);
    rc |= run_data_call_end("history reset, data burst read back whole", START_HISTORY_RESET, 90, 1, 0);
    rc |= run_data_call_end("epoch change, data burst not read back whole", START_EPOCH_CHANGE, 89, 0, 0);
    rc |= run_data_call_end("epoch change, sync word alone", START_EPOCH_CHANGE, SYNC, 0, 0);
    rc |= run_data_call_end("epoch change, data burst read back whole", START_EPOCH_CHANGE, 90, 1, 0);
    return rc;
}

/* A float symbol file whose reader found the symbol at read-back cell 100 (in the first frame) unusable and stood 0 in
   for it (dsd_state::symbol_replay_unusable_clock): the history does not say which symbols were, so that cell and
   every older one carry no confidence; the newer ones keep their own measurements. The dibits are re-sliced as ever. */
static int
test_float_file_unusable_symbol_erases_the_reread(void) {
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
    int rc = 0;
    /* The reader marks the symbol as it reads it, at the clock its tick gives it: the stream's symbol n ticks the
       clock from n to n + 1. */
    r.state->symbol_replay_unusable_clock = (uint64_t)(at + UNUSABLE_CELL) + 1U;
    if (hunt(r.opts, r.state, at + VOICE_PREFIX + SYNC - g_pos) != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "float file unusable symbol: no X2-TDMA voice sync\n");
        rig_close(&r);
        return 1;
    }
    uint8_t conf[VOICE_PREFIX][2];
    expect_readback_conf(r.opts, r.state, at, VOICE_PREFIX, conf);
    for (int i = 0; i <= UNUSABLE_CELL; i++) {
        conf[i][0] = 0U;
        conf[i][1] = 0U;
    }
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst("float file unusable symbol", &b, 0, conf, 0);
    rig_close(&r);
    return rc;
}

/* A soft-format replay of superframes back to back: the first superframe's decoder reads the second's read-back
   prefix live (its last 120 dibits), each dibit with the capture's recorded metric, which the soft buffer keeps beside
   the symbol history. The second's first burst decodes from the re-read with those per-bit confidences, not 255. */
static int
test_soft_replay_chained_superframe_keeps_the_recorded_metrics(void) {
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
    const int at = push_voice_rest_with(&first, 0, X2TDMA_BS_DATA_SYNC, &second);
    push_word(X2TDMA_BS_VOICE_SYNC);
    (void)push_voice_rest_with(&second, 0, NULL, NULL);

    int rc = 0;
    if (hunt(r.opts, r.state, first_at + VOICE_PREFIX + SYNC - g_pos) != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "soft replay: no first X2-TDMA voice sync\n");
        rig_close(&r);
        return 1;
    }
    /* The first superframe's read-back was hunted: its cells weigh what the hunt's entries hold. */
    g_replay_conf = REPLAY_CONF_ENTRIES;
    uint8_t first_conf[VOICE_PREFIX][2];
    expect_readback_conf(r.opts, r.state, first_at, VOICE_PREFIX, first_conf);
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst("soft replay, first superframe", &first, 0, first_conf, 0);

    g_log_count = 0;
    g_hard_calls = 0;
    g_soft_calls = 0;
    if (hunt(r.opts, r.state, SYNC) != DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_FPRINTF(stderr, "soft replay: no second X2-TDMA voice sync\n");
        g_replay_conf = REPLAY_CONF_HARD;
        rig_close(&r);
        return 1;
    }
    /* The second's prefix was read live: every cell weighs the capture's recorded metric for its dibit. */
    uint8_t conf[VOICE_PREFIX][2];
    for (int i = 0; i < VOICE_PREFIX; i++) {
        const dsd_dibit_soft_t soft = recorded_soft(at + i);
        dsd_dibit_bit_confidences(&soft, conf[i]);
    }
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst("soft replay, second superframe", &second, 0, conf, 1);
    g_replay_conf = REPLAY_CONF_HARD;
    rig_close(&r);
    return rc;
}

/* A soft-format replay whose read-back entries no longer pair with the symbol history: a D-STAR reader read the prefix
   (no entry written), or the hunt's soft pointer wrapped at the sync word's first symbol. Every re-read cell weighs a
   hard decision's 255. */
static int
run_soft_replay_out_of_step(const char* what, int wrap) {
    rig r;
    if (!rig_open(&r, AUDIO_IN_SYMBOL_BIN)) {
        rig_close(&r);
        return 1;
    }
    r.state->symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_SOFT;
    r.state->symbol_replay_header_checked = 1;
    burst_frames b;
    make_burst_frames(&b, 2);
    push_filler(HUNT_LEAD + 100);
    const int at = push_voice_readback(&b, 0, X2TDMA_BS_VOICE_SYNC);
    push_voice_rest(&b, 0);
    int rc = 0;
    if (wrap) {
        /* The hunt stores its symbol at sync_at = at + 120 at the place after 900000: it wraps there. */
        const int sync_at = at + VOICE_PREFIX;
        r.state->dmr_payload_p = r.state->dmr_payload_buf + 900001 - sync_at;
        r.state->dmr_soft_p = r.state->dmr_soft_buf + 900001 - sync_at;
        if (hunt(r.opts, r.state, sync_at + SYNC) != DSD_SYNC_X2TDMA_VOICE_POS) {
            DSD_FPRINTF(stderr, "%s: no X2-TDMA voice sync\n", what);
            rig_close(&r);
            return 1;
        }
        if (r.state->dmr_soft_p != r.state->dmr_soft_buf + DSD_ROLLING_DIBIT_FLOOR + SYNC) {
            DSD_FPRINTF(stderr, "%s: the soft pointer did not wrap at the sync word\n", what);
            rc = 1;
        }
    } else {
        if (hunt(r.opts, r.state, at - 20) != DSD_SYNC_NONE) {
            DSD_FPRINTF(stderr, "%s: an early sync\n", what);
            rc = 1;
        }
        r.state->synctype = DSD_SYNC_DSTAR_VOICE_POS;
        for (int i = 0; i < 20 + VOICE_PREFIX; i++) {
            (void)get_dibit_and_analog_signal(r.opts, r.state, NULL);
        }
        r.state->synctype = DSD_SYNC_NONE;
        if (hunt(r.opts, r.state, SYNC) != DSD_SYNC_X2TDMA_VOICE_POS) {
            DSD_FPRINTF(stderr, "%s: no X2-TDMA voice sync\n", what);
            rig_close(&r);
            return 1;
        }
    }
    uint8_t conf[VOICE_PREFIX][2];
    expect_readback_conf(r.opts, r.state, at, VOICE_PREFIX, conf);
    processX2TDMAvoice(r.opts, r.state);
    rc |= check_first_burst(what, &b, 0, conf, 0);
    rig_close(&r);
    return rc;
}

static int
test_soft_replay_out_of_step_prefix_weighs_hard(void) {
    int rc = 0;
    rc |= run_soft_replay_out_of_step("soft replay, two-level reader before the sync", 0);
    rc |= run_soft_replay_out_of_step("soft replay, hunt wrap at the sync word", 1);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_voice_after_a_hunt_decodes_the_stream();
    rc |= test_replayed_voice_after_a_hunt_weighs_hard();
    rc |= test_offset_centre_reads_the_streams_slot();
    rc |= test_two_level_reader_before_the_sync_leaks_nothing();
    rc |= test_back_to_back_superframes_decode_the_same();
    rc |= test_short_history_decodes_nothing_it_cannot_rebuild();
    rc |= test_data_after_a_hunt_reads_its_burst_type();
    rc |= test_data_burst_ends_only_the_call_on_its_slot();
    rc |= test_float_file_unusable_symbol_erases_the_reread();
    rc |= test_soft_replay_chained_superframe_keeps_the_recorded_metrics();
    rc |= test_soft_replay_out_of_step_prefix_weighs_hard();
    if (rc == 0) {
        printf("X2TDMA_READBACK_REREAD: OK\n");
    }
    return rc;
}
