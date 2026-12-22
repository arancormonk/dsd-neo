// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * YSF symbols read at their own sub-sample instant, following the symbol clock's drift (issue #1035), through
 * getSymbol(), the YSF matched filter and the hunt's crossing loop. The grid moves in whole samples and its C4FM window
 * reads half a sample after its centre; behind the matched filter (RRC 0.2) a symbol read a sample off the eye takes
 * about a third of a level from its neighbours. Once a held word's measurement places an instant, the frame behind it
 * and the held hunt for the next word are read there too (dsd_state::symbol_instant), and a decision-directed loop
 * follows the drift inside the frame.
 *
 * The stream is generated: root-raised-cosine 4FSK (roll-off 0.2) at 48 kHz, frames of 480 symbols end to end as on a
 * continuous carrier, their symbols a fraction of a sample off the sample grid, on a transmitter clock @p g_ppm off
 * ours. The test plays the frame sync's and ysf.c's parts: it accepts each word once the grid has read its last symbol
 * (dsd_symbol_ysf_note_accept(), exact unless a case says otherwise), names it to the anchor from its second symbol
 * (dsd_symbol_note_walked_sync_anchor()), reads the frame with have_sync set, and arms the recording of the next word
 * (dsd_symbol_arm_hunt_sync_anchor()). The rails stand still (no warm start runs here) with thresholds at +-1875 about
 * 0, so a reading at the instant comes back as 1000 a dibit level.
 */

#include <assert.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/exitflag.h>
#include <math.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "dsd-neo/core/frontend_types.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_ext.h"
#include "dsd-neo/core/state_fwd.h"
#include "frame_sync_state_buffers.h"
#include "symbol_anchor_internal.h"
#include "symbol_test_support.h"
#include "test_env.h"
#include "test_support.h"

#define TEST_PI      3.14159265358979323846
#define SPS          10
#define FRAME        480
#define SYNC         20
#define FRAMES       8
#define LEAD_SYMBOLS 40
#define MAX_SYMBOLS  (LEAD_SYMBOLS + (FRAMES * FRAME) + 16 + 32) /* 32: room for a late word (g_gap_symbols) */
#define MAX_SAMPLES  (MAX_SYMBOLS * SPS)
#define PULSE_REACH  12     /* symbols either side a pulse is summed over */
#define LEVEL        1000.0 /* one level unit, in WAV counts */
#define MAPPED_LEVEL 1000.0 /* one level unit of a reading at the instant, on the thresholds open_decoder() sets */
/* The first frame read at an instant: frame 0's word acquires (no recording), frame 1's is read into a recording on
   the grid the crossing loop left (not held), and frame 2's is the first a held hunt reads. */
#define FIRST_HELD   2

static uint64_t g_rng = 0x9E3779B97F4A7C15ULL;

static int
random_dibit(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (int)(g_rng >> 62);
}

static double
level_for_dibit(int dibit) {
    static const double levels[4] = {1.0, 3.0, -1.0, -3.0};
    return levels[dibit & 3];
}

/* The root-raised-cosine pulse of roll-off 0.2, t in symbols. */
static double
rrc_pulse(double t) {
    const double a = 0.2;
    if (fabs(t) < 1e-9) {
        return 1.0 - a + (4.0 * a / TEST_PI);
    }
    const double edge = 1.0 / (4.0 * a);
    if (fabs(fabs(t) - edge) < 1e-9) {
        return (a / sqrt(2.0))
               * (((1.0 + (2.0 / TEST_PI)) * sin(TEST_PI / (4.0 * a)))
                  + ((1.0 - (2.0 / TEST_PI)) * cos(TEST_PI / (4.0 * a))));
    }
    const double num = sin(TEST_PI * t * (1.0 - a)) + (4.0 * a * t * cos(TEST_PI * t * (1.0 + a)));
    return num / (TEST_PI * t * (1.0 - ((4.0 * a * t) * (4.0 * a * t))));
}

typedef struct {
    int dibits[MAX_SYMBOLS];
    int symbol_count;
    int frame_start[FRAMES];
    double start; /* where the first symbol's centre sits, in samples */
    short samples[MAX_SAMPLES];
    int sample_count;
} stream;

/* The transmitter's symbol clock against ours, in ppm (+: its symbols come later and later). */
static double g_ppm = 0.0;
/* With g_gap_on, g_gap_symbols of random symbols come before frame g_gap_frame (a word that arrives late). */
static int g_gap_on = 0;
static int g_gap_frame = 0;
static int g_gap_symbols = 0;
/* With g_jump_on, the transmitter's symbols jump by g_jump samples from frame g_jump_frame on (a step in its clock). */
static int g_jump_on = 0;
static double g_jump = 0.0;
static int g_jump_frame = 0;

static void
build_stream(double start, double polarity, stream* s) {
    s->symbol_count = 0;
    for (int k = 0; k < LEAD_SYMBOLS; k++) {
        s->dibits[s->symbol_count++] = random_dibit();
    }
    for (int f = 0; f < FRAMES; f++) {
        assert(!g_gap_on || g_gap_symbols <= 32);
        for (int k = 0; g_gap_on && f == g_gap_frame && k < g_gap_symbols; k++) {
            s->dibits[s->symbol_count++] = random_dibit();
        }
        s->frame_start[f] = s->symbol_count;
        for (int k = 0; k < FRAME; k++) {
            s->dibits[s->symbol_count++] = k < SYNC ? FUSION_SYNC_DIBITS[k] - '0' : random_dibit();
        }
    }
    for (int k = 0; k < 16; k++) {
        s->dibits[s->symbol_count++] = random_dibit();
    }
    s->start = start;
    s->sample_count = s->symbol_count * SPS;
    const double period = SPS * (1.0 + (g_ppm * 1e-6));
    const int jump_at = g_jump_on ? s->frame_start[g_jump_frame] : MAX_SYMBOLS;
    for (int n = 0; n < s->sample_count; n++) {
        const double sym = ((double)n - start) / period;
        const int lo = (int)floor(sym) - PULSE_REACH;
        double v = 0.0;
        for (int k = lo < 0 ? 0 : lo; k <= lo + (2 * PULSE_REACH) && k < s->symbol_count; k++) {
            const double t = sym - (double)k - (k >= jump_at ? g_jump / period : 0.0);
            v += level_for_dibit(s->dibits[k]) * rrc_pulse(t);
        }
        s->samples[n] = (short)lrint(polarity * LEVEL * v);
    }
}

static int
write_wav(const stream* s, char* out_path, size_t out_path_size) {
    int fd = dsd_test_mkstemp(out_path, out_path_size, "dsdneo_ysf_subsample");
    if (fd < 0) {
        return -1;
    }
    dsd_close(fd);
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    info.samplerate = 48000;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    SNDFILE* wav = sf_open(out_path, SFM_WRITE, &info);
    if (wav == NULL) {
        (void)remove(out_path);
        return -1;
    }
    const int ok = sf_write_short(wav, s->samples, s->sample_count) == s->sample_count;
    sf_close(wav);
    if (!ok) {
        (void)remove(out_path);
        return -1;
    }
    return 0;
}

/* The datascope's call line (dsd_dibit.c), which nothing here prints. */
int
dsd_call_state_get(const dsd_state* state, uint8_t slot, dsd_call_snapshot* out) {
    (void)state;
    (void)slot;
    (void)out;
    return -1;
}

/* A decoder on the heap, where dsd_opts and dsd_state belong. */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
} decoder;

static decoder
decoder_open(const char* wav_path) {
    decoder d;
    d.opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    d.state = (dsd_state*)calloc(1, sizeof(dsd_state));
    assert(d.opts != NULL && d.state != NULL);
    dsd_opts* opts = d.opts;
    dsd_state* state = d.state;
    opts->audio_in_file_info = (SF_INFO*)calloc(1, sizeof(*opts->audio_in_file_info));
    assert(opts->audio_in_file_info != NULL);
    opts->audio_in_file = sf_open(wav_path, SFM_READ, opts->audio_in_file_info);
    assert(opts->audio_in_file != NULL);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->audio_out_type = 1;
    opts->input_volume_multiplier = 1;
    opts->wav_sample_rate = 48000;
    opts->use_cosine_filter = 1; /* the YSF matched filter, RRC 0.2: the stream through it is Nyquist */
    opts->frame_ysf = 1;         /* -fy: YSF's word alone is hunted */
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", wav_path);
    state->rf_mod = 0;
    state->center = 0.0f;
    state->umid = (float)(1.875 * MAPPED_LEVEL);
    state->lmid = (float)(-1.875 * MAPPED_LEVEL);
    state->min = -1e6f; /* the synced clip and the crossing loop's rails must not touch anything */
    state->max = 1e6f;
    state->maxref = 1e6f;
    state->minref = -1e6f;
    state->synctype = DSD_SYNC_NONE;
    state->lastsynctype = DSD_SYNC_NONE;
    state->jitter = -1;
    dsd_state_set_symbol_timing(state, SPS, (SPS - 1) / 2, 4800);
    /* The symbol history the warm start fits and the dibit reader's buffers, at the sizes initState() gives them. */
    assert(init_state_buffers(state));
    opts->msize = 1024;
    opts->ssize = 128;
    exitflag = 0;
    return d;
}

static void
decoder_close(decoder* d) {
    free_state_buffers(d->state);
    dsd_state_ext_free_all(d->state);
    if (d->opts->audio_in_file != NULL) {
        sf_close(d->opts->audio_in_file);
    }
    free(d->opts->audio_in_file_info);
    free(d->opts);
    free(d->state);
    d->opts = NULL;
    d->state = NULL;
}

/* What the run read for each sent symbol: the window's reading getSymbol() returned, the reading at the instant (when
   instant[k]) and the sample count consumed after it. */
typedef struct {
    double window[MAX_SYMBOLS];
    double at_instant[MAX_SYMBOLS];
    int instant[MAX_SYMBOLS];
    int read[MAX_SYMBOLS];
    long consumed[MAX_SYMBOLS];
    int dibit[MAX_SYMBOLS];      /* the dibit the reader decided (read_dibit()) */
    double capture[MAX_SYMBOLS]; /* the amplitude its symbol capture (-c) recorded, when the run keeps one */
    /* The symbol history at the run's end, and the rails after each frame's warm start (center, umid, lmid, max, min,
       maxref, minref). */
    float history[DSD_SYMBOL_HISTORY_SIZE];
    int history_head;
    int history_count;
    float rails[FRAMES][7];
} readout;

/* One symbol; returns the index of the sent symbol whose centre the grid's decision centre is nearest (on the
   transmitter's clock): symbolCenter samples into the span, counted back from the last sample taken, and the matched
   filter's group delay before that. */
static int
read_symbol(decoder* d, const stream* s, int have_sync, readout* out) {
    const float value = getSymbol(d->opts, d->state, have_sync);
    assert(exitflag == 0);
    const long consumed = (long)sf_seek(d->opts->audio_in_file, 0, SEEK_CUR);
    const double centre =
        (double)(consumed - d->state->samplesPerSymbol + d->state->symbolCenter - d->state->matched_filter.delay);
    const double period = SPS * (1.0 + (g_ppm * 1e-6));
    int k = (int)lround((centre - s->start) / period);
    if (g_jump_on && k >= s->frame_start[g_jump_frame]) {
        k = (int)lround((centre - s->start - g_jump) / period);
    }
    if (out != NULL && k >= 0 && k < MAX_SYMBOLS) {
        out->window[k] = (double)value;
        out->instant[k] = d->state->symbol_instant_live != 0U;
        out->at_instant[k] = (double)d->state->symbol_instant;
        out->read[k] = 1;
        out->consumed[k] = consumed;
    }
    return k;
}

/* One frame symbol through the real dibit reader (get_dibit_and_analog_signal(): getSymbol(), then digitize() on the
   value the frame is decided on), as ysf.c reads its payload; bookkept as read_symbol() does, with the dibit. */
static int
read_dibit(decoder* d, const stream* s, readout* out) {
    const int dibit = get_dibit_and_analog_signal(d->opts, d->state, NULL);
    assert(exitflag == 0);
    /* What the level ring (sbuf) took: the entry before the one use_symbol() moved on to. */
    const int ssize = d->opts->ssize;
    const float ring = d->state->sbuf[(d->state->sidx + ssize - 1) % ssize];
    double captured = 0.0;
    if (d->opts->symbol_out_f != NULL) {
        unsigned char record[10];
        assert(fflush(d->opts->symbol_out_f) == 0 && fseek(d->opts->symbol_out_f, -10L, SEEK_END) == 0);
        assert(fread(record, 1, sizeof(record), d->opts->symbol_out_f) == sizeof(record));
        const uint32_t raw = (uint32_t)record[6] | ((uint32_t)record[7] << 8) | ((uint32_t)record[8] << 16)
                             | ((uint32_t)record[9] << 24);
        float amplitude = 0.0f;
        DSD_MEMCPY(&amplitude, &raw, sizeof(amplitude));
        captured = (double)amplitude;
        assert(fseek(d->opts->symbol_out_f, 0L, SEEK_END) == 0);
    }
    const long consumed = (long)sf_seek(d->opts->audio_in_file, 0, SEEK_CUR);
    const double centre =
        (double)(consumed - d->state->samplesPerSymbol + d->state->symbolCenter - d->state->matched_filter.delay);
    const double period = SPS * (1.0 + (g_ppm * 1e-6));
    const int k = (int)lround((centre - s->start) / period);
    if (out != NULL && k >= 0 && k < MAX_SYMBOLS) {
        out->instant[k] = d->state->symbol_instant_live != 0U;
        out->at_instant[k] = (double)d->state->symbol_instant;
        out->read[k] = 1;
        out->consumed[k] = consumed;
        out->dibit[k] = dibit;
        out->window[k] = (double)ring;
        out->capture[k] = captured;
    }
    return k;
}

/* How the test treats frame @p f's word. */
typedef enum {
    WORD_EXACT,    /* accepted exactly, as frame_sync_try_ysf() does */
    WORD_TOLERANT, /* accepted through the #1056 tolerant match */
    WORD_MISSING,  /* never named: the hunt reads on past it */
    WORD_INVERTED, /* named with the other polarity's dibits: its level fit has a negative gain */
} word_kind;

/* Reads the hunt up to frame @p f's word, names it as the frame sync and ysf.c do, and returns the index of its last
   symbol. */
static int
read_to_word(decoder* d, const stream* s, int f, int k, int synctype, word_kind kind, readout* out) {
    const int word_end = s->frame_start[f] + SYNC - 1;
    while (k < word_end) {
        k = read_symbol(d, s, 0, out);
    }
    assert(k == word_end);
    if (kind == WORD_MISSING) {
        return k;
    }
    d->state->synctype = synctype;
    d->state->lastsynctype = synctype;
    dsd_symbol_ysf_note_accept(d->state, kind == WORD_TOLERANT);
    const int inverted = (synctype == DSD_SYNC_YSF_NEG) != (kind == WORD_INVERTED);
    const char* word = inverted ? INV_FUSION_SYNC_DIBITS : FUSION_SYNC_DIBITS;
    dsd_symbol_note_walked_sync_anchor(d->state, word + 1, SYNC - 1);
    return k;
}

/* What happens to the grid at one symbol of frame 3 (run_stream()). */
typedef enum {
    DISTURB_NONE,
    DISTURB_GFSK,       /* the symbol is read as GFSK */
    DISTURB_SPAN,       /* a span of 11, as a fractional rate alternates */
    DISTURB_CARRIER,    /* a carrier change */
    DISTURB_STREAM,     /* a stream flush moves the symbol clock's epoch */
    DISTURB_PCM_INPUT,  /* the PCM input reopens (a TCP reconnect) while the symbol is read */
    DISTURB_RATE,       /* from this symbol on, the PCM input says 48,006 Hz: no whole multiple of 4800 */
    DISTURB_CENTRE,     /* the slicer's centre nudge moves the centre a sample */
    DISTURB_TERMINATOR, /* the frame before verified as a terminator (dsd_symbol_end_ysf_transmission()) */
} disturbance;

typedef struct {
    int synctype;
    disturbance disturb;
    int at; /* the symbol of frame 3 disturbed, counted from its first (SYNC: the look-ahead) */
    word_kind kinds[FRAMES];
    int centre_return; /* the centre moves a sample and back while frame 4's word is recorded */
    int no_arm_after;  /* frame 3 arms no recording at its end: the hunt after it is the crossing loop's */
    int epoch_in_word; /* the stream's epoch moves early in frame 4's recorded hunt, which then refills */
    int refill_reads;  /* frame 3's tracker gets its read window back before frame 4's word is named */
    int centre;        /* the grid's sampling centre, 0 for the span's own ((SPS - 1) / 2) */
    int wrap;          /* the symbol counter starts so that frame 4's reads cross its wrap */
    int phase_on;      /* the tracker's offset is set to phase samples before frame 4's symbol 100 */
    double phase;
    int bound_after;       /* out: the tracker was bound two symbols after the disturbed one */
    int instant_at;        /* out: the disturbed symbol was read at the instant */
    int warm_start;        /* each word warms the slicer as the frame sync does (the real fit, rails and clip) */
    int real_reader;       /* frame symbols through the dibit reader (read_dibit()), with a symbol capture kept */
    double offset[FRAMES]; /* out: each word's instant (its level fit), samples after its centres */
    int slip[FRAMES];      /* out: and the whole-sample move queued with it */
} run_case;

static void
apply_disturbance(decoder* d, disturbance disturb) {
    switch (disturb) {
        case DISTURB_GFSK: d->state->rf_mod = 2; break;
        case DISTURB_SPAN: dsd_state_set_symbol_span(d->state, SPS + 1, (SPS - 1) / 2); break;
        case DISTURB_CARRIER: d->state->carrier_seq++; break;
        case DISTURB_STREAM: d->state->symbol_clock_epoch++; break;
        case DISTURB_PCM_INPUT: d->opts->pcm_input_generation++; break;
        case DISTURB_RATE: d->opts->wav_sample_rate = 48006; break;
        case DISTURB_CENTRE: dsd_state_set_symbol_center(d->state, ((SPS - 1) / 2) + 1); break;
        case DISTURB_TERMINATOR: dsd_symbol_end_ysf_transmission(d->state); break;
        case DISTURB_NONE:
        default: break;
    }
}

/* The decoder over the stream, frame after frame, as the frame sync and ysf.c drive it. */
static void
run_stream(const stream* s, const char* wav_path, run_case* c, readout* out) {
    decoder d = decoder_open(wav_path);
    DSD_MEMSET(out, 0, sizeof(*out));
    if (c->centre != 0) {
        dsd_state_set_symbol_center(d.state, c->centre);
    }
    if (c->wrap) {
        d.state->symbolcnt = UINT32_MAX - 2100U;
    }
    const int centre = c->centre != 0 ? c->centre : (SPS - 1) / 2;
    char capture_path[DSD_TEST_PATH_MAX];
    capture_path[0] = '\0';
    if (c->real_reader) {
        /* A project temp file (tmpfile() can fail on Windows, in the drive root). */
        const int fd = dsd_test_mkstemp(capture_path, sizeof(capture_path), "dsdneo_ysf_subsample_capture");
        assert(fd >= 0);
        d.opts->symbol_out_f = dsd_test_fdopen(fd, "w+b");
        assert(d.opts->symbol_out_f != NULL);
    }
    int k = -1;
    for (int f = 0; f < FRAMES; f++) {
        if (f == 4 && (c->centre_return || c->epoch_in_word)) {
            /* Two hunt symbols into the recording: the centre one sample later (back four symbols on, before the
               word), or the stream's epoch moved. */
            for (int n = 0; n < 6; n++) {
                if (n == 2 && c->centre_return) {
                    dsd_state_set_symbol_center(d.state, centre + 1);
                } else if (n == 5 && c->centre_return) {
                    dsd_state_set_symbol_center(d.state, centre);
                } else if (n == 2) {
                    d.state->symbol_clock_epoch++;
                }
                k = read_symbol(&d, s, 0, out);
            }
        }
        k = read_to_word(&d, s, f, k, c->synctype, c->kinds[f], out);
        if (f == 4 && c->refill_reads) {
            dsd_symbol_anchor_test_ysf_refill(d.state);
        }
        if (c->warm_start && c->kinds[f] != WORD_MISSING) {
            const char* word = c->synctype == DSD_SYNC_YSF_NEG ? INV_FUSION_SYNC_DIBITS : FUSION_SYNC_DIBITS;
            (void)dsd_sync_warm_start_thresholds_from_dibits(d.opts, d.state, word, SYNC);
            const dsd_state* st = d.state;
            const float rails[7] = {st->center, st->umid, st->lmid, st->max, st->min, st->maxref, st->minref};
            DSD_MEMCPY(out->rails[f], rails, sizeof(rails));
        }
        if (c->kinds[f] == WORD_MISSING) {
            /* The hunt goes on through the frame, held until its recording lapses. */
            for (int m = SYNC; m < FRAME; m++) {
                k = read_symbol(&d, s, 0, out);
            }
            continue;
        }
        for (int m = SYNC; m < FRAME; m++) {
            if (f == 3 && m == c->at && c->disturb != DISTURB_NONE) {
                apply_disturbance(&d, c->disturb);
                k = read_symbol(&d, s, 1, out);
                c->instant_at = d.state->symbol_instant_live != 0U;
                d.state->rf_mod = 0;
                dsd_state_set_symbol_timing(d.state, SPS, centre, 4800);
                continue;
            }
            if (f == 4 && m == 100 && c->phase_on) {
                dsd_symbol_anchor_test_ysf_set_phase(d.state, c->phase);
            }
            k = c->real_reader ? read_dibit(&d, s, out) : read_symbol(&d, s, 1, out);
            if (f == 3 && m == c->at) {
                c->instant_at = d.state->symbol_instant_live != 0U;
            }
            if (m == SYNC) {
                (void)dsd_symbol_anchor_test_ysf_measurement(d.state, &c->offset[f], &c->slip[f]);
            }
            if (f == 3 && m == c->at + 2) {
                c->bound_after = dsd_symbol_anchor_test_ysf_bound(d.state);
            }
        }
        if (!(f == 3 && c->no_arm_after)) {
            dsd_symbol_arm_hunt_sync_anchor(d.state);
        }
    }
    if (d.opts->symbol_out_f != NULL) {
        fclose(d.opts->symbol_out_f);
        d.opts->symbol_out_f = NULL;
        assert(remove(capture_path) == 0);
    }
    DSD_MEMCPY(out->history, d.state->symbol_history, sizeof(out->history));
    out->history_head = d.state->symbol_history_head;
    out->history_count = d.state->symbol_history_count;
    decoder_close(&d);
}

static run_case
plain_case(int synctype) {
    run_case c;
    DSD_MEMSET(&c, 0, sizeof(c));
    c.synctype = synctype;
    c.at = 100;
    for (int f = 0; f < FRAMES; f++) {
        c.kinds[f] = WORD_EXACT;
    }
    return c;
}

/* How far the readings at the instant over sent symbols [from, to) lie from their levels, in levels, once a
   least-squares gain scales them (@p out_gain, which the word's own level fit makes about 1): the largest distance and
   the rms. Every one of them must have been read at the instant. */
static void
instant_error(const stream* s, const readout* r, int from, int to, double polarity, double* worst, double* rms,
              double* out_gain) {
    double vl = 0.0;
    double ll = 0.0;
    for (int k = from; k < to; k++) {
        assert(r->read[k] && r->instant[k]);
        const double l = polarity * level_for_dibit(s->dibits[k]);
        vl += (r->at_instant[k] / MAPPED_LEVEL) * l;
        ll += l * l;
    }
    const double gain = vl / ll;
    double sum = 0.0;
    *worst = 0.0;
    for (int k = from; k < to; k++) {
        const double e = (r->at_instant[k] / MAPPED_LEVEL / gain) - (polarity * level_for_dibit(s->dibits[k]));
        sum += e * e;
        *worst = fmax(*worst, fabs(e));
    }
    *rms = sqrt(sum / (double)(to - from));
    *out_gain = gain;
}

/* The frames a held word placed: every symbol from the look-ahead (the frame's first, read before the queued move) to
   the next word's last, the held hunt's included, is read at the instant, within @p bound of a level of its own and
   @p bound_rms rms (the matched filter's tails leave about 0.04). The frames before the first held word read no
   instant. */
static void
check_frames(const stream* s, const readout* r, double polarity, double bound, double bound_rms, const char* what) {
    for (int k = 0; k < s->frame_start[FIRST_HELD] + SYNC; k++) {
        assert(!r->instant[k]);
    }
    for (int f = FIRST_HELD; f < FRAMES; f++) {
        const int first = s->frame_start[f] + SYNC;
        const int end = s->frame_start[f] + FRAME + (f + 1 < FRAMES ? SYNC : 0);
        double worst = 0.0;
        double rms = 0.0;
        double gain = 0.0;
        instant_error(s, r, first, end, polarity, &worst, &rms, &gain);
        DSD_FPRINTF(stderr, "%s frame %d: worst %.3f rms %.3f gain %.3f\n", what, f, worst, rms, gain);
        assert(worst <= bound && rms <= bound_rms && fabs(gain - 1.0) <= 0.05);
    }
}

/* Sub-sample phases on matched clocks, either polarity: within 0.15 of a level, 0.06 rms. Read with the window the
   same stream puts symbols up to a level off at these phases. */
static void
check_phases(void) {
    static const double k_starts[] = {4.0, 4.25, 4.4, 4.5, 4.65, 4.85};
    static stream s;
    static readout r;
    for (size_t i = 0; i < sizeof(k_starts) / sizeof(k_starts[0]); i++) {
        for (int p = 0; p < 2; p++) {
            const double polarity = p == 0 ? 1.0 : -1.0;
            build_stream(k_starts[i] + (0.1 * p), polarity, &s);
            char wav_path[DSD_TEST_PATH_MAX];
            assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
            run_case c = plain_case(polarity < 0.0 ? DSD_SYNC_YSF_NEG : DSD_SYNC_YSF_POS);
            run_stream(&s, wav_path, &c, &r);
            char what[64];
            DSD_SNPRINTF(what, sizeof(what), "start %.2f polarity %+.0f", k_starts[i] + (0.1 * p), polarity);
            check_frames(&s, &r, polarity, 0.15, 0.06, what);
            remove(wav_path);
        }
    }
}

/* The transmitter's clock 100 ppm off ours either way: the symbols drift half a sample a frame off any fixed instant.
   The loop follows them, so every frame still reads within 0.3 of a level, 0.085 rms (measured: 0.25 and 0.07 at
   most). Read at the word's instant all frame long (no loop), the frames reach 0.34 to 0.51 and 0.10 to 0.12 rms. */
static void
check_drift(double ppm) {
    static stream s;
    static readout r;
    g_ppm = ppm;
    build_stream(4.3, 1.0, &s);
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
    run_case c = plain_case(DSD_SYNC_YSF_POS);
    run_stream(&s, wav_path, &c, &r);
    char what[64];
    DSD_SNPRINTF(what, sizeof(what), "%+.0f ppm", ppm);
    check_frames(&s, &r, 1.0, 0.3, 0.085, what);
    g_ppm = 0.0;
    remove(wav_path);
}

/* The transmitter's symbols step between frames 3 and 4 (at the span's own centre, and at centre 1, where a word
   placed early has its look-ahead read across the span before it): the held word after the step asks for a move of one or two
   samples (the cap at 48 kHz), its instant up to most of a sample from the move. The look-ahead is read at the word's
   own offset, the symbols after it at what the move leaves, all within the phase bound. A step whose crossing reading
   the cap cuts (here -2.5, a word -3.1 samples off) places no instant (the trust rule): frame 4 reads none, and
   frame 5's word, the grid moved, places its own. */
static void
check_moves_at(int centre) {
    static const double k_jumps[] = {2.1, -1.7, 1.25, -1.2, -2.5};
    static const int k_moves[] = {2, -2, 1, -1, 0};
    static stream s;
    static readout r;
    int negative = 0; /* look-aheads read before the span's first sample (a negative span index) */
    for (size_t j = 0; j < sizeof(k_jumps) / sizeof(k_jumps[0]); j++) {
        g_jump_on = 1;
        g_jump = k_jumps[j];
        g_jump_frame = 4;
        g_rng = 0x2545F4914F6CDD1DULL; /* the same payload for every step */
        build_stream(4.4, 1.0, &s);
        char wav_path[DSD_TEST_PATH_MAX];
        assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
        run_case c = plain_case(DSD_SYNC_YSF_POS);
        c.centre = centre;
        run_stream(&s, wav_path, &c, &r);
        const int ahead = s.frame_start[4] + SYNC;
        DSD_FPRINTF(stderr, "centre %d step %+.2f: frame 4's word at %+.3f, move %d, look-ahead at the instant %d\n",
                    centre, k_jumps[j], c.offset[4], c.slip[4], r.instant[ahead]);
        negative += r.instant[ahead] && (double)centre + c.offset[4] < 0.0;
        if (centre != (SPS - 1) / 2) {
            /* Another centre lands the word elsewhere against the grid: only that each move it places reads. */
        } else if (k_moves[j] == 0) {
            for (int k = ahead; k < ahead + FRAME - SYNC; k++) {
                assert(!r.instant[k]);
            }
        } else {
            assert(c.slip[4] == k_moves[j]);
            assert(fabs(c.offset[4] - (double)c.slip[4]) > 0.1);
        }
        /* Each step the trust rule accepts binds at its look-ahead (at either centre, the same moves). */
        assert(r.instant[ahead] == (k_moves[j] != 0));
        char what[64];
        DSD_SNPRINTF(what, sizeof(what), "step %+.2f", k_jumps[j]);
        /* Frame 3's hunt reads the step's first symbols on the old instant, which the step moved: frames 4 on. */
        for (int f = k_moves[j] != 0 ? 4 : 5; f < FRAMES; f++) {
            const int first = s.frame_start[f] + SYNC;
            const int end = s.frame_start[f] + FRAME;
            double worst = 0.0;
            double rms = 0.0;
            double gain = 0.0;
            instant_error(&s, &r, first, end, 1.0, &worst, &rms, &gain);
            DSD_FPRINTF(stderr, "%s frame %d: worst %.3f rms %.3f gain %.3f\n", what, f, worst, rms, gain);
            assert(worst <= 0.15 && rms <= 0.06 && fabs(gain - 1.0) <= 0.05);
        }
        remove(wav_path);
    }
    g_jump_on = 0;
    g_jump = 0.0;
    /* At centre 1 a word placed more than a sample early is read from the span before it. */
    assert(centre != 1 || negative > 0);
}

/* The instant changes only the YSF decision. Each word warms the slicer from the symbol history as the frame sync does,
   so the rails and the sync clip are real, and the frames go through the dibit reader with a symbol capture kept; a
   twin run with the instant off (dsd_symbol_test_set_instant_off()) must read the same window values (getSymbol()'s in
   the hunt, the level ring's and the capture's amplitude in the frames), consume the same samples (the grid's moves),
   leave the same symbol history and warm
   the slicer to the same rails after every word, a word partly read at the instant included. */
static void
check_state_isolation(void) {
    static stream s;
    static readout on;
    static readout off;
    for (int way = 0; way < 2; way++) {
        /* Way 1: frame 5's word comes ten symbols late, so frame 4's tracker reads its 480th symbol halfway through
           the word, which the warm start then fits read partly at the instant. */
        g_ppm = 60.0;
        g_gap_on = way == 1;
        g_gap_frame = 5;
        g_gap_symbols = 10;
        build_stream(4.5, 1.0, &s);
        g_ppm = 0.0;
        g_gap_on = 0;
        char wav_path[DSD_TEST_PATH_MAX];
        assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
        run_case c = plain_case(DSD_SYNC_YSF_POS);
        c.warm_start = 1;
        c.real_reader = 1;
        run_case twin = c;
        run_stream(&s, wav_path, &c, &on);
        dsd_symbol_test_set_instant_off(1);
        run_stream(&s, wav_path, &twin, &off);
        dsd_symbol_test_set_instant_off(0);

        int compared = 0;
        int instant = 0;
        for (int n = 0; n < MAX_SYMBOLS; n++) {
            assert(on.read[n] == off.read[n]);
            if (on.read[n]) {
                assert(!off.instant[n]);
                assert(on.consumed[n] == off.consumed[n]);
                assert(fabs(on.window[n] - off.window[n]) <= 1e-6 * fmax(1.0, fabs(on.window[n])));
                assert(fabs(on.capture[n] - off.capture[n]) <= 1e-6 * fmax(1.0, fabs(on.capture[n])));
                compared++;
                instant += on.instant[n];
            }
        }
        assert(on.history_head == off.history_head && on.history_count == off.history_count);
        for (int n = 0; n < DSD_SYMBOL_HISTORY_SIZE; n++) {
            assert(fabs((double)on.history[n] - (double)off.history[n])
                   <= 1e-6 * fmax(1.0, fabs((double)on.history[n])));
        }
        for (int f = 0; f < FRAMES; f++) {
            for (int r = 0; r < 7; r++) {
                assert(fabs((double)on.rails[f][r] - (double)off.rails[f][r])
                       <= 1e-6 * fmax(1.0, fabs((double)on.rails[f][r])));
            }
        }
        DSD_FPRINTF(stderr, "state isolation %d: %d symbols alike, %d of them read at the instant; rails %.1f..%.1f\n",
                    way, compared, instant, (double)on.rails[FRAMES - 1][4], (double)on.rails[FRAMES - 1][3]);
        assert(instant > 5 * FRAME);
        int word = 0;
        for (int n = s.frame_start[5]; n < s.frame_start[5] + SYNC; n++) {
            word += on.instant[n];
        }
        assert(way == 0 ? word == SYNC : (word > 0 && word < SYNC));
        remove(wav_path);
        assert(on.rails[FRAMES - 1][3] < 1e5f && on.rails[FRAMES - 1][3] > 0.0f);
    }
}

/* The dibit level a value slices to on the thresholds digitize() cuts at (slice_dibit_from_symbol_regions()). */
static int
threshold_slice(const dsd_state* state, double v) {
    if (v > (double)state->center) {
        return v > (double)state->umid ? 3 : 1;
    }
    return v < (double)state->lmid ? -3 : -1;
}

/* The map onto the slicer's thresholds holds on thresholds that are not symmetric about their centre (as the engine's
   cache can leave them, and a DC offset makes them): every reading at the instant slices on them to the level sent,
   and stands at the level's own place on its side's scale (0 at the centre, 1.875 levels at the inner/outer
   threshold), within 0.2 of a level. Thresholds out of order (the inner/outer one below the centre) map nothing. */
static void
check_asymmetric_thresholds(void) {
    static stream s;
    static readout r;
    build_stream(4.4, 1.0, &s);
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
    for (int way = 0; way < 2; way++) {
        decoder d = decoder_open(wav_path);
        d.state->center = 150.0f;
        d.state->umid = way == 0 ? 2100.0f : 100.0f;
        d.state->lmid = -1500.0f;
        DSD_MEMSET(&r, 0, sizeof(r));
        int k = -1;
        for (int f = 0; f < FRAMES; f++) {
            k = read_to_word(&d, &s, f, k, DSD_SYNC_YSF_POS, WORD_EXACT, &r);
            for (int m = SYNC; m < FRAME; m++) {
                k = read_dibit(&d, &s, &r);
            }
            dsd_symbol_arm_hunt_sync_anchor(d.state);
        }
        int checked = 0;
        for (int f = FIRST_HELD; f < FRAMES; f++) {
            for (int n = s.frame_start[f] + SYNC; n < s.frame_start[f] + FRAME; n++) {
                assert(r.instant[n] == (way == 0));
                if (way != 0) {
                    continue;
                }
                const double level = level_for_dibit(s.dibits[n]);
                const double v = r.at_instant[n] - (double)d.state->center;
                const double side =
                    v >= 0.0 ? (double)(d.state->umid - d.state->center) : (double)(d.state->center - d.state->lmid);
                assert(r.dibit[n] == s.dibits[n]); /* digitize()'s dibit, on the reading at the instant */
                assert(threshold_slice(d.state, r.at_instant[n]) == (int)lround(level));
                assert(fabs((v * 1.875 / side) - level) <= 0.2);
                checked++;
            }
        }
        decoder_close(&d);
        DSD_FPRINTF(stderr, "thresholds way %d: %d symbols slice to the level sent\n", way, checked);
    }
    remove(wav_path);
}

/* The tracker ends at anything that breaks the stream it was bound on: a symbol decided without it (GFSK, a span of
   11), a carrier change, a stream flush, a PCM input that reopens, a PCM rate off 48 kHz, a centre nudge, a verified
   terminator (here mid-frame, where processYSF() ends it at the frame's end); mid-frame and on the word's own
   look-ahead alike, and the disturbed symbol is not read at it. A look-ahead read under another mode (GFSK) leaves its
   word's measurement to expire, not to bind the next YSF symbol. Undisturbed it holds, and a terminator ended just
   before a word's look-ahead leaves that word to place its own. */
static void
check_instant_ends(void) {
    static stream s;
    static readout r;
    build_stream(4.4, 1.0, &s);
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
    static const disturbance k_ways[] = {DISTURB_NONE,    DISTURB_GFSK,   DISTURB_SPAN,
                                         DISTURB_CARRIER, DISTURB_STREAM, DISTURB_PCM_INPUT,
                                         DISTURB_RATE,    DISTURB_CENTRE, DISTURB_TERMINATOR};
    static const int k_at[] = {100, SYNC};
    for (size_t w = 0; w < sizeof(k_ways) / sizeof(k_ways[0]); w++) {
        for (size_t a = 0; a < sizeof(k_at) / sizeof(k_at[0]); a++) {
            run_case c = plain_case(DSD_SYNC_YSF_POS);
            c.disturb = k_ways[w];
            c.at = k_at[a];
            c.bound_after = -1;
            c.instant_at = -1;
            run_stream(&s, wav_path, &c, &r);
            DSD_FPRINTF(stderr, "disturbance %d at %d: read at the instant %d, bound two symbols on %d\n",
                        (int)k_ways[w], k_at[a], c.instant_at, c.bound_after);
            /* A terminator before a word's look-ahead ends the tracker before the word binds its own. */
            const int holds = k_ways[w] == DISTURB_NONE || (k_ways[w] == DISTURB_TERMINATOR && k_at[a] == SYNC);
            assert(c.bound_after == holds);
            assert(c.instant_at == holds);
        }
    }
    remove(wav_path);
}

/* What places an instant: only a held word accepted exactly, read with the polarity it is named with. A word accepted
   through the tolerant match places none for its frame (the next exact word places its own), nor does a word whose
   level fit has a negative gain, nor one recorded while the centre moved a sample and came back, nor one whose
   recording began on another stream (the epoch moved early in it; the raw history refills before the word, and the
   stamp taken when it is named holds), and a refused word ends the tracker of the frame before it even when that one
   has reads left (way 5; ways 1 to 4 meet it after its 480th). Their twin, way 0, places one. */
static void
check_provenance(void) {
    static stream s;
    static readout r;
    build_stream(4.6, 1.0, &s);
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
    for (int way = 0; way < 6; way++) {
        run_case c = plain_case(DSD_SYNC_YSF_POS);
        c.kinds[4] = (way == 1 || way == 5) ? WORD_TOLERANT : (way == 3 ? WORD_INVERTED : WORD_EXACT);
        c.centre_return = way == 2;
        c.epoch_in_word = way == 4;
        c.refill_reads = way == 5;
        run_stream(&s, wav_path, &c, &r);
        const int ahead = s.frame_start[4] + SYNC;
        int frame4 = 0;
        int frame5 = 0;
        for (int k = ahead; k < ahead + FRAME - SYNC; k++) {
            frame4 += r.instant[k];
            frame5 += r.instant[k + FRAME];
        }
        DSD_FPRINTF(stderr, "provenance way %d: frame 4 read %d at the instant, frame 5 %d\n", way, frame4, frame5);
        assert(frame4 == (way == 0 ? FRAME - SYNC : 0));
        assert(frame5 == FRAME - SYNC);
    }
    remove(wav_path);
}

/* The hunt after a frame reads at the instant only while it holds the grid: with no recording armed at frame 3's end
   (its twin arms one) the crossing loop times the hunt, and none of frame 4's word is read at frame 3's instant. */
static void
check_unheld_hunt(void) {
    static stream s;
    static readout r;
    build_stream(4.4, 1.0, &s);
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
    for (int way = 0; way < 2; way++) {
        run_case c = plain_case(DSD_SYNC_YSF_POS);
        c.no_arm_after = way == 1;
        run_stream(&s, wav_path, &c, &r);
        int hunt = 0;
        for (int k = s.frame_start[4]; k < s.frame_start[4] + SYNC; k++) {
            hunt += r.instant[k];
        }
        DSD_FPRINTF(stderr, "hunt after frame 3, %s: %d of its symbols read at the instant\n",
                    way == 1 ? "unheld" : "held", hunt);
        assert(hunt == (way == 1 ? 0 : SYNC));
    }
    remove(wav_path);
}

/* The offset may stray at most 1.5 samples from the grid's centre: set to 1.55 samples either way before frame 4's
   symbol 100 (as a loop that strayed would leave it), the tracker reads that symbol, which the loop pulls back towards
   the symbols by a few hundredths, and ends; the rest of the frame reads with the window, and the next word places its
   own instant. Set to 1.45 either way, it reads on through the frame. */
static void
check_phase_reach(void) {
    static stream s;
    static readout r;
    build_stream(4.4, 1.0, &s);
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
    static const double k_phases[] = {-1.55, -1.45, 1.45, 1.55};
    for (size_t p = 0; p < sizeof(k_phases) / sizeof(k_phases[0]); p++) {
        run_case c = plain_case(DSD_SYNC_YSF_POS);
        c.phase_on = 1;
        c.phase = k_phases[p];
        run_stream(&s, wav_path, &c, &r);
        const int inside = fabs(k_phases[p]) < 1.5;
        for (int f = FIRST_HELD; f < FRAMES; f++) {
            int reads = 0;
            for (int k = s.frame_start[f] + SYNC; k < s.frame_start[f] + FRAME; k++) {
                reads += r.instant[k];
            }
            if (f == 4) {
                DSD_FPRINTF(stderr, "offset set to %+.2f in frame 4: %d of its symbols read at the instant\n", c.phase,
                            reads);
            }
            assert(reads == ((f == 4 && !inside) ? 100 - SYNC + 1 : FRAME - SYNC));
        }
    }
    remove(wav_path);
}

/* Inside a frame a reading at the instant is clipped to the rails, as the sync clip clips the samples; in the hunt it
   is not. With rails at +-2.5 levels the frames' outer symbols read exactly at the rail, the held hunt's (the next
   word's) beyond it. */
static void
check_clip(void) {
    static stream s;
    static readout r;
    build_stream(4.4, 1.0, &s);
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
    decoder d = decoder_open(wav_path);
    d.state->max = (float)(2.5 * MAPPED_LEVEL);
    d.state->min = (float)(-2.5 * MAPPED_LEVEL);
    DSD_MEMSET(&r, 0, sizeof(r));
    int k = -1;
    for (int f = 0; f < FRAMES; f++) {
        k = read_to_word(&d, &s, f, k, DSD_SYNC_YSF_POS, WORD_EXACT, &r);
        for (int m = SYNC; m < FRAME; m++) {
            k = read_dibit(&d, &s, &r);
        }
        dsd_symbol_arm_hunt_sync_anchor(d.state);
    }
    decoder_close(&d);
    int railed = 0;
    int beyond = 0;
    for (int f = FIRST_HELD; f + 1 < FRAMES; f++) {
        for (int m = SYNC; m < FRAME + SYNC; m++) {
            const int n = s.frame_start[f] + m;
            const double level = level_for_dibit(s.dibits[n]);
            assert(r.instant[n]);
            if (fabs(level) < 2.0) {
                continue;
            }
            if (m < FRAME) {
                assert(fabs(fabs(r.at_instant[n]) - (2.5 * MAPPED_LEVEL)) < 1e-3);
                /* Still the outer dibit sent: digitize() on the clipped reading. */
                assert(r.dibit[n] == s.dibits[n]);
                railed++;
            } else {
                assert(fabs(r.at_instant[n]) > 2.7 * MAPPED_LEVEL);
                beyond++;
            }
        }
    }
    DSD_FPRINTF(stderr, "clip: %d outer frame symbols at the rail, %d hunt symbols beyond it\n", railed, beyond);
    assert(railed > 1000 && beyond > 20);
    remove(wav_path);
}

/* A word's instant reads at most 480 symbols, the symbol counter's wrap inside them or not: with frame 5's word never named, frame 4's tracker reads its frame, the
   held hunt through frame 5's word and on to the 480th symbol from its look-ahead, and no further, though the hunt is
   still held (its recording lapses 64 symbols after its arm). */
static void
check_read_window(void) {
    static stream s;
    static readout r;
    build_stream(4.4, 1.0, &s);
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
    /* Twice: the second with the decoder's 32-bit symbol counter crossing its wrap inside frame 4's window. */
    for (int wrap = 0; wrap < 2; wrap++) {
        run_case c = plain_case(DSD_SYNC_YSF_POS);
        c.kinds[5] = WORD_MISSING;
        c.wrap = wrap;
        run_stream(&s, wav_path, &c, &r);
        const int ahead = s.frame_start[4] + SYNC;
        int reads = 0;
        for (int k = ahead; k < s.frame_start[6]; k++) {
            assert(r.instant[k] == (k < ahead + FRAME));
            reads += r.instant[k];
        }
        assert(reads == FRAME);
    }
    remove(wav_path);
}

/* Where the instant does not apply at all: with the sync word's calibration off (DSD_NEO_SYNC_WARMSTART=0), whose fit
   it decides on, or the window frozen (DSD_NEO_WINDOW_FREEZE=1), no symbol is read at it. */
static void
check_instant_scope(void) {
    static stream s;
    static readout r;
    build_stream(4.4, 1.0, &s);
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);

    (void)dsd_test_setenv("DSD_NEO_SYNC_WARMSTART", "0", 1);
    dsd_neo_config_init();
    run_case c = plain_case(DSD_SYNC_YSF_POS);
    run_stream(&s, wav_path, &c, &r);
    (void)dsd_test_unsetenv("DSD_NEO_SYNC_WARMSTART");
    dsd_neo_config_init();
    int any = 0;
    for (int n = 0; n < MAX_SYMBOLS; n++) {
        any += r.instant[n];
    }
    assert(any == 0);

    /* The window frozen (DSD_NEO_WINDOW_FREEZE): the grid reads as it was told to, without the instant. */
    (void)dsd_test_setenv("DSD_NEO_WINDOW_FREEZE", "1", 1);
    dsd_neo_config_init();
    c = plain_case(DSD_SYNC_YSF_POS);
    run_stream(&s, wav_path, &c, &r);
    (void)dsd_test_unsetenv("DSD_NEO_WINDOW_FREEZE");
    dsd_neo_config_init();
    any = 0;
    for (int n = 0; n < MAX_SYMBOLS; n++) {
        any += r.instant[n];
    }
    assert(any == 0);
    DSD_FPRINTF(stderr, "instant scope: none with the warm start off or the window frozen\n");
    remove(wav_path);
}

/* A span given up part way (the input ends inside a symbol) ends the tracker. */
static void
check_cut_span(void) {
    static stream s;
    build_stream(4.4, 1.0, &s);
    s.sample_count = ((s.frame_start[3] + 200) * SPS) + 5;
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
    decoder d = decoder_open(wav_path);
    int k = -1;
    for (int f = 0; f < 4; f++) {
        k = read_to_word(&d, &s, f, k, DSD_SYNC_YSF_POS, WORD_EXACT, NULL);
        if (f < 3) {
            for (int m = SYNC; m < FRAME; m++) {
                k = read_symbol(&d, &s, 1, NULL);
            }
            dsd_symbol_arm_hunt_sync_anchor(d.state);
        }
    }
    int bound_before = 0;
    for (int n = 0; n < 1000 && d.opts->audio_in_file != NULL; n++) {
        bound_before = dsd_symbol_anchor_test_ysf_bound(d.state);
        (void)getSymbol(d.opts, d.state, 1);
    }
    assert(d.opts->audio_in_file == NULL);
    assert(bound_before == 1);
    assert(dsd_symbol_anchor_test_ysf_bound(d.state) == 0);
    exitflag = 0;
    decoder_close(&d);
    remove(wav_path);
}

/* A WAV that ends inside a frame of an interactive session goes on with the Pulse input (input_fallback_pending): the
   frame finishes on zeros the reader stands in, none of them read at the instant, and the tracker ends. */
static void
check_fallback_eof(void) {
    static stream s;
    build_stream(4.4, 1.0, &s);
    s.sample_count = ((s.frame_start[3] + 200) * SPS) + 5;
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(&s, wav_path, sizeof(wav_path)) == 0);
    decoder d = decoder_open(wav_path);
    d.opts->audio_out_type = 0;
    d.opts->frontend_kind = DSD_FRONTEND_TERMINAL;
    int k = -1;
    for (int f = 0; f < 4; f++) {
        k = read_to_word(&d, &s, f, k, DSD_SYNC_YSF_POS, WORD_EXACT, NULL);
        if (f < 3) {
            for (int m = SYNC; m < FRAME; m++) {
                k = read_symbol(&d, &s, 1, NULL);
            }
            dsd_symbol_arm_hunt_sync_anchor(d.state);
        }
    }
    int bound_before = 0;
    for (int n = 0; n < 1000 && d.opts->audio_in_file != NULL; n++) {
        bound_before = dsd_symbol_anchor_test_ysf_bound(d.state);
        (void)getSymbol(d.opts, d.state, 1);
    }
    assert(d.opts->audio_in_file == NULL && d.state->input_fallback_pending);
    assert(bound_before == 1);
    /* The symbol that met the end of the input already: not read at the instant, the tracker ended. */
    assert(!d.state->symbol_instant_live);
    assert(dsd_symbol_anchor_test_ysf_bound(d.state) == 0);
    for (int n = 0; n < 8; n++) {
        (void)getSymbol(d.opts, d.state, 1);
        assert(!d.state->symbol_instant_live);
    }
    assert(dsd_symbol_anchor_test_ysf_bound(d.state) == 0);
    exitflag = 0;
    decoder_close(&d);
    remove(wav_path);
}

int
main(void) {
    /* None of the caller's settings: a DSP override (DSD_NEO_SYNC_WARMSTART, DSD_NEO_WINDOW_FREEZE) changes what the
       instant does. */
    char home[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(home, sizeof(home), "dsdneo_ysf_subsample_home") == NULL || dsd_test_isolate_env(home) != 0) {
        DSD_FPRINTF(stderr, "cannot isolate the environment\n");
        return 1;
    }
    dsd_neo_config_init();
    check_phases();
    check_drift(100.0);
    check_drift(-100.0);
    check_moves_at((SPS - 1) / 2);
    check_moves_at(1);
    check_state_isolation();
    check_asymmetric_thresholds();
    check_instant_scope();
    check_instant_ends();
    check_provenance();
    check_clip();
    check_unheld_hunt();
    check_phase_reach();
    check_read_window();
    check_cut_span();
    check_fallback_eof();
    assert(dsd_test_rmdir(home) == 0);
    DSD_FPRINTF(stderr, "symbol YSF sub-sample read: OK\n");
    return 0;
}
