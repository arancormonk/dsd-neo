// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #806: an I/Q replay runs the chain its live stream ran. A sidecar of a chain the device forced (an Airspy's
 * 2.5 MS/s, say) keeps its recorded passes and runs the live I/Q rate step after them, with the squelches' noise model
 * for that step; every other replay runs none. Each case plans a sidecar as a replay of the options plans it
 * (dsd_iq_replay_plan_rate() with the stream's request and filter domain), opens it, and runs noise through the
 * demodulator and the output chain.
 *
 * - The step, per family: FSK, CQPSK and the audio monitor emit at the rates the plan says, from the capture rate.
 * - post_downsample 1 to 4, for a recorded step and for a chain that does not step: the audio monitor runs at the
 *   complex rate over post, FSK and CQPSK at the complex rate.
 * - TETRA through the step: a forced chain whose passes reach 72 kHz steps there and the TETRA chain runs.
 * - A-B4: an RTL-SDR's EDACS sidecar is not forced, so digital_resample=auto leaves its FSK output at 72 kHz, where a
 *   device-forced one is resampled to 48 kHz for 9600 sym/s; below 48 kHz auto resamples either.
 * - The filter domain the planner takes: none for the analog monitor and for TETRA where its own filter runs at the
 *   recorded rate; the digital ceiling for every other digital mode, and for TETRA under an override its filter does
 *   not run with or with the channel filter off.
 * - Issue #899: the reader's resampler and the step never run together. Every stepped open reads the capture at its
 *   own rate (no reader); a resampled one (48 kHz TETRA to 72 kHz) publishes its reader's plan, builds the
 *   squelches' noise model for it and designs the auto squelch's plan from it before samples arrive, and runs no step;
 *   a stepped open right after it drops both.
 */

#include <atomic>
#include <cmath>
#include <cstdio>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/dsp/demod_state.h>
#include <dsd-neo/io/iq_replay.h>
#include <dsd-neo/io/iq_types.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/digital_channel.h>
#include <stdint.h>
#include <thread>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "rtl_stream_test_support.h"
#include "test_env.h"

namespace {

int
expect_eq(const char* label, long long got, long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s: got=%lld want=%lld\n", label, got, want);
        return 1;
    }
    return 0;
}

/* The step and the channel filter hold back their look-ahead, so a run emits up to that many fewer outputs than its
   input gives at the output rate, never more: at most the 288-tap channel filter's half and the step's tail (under
   100 inputs at these ratios) at the complex rate. */
int
expect_emitted(const char* label, long long got, long long input_pairs, long long out_rate_hz, long long capture_hz) {
    const long long most = input_pairs * out_rate_hz / capture_hz;
    const long long least = most - (144 + 100) * out_rate_hz / 48000 - 4;
    if (got < least || got > most) {
        DSD_FPRINTF(stderr, "FAIL: %s: got=%lld want %lld..%lld\n", label, got, least, most);
        return 1;
    }
    return 0;
}

void
dmr(dsd_opts* o) {
    o->frame_dmr = 1;
    o->mod_c4fm = 1;
}

void
p25_cqpsk(dsd_opts* o) {
    o->frame_p25p1 = 1;
    o->mod_qpsk = 1;
}

void
nfm(dsd_opts* o) {
    o->analog_only = 1;
    o->monitor_input_audio = 1;
    o->analog_demod = DSD_ANALOG_DEMOD_FM;
}

void
edacs(dsd_opts* o) {
    o->frame_provoice = 1;
    o->mod_gfsk = 1;
}

void
tetra(dsd_opts* o) {
    o->frame_tetra = 1;
    o->mod_qpsk = 1;
}

/* A sidecar of @p rate_hz over @p base and @p post for a @p bw_khz DSP bandwidth, with no rate chain recorded. */
dsd_iq_replay_config
sidecar(uint32_t rate_hz, uint32_t base, uint32_t post, int bw_khz) {
    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.container = DSD_IQ_REPLAY_CONTAINER_SIDECAR;
    cfg.format = DSD_IQ_FORMAT_CF32;
    cfg.sample_rate_hz = rate_hz;
    cfg.base_decimation = base;
    cfg.post_downsample = post;
    cfg.demod_rate_hz = rate_hz / base / post;
    cfg.rtl_dsp_bw_khz = bw_khz;
    cfg.recorded_dsp_bw_khz = bw_khz;
    return cfg;
}

/* The sidecar a live forced chain writes: its nominal rate, forced, and the step to @p dsp_hz by @p L / @p M. */
dsd_iq_replay_config
stepped_sidecar(uint32_t rate_hz, uint32_t base, uint32_t post, int bw_khz, uint32_t dsp_hz, uint32_t L, uint32_t M) {
    dsd_iq_replay_config cfg = sidecar(rate_hz, base, post, bw_khz);
    cfg.rate_chain.has_nominal = 1;
    cfg.rate_chain.nominal_rate_hz = rate_hz;
    cfg.rate_chain.has_forced = 1;
    cfg.rate_chain.device_forced = 1;
    cfg.rate_chain.has_step = 1;
    cfg.rate_chain.dsp_rate_hz = dsp_hz;
    cfg.rate_chain.step_l = L;
    cfg.rate_chain.step_m = M;
    return cfg;
}

/* Plan and run @p cfg for the options @p configure sets (digital_resample=auto), 10 blocks of 10 ms of input. */
int
run(const char* label, void (*configure)(dsd_opts*), const dsd_iq_replay_config* cfg, dsd_iq_replay_rate_plan* plan,
    rtl_stream_test_post_chain_result* r) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    configure(&opts);
    opts.digital_resample_mode = DSD_DIGITAL_RESAMPLE_AUTO;
    char sub[192];
    DSD_SNPRINTF(sub, sizeof sub, "%s: planned and opened", label);
    const int pairs = (int)(cfg->sample_rate_hz / 100U);
    return expect_eq(sub, rtl_stream_test_replay_planned_chain(&opts, cfg, 10, pairs, plan, r), 0);
}

/* The step's state after a stepped open: running @p L / @p M, its squelch model built, forced, at @p complex_hz. */
int
expect_stepped(const char* label, const rtl_stream_test_post_chain_result* r, int L, int M, int complex_hz) {
    char sub[192];
    int rc = 0;
    DSD_SNPRINTF(sub, sizeof sub, "%s: the step runs %d/%d", label, L, M);
    rc |= expect_eq(sub, r->step_enabled && r->step_l == L && r->step_m == M, 1);
    DSD_SNPRINTF(sub, sizeof sub, "%s: the squelches' noise model is the step's", label);
    rc |= expect_eq(sub, r->squelch_step_model, 1);
    DSD_SNPRINTF(sub, sizeof sub, "%s: no reader resampler with the step, nor its model", label);
    rc |= expect_eq(sub, r->reader_enabled == 0 && r->reader_in_hz == 0 && r->squelch_reader_model == 0, 1);
    DSD_SNPRINTF(sub, sizeof sub, "%s: forced", label);
    rc |= expect_eq(sub, r->forced, 1);
    DSD_SNPRINTF(sub, sizeof sub, "%s: complex rate", label);
    rc |= expect_eq(sub, r->complex_rate_hz, complex_hz);
    return rc;
}

/* An Airspy capture at 2.5 MS/s, 3 MS/s or 312.5 kS/s for a 48 kHz bandwidth, written before the step fields: its
   passes and the live step to 48 kHz, for FSK, CQPSK and the audio monitor. */
int
test_forced_capture_steps(void) {
    static const struct {
        const char* name;
        uint32_t rate_hz;
        uint32_t base;
        int passes;
        int L;
        int M;
    } k_cases[] = {
        {"2.5 MS/s base 32", 2500000U, 32U, 5, 384, 625},
        {"3 MS/s base 32", 3000000U, 32U, 5, 64, 125},
        {"312.5 kS/s base 4", 312500U, 4U, 2, 384, 625},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        const dsd_iq_replay_config cfg = sidecar(k_cases[i].rate_hz, k_cases[i].base, 1U, 48);
        const long long fs = k_cases[i].rate_hz;
        char label[160];
        dsd_iq_replay_rate_plan plan;
        rtl_stream_test_post_chain_result r{};

        DSD_SNPRINTF(label, sizeof label, "DMR %s", k_cases[i].name);
        rc |= run(label, dmr, &cfg, &plan, &r);
        rc |= expect_stepped(label, &r, k_cases[i].L, k_cases[i].M, 48000);
        rc |= expect_eq(label, r.passes, k_cases[i].passes);
        rc |= expect_eq(label, r.fsk_sample_rate_hz, 48000);
        rc |= expect_eq(label, r.output_rate_hz, 48000);
        rc |= expect_emitted(label, r.emitted, r.input_pairs, 48000, fs);

        DSD_SNPRINTF(label, sizeof label, "P25 CQPSK %s", k_cases[i].name);
        rc |= run(label, p25_cqpsk, &cfg, &plan, &r);
        rc |= expect_stepped(label, &r, k_cases[i].L, k_cases[i].M, 48000);
        rc |= expect_eq(label, r.ted_sps, 10);
        rc |= expect_emitted(label, r.emitted, r.input_pairs, 4800, fs);

        DSD_SNPRINTF(label, sizeof label, "NFM %s", k_cases[i].name);
        rc |= run(label, nfm, &cfg, &plan, &r);
        rc |= expect_stepped(label, &r, k_cases[i].L, k_cases[i].M, 48000);
        rc |= expect_eq(label, r.rate_out_hz, 48000);
        rc |= expect_emitted(label, r.emitted, r.input_pairs, (long long)r.output_rate_hz, fs);
    }
    return rc;
}

/* post_downsample 1 to 4, through the planner: a recorded step at 312.5 kS/s to 48 kHz, and a chain at 24 kHz x post
   that does not step (kept within the digital filter domain). FSK and CQPSK run at the complex rate; the audio monitor
   at it over post, which its output resampler takes to the output rate. */
int
test_post_counts(void) {
    int rc = 0;
    for (uint32_t post = 1U; post <= 4U; post++) {
        const dsd_iq_replay_config stepped = stepped_sidecar(312500U, 4U, post, 48, 48000U, 384U, 625U);
        const dsd_iq_replay_config plain = sidecar(24000U * post, 1U, post, 24);
        const dsd_iq_replay_config* cfgs[2] = {&stepped, &plain};
        for (int c = 0; c < 2; c++) {
            const dsd_iq_replay_config* cfg = cfgs[c];
            const long long fs = cfg->sample_rate_hz;
            const int complex_hz = c == 0 ? 48000 : (int)(24000U * post);
            const char* kind = c == 0 ? "stepped" : "unstepped";
            char label[160];
            dsd_iq_replay_rate_plan plan;
            rtl_stream_test_post_chain_result r{};

            DSD_SNPRINTF(label, sizeof label, "%s post %u DMR", kind, post);
            rc |= run(label, dmr, cfg, &plan, &r);
            rc |= expect_eq(label, r.step_enabled, c == 0);
            rc |= expect_eq(label, r.complex_rate_hz, complex_hz);
            rc |= expect_eq(label, r.fsk_sample_rate_hz, complex_hz);
            rc |= expect_emitted(label, r.emitted, r.input_pairs, (long long)r.output_rate_hz, fs);

            DSD_SNPRINTF(label, sizeof label, "%s post %u P25 CQPSK", kind, post);
            rc |= run(label, p25_cqpsk, cfg, &plan, &r);
            rc |= expect_eq(label, r.complex_rate_hz, complex_hz);
            rc |= expect_emitted(label, r.emitted, r.input_pairs, 4800, fs);

            DSD_SNPRINTF(label, sizeof label, "%s post %u NFM", kind, post);
            rc |= run(label, nfm, cfg, &plan, &r);
            rc |= expect_eq(label, r.complex_rate_hz, complex_hz);
            rc |= expect_eq(label, r.rate_out_hz, complex_hz / (int)post);
            rc |= expect_emitted(label, r.emitted, r.input_pairs, (long long)r.output_rate_hz, fs);
        }
    }
    return rc;
}

/* TETRA through the step: an Airspy capture recorded at a 48 kHz bandwidth replays TETRA at 72 kHz, stepped 576/625
   after its 5 passes, and the TETRA chain runs there (before, the reader resampled 2.5 MS/s to 2.304 MS/s). */
int
test_tetra_through_step(void) {
    int rc = 0;
    const dsd_iq_replay_config cfg = sidecar(2500000U, 32U, 1U, 48);
    dsd_iq_replay_rate_plan plan;
    rtl_stream_test_post_chain_result r{};
    rc |= run("TETRA 2.5 MS/s base 32", tetra, &cfg, &plan, &r);
    rc |= expect_stepped("TETRA 2.5 MS/s base 32", &r, 576, 625, 72000);
    rc |= expect_eq("TETRA 2.5 MS/s base 32: not resampled", plan.resample, 0);
    rc |= expect_eq("TETRA 2.5 MS/s base 32: 4 samples per symbol", r.ted_sps, 4);
    rc |= expect_eq("TETRA 2.5 MS/s base 32: the TETRA chain runs", r.tetra_chain, 1);
    return rc;
}

/* A-B4: an RTL-SDR's EDACS capture (no forced flag recorded) is not forced. At 72 kHz (1.152 MS/s, base 16) auto leaves
   the 9600 sym/s FSK output there, as the live RTL-SDR ran it, where a capture the device forced to it is resampled to
   48 kHz. At 24 kHz (1.536 MS/s, base 64) auto resamples both. */
int
test_derived_forced_edacs(void) {
    int rc = 0;
    const dsd_iq_replay_config rtl = sidecar(1536000U, 64U, 1U, 24);
    dsd_iq_replay_rate_plan plan;
    rtl_stream_test_post_chain_result r{};
    rc |= run("EDACS RTL 24 kHz", edacs, &rtl, &plan, &r);
    rc |= expect_eq("EDACS RTL 24 kHz: not forced, derived",
                    r.forced == 0 && plan.forced_provenance == DSD_IQ_REPLAY_FORCED_DERIVED, 1);
    rc |= expect_eq("EDACS RTL 24 kHz: no step", r.step_enabled, 0);
    rc |= expect_eq("EDACS RTL 24 kHz: FSK resampled to 48 kHz", r.output_rate_hz, 48000);
    rc |= expect_emitted("EDACS RTL 24 kHz: samples at 48 kHz", r.emitted, r.input_pairs, 48000, 1536000);
    const dsd_iq_replay_config rtl72 = sidecar(1152000U, 16U, 1U, 72);
    rc |= run("EDACS RTL 72 kHz", edacs, &rtl72, &plan, &r);
    rc |= expect_eq("EDACS RTL 72 kHz: not forced, derived",
                    r.forced == 0 && plan.forced_provenance == DSD_IQ_REPLAY_FORCED_DERIVED, 1);
    rc |= expect_eq("EDACS RTL 72 kHz: no FSK resample", r.output_rate_hz, 72000);
    rc |= expect_emitted("EDACS RTL 72 kHz: samples at 72 kHz", r.emitted, r.input_pairs, 72000, 1152000);
    /* An RTL-SDR that read back 1 Hz under its request (§2): planned from the request, kept, not forced, no step. */
    const dsd_iq_replay_config rtl_off = sidecar(1535999U, 32U, 1U, 48);
    rc |= run("DMR RTL read back 1535999", dmr, &rtl_off, &plan, &r);
    rc |= expect_eq("DMR RTL read back 1535999: kept, not resampled", plan.resample == 0 && r.passes == 5, 1);
    rc |= expect_eq("DMR RTL read back 1535999: 48000 Hz, no step, not forced",
                    r.complex_rate_hz == 48000 && r.step_enabled == 0 && r.forced == 0, 1);
    dsd_iq_replay_config forced = sidecar(1536000U, 64U, 1U, 24);
    forced.rate_chain.has_forced = 1;
    forced.rate_chain.device_forced = 1;
    rc |= run("EDACS forced 24 kHz", edacs, &forced, &plan, &r);
    rc |= expect_eq("EDACS forced 24 kHz: recorded forced", r.forced, 1);
    rc |= expect_eq("EDACS forced 24 kHz: resampled to 48 kHz", r.output_rate_hz, 48000);
    dsd_iq_replay_config forced72 = sidecar(1152000U, 16U, 1U, 72);
    forced72.rate_chain.has_forced = 1;
    forced72.rate_chain.device_forced = 1;
    rc |= run("EDACS forced 72 kHz", edacs, &forced72, &plan, &r);
    rc |= expect_eq("EDACS forced 72 kHz: recorded forced", r.forced, 1);
    rc |= expect_eq("EDACS forced 72 kHz: resampled to 48 kHz", r.output_rate_hz, 48000);
    return rc;
}

/* The filter domain the replay planner takes (§13.8): which channel filter the mode will run decides it. */
int
test_filter_domain_input(void) {
    int rc = 0;
    static dsd_opts opts;
    const dsd_iq_replay_config cc144 = sidecar(144000U, 1U, 1U, 144);
    const dsd_iq_replay_config cc72 = sidecar(144000U, 2U, 1U, 72);
    const uint32_t digital = DSD_DIGITAL_CHANNEL_MAX_RATE_HZ;
    DSD_MEMSET(&opts, 0, sizeof opts);
    tetra(&opts);
    rc |= expect_eq("TETRA at 144 kHz: its own filter, no ceiling",
                    rtl_stream_test_replay_filter_domain_hz(&opts, &cc144), 0);
    const dsd_iq_replay_config cc144_off = sidecar(144010U, 1U, 1U, 144);
    rc |= expect_eq("TETRA at 144010 Hz (in tolerance of 144 kHz): its own filter",
                    rtl_stream_test_replay_filter_domain_hz(&opts, &cc144_off), 0);
    rc |= expect_eq("TETRA at 72 kHz: no ceiling", rtl_stream_test_replay_filter_domain_hz(&opts, &cc72), 0);
    opts.tetra_uplink = 1;
    rc |= expect_eq("TETRA uplink at 144 kHz: its own filter, no ceiling",
                    rtl_stream_test_replay_filter_domain_hz(&opts, &cc144), 0);
    opts.tetra_uplink = 0;
    (void)dsd_test_setenv("DSD_NEO_CHANNEL_LPF", "0", 1);
    dsd_neo_config_init();
    rc |= expect_eq("TETRA with the channel filter off: the digital ceiling",
                    rtl_stream_test_replay_filter_domain_hz(&opts, &cc144), digital);
    (void)dsd_test_unsetenv("DSD_NEO_CHANNEL_LPF");
    dsd_neo_config_init();
    DSD_MEMSET(&opts, 0, sizeof opts);
    p25_cqpsk(&opts);
    rc |= expect_eq("P25: the digital ceiling", rtl_stream_test_replay_filter_domain_hz(&opts, &cc144), digital);
    DSD_MEMSET(&opts, 0, sizeof opts);
    nfm(&opts);
    rc |= expect_eq("the analog monitor: no ceiling", rtl_stream_test_replay_filter_domain_hz(&opts, &cc144), 0);

    /* Planned and run: P25 on the 144 kHz capture folds a pass to 72 kHz; TETRA keeps 144 kHz. */
    dsd_iq_replay_rate_plan plan;
    rtl_stream_test_post_chain_result r{};
    rc |= run("P25 on a 144 kHz capture", p25_cqpsk, &cc144, &plan, &r);
    rc |=
        expect_eq("P25 on a 144 kHz capture: one more pass to 72 kHz", r.passes == 1 && r.complex_rate_hz == 72000, 1);
    rc |= run("TETRA on a 144 kHz capture", tetra, &cc144, &plan, &r);
    rc |= expect_eq("TETRA on a 144 kHz capture: 144 kHz", r.passes == 0 && r.complex_rate_hz == 144000, 1);
    return rc;
}

} // namespace

/* Issue #899: a 48 kHz TETRA capture replays resampled to 72 kHz: the reader's plan (48 kHz to 72 kHz, protecting
   0.45 x 72 kHz) is published, with no squelch noise model for a digital chain that never runs a dynamic squelch (it
   would hold memory for nothing), and no step runs. An Airspy capture opened next
   steps with the reader off and its model released. */
static int
test_reader_and_step_never_together(void) {
    int rc = 0;
    const dsd_iq_replay_config resampled = sidecar(48000U, 1U, 1U, 48);
    dsd_iq_replay_rate_plan plan;
    rtl_stream_test_post_chain_result r{};
    rc |= run("TETRA 48 kHz resampled", tetra, &resampled, &plan, &r);
    rc |= expect_eq("TETRA 48 kHz resampled: resampled", plan.resample, 1);
    rc |= expect_eq("TETRA 48 kHz resampled: the reader's plan",
                    r.reader_enabled == 1 && r.reader_in_hz == 48000 && r.reader_out_hz == 72000
                        && r.reader_protect_hz == 32400,
                    1);
    rc |= expect_eq("TETRA 48 kHz resampled: no squelch noise model on a digital chain", r.squelch_reader_model, 0);
    rc |= expect_eq("TETRA 48 kHz resampled: no step", r.step_enabled, 0);
    rc |= expect_eq("TETRA 48 kHz resampled: no floor plan for a chain the auto squelch never runs on",
                    r.squelch_plan_designs, 0);

    /* The NFM monitor on an 8 kHz capture with 16 kHz asked for: resampled, and the auto squelch's plan designed at
       the open from the reader's model, before samples arrive. */
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    nfm(&opts);
    opts.digital_resample_mode = DSD_DIGITAL_RESAMPLE_AUTO;
    dsd_opts_set_rtl_dsp_bw(&opts, 16, DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    const dsd_iq_replay_config narrow = sidecar(8000U, 1U, 1U, 8);
    rc |= expect_eq("NFM 8 kHz read into 16 kHz: planned and opened",
                    rtl_stream_test_replay_planned_chain(&opts, &narrow, 10, 80, &plan, &r), 0);
    rc |= expect_eq("NFM 8 kHz read into 16 kHz: the reader's plan",
                    r.reader_enabled == 1 && r.reader_in_hz == 8000 && r.reader_out_hz == 16000
                        && r.reader_protect_hz == 7200 && r.squelch_reader_model == 1 && r.step_enabled == 0,
                    1);
    rc |= expect_eq("NFM 8 kHz read into 16 kHz: the floor plan designed at the open, before samples",
                    r.squelch_plan_designs == 1 && r.squelch_plan_valid == 1, 1);

    const dsd_iq_replay_config forced = sidecar(2500000U, 32U, 1U, 48);
    rc |= run("DMR 2.5 MS/s after the resampled replay", dmr, &forced, &plan, &r);
    rc |= expect_stepped("DMR 2.5 MS/s after the resampled replay", &r, 384, 625, 48000);
    return rc;
}

/* A realtime replay's write deadline is the pass's start plus the samples' time at the replay's rate. The time of a
   sample count past 2^64 / 1e9 (1.84e10 samples: two hours of a 2.4 MS/s pass) must not wrap, or every later deadline
   lies in the past and the replay runs flat out. */
static int
test_realtime_deadline_long_pass(void) {
    int rc = 0;
    const uint64_t start_ns = 5000000000ULL;
    const uint64_t wrap = 18446744074ULL; /* the first count whose product with 1e9 exceeds 2^64 - 1 */
    const uint32_t rates[] = {48000U, 2400000U, 3200000U};
    for (size_t i = 0; i < sizeof rates / sizeof rates[0]; i++) {
        const uint64_t rate = rates[i];
        const uint64_t counts[] = {wrap - 1U, wrap, wrap + rate, 100U * wrap};
        uint64_t previous = 0U;
        for (size_t k = 0; k < sizeof counts / sizeof counts[0]; k++) {
            const uint64_t n = counts[k];
            const uint64_t got = rtl_device_test_replay_wait_deadline_ns((int)(k & 1U), rates[i], start_ns, n);
            /* The time in double precision, independent of the integer split: within a microsecond. */
            const double want_ns = (double)n * 1.0e9 / (double)rate;
            const double got_ns = (double)(got - start_ns);
            char label[96];
            DSD_SNPRINTF(label, sizeof label, "deadline at %llu samples, %u Hz", (unsigned long long)n, rates[i]);
            rc |= expect_eq(label, got >= start_ns && std::fabs(got_ns - want_ns) <= 1000.0, 1);
            DSD_SNPRINTF(label, sizeof label, "deadline at %llu samples, %u Hz, after the last", (unsigned long long)n,
                         rates[i]);
            rc |= expect_eq(label, got > previous, 1);
            previous = got;
        }
    }
    /* A count whose time does not fit 64 bits of ns (a sidecar's absurd MUTE) saturates: the replay waits rather than
       running ahead on a wrapped deadline. */
    for (int enqueue = 0; enqueue < 2; enqueue++) {
        rc |=
            expect_eq("an unrepresentable deadline saturates",
                      rtl_device_test_replay_wait_deadline_ns(enqueue, 48000U, start_ns, UINT64_MAX) == UINT64_MAX, 1);
        rc |= expect_eq(
            "a MUTE of 584 years saturates",
            rtl_device_test_replay_wait_deadline_ns(enqueue, 48000U, start_ns, 885443715538059ULL) == UINT64_MAX, 1);
    }
    for (int enqueue = 0; enqueue < 2; enqueue++) {
        for (size_t k = 0; k < 4U; k++) {
            const uint64_t n = wrap + (uint64_t)k * 1000003ULL;
            const uint64_t got = rtl_device_test_replay_wait_deadline_ns(enqueue, 2400000U, start_ns, n);
            const double want_ns = (double)n * 1.0e9 / 2400000.0;
            rc |= expect_eq(enqueue ? "the enqueue wait's deadline past the wrap"
                                    : "the timeline wait's deadline past the wrap",
                            got >= start_ns && std::fabs((double)(got - start_ns) - want_ns) <= 1000.0, 1);
        }
    }
    return rc;
}

/* The deadline seam is per thread: two threads checking deadlines at once each get their own, so a replay waiting on
 * its reader thread meanwhile is never handed another caller's (TSan names any sharing). */
static int
test_deadline_seam_per_thread(void) {
    std::atomic<int> wrong{0};
    auto check = [&wrong](uint32_t rate) {
        for (uint64_t n = 1U; n <= 20000U; n++) {
            const uint64_t got = rtl_device_test_replay_wait_deadline_ns((int)(n & 1U), rate, 0U, n * rate);
            if (got != n * 1000000000ULL) {
                wrong.fetch_add(1);
            }
        }
    };
    std::thread a(check, 48000U);
    std::thread b(check, 2400000U);
    a.join();
    b.join();
    return expect_eq("each thread's deadline is its own", wrong.load(), 0);
}

int
main(void) {
    int rc = 0;
    /* The caller's own resampler target or CQPSK override is not what these cases expect. */
    (void)dsd_test_unsetenv("DSD_NEO_RESAMP");
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    dsd_neo_config_init();
    rc |= test_realtime_deadline_long_pass();
    rc |= test_deadline_seam_per_thread();
    rc |= test_forced_capture_steps();
    rc |= test_post_counts();
    rc |= test_tetra_through_step();
    rc |= test_derived_forced_edacs();
    rc |= test_filter_domain_input();
    rc |= test_reader_and_step_never_together();
    if (rc == 0) {
        std::printf("IO_RTL_REPLAY_STEP: OK\n");
    }
    return rc;
}
