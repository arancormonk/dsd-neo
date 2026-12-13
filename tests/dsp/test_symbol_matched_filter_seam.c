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

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_analog_audio_block_begin(const dsd_opts* opts, dsd_state* state, dsd_analog_audio_chain chain) {
    (void)opts;
    (void)state;
    (void)chain;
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
write_wav(char* out_path, size_t out_path_size) {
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
    const int ok = sf_write_short(wav, g_raw, TOTAL) == TOTAL;
    sf_close(wav);
    return ok ? 0 : -1;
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
};

/* An optional argument names one case to run alone, for watching it fail. */
int
main(int argc, char** argv) {
    build_references();
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_wav(wav_path, sizeof(wav_path)) == 0);

    int ran = 0;
    for (unsigned c = 0; c < sizeof(kCases) / sizeof(kCases[0]); c++) {
        if (argc > 1 && strcmp(argv[1], kCases[c].name) != 0) {
            continue;
        }
        kCases[c].run(wav_path);
        ran++;
    }
    assert(ran > 0);

    remove(wav_path);
    DSD_FPRINTF(stderr, "symbol matched filter seam: OK\n");
    return 0;
}
