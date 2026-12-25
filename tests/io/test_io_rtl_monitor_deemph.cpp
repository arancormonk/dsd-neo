// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #518 B8/B9: the fixed analog gain's calibration holds whatever de-emphasis the RTL monitor runs. The reference
 * signal (1 kHz at 3 kHz deviation, AM at 50%) goes through the real demodulator, de-emphasis and output ring, and
 * the decoder's side reads it back as dsd_symbol.c does (the `vol` 2 trim) into the analog chain at `-n 50`, with
 * the stream's own de-emphasis gain and generation installed in the runtime hooks as the engine installs them.
 *
 * - Off, 50, 75 and 750 us (DSD_NEO_DEEMPH off, 50, unset, nfm): the tone plays at -15 dBFS RMS +/-0.2, and every
 *   de-emphasis within 0.05 dB of none. Before the fix 75 us read -15.9 and 750 us -28.7.
 * - Across a mode change, FM -> AM -> FM: the switch moves the generation, the gain follows (AM runs none), and each
 *   stretch plays at the reference level.
 * - At a 48 kHz and a 24 kHz live DSP rate, the 78,125 Hz an Airspy forces, and an I/Q replay that decimates by 2
 *   after the demodulator, where the de-emphasis runs at the decimated rate, not the discriminator's.
 * - A stream open starts the next session at no gain (1.0), whatever the last session published.
 * - DSD_NEO_DEEMPH and DSD_NEO_AUDIO_LPF changed while the stream runs (issue #1183): the monitor takes them from the
 *   next block, off and on again included, and one changed under AM is there back on FM. The reference keeps its level
 *   through every de-emphasis change: resampled, inside a decoder block, twice inside one, with old audio waiting and
 *   across a gap in the input. A carrier off the centre stays silent through them, and a digital scan row's symbols
 *   keep the filters the stream loaded.
 *
 * A passing run prints only its OK line; a failing case prints what it measured.
 */

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/dsp/analog_audio.h>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <stdint.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "rtl_stream_test_support.h"
#include "test_env.h"

namespace {

constexpr int kSegmentBlocks = 60; /* 600 ms of input per stretch */
constexpr int kSettleBlocks = 20;  /* the first 200 ms of a stretch settle (filters, the AM carrier estimate) */
constexpr double kReferenceDbfs = -15.0;
constexpr double kReferenceTolDb = 0.2;
constexpr double kAgreeTolDb = 0.05;

/* What the decoder's side measured over each stretch's settled blocks. */
struct ToneLevels {
    dsd_opts* opts;
    dsd_state* state;
    double sum_sq[3];
    long long count[3];
    double gain[3]; /* the gain the stream published at the end of the stretch */
    int last_segment;
};

void
tone_sink(const rtl_stream_test_tone_block* block, void* ctx) {
    ToneLevels* t = static_cast<ToneLevels*>(ctx);
    static float buf[16384];
    const int n = block->count < (int)(sizeof buf / sizeof buf[0]) ? block->count : (int)(sizeof buf / sizeof buf[0]);
    for (int i = 0; i < n; i++) {
        buf[i] = block->samples[i] * (float)t->opts->rtl_volume_multiplier;
    }
    dsd_analog_audio_block_begin(t->opts, t->state, DSD_ANALOG_AUDIO_CHAIN_MONITOR);
    (void)dsd_analog_audio_process_f(t->opts, t->state, DSD_ANALOG_AUDIO_CHAIN_MONITOR, buf, (size_t)n,
                                     DSD_ANALOG_AUDIO_SOURCE_RTL_MONITOR, block->rate_hz, DSD_ANALOG_AUDIO_LEARN);
    const int seg = block->segment;
    if (seg != t->last_segment) {
        t->last_segment = seg;
        t->count[seg] = -kSettleBlocks;
    }
    if (t->count[seg] < 0) {
        t->count[seg]++;
    } else {
        for (int i = 0; i < n; i++) {
            t->sum_sq[seg] += (double)buf[i] * (double)buf[i];
        }
        t->count[seg] += n;
    }
    t->gain[seg] = rtl_stream_monitor_deemph_gain();
}

double
rms_dbfs(double sum_sq, long long count) {
    return count > 0 ? 10.0 * std::log10(sum_sq / (double)count / (32768.0 * 32768.0)) : -200.0;
}

struct RateCase {
    const char* name;
    int rate_hz;
    int forced_rate_hz;
    uint32_t replay_post;
};

struct DeemphCase {
    const char* name;
    const char* env; /* NULL: unset, the 75 us default */
    int tau_us;
};

/* The FM -> AM -> FM levels for one de-emphasis at one rate; @p fm_out the first FM stretch's level. */
int
run_case(const RateCase& rc, const DeemphCase& dc, double* fm_out) {
    if (dc.env) {
        (void)dsd_test_setenv("DSD_NEO_DEEMPH", dc.env, 1);
    } else {
        (void)dsd_test_unsetenv("DSD_NEO_DEEMPH");
    }
    dsd_neo_config_init();

    dsd_opts* opts = static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts)));
    dsd_state* state = static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)));
    if (!opts || !state) {
        std::fprintf(stderr, "out of memory\n");
        std::exit(2);
    }
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_volume_multiplier = 2;
    opts->use_pbf = 1;
    opts->audio_gainA = 50.0f;

    ToneLevels levels = {};
    levels.opts = opts;
    levels.state = state;
    levels.last_segment = -1;
    const rtl_stream_test_tone_segment segments[3] = {
        {DSD_ANALOG_DEMOD_FM, kSegmentBlocks, NULL, NULL, 0, 0},
        {DSD_ANALOG_DEMOD_AM, kSegmentBlocks, NULL, NULL, 0, 0},
        {DSD_ANALOG_DEMOD_FM, kSegmentBlocks, NULL, NULL, 0, 0},
    };
    rtl_stream_test_tone_result r = {};
    int fail = 0;
    if (rtl_stream_test_monitor_tone(opts, rc.rate_hz, rc.forced_rate_hz, rc.replay_post, segments, 3, tone_sink,
                                     &levels, &r)
        != 0) {
        std::fprintf(stderr, "%s, %s: the run failed\n", rc.name, dc.name);
        fail = 1;
    }
    if (r.deemph_tau_us != dc.tau_us) {
        std::fprintf(stderr, "%s, %s: de-emphasis %d us, want %d\n", rc.name, dc.name, r.deemph_tau_us, dc.tau_us);
        fail = 1;
    }
    static const char* const kStretch[3] = {"FM", "AM", "FM after AM"};
    for (int seg = 0; seg < 3; seg++) {
        const double level = rms_dbfs(levels.sum_sq[seg], levels.count[seg]);
        if (std::fabs(level - kReferenceDbfs) > kReferenceTolDb) {
            std::fprintf(stderr, "%s, %s, %s: -n 50 plays the reference at %.3f dBFS RMS, want %.1f +/-%.1f\n", rc.name,
                         dc.name, kStretch[seg], level, kReferenceDbfs, kReferenceTolDb);
            fail = 1;
        }
    }
    /* AM runs no de-emphasis: the stream publishes none for it. */
    if (std::fabs(levels.gain[1] - 1.0) > 1e-6) {
        std::fprintf(stderr, "%s, %s: AM published gain %.6f, want 1\n", rc.name, dc.name, levels.gain[1]);
        fail = 1;
    }
    const double fm_after = rms_dbfs(levels.sum_sq[2], levels.count[2]);
    *fm_out = rms_dbfs(levels.sum_sq[0], levels.count[0]);
    if (std::fabs(fm_after - *fm_out) > kAgreeTolDb) {
        std::fprintf(stderr, "%s, %s: FM after AM %.3f dBFS, before %.3f\n", rc.name, dc.name, fm_after, *fm_out);
        fail = 1;
    }
    /* What a failing case measured, stretch by stretch. */
    for (int seg = 0; fail && seg < 3; seg++) {
        std::fprintf(stderr, "  %s, %s, %s: %.3f dBFS RMS (stream gain %.4f, de-emphasis at %d Hz)\n", rc.name, dc.name,
                     kStretch[seg], rms_dbfs(levels.sum_sq[seg], levels.count[seg]), levels.gain[seg], r.rate_out_hz);
    }
    dsd_state_ext_free_all(state);
    std::free(state);
    std::free(opts);
    return fail;
}

/* A stream open or stop starts a new session at no de-emphasis gain (1.0), whatever the last session published: the
   gain a reader takes before the new stream's first block is not the old stream's. A 750 us session runs before the
   boundary (the one dsd_rtl_stream_open() and dsd_rtl_stream_soft_stop() both move), and a 75 us one after it. */
int
test_session_resets_gain(void) {
    double fm = 0.0;
    const DeemphCase nfm = {"750 us (nfm), first session", "nfm", 750};
    const RateCase live = {"live 48 kHz", 48000, 0, 0U};
    int fail = run_case(live, nfm, &fm);
    const double published = rtl_stream_monitor_deemph_gain();
    const uint32_t session = rtl_stream_session_generation();
    rtl_stream_test_session_boundary();
    const double after = rtl_stream_monitor_deemph_gain();
    if (std::fabs(published - 4.8123) > 1e-3 || rtl_stream_session_generation() == session
        || std::fabs(after - 1.0) > 1e-9) {
        std::fprintf(stderr, "session reset: published %.4f, after the session boundary %.4f, want 4.8123 then 1\n",
                     published, after);
        fail = 1;
    }
    const DeemphCase def = {"75 us (default), second session", NULL, 75};
    fail |= run_case(live, def, &fm);
    return fail;
}

/* The decoder's side of a live change: 20 ms blocks collected across reads, the reception noted before each one's first
   sample, as the decoder's reader does. */
struct LiveChange {
    dsd_opts* opts;
    dsd_state* state;
    int have;          /* samples collected of the block */
    long long samples; /* read, over the run */
    int blocks[8];     /* per stretch, the one a block ends in */
    int silent;        /* blocks played silent, over the run */
    double loudest[8]; /* dBFS RMS */
    double quietest[8];
    double last[8]; /* the last block's */
    double
        own_ms[8];  /* the last block's mean square as the carrier's silence floor reads it, less the stream's scale */
    double gain[8]; /* the stream's gain at the end */
    int tau_us[8];  /* the de-emphasis it ran at the end, and its coefficient */
    float alpha[8];
    float first_alpha[8]; /* ... and its first 10 ms */
    int runs[8];          /* 10 ms runs read */
    double scale[8];      /* what the stream says the audio carries at the end */
    uint32_t first_generation;
    uint32_t generation; /* at the end */
    int seen;
    int bad_rate;
};

void
live_block(LiveChange* c, int seg, float* buf, int n, int rate_hz) {
    const double scale = rtl_stream_monitor_deemph_scale();
    double raw_sq = 0.0;
    for (int i = 0; i < n; i++) {
        raw_sq += (double)buf[i] * (double)buf[i];
    }
    c->own_ms[seg] = raw_sq / (double)n / (scale * scale);
    (void)dsd_analog_audio_process_f(c->opts, c->state, DSD_ANALOG_AUDIO_CHAIN_MONITOR, buf, (size_t)n,
                                     DSD_ANALOG_AUDIO_SOURCE_RTL_MONITOR, rate_hz, DSD_ANALOG_AUDIO_LEARN);
    dsd_analog_audio_block_begin(c->opts, c->state, DSD_ANALOG_AUDIO_CHAIN_MONITOR);
    double sum_sq = 0.0;
    for (int i = 0; i < n; i++) {
        sum_sq += (double)buf[i] * (double)buf[i];
    }
    const double level = sum_sq > 0.0 ? rms_dbfs(sum_sq, n) : -200.0;
    c->loudest[seg] = c->blocks[seg] == 0 || level > c->loudest[seg] ? level : c->loudest[seg];
    c->quietest[seg] = c->blocks[seg] == 0 || level < c->quietest[seg] ? level : c->quietest[seg];
    c->silent += level < -100.0 ? 1 : 0;
    c->last[seg] = level;
    c->blocks[seg]++;
}

void
live_sink(const rtl_stream_test_tone_block* block, void* ctx) {
    LiveChange* c = static_cast<LiveChange*>(ctx);
    static float buf[960]; /* 20 ms at the 48 kHz every run here puts out */
    const int cap = (int)(sizeof buf / sizeof buf[0]);
    if (block->rate_hz != 50 * cap) {
        c->bad_rate = block->rate_hz;
        return;
    }
    if (!c->seen) {
        c->seen = 1;
        c->first_generation = rtl_stream_output_generation();
        dsd_analog_audio_block_begin(c->opts, c->state, DSD_ANALOG_AUDIO_CHAIN_MONITOR);
    }
    c->samples += block->count;
    for (int i = 0; i < block->count; i++) {
        buf[c->have++] = block->samples[i] * (float)c->opts->rtl_volume_multiplier;
        if (c->have == cap) {
            live_block(c, block->segment, buf, cap, block->rate_hz);
            c->have = 0;
        }
    }
    c->gain[block->segment] = rtl_stream_monitor_deemph_gain();
    c->tau_us[block->segment] = block->deemph_tau_us;
    c->alpha[block->segment] = block->deemph_a;
    if (c->runs[block->segment]++ == 0) {
        c->first_alpha[block->segment] = block->deemph_a;
    }
    c->scale[block->segment] = rtl_stream_monitor_deemph_scale();
    c->generation = rtl_stream_output_generation();
}

/* The gain at 1 kHz that makes up @p tau_us at @p rate_hz, the inverse of the one-pole's response there. */
double
own_gain(int rate_hz, int tau_us) {
    const double a = (double)dsd_demod_deemph_alpha(rate_hz, tau_us);
    if (tau_us <= 0) {
        return 1.0;
    }
    const double w = 2.0 * M_PI * 1000.0 / (double)rate_hz;
    return std::sqrt(1.0 - (2.0 * (1.0 - a) * std::cos(w)) + ((1.0 - a) * (1.0 - a))) / a;
}

struct LiveStretch {
    const char* name;
    rtl_stream_test_tone_segment run;
    int tau_us;      /* the de-emphasis it runs */
    double gain;     /* what the stream publishes by its end */
    double level_db; /* where it ends against the reference */
};

/* @p count stretches on one running stream at @p rate_hz into @p c. Returns 1 when it did not run, or not every sample
   the demod made was read. */
int
live_run(const char* name, int rate_hz, const LiveStretch* stretches, int count, LiveChange* c) {
    dsd_opts* opts = static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts)));
    dsd_state* state = static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)));
    if (!opts || !state || count > 8) {
        std::fprintf(stderr, "out of memory\n");
        std::exit(2);
    }
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_volume_multiplier = 2;
    opts->use_pbf = 1;
    opts->audio_gainA = 50.0f;
    *c = {};
    c->opts = opts;
    c->state = state;
    rtl_stream_test_tone_segment segments[8];
    long long want = 0;
    for (int i = 0; i < count; i++) {
        segments[i] = stretches[i].run;
        want += 480LL * segments[i].blocks;
    }
    rtl_stream_test_tone_result r = {};
    int fail = 0;
    /* The filters hold about 74 samples back each time they start, at an open, a gap or a switch: at most four times. */
    if (rtl_stream_test_monitor_tone(opts, rate_hz, 0, 0U, segments, count, live_sink, c, &r) != 0 || c->bad_rate
        || c->samples > want || c->samples < want - 320) {
        std::fprintf(stderr, "%s: the run failed (output rate %d Hz), %lld samples read of %lld\n", name, c->bad_rate,
                     c->samples, want);
        fail = 1;
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    dsd_state_ext_free_all(state);
    std::free(state);
    std::free(opts);
    return fail;
}

/* A run whose stretches each end at their level, with no block louder than the reference; with no @p switches of the
   receiver the output generation stays and nothing plays silent. */
int
run_live(const char* name, int rate_hz, const LiveStretch* stretches, int count, int switches) {
    LiveChange c;
    int fail = live_run(name, rate_hz, stretches, count, &c);
    for (int i = 0; i < count; i++) {
        /* A stretch of a block or two is there to be changed again: only its loudness is judged. */
        const double want = kReferenceDbfs + stretches[i].level_db;
        const int settled = stretches[i].run.blocks > kSettleBlocks;
        const int off = settled && std::fabs(c.last[i] - want) > kReferenceTolDb;
        const int gain_off = settled && std::fabs(c.gain[i] - stretches[i].gain) > 1e-3;
        const int loud = c.blocks[i] > 0 && c.loudest[i] > kReferenceDbfs + 0.5;
        /* The filter it runs, by its coefficient; and the scale, which with the gain makes that filter's own up. */
        const float alpha = dsd_demod_deemph_alpha(rate_hz, stretches[i].tau_us);
        const int filter_off = c.tau_us[i] != stretches[i].tau_us || std::fabs(c.alpha[i] - alpha) > 1e-6f
                               || std::fabs((c.scale[i] * c.gain[i]) - own_gain(rate_hz, stretches[i].tau_us)) > 1e-3;
        /* A digital row runs the row's filters from its first 10 ms on. */
        const int row_off = (stretches[i].run.flags & RTL_STREAM_TEST_TONE_DIGITAL) != 0
                            && (c.quietest[i] < want - 0.5 || std::fabs(c.first_alpha[i] - alpha) > 1e-6f);
        if (off || loud || gain_off || filter_off || row_off) {
            std::fprintf(stderr,
                         "%s, %s: ends at %.3f dBFS RMS (want %.3f), blocks from %.3f to %.3f, gain %.4f (want %.4f), "
                         "de-emphasis %d us (want %d)\n",
                         name, stretches[i].name, c.last[i], want, c.quietest[i], c.loudest[i], c.gain[i],
                         stretches[i].gain, c.tau_us[i], stretches[i].tau_us);
            fail = 1;
        }
    }
    if (!switches && (c.generation != c.first_generation || c.silent != 0)) {
        std::fprintf(stderr, "%s: output generation %u, then %u, %d blocks silent\n", name, c.first_generation,
                     c.generation, c.silent);
        fail = 1;
    }
    return fail;
}

/* What the one-pole low-pass at @p cutoff_hz does to 1 kHz at 48 kHz, in dB. */
double
lpf_db_at_1khz(int cutoff_hz) {
    const double pole = std::exp(-2.0 * M_PI * (double)cutoff_hz / 48000.0);
    const double w = 2.0 * M_PI * 1000.0 / 48000.0;
    return 20.0 * std::log10((1.0 - pole) / std::sqrt(1.0 - (2.0 * pole * std::cos(w)) + (pole * pole)));
}

int
test_live_change(void) {
    const int fm = DSD_ANALOG_DEMOD_FM;
    const int am = DSD_ANALOG_DEMOD_AM;
    static const double k75 = 1.1047;
    static const double kNfm = 4.8123;
    int fail = 0;

    /* The stream opens on 75 us, and the gain stays that one's at the DSP rate through every change. Odd counts of 10 ms blocks: a change
       falls inside a decoder block. */
    static const struct {
        const char* name;
        int rate_hz;
        double gain;
    } kRates[] = {{"changed on the air at 48 kHz", 48000, k75}, {"changed on the air at 24 kHz", 24000, 1.1024}};

    for (const auto& rate : kRates) {
        for (int odd = 0; odd <= 1; odd++) {
            const LiveStretch rows[] = {
                {"75 us", {fm, 60 + odd, "75", NULL, 0, 0}, 75, rate.gain, 0.0},
                {"nfm", {fm, 60, "nfm", NULL, 0, 0}, 750, rate.gain, 0.0},
                {"off", {fm, 60, "off", NULL, 0, 0}, 0, rate.gain, 0.0},
                {"nfm again", {fm, 60, "nfm", NULL, 0, 0}, 750, rate.gain, 0.0},
                {"off for one block", {fm, 1, "off", NULL, 0, 0}, 0, rate.gain, 0.0},
                {"nfm behind it", {fm, 60, "nfm", NULL, 0, 0}, 750, rate.gain, 0.0},
                {"unset", {fm, 60, "", NULL, 0, 0}, 75, rate.gain, 0.0},
            };
            fail |= run_live(rate.name, rate.rate_hz, rows, 7, 0);
        }
    }
    /* The decoder is 300 ms behind when the setting changes, and catches up. */
    const LiveStretch behind[] = {
        {"off", {fm, 60, "off", NULL, 30, 0}, 0, k75, 0.0},
        {"nfm", {fm, 60, "nfm", NULL, 0, 0}, 750, k75, 0.0},
    };
    fail |= run_live("changed with audio waiting", 48000, behind, 2, 0);
    const int gap = RTL_STREAM_TEST_TONE_INPUT_GAP;
    const LiveStretch gaps[] = {
        {"75 us", {fm, 60, "75", NULL, 0, 0}, 75, k75, 0.0},
        {"nfm", {fm, 60, "nfm", NULL, 0, 0}, 750, k75, 0.0},
        {"nfm after a gap", {fm, 60, NULL, NULL, 0, gap}, 750, k75, 0.0},
    };
    fail |= run_live("changed before a gap in the input", 48000, gaps, 3, 0);
    const LiveStretch lane[] = {
        {"75 us", {fm, 60, "75", NULL, 0, 0}, 75, k75, 0.0},
        {"nfm", {fm, 60, "nfm", NULL, 0, 0}, 750, k75, 0.0},
        {"nfm, a lane asked for", {fm, 60, NULL, NULL, 0, RTL_STREAM_TEST_TONE_LANE}, 750, k75, 0.0},
        {"nfm, no more", {fm, 60, NULL, NULL, 0, 0}, 750, k75, 0.0},
    };
    fail |= run_live("changed before a voice lane is asked for", 48000, lane, 4, 0);
    /* The row's profile and the new settings land on the same block; the monitor takes them when it is back. */
    const LiveStretch row[] = {
        {"FM", {fm, 60, "75", "off", 0, 0}, 75, k75, 0.0},
        {"digital row", {fm, 60, "nfm", "400", 0, RTL_STREAM_TEST_TONE_DIGITAL}, 75, k75, 0.0},
        {"FM after it", {fm, 60, NULL, NULL, 0, 0}, 750, kNfm, lpf_db_at_1khz(400)},
        {"FM changed", {fm, 60, "off", "off", 0, 0}, 0, kNfm, 0.0},
        {"digital row after it", {fm, 60, NULL, NULL, 0, RTL_STREAM_TEST_TONE_DIGITAL}, 750, kNfm, lpf_db_at_1khz(400)},
    };
    fail |= run_live("changed at a digital scan row", 48000, row, 5, 1);
    /* A new reception: the switch back to FM takes the new value with the gain an open gives it. */
    const LiveStretch under_am[] = {
        {"FM off", {fm, 60, "off", NULL, 0, 0}, 0, k75, 0.0},
        {"AM", {am, 60, "nfm", NULL, 0, 0}, 0, 1.0, 0.0},
        {"FM after it", {fm, 60, NULL, NULL, 0, 0}, 750, kNfm, 0.0},
    };
    fail |= run_live("changed under AM", 48000, under_am, 3, 1);
    const LiveStretch lpf[] = {
        {"none", {fm, 60, NULL, "off", 0, 0}, 75, k75, 0.0},
        {"1000 Hz", {fm, 60, NULL, "1000", 0, 0}, 75, k75, lpf_db_at_1khz(1000)},
        {"400 Hz with nfm", {fm, 60, "nfm", "400", 0, 0}, 750, k75, lpf_db_at_1khz(400)},
        {"none again", {fm, 60, NULL, "off", 0, 0}, 750, k75, 0.0},
    };
    fail |= run_live("low-pass changed on FM", 48000, lpf, 4, 0);
    const LiveStretch lpf_am[] = {
        {"FM", {fm, 1, NULL, NULL, 0, 0}, 75, k75, 0.0},
        {"AM", {am, 60, NULL, "off", 0, 0}, 0, 1.0, 0.0},
        {"AM 1000 Hz", {am, 60, NULL, "1000", 0, 0}, 0, 1.0, lpf_db_at_1khz(1000)},
    };
    fail |= run_live("low-pass changed on AM", 48000, lpf_am, 3, 1);
    return fail;
}

/* A carrier 3.6 kHz off the centre leaves the discriminator at a level of its own, which the monitor's DC blocker takes
   out behind the filters: no change of either may let it through as a click. */
int
test_off_centre_carrier(void) {
    const int fm = DSD_ANALOG_DEMOD_FM;
    const int off = RTL_STREAM_TEST_TONE_OFF_CENTRE;
    const LiveStretch s[] = {
        {"settling", {fm, 100, "75", "off", 0, off}, 75, 0.0, 0.0},
        {"nfm", {fm, 40, "nfm", NULL, 0, off}, 750, 0.0, 0.0},
        {"unset", {fm, 40, "", NULL, 0, off}, 75, 0.0, 0.0},
        {"nfm, 100 Hz", {fm, 40, "nfm", "100", 0, off}, 750, 0.0, 0.0},
        {"100 Hz alone", {fm, 40, "off", NULL, 0, off}, 0, 0.0, 0.0},
        {"neither", {fm, 40, NULL, "off", 0, off}, 0, 0.0, 0.0},
        {"nfm from none", {fm, 40, "nfm", NULL, 0, off}, 750, 0.0, 0.0},
        {"nfm after a gap", {fm, 100, NULL, NULL, 0, off | RTL_STREAM_TEST_TONE_INPUT_GAP}, 750, 0.0, 0.0},
    };
    LiveChange c;
    int fail = live_run("off-centre carrier", 48000, s, 8, &c);
    /* The gap starts the DC blocker over, as an open does, and it settles as after one: what is left stays under the
       floor a carrier is told by (1e-9, DSD_ANALOG_RX_FLOOR_MEAN_SQUARE). */
    if (c.own_ms[7] > 1e-9 || c.own_ms[7] > 1.5 * c.own_ms[0]) {
        std::fprintf(stderr, "off-centre carrier: mean square %.3g after a gap, %.3g after the open\n", c.own_ms[7],
                     c.own_ms[0]);
        fail = 1;
    }
    for (int i = 1; i < 7; i++) {
        if (c.loudest[i] > -60.0) {
            std::fprintf(stderr, "off-centre carrier, %s: a block at %.1f dBFS RMS, want silence\n", s[i].name,
                         c.loudest[i]);
            fail = 1;
        }
    }
    return fail;
}

} // namespace

int
main(void) {
    (void)dsd_test_unsetenv("DSD_NEO_RESAMP"); /* every run here is measured at 48 kHz out */
    (void)dsd_test_unsetenv("DSD_NEO_AUDIO_LPF");
    dsd_rtl_stream_metrics_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.stream_generation = rtl_stream_output_generation;
    hooks.monitor_deemph_gain = rtl_stream_monitor_deemph_gain;
    dsd_rtl_stream_metrics_hooks_set(&hooks);

    static const RateCase kRates[] = {
        {"live 48 kHz", 48000, 0, 0U},
        {"live 24 kHz", 24000, 0, 0U},
        {"live forced 78125 Hz", 48000, 78125, 0U},
        {"replay 96 kHz decimated by 2", 48000, 0, 2U},
    };
    static const DeemphCase kDeemph[] = {
        {"de-emphasis off", "off", 0},
        {"50 us", "50", 50},
        {"75 us (default)", NULL, 75},
        {"750 us (nfm)", "nfm", 750},
    };
    int fail = 0;
    for (const RateCase& rc : kRates) {
        double off_level = 0.0;
        for (const DeemphCase& dc : kDeemph) {
            double fm = 0.0;
            fail |= run_case(rc, dc, &fm);
            if (dc.tau_us == 0) {
                off_level = fm;
            } else if (std::fabs(fm - off_level) > kAgreeTolDb) {
                std::fprintf(stderr, "%s, %s: FM %.3f dBFS, %.3f with none\n", rc.name, dc.name, fm, off_level);
                fail = 1;
            }
        }
    }
    fail |= test_session_resets_gain();
    (void)dsd_test_unsetenv("DSD_NEO_DEEMPH");
    dsd_neo_config_init();
    fail |= test_live_change();
    fail |= test_off_centre_carrier();
    (void)dsd_test_unsetenv("DSD_NEO_DEEMPH");
    dsd_neo_config_init();
    dsd_rtl_stream_metrics_hooks_set(NULL);
    if (fail) {
        return 1;
    }
    std::printf("IO_RTL_MONITOR_DEEMPH: OK\n");
    return 0;
}
