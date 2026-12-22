// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Sync-anchored correction of the open-loop FSK symbol grid (issue #729).
 */

#include <math.h>
#include <stdint.h>
#include <stdlib.h>

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/sps_filters.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/dsp/symbol_timing_debug.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "symbol_anchor_internal.h"

/* Samples the grid keeps: the longest sync word at the widest span the decoder produces, plus the shift room either
   side and the symbol of look-ahead. A power of two, so the ring index is a mask. */
#define ANCHOR_RING_SAMPLES      4096U
/* Symbols whose centres the grid keeps: the longest sync word and the look-ahead symbol, rounded up. */
#define ANCHOR_RING_SYMBOLS      64U
/* Samples either side of the centre a symbol's level is read over: the decoder's own C4FM window is about this. */
#define ANCHOR_CENTRE_HALF       1
/* A walked YSF word places a sub-sample instant only when its two readings lie within this of each other. */
#define ANCHOR_INSTANT_AGREE     0.25
/* The most of the instant the grid's whole-sample move may leave: the move follows the crossing fit, which a YSF word's
   unequal neighbours move by up to half a sample. The tracker then follows it within ANCHOR_YSF_PHASE_REACH. */
#define ANCHOR_INSTANT_REACH     1.0
/* Symbols from one YSF sync word to the next within a transmission. */
#define ANCHOR_YSF_FRAME_SYMBOLS 480U

/* How a named word is measured: on the centres it was read on, on the grid without the walk the crossing loop took
   while reading it (P25 Phase 1), or both ways, moving only as far as both agree (YSF). A YSF word read after a frame
   whose own word was measured on the seam's raw history is measured without the walk and against the walk undone,
   moving only as far as those agree (ANCHOR_MEASURE_UNWALKED, anchor_unwalk_bind()). */
typedef enum {
    ANCHOR_MEASURE_RECORDED = 0,
    ANCHOR_MEASURE_NOMINAL = 1,
    ANCHOR_MEASURE_AGREED = 2,
    ANCHOR_MEASURE_UNWALKED = 3,
} anchor_measure_kind;

/* What a raw-history measurement was taken under: the reception, the stream's timeline, the input interruptions the
   engine took up and the span. */
typedef struct {
    uint32_t carrier_seq;
    uint32_t epoch;
    uint32_t interrupt_seq;
    int sps;
} anchor_stream_stamp;

/* What the NXDN48 word's move was measured on (issue #1055): the stream as above, and the seam's count of stream
   changes, which a trunked replay's centre change and a stream gap move besides. */
typedef struct {
    anchor_stream_stamp stream;
    uint32_t seam_seq; /* dsd_matched_filter_seam::stream_seq */
} anchor_move_stamp;

enum {
    ANCHOR_NXDN_MOVE_NONE = 0,
    ANCHOR_NXDN_MOVE_QUEUED = 1,
    ANCHOR_NXDN_MOVE_TAKEN = 2,
};

/* Issue #1035. A YSF word's measurement, waiting for the look-ahead it was taken at (anchor_measure_slip()). */
enum {
    ANCHOR_YSF_MEAS_NONE = 0,
    ANCHOR_YSF_MEAS_PLACED = 1,  /* trusted: places the instant */
    ANCHOR_YSF_MEAS_REFUSED = 2, /* a YSF word was measured and does not place one */
};

typedef struct {
    int state;
    uint64_t at;   /* symbol_total when measured: only the look-ahead that ended there takes it */
    double offset; /* the level-fit instant after the word's centres, on the grid the word was read on */
    int slip;      /* the whole-sample move queued with it */
    double gain;   /* the word's levels read at the instant: value = level + gain * dibit level */
    double level;
} anchor_ysf_meas;

/* The tracker (anchor_ysf_settle(), dsd_symbol_anchor_ysf_read()). */
typedef struct {
    int bound;
    double phi; /* samples after the grid's centre the next symbol is read at */
    int ahead;  /* the next symbol is the look-ahead: the queued move applies after it */
    int slip;
    double gain; /* the word's levels at the instant, for the timing error */
    double level;
    uint32_t next;  /* symbolcnt of the next symbol it reads */
    uint32_t reads; /* symbols read since the bind */
    anchor_move_stamp stamp;
    int centre;            /* symbolCenter at the bind */
    uint64_t steady_clock; /* the seam's at the bind: the grid has read its raw history one sample each since */
    int half;              /* the matched filter's half-span: 2 * half + 1 taps */
    float taps[DSD_SPS_FILTER_MAX_TAPS]; /* the matched filter's, oldest sample's first (dsd_sps_filter_copy_taps()) */
} anchor_ysf_track;

struct dsd_symbol_anchor {
    float samples[ANCHOR_RING_SAMPLES];
    uint64_t centres[ANCHOR_RING_SYMBOLS];
    /* Samples each symbol took against its span: the crossing loop's slip (and a queued move) at its start, 0 on a
       grid nothing moved. */
    int8_t shifts[ANCHOR_RING_SYMBOLS];
    uint64_t sample_total; /* Samples pushed since the last reset. */
    uint64_t symbol_total; /* Symbols ended since the last reset. */
    uint64_t symbol_start; /* sample_total when the symbol being pushed started. */
    uint64_t pending_centre;
    int pending_centre_set;
    int samples_per_symbol;
    char sync[DSD_SYMBOL_ANCHOR_MAX_SYMS];
    int sync_count;
    uint64_t sync_end_symbol; /* symbol_total when the sync word's last symbol had ended. */
    int sync_pending;
    int sync_measure;  /* how the named word is measured (anchor_measure_kind) */
    int slip;          /* +1: take one sample more at the next symbol; -1: one fewer. */
    int slip_from_raw; /* the slip was measured on the seam's raw history (anchor_queue_raw_slip()) */
    /* The NXDN48 word's move is bound to the stream it was measured on (anchor_queue_bound_slip()): the grid takes it
       only while the stream is still that one (dsd_symbol_anchor_take_slip()), and gives it back when the stream
       changes inside the symbol that took it. P25's and YSF's raw moves are not bound. */
    int slip_bound;
    anchor_move_stamp slip_stamp;
    /* Issue #1055. The move the NXDN48 word the hunt read with no recording armed asked for: queued, then taken by the
       symbol after the word (the LICH's first), with the symbol clock before that symbol was read. The frame settles it
       once its LICH is read (dsd_symbol_settle_nxdn_sync_anchor()): gives it back when the LICH disproves the word, or
       says whether the LICH was read whole on the moved grid. Anything else that ends or replaces it drops it. */
    int nxdn_move;
    int nxdn_move_state; /* ANCHOR_NXDN_MOVE_NONE, _QUEUED or _TAKEN */
    anchor_move_stamp nxdn_stamp;
    uint64_t nxdn_taken_clock;
    int armed;         /* recording: a protocol said a sync word is coming (dsd_symbol_arm_sync_anchor()) */
    int armed_symbols; /* symbols recorded since it was armed */
    int holds_grid;    /* the hunt reads the word: its crossing loop keeps off the grid while recording */
    int placed;        /* the last recording measured its word: the grid is where a sync word put it */
    int hold_family;   /* the protocol whose frame armed the hold (anchor_sync_family()); 0 none */
    /* Issue #1056. This recording is the one a YSF frame armed for the word that follows it
       (dsd_symbol_arm_hunt_sync_anchor() under a YSF lastsynctype), untouched since: no other arm, no M17 preamble hold,
       no lapse, no reset, no word named. Only such a recording serves dsd_symbol_reread_ysf_word() as a recorded word;
       hold_family alone outlives all of those. */
    int ysf_arm;
    /* The radio stream's symbol rate when the word was named, 0 off the radio: the move's cap is timed for it
       (anchor_slip_cap()). */
    int sync_symbol_rate_hz;
    /* Issue #1034. The YSF word just named had no recording and was measured on the seam's raw history
       (anchor_note_ysf_hunt_word()): the frame behind it is read on a grid that measurement placed. Set until the
       frame's own hunt arm binds it (unwalk_bound), and cleared by anything else. */
    int raw_mark;
    anchor_stream_stamp raw_stamp;
    /* This recording was armed at the end of such a frame: the samples the crossing loop moved the grid by since the
       arm (the shifts the recording took, unwalk_walk) are its walk away from that measured grid, summed until the
       word is named (sync_walk), and the word is measured against that walk undone. */
    int unwalk_bound;
    int unwalk_walk;
    anchor_stream_stamp unwalk_stamp;
    uint64_t unwalk_steady_clock; /* dsd_matched_filter_seam::steady_clock at the bind */
    int sync_walk;
    /* symbol_total of the first symbol of the current run of one span: a word measured inside one run was read at a
       steady rate. */
    uint64_t steady_from;
    /* The stream the named word was read on (anchor_note_sync()), and whether it was read into a recording a YSF frame
       armed while holding the grid, accepted as an exact match: only such a word places a YSF instant. */
    anchor_move_stamp sync_stamp;
    int sync_held_ysf;
    uint32_t sync_lookahead; /* dsd_state::symbolcnt of the symbol after the named word: its look-ahead */
    /* The stream and centre when the hunt's recording was armed (dsd_symbol_arm_hunt_sync_anchor()): a word read since
       on the same ones was read whole on one stream. */
    anchor_move_stamp arm_stamp;
    int arm_centre;
    int arm_centre_moved; /* a symbol of the recording was read at another centre than arm_centre */
    int ysf_tolerant;     /* the hunt last accepted a YSF word through the #1056 tolerant match */
    /* Issue #1035: the YSF read at the instant a held word placed ("The YSF instant" below). */
    anchor_ysf_meas ysf_meas;
    anchor_ysf_track ysf;
};

static void anchor_ysf_end(dsd_symbol_anchor* anchor);

/* Symbols an armed anchor records before giving up on a sync word that was not named: a DMR burst's sync field ends
   25 symbols after the arming point, so this is ample slack. */
#define ANCHOR_ARMED_MAX_SYMBOLS 64

static int
anchor_level_for_dibit(char c) {
    static const int levels[4] = {1, 3, -1, -3};
    if (c < '0' || c > '3') {
        return 0;
    }
    return levels[c - '0'];
}

/* The waveform at a fractional sample index, interpolated between its neighbours. */
static double
anchor_sample_at(const float* samples, double at) {
    const int lo = (int)floor(at);
    const double frac = at - (double)lo;
    return (1.0 - frac) * (double)samples[lo] + frac * (double)samples[lo + 1];
}

static double
anchor_score_at(const float* samples, const int* centres, const char* dibits, int count, int shift) {
    double score = 0.0;
    for (int k = 0; k < count; k++) {
        double sum = 0.0;
        for (int d = -ANCHOR_CENTRE_HALF; d <= ANCHOR_CENTRE_HALF; d++) {
            sum += (double)samples[centres[k] + shift + d];
        }
        score += (double)anchor_level_for_dibit(dibits[k]) * sum;
    }
    return score;
}

/* Whether every symbol is a dibit whose centre has @p reach samples (and the read window) either side in the trace. */
static int
anchor_symbols_readable(int sample_count, const int* centres, const char* dibits, int count, int reach) {
    for (int k = 0; k < count; k++) {
        if (anchor_level_for_dibit(dibits[k]) == 0 || centres[k] - reach - ANCHOR_CENTRE_HALF < 0
            || centres[k] + reach + ANCHOR_CENTRE_HALF >= sample_count) {
            return 0;
        }
    }
    return 1;
}

/* The whole-sample shift within +/-@p reach whose correlation with the symbols' levels peaks, the levels' sign taken
   from the data so an inverted signal measures the same. Returns 0 when no shift correlates (a flat trace). */
static int
anchor_coarse_shift(const float* samples, const int* centres, const char* dibits, int count, int reach, int* out_best) {
    const double sign = (anchor_score_at(samples, centres, dibits, count, 0) < 0.0) ? -1.0 : 1.0;
    int best = -reach;
    double best_score = sign * anchor_score_at(samples, centres, dibits, count, -reach);
    for (int shift = -reach + 1; shift <= reach; shift++) {
        const double score = sign * anchor_score_at(samples, centres, dibits, count, shift);
        if (score > best_score) {
            best_score = score;
            best = shift;
        }
    }
    if (!(best_score > 0.0)) {
        return 0;
    }
    *out_best = best;
    return 1;
}

/* The peak is flat at the centre, so its vertex is the noisiest place to read the phase from. The symbols' sign changes
   are the sharpest: midway between two symbols of opposite sign the waveform crosses zero, steeply. Read the samples
   there, at the coarse shift, and fit the one delay that moves every crossing onto them: the grid sits before a
   crossing by its value over its slope. The straight-line crossing holds within about a sample, so the fit is held
   to that. */
static double
anchor_crossing_fit(const float* samples, const int* centres, const char* dibits, int count, int coarse) {
    double fit_num = 0.0;
    double fit_den = 0.0;
    for (int k = 1; k < count; k++) {
        if (anchor_level_for_dibit(dibits[k]) * anchor_level_for_dibit(dibits[k - 1]) >= 0) {
            continue;
        }
        const double mid = (0.5 * (double)(centres[k - 1] + centres[k])) + (double)coarse;
        const double value = anchor_sample_at(samples, mid);
        const double slope = 0.5 * (anchor_sample_at(samples, mid + 1.0) - anchor_sample_at(samples, mid - 1.0));
        fit_num += value * slope;
        fit_den += slope * slope;
    }
    if (!(fit_den > 1e-12)) {
        return 0.0;
    }
    const double fine = -fit_num / fit_den;
    return fmax(-1.0, fmin(1.0, fine));
}

/* How well the word's levels explain the samples read @p tau after its centres: the share of the samples' variance a
   gain and an offset on the levels account for (1 a perfect fit; a flat trace reads 0). */
static double
anchor_level_fit_at(const float* samples, const int* centres, const char* dibits, int count, double tau) {
    double sl = 0.0;
    double ss = 0.0;
    double sll = 0.0;
    double sss = 0.0;
    double ssl = 0.0;
    for (int k = 0; k < count; k++) {
        const double l = (double)anchor_level_for_dibit(dibits[k]);
        const double v = anchor_sample_at(samples, (double)centres[k] + tau);
        sl += l;
        ss += v;
        sll += l * l;
        sss += v * v;
        ssl += v * l;
    }
    const double n = (double)count;
    const double var_l = sll - (sl * sl / n);
    const double var_s = sss - (ss * ss / n);
    const double cov = ssl - (sl * ss / n);
    if (!(var_l > 1e-12) || !(var_s > 1e-12)) {
        return 0.0;
    }
    return (cov * cov) / (var_l * var_s);
}

/* The sub-sample offset, within a sample of @p around, at which the samples at the word's centres best match its
   levels (anchor_level_fit_at()), to a twentieth of a sample and then the vertex of the parabola through the best and
   its neighbours. Behind a matched filter the eye is Nyquist: at the symbols' own instant every centre reads its level
   whatever its neighbours, where the crossing fit (anchor_crossing_fit()) moves with them, a crossing between unequal
   symbols lying off their midpoint (up to half a sample on a YSF word, issue #938). The samples, read between their
   neighbours as the grid reads a symbol at an instant (dsd_symbol.c), need a sample of room beyond @p around + 1 either
   side of every centre. Returns 0 when there is not that room or nothing fits. */
static int
anchor_level_fit(const float* samples, int sample_count, const int* centres, const char* dibits, int count,
                 double around, double* out_tau) {
    const int room = (int)ceil(fabs(around)) + 2;
    for (int k = 0; k < count; k++) {
        if (anchor_level_for_dibit(dibits[k]) == 0 || centres[k] - room < 0 || centres[k] + room >= sample_count) {
            return 0;
        }
    }

    enum { STEPS = 20 };

    double best_fit = -1.0;
    int best = 0;
    double fits[(2 * STEPS) + 1];
    for (int i = 0; i <= 2 * STEPS; i++) {
        fits[i] = anchor_level_fit_at(samples, centres, dibits, count, around + ((double)(i - STEPS) / STEPS));
        if (fits[i] > best_fit) {
            best_fit = fits[i];
            best = i;
        }
    }
    if (!(best_fit > 0.0)) {
        return 0;
    }
    double vertex = 0.0;
    if (best > 0 && best < 2 * STEPS) {
        const double den = fits[best - 1] - (2.0 * fits[best]) + fits[best + 1];
        if (den < -1e-15) {
            vertex = 0.5 * (fits[best - 1] - fits[best + 1]) / den;
        }
    }
    *out_tau = around + (((double)(best - STEPS) + vertex) / STEPS);
    return 1;
}

int
dsd_symbol_anchor_measure_offset(const float* samples, int sample_count, const int* centres, const char* dibits,
                                 int count, int samples_per_symbol, double* out_offset) {
    if (samples == NULL || centres == NULL || dibits == NULL || out_offset == NULL || count <= 0
        || count > DSD_SYMBOL_ANCHOR_MAX_SYMS) {
        return 0;
    }
    /* Half a symbol either way, short of the neighbours' centres: further than that the fit is the next symbol's. */
    const int reach = samples_per_symbol / 2 - 1;
    if (reach < 1 || !anchor_symbols_readable(sample_count, centres, dibits, count, reach)) {
        return 0;
    }
    int coarse = 0;
    if (!anchor_coarse_shift(samples, centres, dibits, count, reach, &coarse)) {
        return 0;
    }
    *out_offset = (double)coarse + anchor_crossing_fit(samples, centres, dibits, count, coarse);
    return 1;
}

static void
anchor_free(void* ptr) {
    free(ptr);
}

dsd_symbol_anchor*
dsd_symbol_anchor_get(dsd_state* state) {
    if (state == NULL) {
        return NULL;
    }
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    if (anchor != NULL) {
        return anchor;
    }
    anchor = (dsd_symbol_anchor*)calloc(1, sizeof(*anchor));
    if (anchor == NULL) {
        return NULL;
    }
    if (dsd_state_ext_set(state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR, anchor, anchor_free) != 0) {
        anchor_free(anchor);
        return NULL;
    }
    return anchor;
}

void
dsd_symbol_anchor_reset(dsd_state* state) {
    dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    if (anchor == NULL) {
        return;
    }
    state->symbol_anchor_hot = 0U;
    anchor->sample_total = 0;
    anchor->symbol_total = 0;
    anchor->symbol_start = 0;
    anchor->pending_centre_set = 0;
    anchor->sync_pending = 0;
    anchor->slip = 0;
    anchor->slip_from_raw = 0;
    anchor->slip_bound = 0;
    anchor->armed = 0;
    anchor->holds_grid = 0;
    anchor->placed = 0;
    anchor->hold_family = 0;
    anchor->ysf_arm = 0;
    anchor->raw_mark = 0;
    anchor->unwalk_bound = 0;
    anchor->nxdn_move_state = ANCHOR_NXDN_MOVE_NONE;
    anchor->steady_from = 0;
    anchor->ysf_meas.state = ANCHOR_YSF_MEAS_NONE;
    anchor_ysf_end(anchor);
}

void
dsd_symbol_anchor_filter_switched(dsd_state* state, int content_kept) {
    dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    const int raw_mark = anchor != NULL && content_kept && anchor->raw_mark;
    const int nxdn_move_state = (anchor != NULL && content_kept) ? anchor->nxdn_move_state : ANCHOR_NXDN_MOVE_NONE;
    dsd_symbol_anchor_reset(state);
    if (raw_mark) {
        /* The raw measurement was taken on the content position, which a covered switch keeps, as it keeps a move
           measured there (dsd_symbol_anchor_slip_from_raw()). Nothing recorded on the old filter survives. */
        anchor->raw_mark = 1;
    }
    if (anchor != NULL) {
        /* The NXDN filter switches on behind the word that acquires, inside the symbol that took its move: covered, the
           move still describes the content (issue #1055). */
        anchor->nxdn_move_state = nxdn_move_state;
    }
}

void
dsd_symbol_anchor_span_changed(const dsd_state* state) {
    dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    if (anchor != NULL) {
        /* A fractional rate's spans alternate under one filter and keep the recording, but a raw measurement and the
           walk since describe the grid at the span they were taken at: a stream that comes back to it is not the same
           grid. Nor is the NXDN word's move, should the span come back before its frame settles it. */
        anchor->raw_mark = 0;
        anchor->unwalk_bound = 0;
        anchor->nxdn_move_state = ANCHOR_NXDN_MOVE_NONE;
    }
}

int
dsd_symbol_anchor_hot(const dsd_symbol_anchor* anchor) {
    return anchor->armed != 0 || anchor->slip != 0;
}

int
dsd_symbol_anchor_recording(const dsd_symbol_anchor* anchor) {
    return anchor != NULL && anchor->armed != 0;
}

/* The protocols whose frames arm a hunt-read recording, one family each (DMR BS and MS one, P25 Phase 1 on C4FM its
   own); 0 for every other. */
enum {
    ANCHOR_FAMILY_NONE = 0,
    ANCHOR_FAMILY_NXDN,
    ANCHOR_FAMILY_YSF,
    ANCHOR_FAMILY_DMR,
    ANCHOR_FAMILY_P25P1,
};

static int
anchor_sync_family(int synctype) {
    if (DSD_SYNC_IS_NXDN(synctype)) {
        return ANCHOR_FAMILY_NXDN;
    }
    if (DSD_SYNC_IS_YSF(synctype)) {
        return ANCHOR_FAMILY_YSF;
    }
    if (DSD_SYNC_IS_DMR(synctype)) {
        return ANCHOR_FAMILY_DMR;
    }
    if (DSD_SYNC_IS_P25P1(synctype)) {
        return ANCHOR_FAMILY_P25P1;
    }
    return ANCHOR_FAMILY_NONE;
}

int
dsd_symbol_anchor_holds_grid(dsd_symbol_anchor* anchor, int lastsynctype) {
    if (!dsd_symbol_anchor_recording(anchor)) {
        return 0;
    }
    /* The hunt accepted another protocol's sync (or noCarrier forgot the last one): the grid is that frame's to time,
       and the hold ends there for the rest of the recording. The walk the recording sums is no longer the crossing
       loop's alone, so it is not undone either, held or not. */
    if (anchor_sync_family(lastsynctype) != anchor->hold_family) {
        anchor->holds_grid = 0;
        anchor->unwalk_bound = 0;
        anchor->ysf_arm = 0;
        return 0;
    }
    return anchor->holds_grid != 0;
}

void
dsd_symbol_anchor_push_sample(dsd_symbol_anchor* anchor, float sample, int is_centre) {
    if (is_centre) {
        anchor->pending_centre = anchor->sample_total;
        anchor->pending_centre_set = 1;
    }
    anchor->samples[anchor->sample_total & (ANCHOR_RING_SAMPLES - 1U)] = sample;
    anchor->sample_total++;
}

/* The named sync word's centres, oldest first, and the span they cover. A centre the grid never marked (UINT64_MAX)
   declines. */
static int
anchor_gather_centres(const dsd_symbol_anchor* anchor, int count, uint64_t* abs_centres, uint64_t* first,
                      uint64_t* last) {
    *first = UINT64_MAX;
    *last = 0;
    for (int k = 0; k < count; k++) {
        const uint64_t symbol = anchor->sync_end_symbol - (uint64_t)count + (uint64_t)k;
        const uint64_t centre = anchor->centres[symbol & (ANCHOR_RING_SYMBOLS - 1U)];
        if (centre == UINT64_MAX) {
            return 0;
        }
        abs_centres[k] = centre;
        *first = (centre < *first) ? centre : *first;
        *last = (centre > *last) ? centre : *last;
    }
    return 1;
}

/* A P25 Phase 1 word is read by the hunt, and the first one after acquisition, a lapse or a reset on a grid the
   crossing loop still moves (no measured word holds it, dsd_symbol_arm_hunt_sync_anchor()): the loop walks the grid a
   sample at a time over the word's crossings and leaves it where the last ones put it, so the recorded centres are not
   one grid, and a fit against them reads the walk, not the grid the frame is read on. Each symbol's shift moved every
   centre after it: taking back the shifts of the symbols after each centre puts the word on the grid the symbols would
   have had without them, ending at its last centre, which is where the frame's grid goes on. The spans a fractional rate
   alternates stay as recorded. Returns 0 when that grid would start before the recording. */
static int
anchor_nominal_centres(const dsd_symbol_anchor* anchor, int count, uint64_t* abs_centres, uint64_t* first) {
    if (count < 1 || count > DSD_SYMBOL_ANCHOR_MAX_SYMS) {
        return 0;
    }
    int64_t later_shifts = 0;
    *first = abs_centres[count - 1];
    for (int k = count - 2; k >= 0; k--) {
        const uint64_t next_symbol = anchor->sync_end_symbol - (uint64_t)count + (uint64_t)k + 1U;
        later_shifts += anchor->shifts[next_symbol & (ANCHOR_RING_SYMBOLS - 1U)];
        const int64_t centre = (int64_t)abs_centres[k] + later_shifts;
        if (centre < 0) {
            return 0;
        }
        abs_centres[k] = (uint64_t)centre;
        *first = (abs_centres[k] < *first) ? abs_centres[k] : *first;
    }
    return 1;
}

/* The symbol rate a move on @p state's stream is capped for (anchor_slip_cap()): the decoder's active profile on the
   radio's stream, whose span it times from (dsd_symbol.c); 0 on any other input, which keeps the 48 kHz cap. */
static int
anchor_stream_symbol_rate_hz(const dsd_state* state) {
    return (state != NULL && state->rtl_ctx != NULL) ? dsd_frame_sync_active_profile_symbol_rate_hz(state) : 0;
}

/* The most whole samples one measured move takes the grid at @p sps samples per symbol of @p symbol_rate_hz: two at
   48 kHz and below, whatever the symbol rate, and the same time at a faster stream, to the nearest sample (three at
   72 kHz, four at 96). A cap of two samples at 72 kHz left an M17 LSF at 15 samples per symbol two or three samples off
   where the switch-on measured four or five, and those LSFs failed their CRC. With no symbol rate (off the radio) the
   cap is two. */
static int
anchor_slip_cap(int sps, int symbol_rate_hz) {
    const long rate_hz = (long)sps * (long)symbol_rate_hz;
    if (sps <= 0 || symbol_rate_hz <= 0 || rate_hz <= 48000L) {
        return 2;
    }
    return (int)(((2L * rate_hz) + 24000L) / 48000L);
}

/* The whole samples the grid moves for a measured offset: to the nearest (a half rounds down), at most @p cap, none
   within half a sample. */
static int
anchor_slip_for(double offset, int cap) {
    const double magnitude = fabs(offset);
    if (!(magnitude > 0.5)) {
        return 0;
    }
    const double rounded = ceil(magnitude - 0.5);
    const int slip = rounded >= (double)cap ? cap : (int)rounded;
    return offset < 0.0 ? -slip : slip;
}

/* A YSF word's instant (issue #1035): whether the level fit found it, where (samples after the word's centres), and the
   word's gain and level read there (sample = level + gain * dibit level). */
typedef struct {
    int fitted;
    double instant;
    double gain;
    double level;
} anchor_word_fit;

/* The least-squares gain and level of the word's samples read at @p tau after its centres against its dibit levels:
   sample = level + gain * dibit level. Both 0 when the levels do not vary. */
static void
anchor_gain_dc(const float* samples, const int* centres, const char* dibits, int count, double tau, double* out_gain,
               double* out_level) {
    double sl = 0.0;
    double sv = 0.0;
    double sll = 0.0;
    double slv = 0.0;
    for (int k = 0; k < count; k++) {
        const double l = (double)anchor_level_for_dibit(dibits[k]);
        const double v = anchor_sample_at(samples, (double)centres[k] + tau);
        sl += l;
        sv += v;
        sll += l * l;
        slv += l * v;
    }
    const double n = (double)count;
    const double den = (n * sll) - (sl * sl);
    *out_gain = 0.0;
    *out_level = 0.0;
    if (den > 1e-12) {
        *out_gain = ((n * slv) - (sl * sv)) / den;
        *out_level = (sv - (*out_gain * sl)) / n;
    }
}

/* The word's instant by the level fit (anchor_level_fit()) around the crossing reading @p offset, and its gain and
   level there. */
static void
anchor_fit_word(const float* window, int span, const int* centres, const char* dibits, int count, double offset,
                anchor_word_fit* out) {
    out->fitted = anchor_level_fit(window, span, centres, dibits, count, offset, &out->instant);
    out->gain = 0.0;
    out->level = 0.0;
    if (out->fitted) {
        anchor_gain_dc(window, centres, dibits, count, out->instant, &out->gain, &out->level);
    }
}

/* Measures the named sync word with @p margin_before / @p margin_after samples around its first / last centre, on the
   centres it was read on or, with @p nominal, on the grid without the walk (anchor_nominal_centres()), and writes the
   move it asks for and the crossing reading it rounds (@p out_offset). With @p out_fit it also fits the word's instant
   (anchor_fit_word()). Returns 0 when the recording cannot place it. */
static int
anchor_measure_word(const dsd_symbol_anchor* anchor, uint64_t margin_before, uint64_t margin_after, int nominal,
                    int* out_slip, double* out_offset, anchor_word_fit* out_fit) {
    const int count = anchor->sync_count;
    const int sps = anchor->samples_per_symbol;
    if ((uint64_t)count > anchor->symbol_total || sps < 2 || sps > DSD_SYMBOL_TIMING_MAX_SPAN) {
        return 0;
    }

    /* The sync word's centres, and a linear copy of the samples around them, so the measurement reads plain arrays.
       Samples the ring has overwritten since decline. */
    uint64_t abs_centres[DSD_SYMBOL_ANCHOR_MAX_SYMS];
    uint64_t first = 0;
    uint64_t last = 0;
    if (!anchor_gather_centres(anchor, count, abs_centres, &first, &last)) {
        return 0;
    }
    if (nominal && !anchor_nominal_centres(anchor, count, abs_centres, &first)) {
        return 0;
    }
    if (first < margin_before || last + margin_after >= anchor->sample_total
        || anchor->sample_total - (first - margin_before) > ANCHOR_RING_SAMPLES) {
        return 0;
    }
    const uint64_t base = first - margin_before;
    const uint64_t span = last + margin_after - base + 1U;

    float window[ANCHOR_RING_SAMPLES];
    for (uint64_t n = 0; n < span; n++) {
        window[n] = anchor->samples[(base + n) & (ANCHOR_RING_SAMPLES - 1U)];
    }
    int centres[DSD_SYMBOL_ANCHOR_MAX_SYMS];
    for (int k = 0; k < count; k++) {
        centres[k] = (int)(abs_centres[k] - base);
    }

    double offset = 0.0;
    if (!dsd_symbol_anchor_measure_offset(window, (int)span, centres, anchor->sync, count, sps, &offset)) {
        return 0;
    }
    *out_slip = anchor_slip_for(offset, anchor_slip_cap(sps, anchor->sync_symbol_rate_hz));
    *out_offset = offset;
    if (out_fit != NULL) {
        anchor_fit_word(window, (int)span, centres, anchor->sync, count, offset, out_fit);
    }
    return 1;
}

/* The move both readings of a word ask for: the smaller of two moves the same way, none when they disagree. */
static int
anchor_agreed_slip(int recorded, int nominal) {
    if (recorded == 0 || nominal == 0 || (recorded < 0) != (nominal < 0)) {
        return 0;
    }
    return abs(recorded) < abs(nominal) ? recorded : nominal;
}

/* The larger of two moves that point the way @p nominal does, 0 when neither does. */
static int
anchor_larger_same_way(int a, int b, int nominal) {
    const int a_way = a != 0 && (a < 0) == (nominal < 0);
    const int b_way = b != 0 && (b < 0) == (nominal < 0);
    if (a_way && b_way) {
        return abs(a) > abs(b) ? a : b;
    }
    return a_way ? a : (b_way ? b : 0);
}

/* A YSF word read right after a frame the seam's raw history placed (issue #1034). Inside the word the crossing loop
   walks that grid back towards where its own crossings put it, about two samples on a clean signal, and the recorded
   reading of such a word can ask for a sample less than the walk-free one: the agreed rule then moved nothing, held the
   next word a sample off, and lost it. The walk is known exactly (the shifts the recording took since its arm at the
   frame's end, sync_walk), and undoing it is a second reading of where the grid is, short only by the clock drift over
   the frame and the raw measurement's own error. The grid moves as far as the walk-free reading, but no further than
   the larger of the two corroborating readings, the recorded centres and the walk undone, that point the same way;
   nothing when neither does. Without the walk this is the agreed rule; the walk can only let a corroborated move
   through, so drift it does not see (a transmitter's clock tens of ppm off) falls back to the recorded centres. */
static int
anchor_measure_unwalked(const dsd_symbol_anchor* anchor, uint64_t margin_before, uint64_t margin_after, int* out_slip) {
    int recorded = 0;
    int nominal = 0;
    double offset = 0.0;
    if (!anchor_measure_word(anchor, margin_before, margin_after, 0, &recorded, &offset, NULL)
        || !anchor_measure_word(anchor, margin_before, margin_after, 1, &nominal, &offset, NULL)) {
        return 0;
    }
    const int cap = anchor_slip_cap(anchor->samples_per_symbol, anchor->sync_symbol_rate_hz);
    const int undo = anchor->sync_walk > cap ? -cap : (anchor->sync_walk < -cap ? cap : -anchor->sync_walk);
    *out_slip = anchor_agreed_slip(anchor_larger_same_way(recorded, undo, nominal), nominal);
    return 1;
}

/* Whether a YSF word's two readings place the sub-sample instant @p instant (anchor_level_fit() on the walk-free
   reading): both ask for the same whole move, which the cap cut short for neither, they lie within ANCHOR_INSTANT_AGREE of
   each other, the move leaves at most ANCHOR_INSTANT_REACH of the instant, and
   the word and its look-ahead were read at one span with nothing moving the look-ahead. Anything else keeps the
   decoder's usual read, as the agreed rule keeps the grid. */
static int
anchor_instant_trusted(const dsd_symbol_anchor* anchor, double recorded_offset, double nominal_offset,
                       int recorded_move, int nominal_move, int move, double instant) {
    const uint64_t count = (uint64_t)anchor->sync_count;
    if (recorded_move != nominal_move || move != nominal_move
        || fabs(recorded_offset - nominal_offset) > ANCHOR_INSTANT_AGREE || fabs(nominal_offset - (double)move) > 0.5
        || fabs(recorded_offset - (double)move) > 0.5 || fabs(instant - (double)move) > ANCHOR_INSTANT_REACH
        || anchor->sync_end_symbol < count || anchor->steady_from > anchor->sync_end_symbol - count) {
        return 0;
    }
    return anchor->shifts[anchor->sync_end_symbol & (ANCHOR_RING_SYMBOLS - 1U)] == 0;
}

/* Measures the named sync word as anchor_measure_word() does, the way its caller named it. A YSF word
   (ANCHOR_MEASURE_AGREED) is measured both ways and moves the grid only as far as both readings agree: the first
   word after an acquisition is read on the grid the crossing loop walks, its recorded centres are not one grid and
   asked a clean word for twice the move it needed (issue #938), and in noise the walk-free reading of a word the
   loop walked far can ask for too much. On a word nothing walked the two readings are one. With @p place_instant (a
   word measured at its look-ahead) it also leaves the YSF measurement its look-ahead settles ("The YSF instant"):
   placed when the word places the sub-sample instant its frame is read at (anchor_instant_trusted()), refused for
   every other word, which ends the tracker of the frame before it all the same. */
static int
anchor_measure_slip(dsd_symbol_anchor* anchor, uint64_t margin_before, uint64_t margin_after, int place_instant,
                    int* out_slip) {
    anchor->sync_pending = 0;
    /* A word measured at its look-ahead ends the tracker of the frame before it, whatever the measurement finds. */
    anchor->ysf_meas.state = place_instant ? ANCHOR_YSF_MEAS_REFUSED : ANCHOR_YSF_MEAS_NONE;
    anchor->ysf_meas.at = anchor->symbol_total;
    if (anchor->sync_measure == ANCHOR_MEASURE_UNWALKED) {
        return anchor_measure_unwalked(anchor, margin_before, margin_after, out_slip);
    }
    if (anchor->sync_measure != ANCHOR_MEASURE_AGREED) {
        double offset = 0.0;
        return anchor_measure_word(anchor, margin_before, margin_after, anchor->sync_measure == ANCHOR_MEASURE_NOMINAL,
                                   out_slip, &offset, NULL);
    }
    double recorded_offset = 0.0;
    int recorded_move = 0;
    int nominal_move = 0;
    double nominal_offset = 0.0;
    anchor_word_fit fit = {0, 0.0, 0.0, 0.0};
    if (!anchor_measure_word(anchor, margin_before, margin_after, 0, &recorded_move, &recorded_offset, NULL)
        || !anchor_measure_word(anchor, margin_before, margin_after, 1, &nominal_move, &nominal_offset,
                                place_instant ? &fit : NULL)) {
        return 0;
    }
    const int move = anchor_agreed_slip(recorded_move, nominal_move);
    *out_slip = move;
    if (fit.fitted && anchor->sync_held_ysf
        && anchor_instant_trusted(anchor, recorded_offset, nominal_offset, recorded_move, nominal_move, move,
                                  fit.instant)) {
        anchor_ysf_meas* meas = &anchor->ysf_meas;
        meas->state = ANCHOR_YSF_MEAS_PLACED;
        meas->offset = fit.instant;
        meas->slip = move;
        meas->gain = fit.gain;
        meas->level = fit.level;
    }
    return 1;
}

/* A sync word read inside a frame: measured one symbol on, with a symbol of room either side. */
static void
anchor_measure_pending(dsd_symbol_anchor* anchor) {
    const uint64_t margin = (uint64_t)anchor->samples_per_symbol;
    if (anchor->symbol_total < (uint64_t)anchor->sync_count + 1U) {
        anchor->sync_pending = 0;
        anchor->placed = 0;
        anchor_ysf_end(anchor);
        return;
    }
    int slip = 0;
    anchor->placed = anchor_measure_slip(anchor, margin, margin, 1, &slip);
    if (anchor->placed) {
        anchor->slip = slip;
        anchor->slip_from_raw = 0;
        anchor->slip_bound = 0;
    }
}

int
dsd_symbol_anchor_take_switch_offset(const dsd_state* state) {
    dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    if (anchor == NULL || !anchor->sync_pending) {
        return 0;
    }
    /* No look-ahead symbol: the filter switches on at the first sample after the sync word. The measurement reads at
       most half a symbol past the last centre, which the sync word's own last span holds. */
    const uint64_t margin = (uint64_t)(anchor->samples_per_symbol / 2);
    int slip = 0;
    return anchor_measure_slip(anchor, margin, margin, 0, &slip) ? slip : 0;
}

void
dsd_symbol_anchor_end_symbol(dsd_symbol_anchor* anchor, int samples_per_symbol) {
    const uint64_t slot = anchor->symbol_total & (ANCHOR_RING_SYMBOLS - 1U);
    if (samples_per_symbol != anchor->samples_per_symbol) {
        anchor->steady_from = anchor->symbol_total;
    }
    anchor->centres[slot] = anchor->pending_centre_set ? anchor->pending_centre : UINT64_MAX;
    const int64_t shift = (int64_t)(anchor->sample_total - anchor->symbol_start) - (int64_t)samples_per_symbol;
    anchor->shifts[slot] = (int8_t)((shift > INT8_MAX) ? INT8_MAX : ((shift < INT8_MIN) ? INT8_MIN : shift));
    /* The span index the centre sample had: its place in the symbol less the samples a move added before it. */
    if (!anchor->pending_centre_set
        || (int64_t)(anchor->pending_centre - anchor->symbol_start) - shift != (int64_t)anchor->arm_centre) {
        anchor->arm_centre_moved = 1;
    }
    if (anchor->unwalk_bound && !anchor->sync_pending) {
        /* Up to and with the word's last symbol, not the look-ahead after it; bounded far past any cap. */
        const int64_t walk = (int64_t)anchor->unwalk_walk + shift;
        anchor->unwalk_walk = (int)(walk > 64 ? 64 : (walk < -64 ? -64 : walk));
    }
    anchor->symbol_start = anchor->sample_total;
    anchor->pending_centre_set = 0;
    anchor->symbol_total++;
    anchor->samples_per_symbol = samples_per_symbol;
    /* The symbol after the sync word gives the look-ahead the later shifts read; then the recording is done. */
    if (anchor->sync_pending && anchor->symbol_total > anchor->sync_end_symbol) {
        anchor_measure_pending(anchor);
        anchor->armed = 0;
        anchor->ysf_arm = 0;
    } else if (++anchor->armed_symbols > ANCHOR_ARMED_MAX_SYMBOLS) {
        /* No word came: the grid is the hunt's again. */
        anchor->armed = 0;
        anchor->ysf_arm = 0;
        anchor->placed = 0;
        anchor->raw_mark = 0;
        anchor->unwalk_bound = 0;
        anchor_ysf_end(anchor);
    }
}

void
dsd_symbol_hold_sync_anchor(dsd_state* state) {
    dsd_symbol_anchor* anchor = dsd_symbol_anchor_get(state);
    if (anchor == NULL) {
        return;
    }
    if (!anchor->armed) {
        dsd_symbol_arm_sync_anchor(state);
        return;
    }
    anchor->raw_mark = 0;
    anchor->unwalk_bound = 0;
    anchor->ysf_arm = 0;
    /* The run is the hunt's to time: a recording a frame armed for its next word does not hold the grid across it. */
    anchor->armed_symbols = 0;
    anchor->holds_grid = 0;
    state->symbol_anchor_hot = 1U;
}

/* A fresh recording: what an earlier one left is not contiguous with it. A move already queued still applies. */
static dsd_symbol_anchor*
anchor_arm(dsd_state* state) {
    dsd_symbol_anchor* anchor = dsd_symbol_anchor_get(state);
    if (anchor == NULL) {
        return NULL;
    }
    anchor->sample_total = 0;
    anchor->symbol_total = 0;
    anchor->symbol_start = 0;
    anchor->pending_centre_set = 0;
    anchor->sync_pending = 0;
    anchor->steady_from = 0;
    anchor->armed = 1;
    anchor->armed_symbols = 0;
    anchor->holds_grid = 0;
    anchor->ysf_arm = 0;
    anchor->unwalk_bound = 0;
    anchor->unwalk_walk = 0;
    /* Only the hunt arm says at which centre its recording is read (dsd_symbol_arm_hunt_sync_anchor()). */
    anchor->arm_centre_moved = 1;
    anchor->ysf_meas.state = ANCHOR_YSF_MEAS_NONE;
    /* A frame's recording: the NXDN word's move is settled before its frame arms one; one still open is no longer it. */
    anchor->nxdn_move_state = ANCHOR_NXDN_MOVE_NONE;
    state->symbol_anchor_hot = 1U;
    return anchor;
}

void
dsd_symbol_arm_sync_anchor(dsd_state* state) {
    dsd_symbol_anchor* anchor = anchor_arm(state);
    if (anchor != NULL) {
        /* Not the hunt arm of the frame a raw measurement placed: that measurement says nothing of this recording. */
        anchor->raw_mark = 0;
    }
}

/* What @p state's stream is now, for a raw-history measurement's stamp. */
static anchor_stream_stamp
anchor_stream_stamp_now(const dsd_state* state) {
    anchor_stream_stamp stamp;
    stamp.carrier_seq = state->carrier_seq;
    stamp.epoch = state->symbol_clock_epoch;
    stamp.interrupt_seq = state->input_interrupt_seq;
    stamp.sps = state->samplesPerSymbol;
    return stamp;
}

static int
anchor_stream_stamp_holds(const dsd_state* state, const anchor_stream_stamp* stamp) {
    /* A hunt read that gave way to a queued command (input_interrupted, then input_interrupt_seq moved on) cut the
       read the walk was summed over. */
    return stamp->carrier_seq == state->carrier_seq && stamp->epoch == state->symbol_clock_epoch
           && stamp->interrupt_seq == state->input_interrupt_seq && !state->input_interrupted
           && stamp->sps == state->samplesPerSymbol;
}

static anchor_move_stamp
anchor_move_stamp_now(const dsd_state* state) {
    anchor_move_stamp stamp;
    stamp.stream = anchor_stream_stamp_now(state);
    stamp.seam_seq = state->matched_filter.stream_seq;
    return stamp;
}

static int
anchor_move_stamp_holds(const dsd_state* state, const anchor_move_stamp* stamp) {
    return anchor_stream_stamp_holds(state, &stamp->stream) && stamp->seam_seq == state->matched_filter.stream_seq;
}

/* The YSF hunt arm at the end of a frame whose word the raw history measured binds that measurement to this recording
   (unwalk_bound): from here the shifts it takes are the crossing loop's walk away from the measured grid. Only on the
   stream, the reception and the span the measurement was taken on, with no move queued that the shifts would count. */
static void
anchor_unwalk_bind(const dsd_state* state, dsd_symbol_anchor* anchor, int raw_mark) {
    if (!raw_mark || anchor->hold_family != ANCHOR_FAMILY_YSF || anchor->slip != 0
        || !anchor_stream_stamp_holds(state, &anchor->raw_stamp)) {
        return;
    }
    anchor->unwalk_bound = 1;
    anchor->unwalk_stamp = anchor->raw_stamp;
    anchor->unwalk_steady_clock = state->matched_filter.steady_clock;
}

void
dsd_symbol_arm_hunt_sync_anchor(dsd_state* state) {
    const dsd_symbol_anchor* existing =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    const int raw_mark = existing != NULL && existing->raw_mark;
    dsd_symbol_anchor* anchor = anchor_arm(state);
    if (anchor != NULL) {
        anchor->raw_mark = 0;
        /* Only a grid a measured word placed is worth holding: the hunt's acquisition left the first frame wherever
           the crossings put it, which can be far enough off to miss the next word's signs, and the crossing loop is
           what brings that one in. */
        anchor->hold_family = anchor_sync_family(state->lastsynctype);
        anchor->holds_grid = anchor->placed && anchor->hold_family != 0;
        anchor->ysf_arm = anchor->hold_family == ANCHOR_FAMILY_YSF;
        anchor->arm_stamp = anchor_move_stamp_now(state);
        anchor->arm_centre = state->symbolCenter;
        anchor->arm_centre_moved = 0;
        anchor_unwalk_bind(state, anchor, raw_mark);
    }
}

#ifdef DSD_NEO_TEST_HOOKS
int
dsd_symbol_anchor_test_ysf_bound(const dsd_state* state) {
    const dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    return anchor != NULL && anchor->ysf.bound;
}

int
dsd_symbol_anchor_test_ysf_tolerant(const dsd_state* state) {
    const dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    return anchor != NULL && anchor->ysf_tolerant;
}

void
dsd_symbol_anchor_test_ysf_set_phase(const dsd_state* state, double phase) {
    dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    if (anchor != NULL) {
        anchor->ysf.phi = phase;
    }
}

void
dsd_symbol_anchor_test_ysf_refill(const dsd_state* state) {
    dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    if (anchor != NULL) {
        anchor->ysf.reads = 0U;
    }
}

int
dsd_symbol_anchor_test_ysf_measurement(const dsd_state* state, double* out_offset, int* out_slip) {
    const dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    if (anchor == NULL) {
        return 0;
    }
    if (out_offset != NULL) {
        *out_offset = anchor->ysf_meas.offset;
    }
    if (out_slip != NULL) {
        *out_slip = anchor->ysf_meas.slip;
    }
    return anchor->ysf_meas.state;
}

int
dsd_symbol_anchor_test_instant_trusted(double recorded_offset, double nominal_offset, double instant) {
    dsd_symbol_anchor* anchor = (dsd_symbol_anchor*)calloc(1, sizeof(*anchor));
    if (anchor == NULL) {
        return -1;
    }
    /* A 19-symbol word read at a steady span of 10, its look-ahead unshifted, measured as anchor_measure_word() reads
       a word at 48 kHz. */
    anchor->sync_count = 19;
    anchor->sync_end_symbol = 40;
    anchor->steady_from = 0;
    anchor->samples_per_symbol = 10;
    const int cap = anchor_slip_cap(10, 0);
    const int recorded_move = anchor_slip_for(recorded_offset, cap);
    const int nominal_move = anchor_slip_for(nominal_offset, cap);
    const int trusted = anchor_instant_trusted(anchor, recorded_offset, nominal_offset, recorded_move, nominal_move,
                                               anchor_agreed_slip(recorded_move, nominal_move), instant);
    free(anchor);
    return trusted;
}

void
dsd_symbol_anchor_test_place_grid(dsd_state* state) {
    dsd_symbol_anchor* anchor = dsd_symbol_anchor_get(state);
    if (anchor != NULL) {
        anchor->placed = 1;
    }
}

int
dsd_symbol_anchor_test_placed(const dsd_state* state) {
    const dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    return anchor != NULL && anchor->placed != 0;
}

void
dsd_symbol_anchor_test_mark_raw(dsd_state* state) {
    dsd_symbol_anchor* anchor = dsd_symbol_anchor_get(state);
    if (anchor != NULL) {
        anchor->raw_mark = 1;
        anchor->raw_stamp = anchor_stream_stamp_now(state);
    }
}

int
dsd_symbol_anchor_test_raw_mark(const dsd_state* state) {
    const dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    return anchor != NULL && anchor->raw_mark != 0;
}

int
dsd_symbol_anchor_test_unwalk_bound(const dsd_state* state) {
    const dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    return anchor != NULL && anchor->unwalk_bound != 0;
}

static dsd_symbol_anchor* anchor_queue_raw_slip(dsd_state* state, int slip);
static dsd_symbol_anchor* anchor_queue_bound_slip(dsd_state* state, int slip);

void
dsd_symbol_anchor_test_queue_raw_slip(dsd_state* state, int slip, int bound) {
    if (bound) {
        (void)anchor_queue_bound_slip(state, slip);
    } else {
        (void)anchor_queue_raw_slip(state, slip);
    }
}

int
dsd_symbol_anchor_test_nxdn_move(const dsd_state* state, int* out_move) {
    const dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    if (anchor == NULL) {
        return ANCHOR_NXDN_MOVE_NONE;
    }
    if (out_move != NULL) {
        *out_move = anchor->nxdn_move;
    }
    return anchor->nxdn_move_state;
}

void
dsd_symbol_anchor_test_queue_slip(dsd_state* state, int slip) {
    dsd_symbol_anchor* anchor = dsd_symbol_anchor_get(state);
    if (anchor != NULL) {
        anchor->slip = slip;
        anchor->slip_from_raw = 0;
        anchor->slip_bound = 0;
        state->symbol_anchor_hot = 1U;
    }
}
#endif

int
dsd_symbol_anchor_take_slip(dsd_symbol_anchor* anchor, const dsd_state* state) {
    if (anchor == NULL) {
        return 0;
    }
    const int slip = anchor->slip;
    const int bound = anchor->slip_bound;
    anchor->slip = 0;
    anchor->slip_from_raw = 0;
    anchor->slip_bound = 0;
    if (slip == 0) {
        return 0;
    }
    if (bound && (state == NULL || !anchor_move_stamp_holds(state, &anchor->slip_stamp))) {
        /* Measured on a stream that has changed since (a rigctl retune taken at this read moves the clock epoch and
           drops input without resetting the anchor): the samples ahead are not the ones it was measured for. */
        anchor->nxdn_move_state = ANCHOR_NXDN_MOVE_NONE;
        return 0;
    }
    if (anchor->nxdn_move_state == ANCHOR_NXDN_MOVE_QUEUED) {
        if (bound && slip == anchor->nxdn_move) {
            anchor->nxdn_move_state = ANCHOR_NXDN_MOVE_TAKEN;
            anchor->nxdn_taken_clock = state->symbol_clock;
        } else {
            anchor->nxdn_move_state = ANCHOR_NXDN_MOVE_NONE;
        }
    }
    return slip;
}

int
dsd_symbol_anchor_slip_bound(const dsd_symbol_anchor* anchor) {
    return anchor != NULL && anchor->slip != 0 && anchor->slip_bound != 0;
}

int
dsd_symbol_anchor_bound_stamp_holds(const dsd_symbol_anchor* anchor, const dsd_state* state) {
    return anchor != NULL && state != NULL && anchor_move_stamp_holds(state, &anchor->slip_stamp);
}

void
dsd_symbol_anchor_owe_samples(dsd_state* state, int samples) {
    dsd_symbol_anchor* anchor = samples != 0 ? dsd_symbol_anchor_get(state) : NULL;
    if (anchor == NULL) {
        return;
    }
    /* Not measured on any stream: a plain move, taken at the next symbol whatever the stream. */
    anchor->slip += samples;
    anchor->slip_from_raw = 0;
    anchor->slip_bound = 0;
    state->symbol_anchor_hot = 1U;
}

void
dsd_symbol_anchor_raw_move_given_back(dsd_symbol_anchor* anchor) {
    if (anchor != NULL) {
        anchor->nxdn_move_state = ANCHOR_NXDN_MOVE_NONE;
    }
}

int
dsd_symbol_anchor_slip_from_raw(const dsd_symbol_anchor* anchor) {
    return anchor != NULL && anchor->slip != 0 && anchor->slip_from_raw != 0;
}

/*
 * The YSF instant (issue #1035).
 *
 * A YSF word read into a recording a YSF frame armed while holding the grid, accepted as an exact match and measured
 * with both readings agreeing (anchor_instant_trusted()), places the sub-sample instant its frame is read at: the
 * look-ahead (the first FICH symbol, read right after the measurement on the grid the word was read on) at the word's
 * level-fit offset, every later symbol at that offset less the queued whole-sample move. Inside the frame a
 * first-order decision-directed loop follows the symbol clock's drift: after each symbol the miss of the reading
 * against the word's level for the dibit it slices to, times the waveform's slope at the instant, moves the offset.
 * Nothing carries from one frame to the next but the grid: the next word's measurement places the next frame afresh,
 * and the held hunt behind a frame reads at the loop's offset up to the next word's look-ahead, and no further.
 *
 * The measurement is single-use (taken only at the look-ahead it was measured at) and holds only on the stream, span
 * and centre its recording was armed on. The tracker reads at most ANCHOR_YSF_TRACK_SYMBOLS symbols, each the one after
 * the last it read, on the stream, span and centre it was bound on; anything else ends it, as does a phase past
 * ANCHOR_YSF_PHASE_REACH, a missing pair of samples around the instant, a verified terminator
 * (dsd_symbol_end_ysf_transmission()) and the grid's own ends (an unheld hunt, a filter or input change, an interrupted
 * read: dsd_symbol.c).
 *
 * The instant changes only the YSF decision. getSymbol() returns the window's reading as before, so every history,
 * level ring, rail, clip, crossing, recording and the grid stay what they would be without it; the reading at the
 * instant goes beside it (dsd_state::symbol_instant), mapped from the word's levels at the instant onto the slicer's
 * thresholds, so that the dibit is decided as on thresholds fitted at the instant: the issue's "calibrated from the
 * read it is decided with".
 */

/* The most the offset may stray from the grid's centre before the tracker ends: the read stays inside the span, and the
   next word's move brings the centre back. A word places the instant within ANCHOR_INSTANT_REACH of its move
   (anchor_instant_trusted()). */
#define ANCHOR_YSF_PHASE_REACH   1.5
/* Symbols a word's instant is read for: its look-ahead, the rest of the frame and the held hunt up to the symbol before
   the next word's look-ahead. */
#define ANCHOR_YSF_TRACK_SYMBOLS ANCHOR_YSF_FRAME_SYMBOLS
/* The loop's gain: a step of mu times the timing error each symbol, about 25 symbols to follow a step and a lag of
   0.02 samples at 100 ppm (measured best across 0 to +-100 ppm and 9 to 40 dB S/N). */
#define ANCHOR_YSF_LOOP_GAIN     0.04
/* The level, in dibit levels, the slicer's inner/outer threshold stands for: 5/8 of the outer level 3
   (dsd_engine_slicer_thresholds_refresh()). */
#define ANCHOR_YSF_MID_LEVEL     1.875

static void
anchor_ysf_end(dsd_symbol_anchor* anchor) {
    anchor->ysf.bound = 0;
    anchor->ysf.ahead = 0;
}

void
dsd_symbol_anchor_ysf_end(dsd_symbol_anchor* anchor) {
    anchor_ysf_end(anchor);
}

/* Takes a measurement made at this symbol (its word's look-ahead) and binds the tracker to it when @p may_bind and it
   places an instant; any other expires here. The tracker of the frame before ends at the look-ahead whatever the new
   word does. */
static void
anchor_ysf_settle(const dsd_state* state, dsd_symbol_anchor* anchor, int may_bind) {
    anchor_ysf_meas* m = &anchor->ysf_meas;
    if (m->state == ANCHOR_YSF_MEAS_NONE) {
        return;
    }
    const int placed = m->state == ANCHOR_YSF_MEAS_PLACED;
    /* Only the look-ahead the word was measured at takes it: the anchor's count stops with its recording, the symbol
       count does not (a look-ahead read under another mode leaves it to expire at the next YSF symbol). */
    const int fresh = m->at == anchor->symbol_total && (uint32_t)state->symbolcnt == anchor->sync_lookahead;
    m->state = ANCHOR_YSF_MEAS_NONE;
    anchor_ysf_end(anchor);
    /* A usable fit reads the word with the polarity its dibits name (a positive gain), on the stream and at the centre
       the recording was armed on, the centre unchanged through it. */
    if (!fresh || !placed || !may_bind || !anchor_move_stamp_holds(state, &anchor->arm_stamp)
        || !anchor_move_stamp_holds(state, &anchor->sync_stamp) || anchor->arm_centre_moved
        || state->symbolCenter != anchor->arm_centre || !(m->gain > 1e-9)) {
        return;
    }
    anchor_ysf_track* t = &anchor->ysf;
    const dsd_matched_filter_seam* seam = &state->matched_filter;
    const int taps = seam->kind == (int)DSD_SPS_FILTER_DMR
                         ? dsd_sps_filter_copy_taps(DSD_SPS_FILTER_DMR, seam->sps, t->taps, DSD_SPS_FILTER_MAX_TAPS)
                         : 0;
    if (taps <= 0 || (taps & 1) == 0 || taps / 2 != seam->delay) {
        return;
    }
    t->half = taps / 2;
    t->steady_clock = seam->steady_clock;
    t->bound = 1;
    t->phi = m->offset;
    t->ahead = 1;
    t->slip = m->slip;
    t->gain = m->gain;
    t->level = m->level;
    t->next = (uint32_t)state->symbolcnt;
    t->reads = 0U;
    t->stamp = anchor_move_stamp_now(state);
    t->centre = state->symbolCenter;
}

/* Matched-filter outputs the read takes: the two either side of the instant and one beyond each, for the slope. */
#define ANCHOR_YSF_OUTPUTS 4

/* Where in the seam's raw ring the samples for the matched filter's outputs at span indices @p first .. @p first +
   @p count - 1 of the symbol just read begin, oldest first (its last sample, span - 1, is the seam's newest raw sample);
   -1 when the history does not hold every sample they need from the current stream. */
static int
anchor_ysf_outputs_start(const anchor_ysf_track* t, const dsd_matched_filter_seam* seam, int span, int first,
                         int count) {
    const int taps = (2 * t->half) + 1;
    const int newest = span - (first + count - 1); /* samples behind the newest raw sample, 1: the newest */
    const int oldest = span - first + taps - 1;
    if (t->half < 0 || taps > DSD_SPS_FILTER_MAX_TAPS || count < 1 || count > ANCHOR_YSF_OUTPUTS || newest < 1
        || oldest > seam->raw_since_change || oldest > seam->raw_count || oldest > DSD_MATCHED_FILTER_HISTORY
        || seam->raw_head < 0 || seam->raw_head >= DSD_MATCHED_FILTER_HISTORY) {
        return -1;
    }
    const int start = seam->raw_head - oldest;
    return start < 0 ? start + DSD_MATCHED_FILTER_HISTORY : start;
}

/* One matched-filter output from the raw ring position @p at (0 .. DSD_MATCHED_FILTER_HISTORY - 1) on, as the live
   filter computes it (dsd_filters.c apply_sps_fir(): the same taps, oldest sample's first, summed in float in that
   order), over the ring's two runs either side of its wrap. */
static float
anchor_ysf_dot(const anchor_ysf_track* t, const float* raw, int at) {
    const int taps = (2 * t->half) + 1;
    const int run = DSD_MATCHED_FILTER_HISTORY - at < taps ? DSD_MATCHED_FILTER_HISTORY - at : taps;
    float acc = 0.0f;
    for (int k = 0; k < run; k++) {
        acc += t->taps[k] * raw[at + k];
    }
    for (int k = run; k < taps; k++) {
        acc += t->taps[k] * raw[k - run];
    }
    return acc;
}

/* The matched filter's outputs at span indices @p first .. @p first + @p count - 1 of the symbol just read, refiltered
   from the seam's raw history. Returns 0 when the history does not hold every sample they need from the current
   stream. */
static int
anchor_ysf_outputs(const anchor_ysf_track* t, const dsd_matched_filter_seam* seam, int span, int first, int count,
                   float* out) {
    const int start = anchor_ysf_outputs_start(t, seam, span, first, count);
    if (start < 0) {
        return 0;
    }
    for (int c = 0; c < count; c++) {
        const int at = (start + c) % DSD_MATCHED_FILTER_HISTORY;
        out[c] = anchor_ysf_dot(t, seam->raw, at);
    }
    return 1;
}

/* The dibit level a reading in dibit levels lies nearest. */
static double
anchor_ysf_slice(double x) {
    return x > 2.0 ? 3.0 : (x > 0.0 ? 1.0 : (x > -2.0 ? -1.0 : -3.0));
}

/* A reading @p u in dibit levels onto the slicer's thresholds: 0 onto the centre, +-ANCHOR_YSF_MID_LEVEL onto the
   inner/outer thresholds, so digitize() cuts it where it cuts a reading on thresholds fitted to it, and clipped to the
   rails inside a frame as the sync clip clips the samples. Returns 0 when the thresholds are not in order. */
static int
anchor_ysf_map(const dsd_state* state, int have_sync, double u, double* out) {
    const double centre = (double)state->center;
    const double above = (double)state->umid - centre;
    const double below = centre - (double)state->lmid;
    if (!(above > 0.0) || !(below > 0.0)) {
        return 0;
    }
    double mapped = centre + (u * ((u >= 0.0 ? above : below) / ANCHOR_YSF_MID_LEVEL));
    if (have_sync == 1) {
        mapped = mapped > (double)state->max ? (double)state->max
                                             : (mapped < (double)state->min ? (double)state->min : mapped);
    }
    *out = mapped;
    return 1;
}

/* Whether the bound tracker reads this symbol: the one after the last it read, inside its window, at the span and
   centre and on the stream and steady seam it was bound on. */
static int
anchor_ysf_reads(const anchor_ysf_track* t, const dsd_state* state, int span) {
    const dsd_matched_filter_seam* seam = &state->matched_filter;
    return (uint32_t)state->symbolcnt == t->next && t->reads < ANCHOR_YSF_TRACK_SYMBOLS && span == DSD_YSF_REREAD_SPS
           && state->symbolCenter == t->centre && anchor_move_stamp_holds(state, &t->stamp)
           && seam->kind == (int)DSD_SPS_FILTER_DMR && seam->replay == 0 && seam->steady_clock == t->steady_clock;
}

/* The loop's step after a symbol read @p v (@p u in dibit levels) at @p frac between the outputs @p y (at lo - 1 ..
   lo + 2; @p count of them): the miss against the level the reading slices to, times the slope a sample either side,
   over the gain squared. None without the outer pair. The look-ahead's queued move applies after it. */
static void
anchor_ysf_step(anchor_ysf_track* t, const float* y, int count, double frac, double v, double u) {
    if (count == ANCHOR_YSF_OUTPUTS) {
        const double g = t->gain;
        const double early = ((1.0 - frac) * (double)y[0]) + (frac * (double)y[1]);
        const double late = ((1.0 - frac) * (double)y[2]) + (frac * (double)y[3]);
        const double miss = v - (t->level + (g * anchor_ysf_slice(u)));
        t->phi -= ANCHOR_YSF_LOOP_GAIN * miss * 0.5 * (late - early) / (g * g);
    }
    if (t->ahead) {
        /* The look-ahead was read on the grid the word was; the queued move applies from the next symbol. */
        t->phi -= (double)t->slip;
        t->ahead = 0;
    }
    t->next++;
    t->reads++;
}

int
dsd_symbol_anchor_ysf_read(dsd_symbol_anchor* anchor, const dsd_state* state, int have_sync, int span, int may_bind,
                           float* out_symbol) {
    anchor_ysf_settle(state, anchor, may_bind);
    anchor_ysf_track* t = &anchor->ysf;
    if (!t->bound) {
        return 0;
    }
    const double at = (double)state->symbolCenter + t->phi;
    const double lo_f = floor(at);
    /* The outputs at lo - 1 .. lo + 2; the last only when the symbol reached it (a missing slope pair holds the
       offset for this symbol, a missing pair around the instant ends the tracker). */
    float y[ANCHOR_YSF_OUTPUTS] = {0.0f, 0.0f, 0.0f, 0.0f};
    const int in_span = lo_f > -(double)span && lo_f < (double)span;
    const int lo = in_span ? (int)lo_f : 0;
    const int count = lo + 2 <= span - 1 ? ANCHOR_YSF_OUTPUTS : ANCHOR_YSF_OUTPUTS - 1;
    double mapped = 0.0;
    const double frac = at - lo_f;
    double v = 0.0;
    double u = 0.0;
    int ok = may_bind && in_span && anchor_ysf_reads(t, state, span)
             && anchor_ysf_outputs(t, &state->matched_filter, span, lo - 1, count, y);
    if (ok) {
        v = ((1.0 - frac) * (double)y[1]) + (frac * (double)y[2]);
        u = (v - t->level) / t->gain;
        ok = anchor_ysf_map(state, have_sync, u, &mapped);
    }
    if (!ok) {
        anchor_ysf_end(anchor);
        return 0;
    }
    anchor_ysf_step(t, y, count, frac, v, u);
    *out_symbol = (float)mapped;
    if (fabs(t->phi) > ANCHOR_YSF_PHASE_REACH) {
        /* The next symbol would read too far from the centre; this one was in reach. */
        anchor_ysf_end(anchor);
    }
    return 1;
}

void
dsd_symbol_ysf_note_accept(const dsd_state* state, int tolerant) {
    dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    if (anchor != NULL) {
        anchor->ysf_tolerant = tolerant != 0;
    }
}

void
dsd_symbol_end_ysf_transmission(const dsd_state* state) {
    dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    if (anchor != NULL) {
        anchor_ysf_end(anchor);
    }
}

/* The raw sample @p back samples behind the newest the seam holds (1: the newest). */
static float
anchor_seam_raw_at(const dsd_matched_filter_seam* seam, int back) {
    int idx = seam->raw_head - back;
    while (idx < 0) {
        idx += DSD_MATCHED_FILTER_HISTORY;
    }
    return seam->raw[idx];
}

/* Where a word the hunt read lies in the seam's raw history, in samples behind the newest (1: the newest). */
typedef struct {
    int sps;
    int half;       /* samples either side the smoothing averages over */
    int last_back;  /* the last measured centre */
    int first_back; /* the first measured centre */
    int span;       /* samples the measurement reads, from half a symbol before the first centre */
    int read_back;  /* the oldest sample the smoothing reads */
    int count;      /* symbols measured */
} anchor_hunt_word;

/* The word of @p count symbols at @p sps whose last symbol but one has its centre @p last_back samples behind the
   newest: the P25 word ends in five symbols of one level, so its last symbol holds no crossing and is left out, and the
   samples past the last measured centre that the smoothing reads are then all there. */
static void
anchor_hunt_word_place(int sps, int last_back, int count, anchor_hunt_word* out) {
    const int margin = sps / 2;
    out->sps = sps;
    out->half = sps / 2;
    out->count = count - 1;
    out->last_back = last_back;
    out->first_back = last_back + ((out->count - 1) * sps);
    out->span = out->first_back - last_back + (2 * margin) + 1;
    out->read_back = out->first_back + margin + out->half;
}

/*
 * The word as the grid read it: its last symbol's centre sits symbolCenter samples into the span, counted back from the
 * newest sample, and a filter's group delay further back in the raw stream when the hunt read through one. The word is
 * measured on the grid without the crossing loop's slips, ending at that centre, as a recorded P25 word is
 * (anchor_nominal_centres()): its centres a span apart. That holds only on samples the grid took live, one each, at one
 * span, since before the word's first symbol (dsd_matched_filter_seam::steady_clock); a fractional rate alternates its
 * span, and declines. A filter switch inside the word does not matter: the seam keeps the content position, and the
 * current group delay maps the grid onto the raw stream.
 */
static int
anchor_hunt_word_locate(const dsd_state* state, int count, anchor_hunt_word* out) {
    const dsd_matched_filter_seam* seam = &state->matched_filter;
    const int sps = seam->sps;
    if (count < 2 || sps < 2 || sps > DSD_SYMBOL_TIMING_MAX_SPAN || sps != state->samplesPerSymbol || seam->replay != 0
        || state->symbolCenter < 0 || state->symbolCenter >= sps) {
        return 0;
    }
    anchor_hunt_word_place(sps, (2 * sps) - state->symbolCenter + seam->delay, count, out);
    /* Every symbol the oldest sample may lie in, and one more for the slips the word was read with, came after the
       last change. */
    const uint64_t symbols_back = (uint64_t)((out->read_back + sps - 1) / sps) + 1U;
    return out->last_back - (sps / 2) - out->half >= 1 && out->read_back <= seam->raw_count
           && state->symbol_clock > seam->steady_clock + symbols_back;
}

/*
 * Where a P25 Phase 1 word the hunt read with no recording armed sits against the grid: the first word of a
 * transmission, or the first after a lapse or a reset. The anchor recorded nothing, but the matched-filter seam keeps
 * every raw sample the grid took (dsd_matched_filter_seam::raw), so the word is measured there and the hunt pays
 * nothing for it. The raw stream carries the discriminator's noise up to half the sample rate, far above the symbols,
 * where the frame behind the word is read through the P25 filter: a boxcar a symbol wide, odd and so symmetric about
 * each sample, moves no centre or crossing and takes most of it out. On generated 48 kHz calls at 8 and 10 dB it brought
 * the share of measurements more than half a sample off from about half to under a tenth.
 */
static int
anchor_measure_hunt_word(const dsd_matched_filter_seam* seam, const anchor_hunt_word* word, const char* dibits,
                         double* out_offset) {
    const int window_first_back = word->first_back + (word->sps / 2);
    double sum = 0.0;
    for (int back = window_first_back + word->half; back >= window_first_back - word->half; back--) {
        sum += (double)anchor_seam_raw_at(seam, back);
    }
    const double width = (double)((2 * word->half) + 1);
    float window[DSD_MATCHED_FILTER_HISTORY];
    window[0] = (float)(sum / width);
    for (int n = 1; n < word->span; n++) {
        sum += (double)anchor_seam_raw_at(seam, window_first_back - n - word->half)
               - (double)anchor_seam_raw_at(seam, window_first_back - n + 1 + word->half);
        window[n] = (float)(sum / width);
    }
    int centres[DSD_SYMBOL_ANCHOR_MAX_SYMS];
    for (int k = 0; k < word->count; k++) {
        centres[k] = (word->sps / 2) + (k * word->sps);
    }
    return dsd_symbol_anchor_measure_offset(window, word->span, centres, dibits, word->count, word->sps, out_offset);
}

/* The dead zone of a word the hunt read: the grid moves only when the word sits this far off it or more. It is an
   offset threshold, not a check of the fit: measured on the raw stream, on a grid the crossing loop has just walked, an
   offset near the half-sample line falls on the wrong side of it too often, and neither the fit's residual nor the
   word's correlation told those fits from good ones. On generated 48 kHz calls at 8 and 10 dB, with the line at half a
   sample 20 of the 264 grids it moved went the wrong way; at three quarters none did. */
#define ANCHOR_HUNT_DEAD_ZONE 0.75

/* Queues @p slip, measured on the seam's raw history, for the next symbol: the seam keeps the content position across a
   covered filter switch, so the switch does not discard it (dsd_symbol_anchor_slip_from_raw()). */
static dsd_symbol_anchor*
anchor_queue_raw_slip(dsd_state* state, int slip) {
    dsd_symbol_anchor* anchor = dsd_symbol_anchor_get(state);
    if (anchor == NULL) {
        return NULL;
    }
    anchor->slip = slip;
    anchor->slip_from_raw = 1;
    anchor->slip_bound = 0;
    state->symbol_anchor_hot = 1U;
    return anchor;
}

/* As anchor_queue_raw_slip(), bound to the stream as it is now: the grid takes it only on that stream
   (dsd_symbol_anchor_take_slip()) and gives it back inside the symbol that took it when the stream changes there
   (issue #1055, NXDN48's word). */
static dsd_symbol_anchor*
anchor_queue_bound_slip(dsd_state* state, int slip) {
    dsd_symbol_anchor* anchor = anchor_queue_raw_slip(state, slip);
    if (anchor != NULL) {
        anchor->slip_bound = 1;
        anchor->slip_stamp = anchor_move_stamp_now(state);
    }
    return anchor;
}

/* Queues the move a P25 Phase 1 word the hunt read with no recording armed asks for (anchor_measure_hunt_word()). It
   was measured on the raw stream, so the matched filter that switches on behind the word does not discard it: the
   seam keeps the content position across the switch (dsd_symbol.c). The grid is not placed for a hold: the frame
   behind the word arms the next word's recording as before, and that word is read on the crossing loop's grid. */
/* The whole-sample move a word the hunt read asks for, measured on the seam's raw history: none inside the dead zone,
   otherwise rounded and capped as every move is. Returns 0 when the measurement cannot place the word. Shared by the
   move queued below and the YSF re-read (dsd_symbol_reread_ysf_word()), so the re-read is taken where the move puts the
   grid. */
static int
anchor_hunt_word_slip(const dsd_state* state, const anchor_hunt_word* word, const char* sync_dibits, int* out_slip) {
    double offset = 0.0;
    if (!anchor_measure_hunt_word(&state->matched_filter, word, sync_dibits, &offset)) {
        return 0;
    }
    *out_slip = 0;
    if (fabs(offset) >= ANCHOR_HUNT_DEAD_ZONE) {
        *out_slip = anchor_slip_for(offset, anchor_slip_cap(word->sps, anchor_stream_symbol_rate_hz(state)));
    }
    return 1;
}

static int
anchor_note_hunt_word(dsd_state* state, const anchor_hunt_word* word, const char* sync_dibits) {
    int slip = 0;
    if (!anchor_hunt_word_slip(state, word, sync_dibits, &slip)) {
        return 0;
    }
    if (slip != 0) {
        (void)anchor_queue_raw_slip(state, slip);
    }
    {
        dsd_symbol_anchor* raw_anchor = dsd_symbol_anchor_get(state);
        if (raw_anchor != NULL) {
            anchor_ysf_end(raw_anchor);
        }
    }
    return 1;
}

/* Issue #1035: the word being named was read into the recording a YSF frame's hunt arm started while holding the
   grid, and accepted exactly. */
static int
anchor_word_held_ysf(const dsd_symbol_anchor* anchor) {
    return anchor->armed && anchor->holds_grid && anchor->hold_family == ANCHOR_FAMILY_YSF && anchor->ysf_arm
           && !anchor->ysf_tolerant;
}

/* Names the word for a measurement, measured as @p measure (anchor_measure_kind) says. */
static void
anchor_note_sync(const dsd_state* state, const char* sync_dibits, int count, int measure) {
    if (state == NULL || sync_dibits == NULL || count <= 0 || count > DSD_SYMBOL_ANCHOR_MAX_SYMS) {
        return;
    }
    /* Only a recording armed ahead of the sync word holds its samples. */
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    if (anchor == NULL) {
        return;
    }
    /* A word named consumes the raw measurement's mark, whoever names it: only the YSF word on the recording the mark
       was bound to, on the same stream and span, is measured against the walk, and only the word that follows the
       frame with no gap (named from its second symbol, so ending one symbol past the named count since the arm). A
       later word is another transmission's, or the frame's after a symbol of nothing, and the walk says nothing of it. */
    const int unwalked = measure == ANCHOR_MEASURE_AGREED && anchor->armed && anchor->unwalk_bound
                         && anchor->symbol_total == (uint64_t)count + 1U
                         && anchor_stream_stamp_holds(state, &anchor->unwalk_stamp)
                         && state->matched_filter.steady_clock == anchor->unwalk_steady_clock;
    const int held_ysf = anchor_word_held_ysf(anchor);
    anchor->raw_mark = 0;
    anchor->unwalk_bound = 0;
    anchor->ysf_arm = 0;
    if (!anchor->armed || anchor->symbol_total < (uint64_t)count) {
        /* The word was read on a grid the hunt timed, not on one a measured word placed. */
        anchor->placed = 0;
        anchor->sync_held_ysf = 0;
        return;
    }
    anchor->sync_held_ysf = held_ysf;
    anchor->sync_stamp = anchor_move_stamp_now(state);
    anchor->sync_lookahead = (uint32_t)state->symbolcnt;
    DSD_MEMCPY(anchor->sync, sync_dibits, (size_t)count);
    anchor->sync_count = count;
    anchor->sync_measure = unwalked ? ANCHOR_MEASURE_UNWALKED : measure;
    anchor->sync_walk = anchor->unwalk_walk;
    anchor->sync_symbol_rate_hz = anchor_stream_symbol_rate_hz(state);
    anchor->sync_end_symbol = anchor->symbol_total;
    anchor->sync_pending = 1;
}

void
dsd_symbol_note_sync_anchor(const dsd_state* state, const char* sync_dibits, int count) {
    anchor_note_sync(state, sync_dibits, count, ANCHOR_MEASURE_RECORDED);
}

/* The sample rate of the stream the grid reads, when it is known exactly: the radio's FSK output rate (the I/Q replay's
   too: its sidecar's demod rate can differ from the rate it emits), or a PCM input's rate after its integer upsample.
   0 for symbol replay and anything else. */
static long
anchor_stream_rate_hz(const dsd_opts* opts) {
    if (opts == NULL) {
        return 0;
    }
    switch (opts->audio_in_type) {
        case AUDIO_IN_RTL: return (long)dsd_rtl_stream_metrics_hook_output_rate_hz();
        case AUDIO_IN_PULSE:
        case AUDIO_IN_STDIN:
        case AUDIO_IN_WAV:
        case AUDIO_IN_UDP:
        case AUDIO_IN_TCP: return (long)dsd_opts_current_input_timing_rate(opts);
        default: return 0;
    }
}

/* A YSF word the hunt read with no recording armed (issue #1034): the first after an acquisition, a lapse, a cut frame
   or a frame whose FICH named no payload. It is measured on the seam's raw history as a P25 Phase 1 word is
   (anchor_hunt_word_locate(), anchor_note_hunt_word()), so the frame behind it is read on a measured grid rather than
   where the hunt's crossing loop left it, about two samples early on YSF's word. The locator leaves the word's last
   symbol out (P25's holds no crossing; YSF's, a +3 after a -3, does), as the smoothing past it is not in the history
   yet: 18 of the 19 named symbols are measured. The measurement marks the anchor even when the word sits inside the
   dead zone and nothing moves (raw_mark, anchor_unwalk_bind()).
   Only at ANCHOR_YSF_RAW_SPS samples a symbol. The measurement places the grid's centre sample on the symbols, as the
   recorded one does, while YSF's C4FM symbol is the mean of samples centre - 1 to centre + 2, half a sample later: at 10
   samples a symbol the frames read clean there (measured on generated and off-air YSF), at 5 (24 kHz) that half sample
   is a tenth of a symbol, and a frame the hunt's grid read clean lost its FICH. Other spans keep the hunt's grid. */
#define ANCHOR_YSF_RAW_SPS        DSD_YSF_REREAD_SPS
/* YSF's symbol rate. The word's re-read (dsd_symbol_reread_ysf_word(), issue #1056) runs only on a stream whose rate is
   exactly ANCHOR_YSF_RAW_SPS of them: a rate that only rounds to that span (a 48.05 to 48.5 kHz input) keeps one span
   while the symbols drift against it, as for NXDN48 (anchor_nxdn_hunt_word_eligible()). Generated calls replayed at
   47.9 to 48.2 kHz gained frames on average when re-read there but lost some per call and added syncs whose FICH
   failed; at 48.5 kHz nothing decodes and the re-read only added such syncs. #1034's raw measurement of the same word
   keeps the span alone: switched off at those rates, the calls lost a third of their frames. */
#define ANCHOR_YSF_SYMBOL_RATE_HZ 4800L

/* Whether the grid reads YSF where the re-read reads it again: C4FM slicing at ANCHOR_YSF_RAW_SPS samples a symbol, on a
   stream of exactly that many symbols' rate. */
static int
anchor_ysf_raw_domain(const dsd_opts* opts, const dsd_state* state) {
    return state->rf_mod == 0 && state->samplesPerSymbol == ANCHOR_YSF_RAW_SPS
           && anchor_stream_rate_hz(opts) == (long)ANCHOR_YSF_RAW_SPS * ANCHOR_YSF_SYMBOL_RATE_HZ;
}

int
dsd_symbol_anchor_ysf_domain(const dsd_opts* opts, const dsd_state* state) {
    return opts != NULL && state != NULL && anchor_ysf_raw_domain(opts, state);
}

static void
anchor_note_ysf_hunt_word(dsd_state* state, const char* sync_dibits, int count) {
    anchor_hunt_word word;
    if (state->rf_mod != 0 || state->samplesPerSymbol != ANCHOR_YSF_RAW_SPS
        || !anchor_hunt_word_locate(state, count, &word)) {
        return;
    }
    dsd_symbol_anchor* anchor = dsd_symbol_anchor_get(state);
    if (anchor == NULL || !anchor_note_hunt_word(state, &word, sync_dibits)) {
        return;
    }
    anchor->raw_mark = 1;
    anchor->raw_stamp = anchor_stream_stamp_now(state);
}

void
dsd_symbol_note_walked_sync_anchor(dsd_state* state, const char* sync_dibits, int count) {
    if (state == NULL || sync_dibits == NULL || count <= 0 || count > DSD_SYMBOL_ANCHOR_MAX_SYMS) {
        return;
    }
    const dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    const int armed = anchor != NULL && anchor->armed;
    anchor_note_sync(state, sync_dibits, count, ANCHOR_MEASURE_AGREED);
    if (!armed) {
        anchor_note_ysf_hunt_word(state, sync_dibits, count);
    }
}

/* Issue #1056. The C4FM slicer's window about a YSF symbol's centre sample (select_window_c4fm()): centre - 1 to
   centre + 2, or centre - 2 to centre + 2 under DSD_NEO_WINDOW_FREEZE, which keeps every protocol on the default
   window (anchor_ysf_window_before()). */
#define ANCHOR_YSF_WINDOW_AFTER 2
/* The YSF word: 20 symbols, the first not measured (named from the second). */
#define ANCHOR_YSF_WORD_SYMBOLS 20

/* The samples the slicer's window takes before a YSF symbol's centre sample, as select_window_c4fm() picks them. */
static int
anchor_ysf_window_before(void) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    const int frozen = (cfg != NULL && cfg->window_freeze_is_set) ? (cfg->window_freeze != 0) : 0;
    return frozen ? 2 : 1;
}

/* Whether the stream the seam's raw history describes is still the one the grid reads: the stamps the seam took at the
   last symbol's start and end still name it (a change a matcher reconciled since, such as an unflushed retune taken in
   the hunt, moves one before seam_note_stream() sees it), and no input interruption cut the read. A tune still to land
   is the frame sync's to check (frame_sync_ysf_reread()), which owns those queues. */
static int
anchor_raw_stream_current(const dsd_opts* opts, const dsd_state* state) {
    const dsd_matched_filter_seam* seam = &state->matched_filter;
    return seam->stream_epoch == state->symbol_clock_epoch && seam->stream_carrier == state->carrier_seq
           && seam->stream_center == opts->iq_replay_center_freq && seam->stream_gap_seq == state->rtl_stream_gap_seq
           && seam->stream_interrupt_seq == state->input_interrupt_seq && !state->input_interrupted;
}

/* Which word the re-read may serve: one read with no recording armed, or one read into the recording the YSF frame
   before it armed, as the first 20 symbols of that recording, while the hunt named YSF (@p named_sync, lastsynctype as
   it stood before this symbol's matchers ran: a later matcher may write it without accepting anything). */
static int
anchor_ysf_reread_word_kind(const dsd_state* state, int named_sync) {
    const dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    if (anchor == NULL || !anchor->armed) {
        return DSD_YSF_REREAD_ACQUIRING;
    }
    if (anchor->ysf_arm && anchor->hold_family == ANCHOR_FAMILY_YSF && DSD_SYNC_IS_YSF(named_sync)
        && anchor->symbol_total == (uint64_t)ANCHOR_YSF_WORD_SYMBOLS) {
        return DSD_YSF_REREAD_RECORDED;
    }
    return DSD_YSF_REREAD_NONE;
}

/* The mean of the slicer's window (@p before samples before the centre, ANCHOR_YSF_WINDOW_AFTER after) about the centre
   @p centre_index of @p span (the raw samples, oldest first), run through @p taps (oldest sample's tap first,
   accumulated in float as the live filter does; one tap of 1 for the raw stream). Contiguous, so the tap loop
   vectorizes. */
static float
anchor_ysf_window_read(const float* span, const float* taps, int half_taps, int centre_index, int before) {
    float sum = 0.0f;
    for (int s = -before; s <= ANCHOR_YSF_WINDOW_AFTER; s++) {
        const float* in = span + centre_index + s - half_taps;
        float acc = 0.0f;
        for (int i = 0; i <= 2 * half_taps; i++) {
            acc += taps[i] * in[i];
        }
        sum += acc;
    }
    return sum / (float)(before + ANCHOR_YSF_WINDOW_AFTER + 1);
}

/* The filter the hunt read the word through, as taps the re-read applies (one tap of 1 for the raw stream). Returns the
   half-span, or -1 when the taps are not the seam's filter: its group delay is the same filter's
   (dsd_sps_filter_group_delay()), and a mismatch would read another content position. */
static int
anchor_ysf_reread_taps(const dsd_matched_filter_seam* seam, int sps, float* taps) {
    int tap_count = 1;
    taps[0] = 1.0f;
    if (seam->kind != (int)DSD_SPS_FILTER_NONE) {
        tap_count = dsd_sps_filter_copy_taps((dsd_sps_filter_kind)seam->kind, sps, taps, DSD_SPS_FILTER_MAX_TAPS);
    }
    if (tap_count <= 0 || (tap_count & 1) == 0 || tap_count / 2 != seam->delay) {
        return -1;
    }
    return tap_count / 2;
}

/* The raw samples the re-read can touch, in samples behind the newest (1: the newest): each window either side of its
   centre, at the largest move, through the filter's half-span. */
typedef struct {
    int oldest;
    int newest;
} anchor_ysf_reread_reach;

static anchor_ysf_reread_reach
anchor_ysf_reread_reach_of(const anchor_hunt_word* word, int last_back, int cap, int half_taps, int before) {
    anchor_ysf_reread_reach reach;
    reach.oldest = last_back + ((ANCHOR_YSF_WORD_SYMBOLS - 1) * word->sps) + cap + before + half_taps;
    reach.newest = last_back - cap - ANCHOR_YSF_WINDOW_AFTER - half_taps;
    return reach;
}

/* Whether every sample of @p reach, and every one the measurement behind the move reads, is this stream's
   (raw_since_change) and still held. */
static int
anchor_ysf_reread_reach_holds(const dsd_matched_filter_seam* seam, const anchor_hunt_word* word,
                              const anchor_ysf_reread_reach* reach) {
    const int back = reach->oldest > word->read_back ? reach->oldest : word->read_back;
    return reach->newest >= 1 && back <= seam->raw_since_change && back <= seam->raw_count;
}

/* The samples @p reach covers, oldest first, out of the ring at once (at most two runs, either side of its wrap):
   span[n] lies reach->oldest - n back. */
static void
anchor_ysf_reread_span(const dsd_matched_filter_seam* seam, const anchor_ysf_reread_reach* reach, float* span) {
    const int span_len = reach->oldest - reach->newest + 1;
    int start = seam->raw_head - reach->oldest;
    if (start < 0) {
        start += DSD_MATCHED_FILTER_HISTORY;
    }
    const int first_run = DSD_MATCHED_FILTER_HISTORY - start < span_len ? DSD_MATCHED_FILTER_HISTORY - start : span_len;
    DSD_MEMCPY(span, seam->raw + start, (size_t)first_run * sizeof(float));
    if (first_run < span_len) {
        DSD_MEMCPY(span + first_run, seam->raw, (size_t)(span_len - first_run) * sizeof(float));
    }
}

/* Whether @p value has the sign of the word's dibit @p dibit ('0' and '1' positive), against 0 as the hunt decides. */
static int
anchor_ysf_sign_is_words(float value, char dibit) {
    return (value > 0.0f) == (dibit == '0' || dibit == '1');
}

/* The re-read's preconditions on the state: its domain, an uninterrupted current stream, and a word it may serve. */
static int
anchor_ysf_reread_kind_now(const dsd_opts* opts, const dsd_state* state, int named_sync, const char* sync_dibits,
                           const float* out_values) {
    if (opts == NULL || state == NULL || sync_dibits == NULL || out_values == NULL
        || !anchor_ysf_raw_domain(opts, state) || !anchor_raw_stream_current(opts, state)) {
        return DSD_YSF_REREAD_NONE;
    }
    return anchor_ysf_reread_word_kind(state, named_sync);
}

int
dsd_symbol_reread_ysf_word(const dsd_opts* opts, const dsd_state* state, int named_sync, const char* sync_dibits,
                           int stop_on_sign, float* out_values) {
    const int kind = anchor_ysf_reread_kind_now(opts, state, named_sync, sync_dibits, out_values);
    anchor_hunt_word word;
    if (kind == DSD_YSF_REREAD_NONE || !anchor_hunt_word_locate(state, ANCHOR_YSF_WORD_SYMBOLS - 1, &word)) {
        return DSD_YSF_REREAD_NONE;
    }
    const dsd_matched_filter_seam* seam = &state->matched_filter;
    float taps[DSD_SPS_FILTER_MAX_TAPS];
    const int half_taps = anchor_ysf_reread_taps(seam, word.sps, taps);
    /* The word's last centre, a filter's group delay back in the raw stream when the hunt read through one (as
       anchor_hunt_word_locate() places it). */
    const int last_back = word.sps - state->symbolCenter + seam->delay;
    const int cap = anchor_slip_cap(word.sps, anchor_stream_symbol_rate_hz(state));
    const int before = anchor_ysf_window_before();
    const anchor_ysf_reread_reach reach = anchor_ysf_reread_reach_of(&word, last_back, cap, half_taps, before);
    int slip = 0;
    if (half_taps < 0 || !anchor_ysf_reread_reach_holds(seam, &word, &reach)
        || !anchor_hunt_word_slip(state, &word, sync_dibits + 1, &slip)) {
        return DSD_YSF_REREAD_NONE;
    }
    float span[DSD_MATCHED_FILTER_HISTORY];
    anchor_ysf_reread_span(seam, &reach, span);
    for (int k = 0; k < ANCHOR_YSF_WORD_SYMBOLS; k++) {
        const int centre_back = last_back + ((ANCHOR_YSF_WORD_SYMBOLS - 1 - k) * word.sps) - slip;
        out_values[k] = anchor_ysf_window_read(span, taps, half_taps, reach.oldest - centre_back, before);
        /* A symbol whose sign is not the word's: the reading is not the word, and the rest is not read. Noise stops
           here within a few symbols. */
        if (stop_on_sign && !anchor_ysf_sign_is_words(out_values[k], sync_dibits[k])) {
            return DSD_YSF_REREAD_NONE;
        }
    }
    return kind;
}

void
dsd_symbol_note_p25p1_sync_anchor(dsd_state* state, const char* sync_dibits, int count) {
    if (state == NULL || sync_dibits == NULL || count <= 0 || count > DSD_SYMBOL_ANCHOR_MAX_SYMS) {
        return;
    }
    const dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    anchor_hunt_word word;
    if ((anchor == NULL || !anchor->armed) && anchor_hunt_word_locate(state, count, &word)) {
        (void)anchor_note_hunt_word(state, &word, sync_dibits);
    }
    anchor_note_sync(state, sync_dibits, count, ANCHOR_MEASURE_NOMINAL);
}

/*
 * Issue #1055. The NXDN48 FSW the hunt read with no recording armed: the word that acquires a transmission, or the
 * first after a lapse. NXDN48's crossing loop runs the 2400 symbol/s bands (symbol_adjust_timing_nxdn()), which slip
 * only on a crossing 7..14 twentieths into a symbol, so the hunt leaves the grid wherever it entered that dead band, up
 * to about six samples of 20 off the symbols, and the frame behind the word was read there: on a generated clean signal
 * a third of a symbol off, 51 symbol errors. The word is measured on the seam's raw history as P25's and YSF's are
 * (anchor_hunt_word_locate(), anchor_measure_hunt_word()). It is named from its second symbol and the locator leaves
 * the last named one out, so symbols 2-9 of 10 are measured: next to each of the FSW's two inner symbols (the 2nd and
 * the 9th) one crossing lies a quarter symbol late and one early, and those eight keep one of each.
 */
/* Spans the measurement runs at: 20, 30 and 40 samples a symbol (48, 72 and 96 kHz), where it was measured. The 2400
   symbol/s bands run above 10 samples a symbol (at 10 and below the 4800 symbol/s rules do, and leave the grid close),
   and a span plus its largest move fits the 64 samples a symbol's recording holds. The measurement places the grid's
   centre sample on the symbols, while the slicer averages a window whose centre lies a little later; at the spans
   between those measured the offset is a larger share of the dead zone (0.7 of a sample at 14, where a word read 2.5
   samples off was moved three and its frame read more errors than on main). */
#define ANCHOR_NXDN_MIN_SPS  20
#define ANCHOR_NXDN_MAX_SPS  40
#define ANCHOR_NXDN_SPS_STEP 10
/* Only with GFSK slicing (dsd_state::rf_mod 2), NXDN48's own. C4FM slicing (-mc) clips the samples inside a frame at
   the rails the FSW set off the grid (symbol_apply_sync_clip()), so the LICH cannot set them again, and a frame read on
   the moved grid against those rails read inner symbols as outer: a real NXDN48 capture lost a call's first FACCH1
   that way in every realization. C4FM keeps the hunt's grid. */
#define ANCHOR_NXDN_GFSK     2

/* Whether the grid reads NXDN48, sliced as GFSK, at a whole span of the 2400 symbol/s bands: a rate that only rounds to the span (a
   44.1 kHz WAV at 18 for 18.375, a radio a little off 48 kHz) keeps one span for thousands of symbols while the symbols
   drift against it, which the seam's steady-span check does not see. */
static int
anchor_nxdn_hunt_word_eligible(const dsd_opts* opts, const dsd_state* state) {
    const int sps = state->samplesPerSymbol;
    if (state->rf_mod != ANCHOR_NXDN_GFSK || sps < ANCHOR_NXDN_MIN_SPS || sps > ANCHOR_NXDN_MAX_SPS
        || sps % ANCHOR_NXDN_SPS_STEP != 0 || dsd_frame_sync_active_nxdn_variant(opts, state) != DSD_NXDN_VARIANT_48) {
        return 0;
    }
    const long rate_hz = anchor_stream_rate_hz(opts);
    return rate_hz > 0 && rate_hz == (long)sps * 2400L;
}

/* The move for an NXDN48 word sitting @p offset samples off the grid: to the nearest sample, at most the measurement's
   reach (just under half a symbol: the crossing loop's dead band leaves up to six of 20 samples, which the 48 kHz cap
   of two would take three frames to undo), none within an eighth of a symbol. Below an eighth a frame reads as well as
   on the grid (generated calls: a first frame read clean up to two samples of 20 off at every S/N tried and broke from
   three), so a move there only adds the reading's own noise, which at 8-10 dB S/N is one to two samples. */
static int
anchor_nxdn_hunt_slip(double offset, int sps) {
    if (8.0 * fabs(offset) < (double)sps) {
        return 0;
    }
    return anchor_slip_for(offset, (sps / 2) - 1);
}

void
dsd_symbol_note_nxdn_sync_anchor(const dsd_opts* opts, dsd_state* state, const char* fsw_dibits) {
    if (state == NULL || fsw_dibits == NULL) {
        return;
    }
    const dsd_symbol_anchor* existing = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    const int armed = existing != NULL && existing->armed;
    /* A word read into a recording is measured on its recorded centres, as before; named from its second symbol, which
       leaves the measurement its sample of margin before the first centre. */
    dsd_symbol_note_sync_anchor(state, fsw_dibits + 1, DSD_SYMBOL_ANCHOR_NXDN_FSW_SYMBOLS - 1);
    if (armed || opts == NULL || !anchor_nxdn_hunt_word_eligible(opts, state)) {
        return;
    }
    anchor_hunt_word word;
    double offset = 0.0;
    /* Every sample of the word's window after the stream last changed (a retune, a flush, an input change, a carrier
       boundary, a replay centre change, a gap: dsd_matched_filter_seam::raw_since_change). */
    if (!anchor_hunt_word_locate(state, DSD_SYMBOL_ANCHOR_NXDN_FSW_SYMBOLS - 1, &word)
        || word.read_back > state->matched_filter.raw_since_change
        || !anchor_measure_hunt_word(&state->matched_filter, &word, fsw_dibits + 1, &offset)) {
        return;
    }
    const int slip = anchor_nxdn_hunt_slip(offset, word.sps);
    if (slip == 0) {
        return;
    }
    dsd_symbol_anchor* anchor = anchor_queue_bound_slip(state, slip);
    if (anchor != NULL) {
        anchor->nxdn_move = slip;
        anchor->nxdn_move_state = ANCHOR_NXDN_MOVE_QUEUED;
        anchor->nxdn_stamp = anchor->slip_stamp;
    }
}

int
dsd_symbol_settle_nxdn_sync_anchor(dsd_state* state, int lich_ok) {
    dsd_symbol_anchor* anchor =
        state ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) : NULL;
    if (anchor == NULL || anchor->nxdn_move_state == ANCHOR_NXDN_MOVE_NONE) {
        return 0;
    }
    const int move_state = anchor->nxdn_move_state;
    anchor->nxdn_move_state = ANCHOR_NXDN_MOVE_NONE;
    const int stream_held = anchor_move_stamp_holds(state, &anchor->nxdn_stamp);
    if (move_state == ANCHOR_NXDN_MOVE_QUEUED) {
        /* Never taken: whatever the LICH said, the frame was not read on it, and nothing takes it now. */
        if (anchor->slip == anchor->nxdn_move && anchor->slip_bound) {
            anchor->slip = 0;
            anchor->slip_from_raw = 0;
            anchor->slip_bound = 0;
        }
        return 0;
    }
    if (!lich_ok) {
        if (stream_held) {
            /* Taken on this stream: the grid goes back where the hunt had it, at the next symbol, on the same terms as
               any raw move (dsd_symbol_anchor_take_slip()). */
            (void)anchor_queue_bound_slip(state, -anchor->nxdn_move);
        }
        return 0;
    }
    /* The LICH's eight symbols were all read on the moved grid: the move was taken at the first, on the stream it was
       measured on, and eight symbols were committed since, none of them a read an interruption or an input fallback cut
       short (those commit no samples, or zeros). */
    return move_state == ANCHOR_NXDN_MOVE_TAKEN && stream_held && !state->input_fallback_pending
           && state->symbol_clock - anchor->nxdn_taken_clock == (uint64_t)DSD_SYMBOL_ANCHOR_NXDN_LICH_SYMBOLS
           && state->symbol_history != NULL && state->symbol_history_count >= DSD_SYMBOL_ANCHOR_NXDN_LICH_SYMBOLS;
}

void
dsd_symbol_mark_p25p1_sync_anchor(const dsd_state* state, int count, dsd_matched_filter_seam_mark* out) {
    if (out == NULL) {
        return;
    }
    out->valid = 0U;
    if (state == NULL || count <= 0 || count > DSD_SYMBOL_ANCHOR_MAX_SYMS) {
        return;
    }
    const dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    anchor_hunt_word word;
    if ((anchor != NULL && anchor->armed) || !anchor_hunt_word_locate(state, count, &word)) {
        return;
    }
    out->symbol_clock = state->symbol_clock;
    out->raw_head = state->matched_filter.raw_head;
    out->raw_count = state->matched_filter.raw_count;
    out->last_back = word.last_back;
    out->sps = word.sps;
    out->valid = 1U;
}

/*
 * The marked word, behind every sample the seam took since the mark. The write index's move is that count while it is
 * under the ring's size: a symbol takes at most its span and the slip cap (the crossing loop's one sample, or a queued
 * move, never both: anchor_slip_cap()) and a filter switching on its group delay more, and the frame being read on the stream the word was accepted on makes no other
 * switch. The count held then grew by the same, short of the ring's size: a seam forgotten since (a stream flush)
 * holds fewer, and the word is gone with it.
 */
static int
anchor_hunt_word_find_marked(const dsd_state* state, const dsd_matched_filter_seam_mark* mark, int count,
                             anchor_hunt_word* out) {
    const dsd_matched_filter_seam* seam = &state->matched_filter;
    if (!mark->valid || mark->sps != state->samplesPerSymbol || state->symbol_clock < mark->symbol_clock) {
        return 0;
    }
    anchor_hunt_word then;
    anchor_hunt_word_place(mark->sps, mark->last_back, count, &then);
    const uint64_t symbols = state->symbol_clock - mark->symbol_clock;
    const uint64_t most = (uint64_t)then.read_back + (uint64_t)seam->delay;
    if (symbols > (uint64_t)DSD_MATCHED_FILTER_HISTORY
        || most + (symbols * (uint64_t)(mark->sps + anchor_slip_cap(mark->sps, anchor_stream_symbol_rate_hz(state))))
               >= (uint64_t)DSD_MATCHED_FILTER_HISTORY) {
        return 0;
    }
    const int taken = (seam->raw_head - mark->raw_head + DSD_MATCHED_FILTER_HISTORY) % DSD_MATCHED_FILTER_HISTORY;
    const int held =
        mark->raw_count + taken < DSD_MATCHED_FILTER_HISTORY ? mark->raw_count + taken : DSD_MATCHED_FILTER_HISTORY;
    anchor_hunt_word_place(mark->sps, mark->last_back + taken, count, out);
    return seam->raw_count == held && out->read_back <= seam->raw_count;
}

int
dsd_symbol_note_p25p1_marked_sync_anchor(dsd_state* state, const dsd_matched_filter_seam_mark* mark,
                                         const char* sync_dibits, int count) {
    if (state == NULL || mark == NULL || sync_dibits == NULL || count <= 0 || count > DSD_SYMBOL_ANCHOR_MAX_SYMS) {
        return 0;
    }
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    if (anchor != NULL && anchor->armed) {
        return 0;
    }
    anchor_hunt_word word;
    const int measured =
        anchor_hunt_word_find_marked(state, mark, count, &word) && anchor_note_hunt_word(state, &word, sync_dibits);
    /* As for an exact word read with no recording armed (anchor_note_sync()): the grid is the hunt's, placed by no
       recorded word, and a YSF raw measurement's mark is gone with the frame it placed. */
    anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    if (anchor != NULL) {
        anchor->placed = 0;
        anchor->raw_mark = 0;
        anchor->unwalk_bound = 0;
    }
    return measured;
}
