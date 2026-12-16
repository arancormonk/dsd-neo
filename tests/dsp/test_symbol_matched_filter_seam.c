// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The symbol grid reads the raw discriminator until a sync names a protocol and
 * the matched filter's output afterwards, and those describe different instants:
 * a symmetric FIR of L taps reports the signal (L-1)/2 samples in the past. These
 * cases drive getSymbol() from a WAV across every switch the grid can make --
 * raw to a filter, a filter to a shorter one, to a longer one, and back to raw --
 * and check one property at each: the content position the grid reads continues
 * without a rewind or a skip, and what it reads there is what a filter that had
 * been running all along would have produced at that position (issue #444).
 *
 * The switch is keyed on lastsynctype, which frame sync sets at an accept and
 * noCarrier clears, always between symbols; flipping it between getSymbol()
 * calls is the real sequence. have_sync is 1 throughout so the inter-frame
 * timing nudge stays out of the way and the grid moves one span per symbol.
 */

#include <assert.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/analog_audio.h>
#include <dsd-neo/dsp/sps_filters.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/io/rigctl_client.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/shutdown.h>
#include <math.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_ext.h"
#include "dsd-neo/core/state_fwd.h"
#include "symbol_anchor_internal.h"
#include "test_support.h"

dsd_socket_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
Connect(char* hostname, int portno) {
    (void)hostname;
    (void)portno;
    return (dsd_socket_t)0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
openAudioInput(dsd_opts* opts) {
    (void)opts;
    return -1;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_audio_reconfigure_output_for_input_policy(dsd_opts* opts) {
    (void)opts;
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_request_shutdown(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    exitflag = 1;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_audio_rescale_symbol_timing(dsd_state* state, int old_rate_hz, int new_rate_hz) {
    (void)state;
    (void)old_rate_hz;
    (void)new_rate_hz;
}

double
// NOLINTNEXTLINE(misc-use-internal-linkage)
pwr_to_dB(double mean_power) {
    (void)mean_power;
    return 0.0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_analog_audio_process_f(const dsd_opts* opts, dsd_state* state, dsd_analog_audio_chain chain, float* buf, size_t n,
                           dsd_analog_audio_source source, int rate_hz, unsigned int flags) {
    (void)opts;
    (void)state;
    (void)chain;
    (void)buf;
    (void)n;
    (void)source;
    (void)rate_hz;
    (void)flags;
    return 0;
}

/* The chain with a learn flag per sample: the same stub, the flags aside. */
int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_analog_audio_process_runs_f(const dsd_opts* opts, dsd_state* state, dsd_analog_audio_chain chain, float* buf,
                                size_t n, dsd_analog_audio_source source, int rate_hz, unsigned int flags,
                                const uint8_t* learn) {
    (void)learn;
    return dsd_analog_audio_process_f(opts, state, chain, buf, n, source, rate_hz, flags);
}

/* The stream changes a move measured on the seam's raw history is stamped against (issue #1055), and a PCM input
   change (issue #1034). */
typedef enum {
    STREAM_SAME = -1,
    STREAM_EPOCH = 0,     /* a stream flush, an input change, a rigctl retune taken at a read */
    STREAM_CARRIER = 1,   /* a carrier boundary, a replay batch's new centre */
    STREAM_INTERRUPT = 2, /* a read a queued command cut */
    STREAM_PCM = 3,       /* a PCM reconnect or input switch */
    STREAM_CENTER = 4,    /* an I/Q replay's centre change, which a trunked replay makes alone */
    STREAM_GAP = 5,       /* a gap in the radio stream */
} stream_change;

static void
apply_stream_change(dsd_opts* opts, dsd_state* state, int change) {
    switch (change) {
        case STREAM_EPOCH: state->symbol_clock_epoch++; break;
        case STREAM_CARRIER: state->carrier_seq++; break;
        case STREAM_INTERRUPT: state->input_interrupt_seq++; break;
        case STREAM_PCM: opts->pcm_input_generation++; break;
        case STREAM_CENTER: opts->iq_replay_center_freq += 200000U; break;
        case STREAM_GAP: state->rtl_stream_gap_seq++; break;
        default: break;
    }
}

/* A stream change a case lands inside a symbol: the next analog monitor block to begin makes it, once
   (change_stream_inside_next_symbol()). */
static int g_block_change = STREAM_SAME;
static dsd_opts* g_block_opts = NULL;

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_analog_audio_block_begin(const dsd_opts* opts, dsd_state* state, dsd_analog_audio_chain chain) {
    (void)opts;
    (void)chain;
    if (g_block_change != STREAM_SAME && state != NULL) {
        const int change = g_block_change;
        g_block_change = STREAM_SAME;
        apply_stream_change(g_block_opts, state, change);
    }
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_analog_audio_note_reception(const dsd_state* state) {
    (void)state;
}

#define SPS        10
#define CENTER     4
#define TOTAL      6000 /* samples in the WAV: far more than any sequence reads */
#define PHASE_SYMS 20   /* symbols read in each phase of a sequence */
#define MAX_KINDS  4

/* Deterministic and non-repeating, so a rewind or a skip of one sample shows. */
static short
stimulus(int n) {
    const float v = sinf(0.13f * (float)n) * 6000.0f + cosf(0.021f * (float)n) * 2500.0f + 11.0f * (float)(n % 7);
    return (short)lrintf(v);
}

static short g_raw[TOTAL];
/* What each filter would have produced at every content position, had it been
   running from the start. Index is the position, not the feed count. */
static float g_ref[MAX_KINDS][TOTAL];

static int
kind_slot(dsd_sps_filter_kind kind) {
    switch (kind) {
        case DSD_SPS_FILTER_NONE: return 0;
        case DSD_SPS_FILTER_P25: return 1;
        case DSD_SPS_FILTER_DMR: return 2;
        case DSD_SPS_FILTER_M17: return 3;
        default: assert(0); return 0;
    }
}

static const char*
kind_name(dsd_sps_filter_kind kind) {
    switch (kind) {
        case DSD_SPS_FILTER_P25: return "p25";
        case DSD_SPS_FILTER_DMR: return "dmr";
        case DSD_SPS_FILTER_M17: return "m17";
        default: return "raw";
    }
}

static void
build_references(void) {
    for (int n = 0; n < TOTAL; n++) {
        g_raw[n] = stimulus(n);
        g_ref[0][n] = (float)g_raw[n];
    }
    const dsd_sps_filter_kind kinds[] = {DSD_SPS_FILTER_P25, DSD_SPS_FILTER_DMR, DSD_SPS_FILTER_M17};
    for (unsigned k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
        const int delay = dsd_sps_filter_group_delay(kinds[k], SPS);
        assert(delay > 0);
        init_rrc_filter_memory();
        for (int n = 0; n < TOTAL; n++) {
            /* Feeding sample n yields the filtered signal at position n - delay. */
            const float y = dsd_sps_filter_apply(kinds[k], (float)g_raw[n], SPS);
            if (n - delay >= 0) {
                g_ref[kind_slot(kinds[k])][n - delay] = y;
            }
        }
    }
    init_rrc_filter_memory();
}

static int
write_wav_samples(char* out_path, size_t out_path_size, const short* samples, int count) {
    int fd = dsd_test_mkstemp(out_path, out_path_size, "dsdneo_seam");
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
        return -1;
    }
    const int ok = sf_write_short(wav, samples, count) == count;
    sf_close(wav);
    return ok ? 0 : -1;
}

static int
write_wav(char* out_path, size_t out_path_size) {
    return write_wav_samples(out_path, out_path_size, g_raw, TOTAL);
}

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    int position; /* content position of the next symbol's first sample */
} grid;

static void
grid_open(grid* g, dsd_opts* opts, dsd_state* state, const char* wav_path) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_file_info = (SF_INFO*)calloc(1, sizeof(*opts->audio_in_file_info));
    assert(opts->audio_in_file_info != NULL);
    opts->audio_in_file = sf_open(wav_path, SFM_READ, opts->audio_in_file_info);
    assert(opts->audio_in_file != NULL);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->audio_out_type = 1;
    opts->input_volume_multiplier = 1;
    opts->wav_sample_rate = 48000;
    opts->use_cosine_filter = 1;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", wav_path);

    state->samplesPerSymbol = SPS;
    state->symbolCenter = CENTER;
    state->rf_mod = 0;
    state->center = 0.0f;
    state->min = -32768.0f; /* the synced clip must not touch anything */
    state->max = 32767.0f;
    state->synctype = DSD_SYNC_NONE;
    state->lastsynctype = DSD_SYNC_NONE;
    state->jitter = -1;
    exitflag = 0;
    init_rrc_filter_memory();

    g->opts = opts;
    g->state = state;
    g->position = 0;
}

static void
grid_close(grid* g) {
    if (g->opts->audio_in_file) {
        sf_close(g->opts->audio_in_file);
        g->opts->audio_in_file = NULL;
    }
    free(g->opts->audio_in_file_info);
    g->opts->audio_in_file_info = NULL;
}

/* The C4FM decision window the symbolizer uses for this lastsynctype. */
static void
window_for(int lastsynctype, int* l, int* r) {
    *l = DSD_SYNC_IS_DMR_BS(lastsynctype) ? 1 : 2;
    *r = 2;
}

/*
 * Read @p symbols symbols with the grid told that @p lastsynctype is the stream
 * it is on, and count the ones that are not the mean of @p kind's reference
 * over the decision window at the positions the grid should be reading.
 */
static int
run_symbols_sync(grid* g, int lastsynctype, dsd_sps_filter_kind kind, int symbols, const char* label, int have_sync) {
    g->state->lastsynctype = lastsynctype;
    int l = 0;
    int r = 0;
    window_for(lastsynctype, &l, &r);
    const float* ref = g_ref[kind_slot(kind)];
    int mismatches = 0;
    for (int m = 0; m < symbols; m++) {
        const float got = getSymbol(g->opts, g->state, have_sync);
        assert(exitflag == 0);
        float want = 0.0f;
        for (int i = CENTER - l; i <= CENTER + r; i++) {
            want += ref[g->position + i];
        }
        want /= (float)(l + r + 1);
        const float tol = 1e-3f * (fabsf(want) + 1.0f);
        if (fabsf(got - want) > tol) {
            if (mismatches < 3) {
                DSD_FPRINTF(stderr, "  %s: %s symbol %d at position %d: got %.2f want %.2f\n", label, kind_name(kind),
                            m, g->position, (double)got, (double)want);
            }
            mismatches++;
        }
        g->position += SPS;
    }
    DSD_FPRINTF(stderr, "%s: %s phase, %d of %d symbols off\n", label, kind_name(kind), mismatches, symbols);
    return mismatches;
}

static int
run_symbols(grid* g, int lastsynctype, dsd_sps_filter_kind kind, int symbols, const char* label) {
    return run_symbols_sync(g, lastsynctype, kind, symbols, label, 1);
}

static int
run_phase(grid* g, int lastsynctype, dsd_sps_filter_kind kind, const char* label) {
    return run_symbols(g, lastsynctype, kind, PHASE_SYMS, label);
}

/* Sanity: with no filter in play the grid reads contiguous raw positions, which
   is what every other case's bookkeeping assumes. */
static void
test_raw_grid_reads_contiguous_positions(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    grid g;
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "raw only") == 0);
    grid_close(&g);
}

/* Raw to a filter: the classic switch-on at a sync accept. The first symbol
   after it must already be the filtered signal at the position the grid was
   about to read, from a full window of real history. */
static void
test_switch_on_from_raw_continues_the_position(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    grid g;
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "switch-on") == 0);
    assert(run_phase(&g, DSD_SYNC_P25P1_POS, DSD_SPS_FILTER_P25, "switch-on") == 0);
    grid_close(&g);
}

/* A filter back to raw: noCarrier. The filter was reporting the signal a group
   delay in the past, so the raw stream has to resume from there, not from the
   live sample, or the grid skips that much content. */
static void
test_switch_off_to_raw_continues_the_position(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    grid g;
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "switch-off") == 0);
    assert(run_phase(&g, DSD_SYNC_P25P1_POS, DSD_SPS_FILTER_P25, "switch-off") == 0);
    assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "switch-off") == 0);
    grid_close(&g);
}

/* A longer filter to a shorter one, which AUTO does when the sync it accepts
   changes protocol: the shorter one reports less far back, so the difference
   has to be re-read, not skipped. */
static void
test_switch_to_shorter_filter_continues_the_position(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    grid g;
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "shorter") == 0);
    assert(run_phase(&g, DSD_SYNC_P25P1_POS, DSD_SPS_FILTER_P25, "shorter") == 0);
    assert(run_phase(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, "shorter") == 0);
    grid_close(&g);
}

/* A shorter filter to a longer one: only the difference in delay is owed. */
static void
test_switch_to_longer_filter_continues_the_position(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    grid g;
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "longer") == 0);
    assert(run_phase(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, "longer") == 0);
    assert(run_phase(&g, DSD_SYNC_P25P1_POS, DSD_SPS_FILTER_P25, "longer") == 0);
    grid_close(&g);
}

/* A sync accept can land while a switch-off is still handing samples back: the
   P25 filter's 45 span four and a half symbols, and noCarrier clears the sync
   between frames. The filter switching on then has to prime from before the
   samples still owed and consume them, in order, as part of its catch-up. */
static void
test_switch_on_while_handing_back_continues_the_position(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    grid g;
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "handing back") == 0);
    assert(run_phase(&g, DSD_SYNC_P25P1_POS, DSD_SPS_FILTER_P25, "handing back") == 0);
    assert(run_symbols(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, 2, "handing back") == 0);
    assert(g.state->matched_filter.replay > 0);
    assert(run_phase(&g, DSD_SYNC_P25P1_POS, DSD_SPS_FILTER_P25, "handing back") == 0);
    assert(run_symbols(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, 1, "handing back") == 0);
    assert(g.state->matched_filter.replay > 0);
    assert(run_phase(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, "handing back") == 0);
    grid_close(&g);
}

/* A fractional rate alternates samplesPerSymbol, and the filter's group delay with it, under the same filter: the seam
   keeps the content position, so the samples a sync anchor has recorded still line up and it keeps recording toward
   the sync word a protocol is about to name. A switch to another filter does reset it: the samples it holds were shaped
   by the old one (issue #729). */
static void
test_fractional_span_keeps_the_sync_anchor(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    grid g;
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, "fractional") == 0);
    dsd_symbol_arm_sync_anchor(&state);
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, &state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    assert(anchor != NULL);
    for (int m = 0; m < 12; m++) {
        state.samplesPerSymbol = (m % 2 == 0) ? SPS + 1 : SPS;
        (void)getSymbol(&opts, &state, 1);
        assert(exitflag == 0);
        assert(dsd_symbol_anchor_recording(anchor));
    }
    assert(state.matched_filter.sps == SPS);
    state.lastsynctype = DSD_SYNC_P25P1_POS;
    (void)getSymbol(&opts, &state, 1);
    assert(!dsd_symbol_anchor_recording(anchor));
    dsd_state_ext_free_all(&state);
    grid_close(&g);
}

/* A move the anchor queued is taken at the next symbol's start. When a seam in that same symbol discards the anchor's
   samples (a switch to another filter), it discards the move measured on them too: the grid reads on at the content
   position it had, with no displacement left over (issue #729). */
static void
test_filter_switch_drops_the_anchor_move(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    grid g;
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, "anchor move") == 0);
    dsd_symbol_arm_sync_anchor(&state);
    dsd_symbol_anchor_test_queue_slip(&state, 1);
    assert(run_phase(&g, DSD_SYNC_P25P1_POS, DSD_SPS_FILTER_P25, "anchor move") == 0);
    dsd_state_ext_free_all(&state);
    grid_close(&g);
}

/* M17 switches its filter on at the sync that opens a transmission, the link setup frame's, and keeps it through the
   stream until the grid returns to the hunt: the LSF behind that sync is read from the filter's output at the
   position the grid was about to read, which is what a filter switching on from a cold history once cost its CRC
   (#399, #834). */
static void
test_m17_filter_switches_at_the_lsf_and_back(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    grid g;
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "m17") == 0);
    assert(run_phase(&g, DSD_SYNC_M17_LSF_POS, DSD_SPS_FILTER_M17, "m17") == 0);
    assert(run_phase(&g, DSD_SYNC_M17_STR_POS, DSD_SPS_FILTER_M17, "m17") == 0);
    assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "m17") == 0);
    grid_close(&g);
}

/* A raised-cosine pulse (roll-off 0.2) @p t symbols from its centre. */
static double
raised_cosine(double t) {
    const double pi = 3.14159265358979323846;
    const double alpha = 0.2;
    if (fabs(t) < 1e-9) {
        return 1.0;
    }
    const double sinc = sin(pi * t) / (pi * t);
    const double den = 1.0 - 4.0 * alpha * alpha * t * t;
    if (fabs(den) < 1e-9) {
        return pi / 4.0 * sinc;
    }
    return sinc * cos(pi * alpha * t) / den;
}

/* What the anchor holds when an M17 link setup's sync word is accepted: the preamble's last symbols and the word,
   recorded ahead of the switch-on with the symbols @p move samples later than the grid's centres, and the word named.
   The samples go to the anchor alone: the grid's own read position is the test's to move. */
static void
seed_m17_sync_word(dsd_state* state, int move) {
    static const char word[] = M17_PIV M17_PIV M17_LSF;
    const int word_len = (int)strlen(word);
    const int lead = 8;
    const int symbols = lead + word_len + 8;
    dsd_symbol_hold_sync_anchor(state);
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    assert(anchor != NULL);
    for (int k = 0; k < lead + word_len; k++) {
        for (int i = 0; i < SPS; i++) {
            double v = 0.0;
            for (int j = 0; j < symbols; j++) {
                const char c = (j >= lead && j < lead + word_len) ? word[j - lead] : ((j % 2) ? '1' : '3');
                const double level = (c == '1') ? 3.0 : -3.0;
                v += level * raised_cosine((double)(k * SPS + i - (j * SPS + CENTER + move)) / (double)SPS);
            }
            dsd_symbol_anchor_push_sample(anchor, (float)v, i == CENTER);
        }
        dsd_symbol_anchor_end_symbol(anchor, SPS);
    }
    dsd_symbol_note_sync_anchor(state, word, word_len);
}

/* M17's switch-on takes the move the anchor measured on its sync word with the delay it owes, a negative one (the
   symbols sit earlier than the grid) by handing samples back. Under AUTO the preamble runs behind DMR's filter, whose
   delay is M17's, so the move is all that is owed; behind P25's longer one the switch hands back samples, and the move
   adds to or takes from them (issue #834). */
static void
test_m17_switch_on_takes_the_measured_move(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    const dsd_sps_filter_kind before[] = {DSD_SPS_FILTER_DMR, DSD_SPS_FILTER_P25};
    const int before_sync[] = {DSD_SYNC_DMR_BS_VOICE_POS, DSD_SYNC_P25P1_POS};
    const int moves[] = {2, -2, 1, -1};
    assert(dsd_sps_filter_group_delay(DSD_SPS_FILTER_DMR, SPS) == dsd_sps_filter_group_delay(DSD_SPS_FILTER_M17, SPS));
    assert(dsd_sps_filter_group_delay(DSD_SPS_FILTER_P25, SPS) > dsd_sps_filter_group_delay(DSD_SPS_FILTER_M17, SPS));
    for (unsigned b = 0; b < sizeof(before) / sizeof(before[0]); b++) {
        for (unsigned m = 0; m < sizeof(moves) / sizeof(moves[0]); m++) {
            grid g;
            grid_open(&g, &opts, &state, wav_path);
            assert(run_phase(&g, before_sync[b], before[b], "m17 move") == 0);
            seed_m17_sync_word(&state, moves[m]);
            DSD_FPRINTF(stderr, "m17 move: %d samples after %s\n", moves[m], kind_name(before[b]));
            g.position += moves[m];
            assert(run_phase(&g, DSD_SYNC_M17_LSF_POS, DSD_SPS_FILTER_M17, "m17 move") == 0);
            dsd_state_ext_free_all(&state);
            grid_close(&g);
        }
    }
}

/* A frame that arms the recording for the word the hunt reads next (dsd_symbol_arm_hunt_sync_anchor(): NXDN, YSF, DMR
   MS) keeps the hunt's crossing loop off a grid a measured word placed: the hunt reads on at the content position the
   frame left, until the recording lapses. A recording on a grid no word placed leaves the loop to slip it, as before
   (issue #834). */
static void
test_hunt_recording_holds_a_placed_grid(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    grid g;
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, "hunt hold") == 0);
    /* Rails the stimulus crosses inside, so its centre crossings latch the slips the hunt takes (maxref/minref). */
    state.maxref = 30000.0f;
    state.minref = -30000.0f;
    dsd_symbol_anchor_test_place_grid(&state);
    dsd_symbol_arm_hunt_sync_anchor(&state);
    /* 64 symbols are recorded before an unnamed recording lapses: every one of them is read in place. */
    assert(run_symbols_sync(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, 64, "hunt hold", 0) == 0);
    dsd_state_ext_free_all(&state);
    grid_close(&g);

    /* The control: unplaced, the crossing loop slips the hunt's reads on this stimulus. */
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, "hunt unheld") == 0);
    state.maxref = 30000.0f;
    state.minref = -30000.0f;
    dsd_symbol_arm_hunt_sync_anchor(&state);
    assert(run_symbols_sync(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, 64, "hunt unheld", 0) > 0);
    dsd_state_ext_free_all(&state);
    grid_close(&g);
}

/* The raw history behind the grid, as the sync anchor reads a P25 word the hunt read with no recording armed
   (symbol_anchor.c): sample n back from the newest is the content the grid read n - 1 samples before its last, one
   group delay on, across a filter switching on and a switch to a shorter filter alike, since the samples a switch-on
   consumes are recorded and a hand-back's are not recorded twice. So only a change of span and the end of a hand-back
   stamp steady_clock, not a filter switch alone. */
static int
raw_history_maps_the_grid(const grid* g, int samples) {
    const dsd_matched_filter_seam* seam = &g->state->matched_filter;
    const int last = g->position - 1 + seam->delay; /* the raw sample the grid took last */
    for (int back = 1; back <= samples && back <= seam->raw_count; back++) {
        int idx = seam->raw_head - back;
        while (idx < 0) {
            idx += DSD_MATCHED_FILTER_HISTORY;
        }
        if (fabsf(seam->raw[idx] - (float)g_raw[last - back + 1]) > 0.5f) {
            return 0;
        }
    }
    return 1;
}

static void
test_raw_history_maps_the_grid_across_a_switch(const char* wav_path) {
    static dsd_opts opts;
    static dsd_state state;
    grid g;
    grid_open(&g, &opts, &state, wav_path);
    assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "raw history") == 0);
    assert(raw_history_maps_the_grid(&g, PHASE_SYMS * SPS));
    const uint64_t steady = state.matched_filter.steady_clock;
    assert(run_symbols(&g, DSD_SYNC_P25P1_POS, DSD_SPS_FILTER_P25, 4, "raw history") == 0);
    assert(state.matched_filter.steady_clock == steady); /* a switch-on alone */
    assert(raw_history_maps_the_grid(&g, (PHASE_SYMS + 4) * SPS));
    assert(run_phase(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, "raw history") == 0);
    assert(state.matched_filter.replay == 0);
    assert(state.matched_filter.steady_clock > steady); /* the hand-back ended */
    assert(raw_history_maps_the_grid(&g, (PHASE_SYMS + 4 + PHASE_SYMS) * SPS));
    grid_close(&g);
}

/* Issue #1034: a YSF word's raw-history measurement was taken on the content position, which a filter switch keeps
   when the seam takes or hands back every sample it owes (the YSF filter switching on behind the word, or off again):
   the mark stays for the frame's hunt arm, and nothing the anchor recorded through the old filter does. A hand-back
   the history cannot cover, or a new span, moves the grid in the content and drops the mark; so does a span change
   under the same filter (a fractional rate), which keeps the recording. */
static void
test_filter_switch_keeps_only_a_raw_mark(const char* wav_path) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    grid g;
    for (int k = 0; k < 5; k++) {
        grid_open(&g, opts, state, wav_path);
        if (k != 0) {
            assert(run_phase(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, "raw mark") == 0);
        } else {
            assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "raw mark") == 0);
        }
        dsd_symbol_arm_sync_anchor(state);
        dsd_symbol_anchor_test_mark_raw(state);
        dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
        assert(anchor != NULL && dsd_symbol_anchor_recording(anchor));
        if (k == 0) {
            /* Switch-on: the delay owed is consumed. */
            assert(run_symbols(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, 1, "raw mark") == 0);
        } else if (k == 1) {
            /* Switch-off: the samples in flight are handed back from the history, which holds them. */
            assert(run_symbols(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, 1, "raw mark") == 0);
        } else if (k == 2) {
            /* Switch-off with less history than the hand-back: content is skipped. */
            state->matched_filter.raw_count = 3;
            state->lastsynctype = DSD_SYNC_NONE;
            (void)getSymbol(opts, state, 1);
        } else if (k == 3) {
            /* Another filter at another span. */
            state->samplesPerSymbol = SPS + 1;
            state->lastsynctype = DSD_SYNC_P25P1_POS;
            (void)getSymbol(opts, state, 1);
        } else {
            /* The same filter at another span and back, as a fractional rate alternates: the recording stays. */
            state->samplesPerSymbol = SPS + 1;
            (void)getSymbol(opts, state, 1);
            state->samplesPerSymbol = SPS;
            (void)getSymbol(opts, state, 1);
        }
        assert(exitflag == 0);
        assert(dsd_symbol_anchor_recording(anchor) == (k == 4)); /* recorded through the old filter: gone */
        assert(dsd_symbol_anchor_test_raw_mark(state) == (k < 2));
        dsd_state_ext_free_all(state);
        grid_close(&g);
    }
    free(state);
    free(opts);
}

/* A PCM input reconnect or switch (dsd_opts::pcm_input_generation) between a queued anchor move and the samples it
   would move: the move was measured on the old input, so it is given back and the samples are read where they would
   have been without it, and the anchor (its raw-history mark included) starts over (issue #1034). The control: the
   same move with no input change takes the grid a sample on. */
static void
test_pcm_input_change_drops_the_anchor(const char* wav_path) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    grid g;
    for (int changed = 0; changed <= 1; changed++) {
        grid_open(&g, opts, state, wav_path);
        assert(run_phase(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, "pcm change") == 0);
        dsd_symbol_arm_sync_anchor(state);
        dsd_symbol_anchor_test_mark_raw(state);
        dsd_symbol_anchor_test_queue_slip(state, 1);
        if (changed) {
            opts->pcm_input_generation++;
        }
        const int off = run_symbols(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, 4, "pcm change");
        assert(changed ? off == 0 : off > 0);
        dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
        assert(anchor != NULL);
        assert(dsd_symbol_anchor_recording(anchor) == !changed);
        assert(dsd_symbol_anchor_test_raw_mark(state) == !changed);
        dsd_state_ext_free_all(state);
        grid_close(&g);
    }
    free(state);
    free(opts);
}

/* The decoder state and options the cases below share, on the heap (main() allocates and frees them): grid_open()
   clears both for each case. */
static dsd_opts* g_new_opts;
static dsd_state* g_new_state;

/* How far into the WAV the grid has read: the samples it took live, less those a switch handed back that it has still
   to read again from the seam's history. A move of the grid shows here sample for sample, a move of +n taking n more
   and a move given back taking them back out of the symbol. */
static long
wav_frames_read(const grid* g) {
    return (long)sf_seek(g->opts->audio_in_file, 0, SF_SEEK_CUR) - (long)g->state->matched_filter.replay;
}

static const char*
stream_change_name(int change) {
    switch (change) {
        case STREAM_EPOCH: return "epoch";
        case STREAM_CARRIER: return "carrier";
        case STREAM_INTERRUPT: return "interruption";
        case STREAM_PCM: return "pcm input";
        case STREAM_CENTER: return "replay centre";
        case STREAM_GAP: return "stream gap";
        default: return "none";
    }
}

/* Lands @p change in the next symbol read, behind its first @p samples samples: the analog monitor block fills on the
   last of them and the next one begins on the sample after (symbol_process_analog_capture(),
   dsd_analog_audio_block_begin() above). */
static void
change_stream_after_samples(grid* g, int change, int samples) {
    g_block_opts = g->opts;
    g_block_change = change;
    g->state->analog_sample_counter = (int)(sizeof(g->state->analog_out) / sizeof(g->state->analog_out[0])) - samples;
}

/* Lands @p change inside the next symbol read: the analog monitor block fills on the first sample that symbol collects
   and the next one begins on its second (symbol_process_analog_capture(), dsd_analog_audio_block_begin() above),
   after the checks the reader made on that sample, so the reader sees the change from the next sample on. */
static void
change_stream_inside_next_symbol(grid* g, int change) {
    change_stream_after_samples(g, change, 1);
}

/* A move measured on the seam's raw history, in samples: a word read with no recording armed asks for it. */
#define RAW_MOVE 2

/* Issue #1055. The NXDN48 word's move, measured on the seam's raw history, is bound to the stream it was measured on. A
   clock epoch, carrier, input-interruption, replay centre or stream-gap change before the symbol that would take it
   means the samples ahead are another stream's (a rigctl retune taken at that read moves the epoch and drops input
   without resetting the anchor): the move is dropped and the grid reads on where it was. On an unchanged stream the
   grid takes it; and P25's and YSF's raw moves, which are not bound, are taken as on main whatever changed. */
static void
test_stream_change_drops_a_queued_raw_move(const char* wav_path) {
    dsd_opts* const opts = g_new_opts;
    dsd_state* const state = g_new_state;
    const int changes[] = {STREAM_SAME, STREAM_EPOCH, STREAM_CARRIER, STREAM_INTERRUPT, STREAM_CENTER, STREAM_GAP};
    for (int bound = 1; bound >= 0; bound--) {
        for (unsigned c = 0; c < sizeof(changes) / sizeof(changes[0]); c++) {
            grid g;
            grid_open(&g, opts, state, wav_path);
            assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "raw pickup") == 0);
            dsd_symbol_anchor_test_queue_raw_slip(state, RAW_MOVE, bound);
            apply_stream_change(opts, state, changes[c]);
            DSD_FPRINTF(stderr, "raw pickup: %s move, %s change\n", bound ? "bound" : "unbound",
                        stream_change_name(changes[c]));
            if (changes[c] == STREAM_SAME || !bound) {
                g.position += RAW_MOVE;
            }
            assert(run_symbols(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, 4, "raw pickup") == 0);
            dsd_state_ext_free_all(state);
            grid_close(&g);
        }
    }
}

/* The samples one symbol the hunt reads (have_sync 0) takes live, with the crossing the loop has pending from the
   symbol before at @p jitter, a raw-history move of @p move samples (0 none) queued for it, and @p change made before
   it. */
static long
frames_of_one_hunt_symbol(const char* wav_path, int jitter, int move, int change) {
    dsd_opts* const opts = g_new_opts;
    dsd_state* const state = g_new_state;
    grid g;
    grid_open(&g, opts, state, wav_path);
    assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "hunt pickup") == 0);
    if (move != 0) {
        dsd_symbol_anchor_test_queue_raw_slip(state, move, 1);
    }
    apply_stream_change(opts, state, change);
    state->jitter = jitter;
    const long before = wav_frames_read(&g);
    (void)getSymbol(opts, state, 0);
    assert(exitflag == 0);
    const long frames = wav_frames_read(&g) - before;
    dsd_state_ext_free_all(state);
    grid_close(&g);
    return frames;
}

/* Issue #1055. A bound move (the NXDN48 word's) dropped at pickup leaves the symbol as it would have been with nothing
   queued: the hunt's crossing loop still acts on the crossing pending from the symbol before (here one in the early
   half, which takes a sample more). A move the grid takes replaces that crossing; one taken and then given back on the
   symbol's first sample would have discarded it. */
static void
test_dropped_raw_move_leaves_the_hunt_its_crossing(const char* wav_path) {
    const int early_crossing = 2;
    const long unqueued = frames_of_one_hunt_symbol(wav_path, early_crossing, 0, STREAM_SAME);
    assert(unqueued == SPS + 1);
    assert(frames_of_one_hunt_symbol(wav_path, early_crossing, RAW_MOVE, STREAM_SAME) == SPS + RAW_MOVE);
    const int changes[] = {STREAM_EPOCH, STREAM_CARRIER, STREAM_INTERRUPT, STREAM_CENTER, STREAM_GAP};
    for (unsigned c = 0; c < sizeof(changes) / sizeof(changes[0]); c++) {
        const long frames = frames_of_one_hunt_symbol(wav_path, early_crossing, RAW_MOVE, changes[c]);
        DSD_FPRINTF(stderr, "hunt pickup: %s change: %ld samples, %ld with nothing queued\n",
                    stream_change_name(changes[c]), frames, unqueued);
        assert(frames == unqueued);
    }
}

/* Issue #1055. A stream change the grid reads inside the symbol that took a bound move (the NXDN48 word's; a replay
   batch's new centre moving the carrier count, a catch-up across a flush) gives the move back there, once, either way: the
   symbols after it read where they would have without it, not a move further back. The control: nothing lands
   inside, and the move holds. */
static void
test_stream_change_inside_the_symbol_gives_a_raw_move_back(const char* wav_path) {
    dsd_opts* const opts = g_new_opts;
    dsd_state* const state = g_new_state;
    const int changes[] = {STREAM_SAME, STREAM_EPOCH, STREAM_CARRIER, STREAM_INTERRUPT, STREAM_CENTER, STREAM_GAP};
    const int moves[] = {RAW_MOVE, -RAW_MOVE};
    for (unsigned c = 0; c < sizeof(changes) / sizeof(changes[0]); c++) {
        for (unsigned m = 0; m < sizeof(moves) / sizeof(moves[0]); m++) {
            grid g;
            grid_open(&g, opts, state, wav_path);
            assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "raw give-back") == 0);
            dsd_symbol_anchor_test_queue_raw_slip(state, moves[m], 1);
            change_stream_inside_next_symbol(&g, changes[c]);
            DSD_FPRINTF(stderr, "raw give-back: %+d samples, %s change inside\n", moves[m],
                        stream_change_name(changes[c]));
            (void)getSymbol(opts, state, 1);
            assert(exitflag == 0);
            assert(g_block_change == STREAM_SAME); /* it landed */
            g.position += SPS + (changes[c] == STREAM_SAME ? moves[m] : 0);
            assert(run_symbols(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, 4, "raw give-back") == 0);
            dsd_state_ext_free_all(state);
            grid_close(&g);
        }
    }
}

/* Issue #1055. A stream change read after the span's last sample, in the extra samples a positive raw-history move
   takes: those samples were read and cannot go back inside the symbol, so the next symbol takes as many fewer, and from
   then on the grid reads where it would have without the move (two symbols, two spans of samples). */
static void
test_late_stream_change_returns_the_samples_read_past_the_span(const char* wav_path) {
    dsd_opts* const opts = g_new_opts;
    dsd_state* const state = g_new_state;
    const int changes[] = {STREAM_EPOCH, STREAM_CARRIER, STREAM_INTERRUPT, STREAM_CENTER, STREAM_GAP};
    for (unsigned c = 0; c < sizeof(changes) / sizeof(changes[0]); c++) {
        grid g;
        grid_open(&g, opts, state, wav_path);
        assert(run_phase(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, "late give-back") == 0);
        const long before = wav_frames_read(&g);
        dsd_symbol_anchor_test_queue_raw_slip(state, RAW_MOVE, 1);
        change_stream_after_samples(&g, changes[c], SPS);
        (void)getSymbol(opts, state, 1);
        assert(exitflag == 0);
        assert(g_block_change == STREAM_SAME); /* it landed */
        const long first = wav_frames_read(&g) - before;
        (void)getSymbol(opts, state, 1);
        const long two = wav_frames_read(&g) - before;
        DSD_FPRINTF(stderr, "late give-back: %s change: %ld samples, then %ld\n", stream_change_name(changes[c]), first,
                    two - first);
        assert(first > SPS); /* it read past the span before the change */
        assert(two == 2L * SPS);
        g.position += 2 * SPS;
        assert(run_symbols(&g, DSD_SYNC_NONE, DSD_SPS_FILTER_NONE, 4, "late give-back") == 0);
        dsd_state_ext_free_all(state);
        grid_close(&g);
    }
}

/* A filter switch in the symbol that takes a raw-history move. */
typedef struct {
    const char* name;
    int before;        /* lastsynctype up to that symbol */
    int after;         /* lastsynctype from it on */
    int span;          /* samplesPerSymbol from it on */
    int short_history; /* the seam's history holds less than the switch hands back */
    int kept;          /* whether the move stands */
} raw_move_switch_case;

/* How far into the WAV the grid had read (wav_frames_read()) by the end of four symbols read from @p c's switch on, with
   a raw-history move of @p move samples (0 none) queued for the first of them. */
static long
frames_after_switch(const char* wav_path, const raw_move_switch_case* c, int move) {
    dsd_opts* const opts = g_new_opts;
    dsd_state* const state = g_new_state;
    grid g;
    grid_open(&g, opts, state, wav_path);
    for (int m = 0; m < PHASE_SYMS; m++) {
        state->lastsynctype = c->before;
        (void)getSymbol(opts, state, 1);
    }
    if (move != 0) {
        dsd_symbol_anchor_test_queue_raw_slip(state, move, 1);
    }
    if (c->short_history) {
        state->matched_filter.raw_count = 3;
    }
    state->lastsynctype = c->after;
    state->samplesPerSymbol = c->span;
    for (int m = 0; m < 4; m++) {
        (void)getSymbol(opts, state, 1);
    }
    assert(exitflag == 0);
    const long frames = wav_frames_read(&g);
    dsd_state_ext_free_all(state);
    grid_close(&g);
    return frames;
}

/* Issue #1055. A raw-history move is measured on the content position, which a filter switch keeps when the seam takes
   or hands back every sample it owes (the NXDN or P25 filter switching on behind the word that acquires, in the symbol
   that takes its move): the move stands. A switch the seam cannot cover (a hand-back longer than the history holds)
   moves the grid in the content and gives the move back; a new span drops it before it is taken (the stamp's span).
   A raw move is in none of the samples the anchor recorded, so this is a rule of its own, apart from the recorded
   move's (test_filter_switch_drops_the_anchor_move). */
static void
test_filter_switch_keeps_a_raw_move_only_where_covered(const char* wav_path) {
    static const raw_move_switch_case cases[] = {
        {"switch-on to dmr", DSD_SYNC_NONE, DSD_SYNC_DMR_BS_VOICE_POS, SPS, 0, 1},
        {"switch-on to p25", DSD_SYNC_NONE, DSD_SYNC_P25P1_POS, SPS, 0, 1},
        {"switch-off, history holds it", DSD_SYNC_DMR_BS_VOICE_POS, DSD_SYNC_NONE, SPS, 0, 1},
        {"switch-off, history short", DSD_SYNC_DMR_BS_VOICE_POS, DSD_SYNC_NONE, SPS, 1, 0},
        {"new span, same filter", DSD_SYNC_NONE, DSD_SYNC_NONE, SPS + 1, 0, 0},
        {"new span, new filter", DSD_SYNC_DMR_BS_VOICE_POS, DSD_SYNC_P25P1_POS, SPS + 1, 0, 0},
    };
    const int moves[] = {RAW_MOVE, -RAW_MOVE};
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        const long unmoved = frames_after_switch(wav_path, &cases[k], 0);
        for (unsigned m = 0; m < sizeof(moves) / sizeof(moves[0]); m++) {
            const long moved = frames_after_switch(wav_path, &cases[k], moves[m]);
            DSD_FPRINTF(stderr, "raw move across a switch: %s, %+d samples: grid moved %ld\n", cases[k].name, moves[m],
                        moved - unmoved);
            assert(moved - unmoved == (cases[k].kept ? moves[m] : 0));
        }
    }
}

/* A move recorded through the old filter goes back when a switch to another filter discards those samples (issue
   #729), and a move a PCM input change finds still taken goes back then (issue #1034). Both inside one symbol give it
   back once: the switch clears what was taken, so the input change after it in that symbol finds nothing to give.
   Given back twice, the grid would read every symbol after it a sample early. */
static void
test_switch_then_pcm_change_gives_a_move_back_once(const char* wav_path) {
    dsd_opts* const opts = g_new_opts;
    dsd_state* const state = g_new_state;
    grid g;
    grid_open(&g, opts, state, wav_path);
    assert(run_phase(&g, DSD_SYNC_DMR_BS_VOICE_POS, DSD_SPS_FILTER_DMR, "give back once") == 0);
    dsd_symbol_arm_sync_anchor(state);
    dsd_symbol_anchor_test_queue_slip(state, 1);
    change_stream_inside_next_symbol(&g, STREAM_PCM);
    assert(run_phase(&g, DSD_SYNC_P25P1_POS, DSD_SPS_FILTER_P25, "give back once") == 0);
    assert(g_block_change == STREAM_SAME); /* the input changed inside the switch's symbol */
    assert(state->symbol_clock_input == opts->pcm_input_generation);
    dsd_state_ext_free_all(state);
    grid_close(&g);
}

/* Issue #1055: NXDN48's FSW at 20 samples a symbol (48 kHz), the word the hunt acquires on, read with no recording
   armed and measured on the seam's raw history. The WAV carries raised-cosine symbols whose centres sit a chosen
   number of samples after the grid's, the FSW NXDN_LEAD symbols in. */
#define NXDN_SPS     20
#define NXDN_LEAD    40
#define NXDN_SYMBOLS 160
#define NXDN_MOVE    9 /* the measurement's reach at 20 samples a symbol: the largest move */

static short g_nxdn[NXDN_SYMBOLS * NXDN_SPS];

/* The symbol stream: a fixed pseudo-random run of the four levels with the FSW in it. */
static int
nxdn_level(int k) {
    static const char fsw[] = NXDN_FSW_DIBITS;
    static const int levels[4] = {1, 3, -1, -3}; /* dibits 0..3 */
    if (k >= NXDN_LEAD && k < NXDN_LEAD + DSD_SYMBOL_ANCHOR_NXDN_FSW_SYMBOLS) {
        return levels[fsw[k - NXDN_LEAD] - '0'];
    }
    uint32_t x = (uint32_t)k * 2654435761U;
    x ^= x >> 15;
    return levels[(x >> 9) & 3U];
}

static int
write_nxdn_wav(char* out_path, size_t out_path_size, int offset) {
    const int center = dsd_opts_symbol_center(NXDN_SPS);
    for (int n = 0; n < NXDN_SYMBOLS * NXDN_SPS; n++) {
        double v = 0.0;
        for (int k = 0; k < NXDN_SYMBOLS; k++) {
            const double t = (double)(n - (k * NXDN_SPS + center + offset)) / (double)NXDN_SPS;
            if (fabs(t) <= 8.0) {
                v += (double)nxdn_level(k) * raised_cosine(t);
            }
        }
        g_nxdn[n] = (short)lrint(2000.0 * v);
    }
    return write_wav_samples(out_path, out_path_size, g_nxdn, NXDN_SYMBOLS * NXDN_SPS);
}

/* An NXDN48 grid on a WAV whose symbols sit @p offset samples after it: a known 48 kHz PCM input, NXDN48 alone
   enabled, and a symbol history for the LICH's warm start to read (dsd_symbol_settle_nxdn_sync_anchor()). */
static void
nxdn_grid_open(grid* g, dsd_opts* opts, dsd_state* state, char* path, size_t path_size, int offset) {
    assert(write_nxdn_wav(path, path_size, offset) == 0);
    grid_open(g, opts, state, path);
    opts->frame_nxdn48 = 1;
    opts->frame_nxdn96 = 0;
    state->rf_mod = 2; /* GFSK slicing, NXDN48's own */
    state->samplesPerSymbol = NXDN_SPS;
    state->symbolCenter = dsd_opts_symbol_center(NXDN_SPS);
    state->symbol_history_size = 64;
    state->symbol_history = (float*)calloc((size_t)state->symbol_history_size, sizeof(float));
    assert(state->symbol_history != NULL);
}

static void
nxdn_grid_close(grid* g, const char* path) {
    free(g->state->symbol_history);
    g->state->symbol_history = NULL;
    dsd_state_ext_free_all(g->state);
    grid_close(g);
    (void)remove(path);
}

static void
read_symbols(grid* g, int symbols) {
    for (int m = 0; m < symbols; m++) {
        (void)getSymbol(g->opts, g->state, 1);
    }
    assert(exitflag == 0);
}

/* Reads the lead and the FSW on the raw grid (on a grid the crossing loop leaves alone, so the word sits exactly where
   the WAV put it), the last @p tail symbols after @p change, and names the word as the NXDN frame sync does. Returns
   the move it queued, 0 none. */
static int
nxdn_read_word(grid* g, int change, int tail) {
    g->state->lastsynctype = DSD_SYNC_NONE;
    read_symbols(g, NXDN_LEAD + DSD_SYMBOL_ANCHOR_NXDN_FSW_SYMBOLS - tail);
    apply_stream_change(g->opts, g->state, change);
    read_symbols(g, tail);
    dsd_symbol_note_nxdn_sync_anchor(g->opts, g->state, NXDN_FSW_DIBITS);
    int move = 0;
    const int queued = dsd_symbol_anchor_test_nxdn_move(g->state, &move);
    assert(queued == 0 || queued == 1);
    return queued ? move : 0;
}

/* How the frame behind an NXDN48 word that moved the grid goes on before its LICH is settled. */
typedef struct {
    const char* name;
    int change_before;   /* a stream change before the symbol that takes the move */
    int change_inside;   /* a stream change inside it */
    int lich_symbols;    /* symbols committed from that one on, to the settle */
    int change_after;    /* a stream change after it, before the settle */
    int fallback;        /* an input fallback pending at the settle */
    int history_cleared; /* the symbol history cleared after the LICH's second symbol */
    int taken;           /* the move stands after the symbol that takes it */
    int settles;         /* settle(..., 1): the LICH was read whole on the moved grid */
} nxdn_ticket_case;

/* The LICH's symbols after the one that took the move, with @p c's changes. */
static void
nxdn_read_lich(grid* g, const nxdn_ticket_case* c) {
    if (c->history_cleared) {
        read_symbols(g, 1);
        g->state->symbol_history_count = 0; /* as an acquisition reset clears it */
        g->state->symbol_history_head = 0;
        read_symbols(g, c->lich_symbols - 2);
    } else {
        read_symbols(g, c->lich_symbols - 1);
    }
    apply_stream_change(g->opts, g->state, c->change_after);
    g->state->input_fallback_pending = c->fallback ? 1 : 0;
}

/* One case at one offset. The NXDN filter switches on in the symbol that takes the move, behind the word, as at an
   NXDN accept: the seam takes the 80 samples the switch owes, which keeps the content position and the ticket. */
static void
run_nxdn_ticket_case(const nxdn_ticket_case* c, int offset) {
    dsd_opts* const opts = g_new_opts;
    dsd_state* const state = g_new_state;
    char path[DSD_TEST_PATH_MAX];
    grid g;
    nxdn_grid_open(&g, opts, state, path, sizeof(path), offset);
    assert(nxdn_read_word(&g, STREAM_SAME, 0) == offset);
    const long start = wav_frames_read(&g);
    apply_stream_change(opts, state, c->change_before);
    change_stream_inside_next_symbol(&g, c->change_inside);
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    read_symbols(&g, 1);
    assert(g_block_change == STREAM_SAME);
    const int delay = dsd_sps_filter_group_delay(DSD_SPS_FILTER_NXDN, NXDN_SPS);
    const long moved = wav_frames_read(&g) - start - NXDN_SPS - delay;
    const int ticket = dsd_symbol_anchor_test_nxdn_move(state, NULL);
    nxdn_read_lich(&g, c);
    const int settled = dsd_symbol_settle_nxdn_sync_anchor(state, 1);
    DSD_FPRINTF(stderr, "nxdn ticket: %s, word %+d: grid moved %ld, ticket %d, settled %d\n", c->name, offset, moved,
                ticket, settled);
    assert(moved == (c->taken ? offset : 0));
    assert(ticket == (c->taken ? 2 : 0));
    assert(settled == c->settles);
    assert(dsd_symbol_anchor_test_nxdn_move(state, NULL) == 0); /* settled: gone either way */
    state->input_fallback_pending = 0;
    nxdn_grid_close(&g, path);
}

/* Issue #1055 (D4, D5). The NXDN48 word the hunt acquires on, measured on the raw history, moves the grid at the next
   symbol, the LICH's first, up to its reach both ways, and the move holds across the NXDN filter switching on in that
   symbol. The frame warm-starts its slicer from the LICH only when all eight of its symbols were read on the moved
   grid: the move taken at the first on the stream it was measured on, exactly eight symbols committed since, none an
   input fallback's, with the history holding them. A stream change before or inside the symbol that would take the
   move drops or gives it back, and the ticket with it. */
static void
test_nxdn_word_move_and_its_lich(const char* wav_path) {
    (void)wav_path;
    static const nxdn_ticket_case cases[] = {
        {"lich read whole", STREAM_SAME, STREAM_SAME, 8, STREAM_SAME, 0, 0, 1, 1},
        {"seven symbols", STREAM_SAME, STREAM_SAME, 7, STREAM_SAME, 0, 0, 1, 0},
        {"nine symbols", STREAM_SAME, STREAM_SAME, 9, STREAM_SAME, 0, 0, 1, 0},
        {"input fallback pending", STREAM_SAME, STREAM_SAME, 8, STREAM_SAME, 1, 0, 1, 0},
        {"history cleared", STREAM_SAME, STREAM_SAME, 8, STREAM_SAME, 0, 1, 1, 0},
        {"carrier after the take", STREAM_SAME, STREAM_SAME, 8, STREAM_CARRIER, 0, 0, 1, 0},
        {"interruption after the take", STREAM_SAME, STREAM_SAME, 8, STREAM_INTERRUPT, 0, 0, 1, 0},
        {"epoch before the take", STREAM_EPOCH, STREAM_SAME, 8, STREAM_SAME, 0, 0, 0, 0},
        {"carrier inside the take", STREAM_SAME, STREAM_CARRIER, 8, STREAM_SAME, 0, 0, 0, 0},
    };
    const int offsets[] = {NXDN_MOVE, -NXDN_MOVE};
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        for (unsigned o = 0; o < sizeof(offsets) / sizeof(offsets[0]); o++) {
            run_nxdn_ticket_case(&cases[k], offsets[o]);
        }
    }
}

/* The LICH failed: settle(..., 0) once @p lich_symbols were read (0: before the move was taken), with @p change_before
   made before the settle and @p change_after after it. Returns the samples the grid stands moved by after the next
   symbol. */
static long
nxdn_moved_after_failed_lich(int offset, int lich_symbols, int change_before, int change_after) {
    dsd_opts* const opts = g_new_opts;
    dsd_state* const state = g_new_state;
    char path[DSD_TEST_PATH_MAX];
    grid g;
    nxdn_grid_open(&g, opts, state, path, sizeof(path), offset);
    assert(nxdn_read_word(&g, STREAM_SAME, 0) == offset);
    const long start = wav_frames_read(&g);
    if (lich_symbols == 0) {
        /* Cut before the move was taken: the queued move is cancelled. */
        assert(dsd_symbol_settle_nxdn_sync_anchor(state, 0) == 0);
    }
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    read_symbols(&g, lich_symbols);
    if (lich_symbols > 0) {
        assert(dsd_symbol_anchor_test_nxdn_move(state, NULL) == 2);
        apply_stream_change(opts, state, change_before);
        assert(dsd_symbol_settle_nxdn_sync_anchor(state, 0) == 0);
    }
    assert(dsd_symbol_anchor_test_nxdn_move(state, NULL) == 0);
    apply_stream_change(opts, state, change_after);
    read_symbols(&g, 1);
    const int delay = dsd_sps_filter_group_delay(DSD_SPS_FILTER_NXDN, NXDN_SPS);
    const long moved = wav_frames_read(&g) - start - ((long)(lich_symbols + 1) * NXDN_SPS) - delay;
    nxdn_grid_close(&g, path);
    return moved;
}

/* Issue #1055 (D5, B3). A LICH that fails its checks says the word was no FSW of the frame followed, so the move it
   asked for goes: cancelled while still queued, or, once taken, reversed at the next symbol under a fresh stamp, which
   puts the grid back where the hunt had it. Once the stream changed, nothing is given back: a change before the
   settle queues no reversal, and one after it drops the reversal as it drops any raw-history move, since the samples
   ahead are another stream's. */
static void
test_nxdn_word_move_given_back_when_its_lich_fails(const char* wav_path) {
    (void)wav_path;
    const int offsets[] = {NXDN_MOVE, -NXDN_MOVE};
    for (unsigned o = 0; o < sizeof(offsets) / sizeof(offsets[0]); o++) {
        const int offset = offsets[o];
        assert(nxdn_moved_after_failed_lich(offset, 0, STREAM_SAME, STREAM_SAME) == 0);
        assert(nxdn_moved_after_failed_lich(offset, 8, STREAM_SAME, STREAM_SAME) == 0);
        assert(nxdn_moved_after_failed_lich(offset, 3, STREAM_SAME, STREAM_SAME) == 0);
        assert(nxdn_moved_after_failed_lich(offset, 8, STREAM_CARRIER, STREAM_SAME) == offset);
        assert(nxdn_moved_after_failed_lich(offset, 8, STREAM_SAME, STREAM_CARRIER) == offset);
        assert(nxdn_moved_after_failed_lich(offset, 8, STREAM_SAME, STREAM_EPOCH) == offset);
        DSD_FPRINTF(stderr, "nxdn give-back: word %+d: cancelled, reversed, nothing once the stream changed\n", offset);
    }
}

/* Issue #1055. A stream change (a retune, a flush, a carrier boundary, a replay centre change, a gap, and since #1056 an
   input interruption the engine took up) starts the seam's
   count of samples since over (dsd_matched_filter_seam::raw_since_change), and a raw word is measured only on samples
   wholly within it: three symbols before the word ends, the window reaches back across the change and nothing is
   measured; eleven before, the window (191 samples at 20 a symbol, unfiltered) lies wholly after it and the word moves
   the grid, as it does on an unchanged stream. */
static void
test_stream_change_starts_the_raw_window_over(const char* wav_path) {
    dsd_opts* const opts = g_new_opts;
    dsd_state* const state = g_new_state;
    (void)wav_path;
    const int changes[] = {STREAM_SAME, STREAM_EPOCH, STREAM_CARRIER, STREAM_INTERRUPT, STREAM_CENTER, STREAM_GAP};
    const int tails[] = {3, 11};
    for (unsigned c = 0; c < sizeof(changes) / sizeof(changes[0]); c++) {
        for (unsigned t = 0; t < sizeof(tails) / sizeof(tails[0]); t++) {
            char path[DSD_TEST_PATH_MAX];
            grid g;
            nxdn_grid_open(&g, opts, state, path, sizeof(path), NXDN_MOVE);
            const int move = nxdn_read_word(&g, changes[c], tails[t]);
            DSD_FPRINTF(stderr, "raw window: %s change %d symbols before the word's end: %d samples since, move %d\n",
                        stream_change_name(changes[c]), tails[t], state->matched_filter.raw_since_change, move);
            if (changes[c] == STREAM_SAME) {
                assert(move == NXDN_MOVE);
            } else {
                assert(state->matched_filter.raw_since_change == tails[t] * NXDN_SPS);
                assert(move == (tails[t] == 3 ? 0 : NXDN_MOVE));
            }
            nxdn_grid_close(&g, path);
        }
    }
}

typedef struct {
    const char* name;
    void (*run)(const char* wav_path);
} seam_case;

static const seam_case kCases[] = {
    {"raw", test_raw_grid_reads_contiguous_positions},
    {"switch-on", test_switch_on_from_raw_continues_the_position},
    {"switch-off", test_switch_off_to_raw_continues_the_position},
    {"shorter", test_switch_to_shorter_filter_continues_the_position},
    {"longer", test_switch_to_longer_filter_continues_the_position},
    {"handing-back", test_switch_on_while_handing_back_continues_the_position},
    {"fractional-anchor", test_fractional_span_keeps_the_sync_anchor},
    {"anchor-move", test_filter_switch_drops_the_anchor_move},
    {"m17", test_m17_filter_switches_at_the_lsf_and_back},
    {"m17-move", test_m17_switch_on_takes_the_measured_move},
    {"hunt-hold", test_hunt_recording_holds_a_placed_grid},
    {"raw-history", test_raw_history_maps_the_grid_across_a_switch},
    {"raw-mark", test_filter_switch_keeps_only_a_raw_mark},
    {"pcm-change", test_pcm_input_change_drops_the_anchor},
    {"raw-pickup", test_stream_change_drops_a_queued_raw_move},
    {"raw-pickup-hunt", test_dropped_raw_move_leaves_the_hunt_its_crossing},
    {"raw-give-back", test_stream_change_inside_the_symbol_gives_a_raw_move_back},
    {"late-give-back", test_late_stream_change_returns_the_samples_read_past_the_span},
    {"raw-switch", test_filter_switch_keeps_a_raw_move_only_where_covered},
    {"give-back-once", test_switch_then_pcm_change_gives_a_move_back_once},
    {"nxdn-ticket", test_nxdn_word_move_and_its_lich},
    {"nxdn-give-back", test_nxdn_word_move_given_back_when_its_lich_fails},
    {"raw-window", test_stream_change_starts_the_raw_window_over},
};

/* An optional argument names one case to run alone, for watching it fail. */
int
main(int argc, char** argv) {
    build_references();
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(wav_path, sizeof(wav_path)) == 0);

    g_new_opts = (dsd_opts*)calloc(1, sizeof(*g_new_opts));
    g_new_state = (dsd_state*)calloc(1, sizeof(*g_new_state));
    assert(g_new_opts != NULL && g_new_state != NULL);

    int ran = 0;
    for (unsigned c = 0; c < sizeof(kCases) / sizeof(kCases[0]); c++) {
        if (argc > 1 && strcmp(argv[1], kCases[c].name) != 0) {
            continue;
        }
        kCases[c].run(wav_path);
        ran++;
    }
    assert(ran > 0);
    free(g_new_opts);
    free(g_new_state);

    remove(wav_path);
    DSD_FPRINTF(stderr, "symbol matched filter seam: OK\n");
    return 0;
}
