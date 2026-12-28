// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/dsp/costas.h>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/dsp/demod_state.h>
#include <dsd-neo/dsp/fsk_modem.h>
#include <dsd-neo/dsp/snr_bias.h>
#include <dsd-neo/io/rate_plan.h>
#include <dsd-neo/io/rtl_demod_config.h>
#include <dsd-neo/io/rtl_metrics.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/mem.h>
#include <dsd-neo/runtime/ring.h>
#include <mutex>
#include <stdint.h>
#include <string>
#include <thread>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "rtl_stream_shared.hpp"
#include "rtl_stream_test_support.h"
#include "test_env.h"

extern demod_state demod;
extern std::atomic<double> g_snr_c4fm_db;
extern std::atomic<double> g_snr_gfsk_db;
extern std::atomic<double> g_snr_qpsk_db;

/* A zeroed demod_state from the aligned allocator (its members need 64-byte alignment, which calloc() does not give);
 * release it with dsd_neo_aligned_free(). */
static demod_state*
alloc_zeroed_demod(void) {
    demod_state* demod = static_cast<demod_state*>(dsd_neo_aligned_malloc(sizeof(demod_state)));
    if (demod) {
        DSD_MEMSET(demod, 0, sizeof(*demod));
    }
    return demod;
}

#if defined(DSD_NEO_TEST_ALIGNED_MALLOC_WRAP)
/* GNU ld --wrap seam: fails the resampler's tap and history allocations on demand (issue #633). */
static int g_fail_aligned_malloc = 0;

// GNU ld --wrap requires these exact external symbol names.
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
extern "C" void* __real_dsd_neo_aligned_malloc(size_t size);

extern "C" void*
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_dsd_neo_aligned_malloc(size_t size) {
    if (g_fail_aligned_malloc) {
        return NULL;
    }
    return __real_dsd_neo_aligned_malloc(size);
}
#endif

static int
is_fsk_output_kind(int kind) {
    return kind == DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
}

static int
expect_int_eq(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got=%d want=%d\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_double_near(const char* label, double got, double want, double tolerance) {
    if (fabs(got - want) > tolerance) {
        DSD_FPRINTF(stderr, "%s: got=%f want=%f tolerance=%f\n", label, got, want, tolerance);
        return 1;
    }
    return 0;
}

static int
expect_size_eq(const char* label, size_t got, size_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got=%zu want=%zu\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_generation_eq(const char* label, uint32_t before, uint32_t after) {
    if (before != after) {
        DSD_FPRINTF(stderr, "%s: before=%u after=%u\n", label, before, after);
        return 1;
    }
    return 0;
}

static int
expect_generation_changed(const char* label, uint32_t before, uint32_t after) {
    if (before == after) {
        DSD_FPRINTF(stderr, "%s: before=%u after=%u\n", label, before, after);
        return 1;
    }
    return 0;
}

static int
expect_sps(const char* label, const dsd_opts& opts, int rate_hz, int want_sps, int want_profile) {
    static demod_state demod;
    output_state output;
    DSD_MEMSET(&demod, 0, sizeof(demod));
    DSD_MEMSET(&output, 0, sizeof(output));
    demod.cqpsk_enable = opts.mod_qpsk ? 1 : 0;
    demod.rate_out = rate_hz;
    demod.complex_rate = rate_hz;
    output.rate = static_cast<unsigned int>(rate_hz);

    rtl_demod_maybe_refresh_ted_sps_after_rate_change(&demod, &opts, &output, /*preserve_active_profile=*/0);
    if (demod.ted_sps != want_sps) {
        DSD_FPRINTF(stderr, "%s: got ted_sps=%d want=%d\n", label, demod.ted_sps, want_sps);
        return 1;
    }
    if (want_profile >= 0 && demod.channel_lpf_profile != want_profile) {
        DSD_FPRINTF(stderr, "%s: got channel_lpf_profile=%d want=%d\n", label, demod.channel_lpf_profile, want_profile);
        return 1;
    }
    return 0;
}

/*
 * Retunes must keep the symbol profile the front end is already on (whatever the SPS hunt, the
 * trunking engine, or the operator last published) and recompute only the timing SPS for the
 * current output rate. Re-deriving the profile from the option flags here snapped multi-protocol
 * runs back to 4800/4 on every hop.
 */
static int
expect_preserved_profile(const char* label, const dsd_opts* opts, int rate_hz, int seed_rate, int seed_levels,
                         int want_rate, int want_levels, int want_sps) {
    static demod_state demod;
    output_state output;
    DSD_MEMSET(&demod, 0, sizeof(demod));
    DSD_MEMSET(&output, 0, sizeof(output));
    demod.output_kind = DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    demod.rate_out = rate_hz;
    demod.complex_rate = rate_hz;
    demod.symbol_rate_hz = seed_rate;
    demod.symbol_levels = seed_levels;
    output.rate = static_cast<unsigned int>(rate_hz);

    rtl_demod_maybe_refresh_ted_sps_after_rate_change(&demod, opts, &output, /*preserve_active_profile=*/1);

    int rc = 0;
    rc |= expect_int_eq(label, demod.symbol_rate_hz, want_rate);
    rc |= expect_int_eq(label, demod.symbol_levels, want_levels);
    rc |= expect_int_eq(label, demod.ted_sps, want_sps);
    return rc;
}

static int
expect_retune_preserves_active_profile(void) {
    int rc = 0;

    /* Multi-protocol opts: opts_symbol_rate_hz() answers 4800 because the enabled decoders span
     * more than one rate class, which is what -fa always looks like. */
    static dsd_opts fa_opts;
    DSD_MEMSET(&fa_opts, 0, sizeof(fa_opts));
    fa_opts.frame_dmr = 1;
    fa_opts.frame_nxdn48 = 1;

    rc |= expect_preserved_profile("retune keeps hunt profile 2400/4", &fa_opts, 48000, 2400, 4, 2400, 4, 20);
    rc |= expect_preserved_profile("retune keeps hunt profile at 24 kHz", &fa_opts, 24000, 2400, 4, 2400, 4, 10);
    rc |= expect_preserved_profile("retune keeps two-level profile", &fa_opts, 48000, 4800, 2, 4800, 2, 10);

    static dsd_opts fa_provoice;
    DSD_MEMSET(&fa_provoice, 0, sizeof(fa_provoice));
    fa_provoice.frame_dmr = 1;
    fa_provoice.frame_provoice = 1;
    rc |= expect_preserved_profile("retune keeps ProVoice 9600/2", &fa_provoice, 48000, 9600, 2, 9600, 2, 5);

    /* The mod_qpsk snap to 4800 belongs to stream open only. */
    static dsd_opts p25p1_qpsk_opts;
    DSD_MEMSET(&p25p1_qpsk_opts, 0, sizeof(p25p1_qpsk_opts));
    p25p1_qpsk_opts.frame_p25p1 = 1;
    p25p1_qpsk_opts.mod_qpsk = 1;
    rc |= expect_preserved_profile("retune does not snap QPSK to 4800", &p25p1_qpsk_opts, 48000, 2400, 4, 2400, 4, 20);

    /* Replay RESET events reach the refresh with no opts at all. */
    rc |= expect_preserved_profile("replay reset keeps 9600/2 without opts", NULL, 48000, 9600, 2, 9600, 2, 5);
    rc |= expect_preserved_profile("replay reset keeps 2400/4 without opts", NULL, 48000, 2400, 4, 2400, 4, 20);

    /* An unset profile still falls back to the opts-derived default. */
    rc |= expect_preserved_profile("unset profile falls back to opts", &fa_opts, 48000, 0, 0, 4800, 4, 10);
    rc |= expect_preserved_profile("unset profile without opts falls back to 4800/4", NULL, 48000, 0, 0, 4800, 4, 10);

    return rc;
}

/* A CQPSK retune that keeps the active profile keeps that profile's channel filter too. A stream that opened in another
 * mode and switched live to TETRA still holds the options it opened with, which describe the old mode: TETRA's 18 ksym/s
 * profile keeps the filter it runs whatever they say (its own TETRA profile, or WIDE where something left WIDE), and a
 * P25 CQPSK profile keeps the P25 CQPSK filter. */
static int
expect_cqpsk_retune_keeps_profile_filter(const char* label, const dsd_opts* opts, int seed_rate, int seed_profile,
                                         int want_profile, int want_sps) {
    static demod_state demod;
    output_state output;
    DSD_MEMSET(&demod, 0, sizeof(demod));
    DSD_MEMSET(&output, 0, sizeof(output));
    demod.output_kind = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
    demod.cqpsk_enable = 1;
    demod.rate_out = 72000;
    demod.complex_rate = 72000;
    demod.symbol_rate_hz = seed_rate;
    demod.symbol_levels = 4;
    demod.channel_lpf_profile = seed_profile;
    output.rate = 72000U;

    rtl_demod_maybe_refresh_ted_sps_after_rate_change(&demod, opts, &output, /*preserve_active_profile=*/1);
    int rc = 0;
    rc |= expect_int_eq(label, demod.symbol_rate_hz, seed_rate);
    rc |= expect_int_eq(label, demod.channel_lpf_profile, want_profile);
    rc |= expect_int_eq(label, demod.ted_sps, want_sps);
    return rc;
}

static int
expect_retune_keeps_tetra_filter(void) {
    int rc = 0;
    static dsd_opts p25_opts;
    DSD_MEMSET(&p25_opts, 0, sizeof(p25_opts));
    p25_opts.frame_p25p1 = 1;
    p25_opts.mod_qpsk = 1;
    static dsd_opts auto_opts;
    DSD_MEMSET(&auto_opts, 0, sizeof(auto_opts));
    auto_opts.frame_p25p1 = 1;
    auto_opts.frame_dmr = 1;
    auto_opts.frame_nxdn48 = 1;
    rc |= expect_cqpsk_retune_keeps_profile_filter("TETRA keeps WIDE under P25 options", &p25_opts, 18000,
                                                   DSD_CH_LPF_PROFILE_WIDE, DSD_CH_LPF_PROFILE_WIDE, 4);
    rc |= expect_cqpsk_retune_keeps_profile_filter("TETRA keeps WIDE under AUTO options", &auto_opts, 18000,
                                                   DSD_CH_LPF_PROFILE_WIDE, DSD_CH_LPF_PROFILE_WIDE, 4);
    rc |= expect_cqpsk_retune_keeps_profile_filter("TETRA keeps WIDE without options", NULL, 18000,
                                                   DSD_CH_LPF_PROFILE_WIDE, DSD_CH_LPF_PROFILE_WIDE, 4);
    rc |= expect_cqpsk_retune_keeps_profile_filter("TETRA keeps its own profile under P25 options", &p25_opts, 18000,
                                                   DSD_CH_LPF_PROFILE_TETRA, DSD_CH_LPF_PROFILE_TETRA, 4);
    rc |= expect_cqpsk_retune_keeps_profile_filter("TETRA keeps its own profile under AUTO options", &auto_opts, 18000,
                                                   DSD_CH_LPF_PROFILE_TETRA, DSD_CH_LPF_PROFILE_TETRA, 4);
    rc |= expect_cqpsk_retune_keeps_profile_filter("TETRA keeps its own profile without options", NULL, 18000,
                                                   DSD_CH_LPF_PROFILE_TETRA, DSD_CH_LPF_PROFILE_TETRA, 4);
    rc |= expect_cqpsk_retune_keeps_profile_filter("P25 CQPSK keeps its filter", &p25_opts, 4800,
                                                   DSD_CH_LPF_PROFILE_P25_CQPSK, DSD_CH_LPF_PROFILE_P25_CQPSK, 15);
    rc |= expect_cqpsk_retune_keeps_profile_filter("CQPSK off TETRA takes the P25 CQPSK filter", &auto_opts, 4800,
                                                   DSD_CH_LPF_PROFILE_12K5, DSD_CH_LPF_PROFILE_P25_CQPSK, 15);
    return rc;
}

/*
 * The FSK modem only resets its DC-centering and peak-AGC estimators when its configuration
 * actually changes, so preserving the profile across a retune also stops the needless reset.
 */
static int
expect_preserved_profile_keeps_fsk_modem_config(void) {
    static demod_state demod;
    output_state output;
    static dsd_opts fa_opts;
    int rc = 0;

    DSD_MEMSET(&fa_opts, 0, sizeof(fa_opts));
    fa_opts.frame_dmr = 1;
    fa_opts.frame_nxdn48 = 1;

    for (int preserve = 0; preserve <= 1; preserve++) {
        DSD_MEMSET(&demod, 0, sizeof(demod));
        DSD_MEMSET(&output, 0, sizeof(output));
        demod.output_kind = DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
        demod.rate_out = 48000;
        demod.complex_rate = 48000;
        demod.symbol_rate_hz = 2400;
        demod.symbol_levels = 4;
        demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_6K25;
        output.rate = 48000U;

        dsd_fsk_modem_config cfg;
        cfg.sample_rate_hz = 48000;
        cfg.symbol_rate_hz = 2400;
        cfg.levels = 4;
        cfg.channel_profile = DSD_CH_LPF_PROFILE_6K25;
        dsd_fsk_modem_configure(&demod.fsk_modem_state, &cfg);
        demod.fsk_modem_state.dc_est = 0.5f;

        rtl_demod_maybe_refresh_ted_sps_after_rate_change(&demod, &fa_opts, &output, preserve);

        if (preserve) {
            rc |= expect_double_near("preserved profile keeps FSK modem estimators",
                                     static_cast<double>(demod.fsk_modem_state.dc_est), 0.5, 1e-6);
        } else {
            rc |= expect_double_near("opts-derived profile resets FSK modem estimators",
                                     static_cast<double>(demod.fsk_modem_state.dc_est), 0.0, 1e-6);
        }
    }
    return rc;
}

/*
 * Cover the wiring, not just the helper: run the real retune finalize path and confirm the
 * published profile survives it.
 */
static int
expect_finalize_rate_chain_preserves_profile(void) {
    int rc = 0;
    rtl_stream_test_finalize_profile_result result;

    static dsd_opts fa_opts;
    DSD_MEMSET(&fa_opts, 0, sizeof(fa_opts));
    fa_opts.frame_dmr = 1;
    fa_opts.frame_nxdn48 = 1;

    DSD_MEMSET(&result, 0, sizeof(result));
    rc |= expect_int_eq(
        "finalize seam accepts NXDN48 profile",
        rtl_stream_test_finalize_rate_chain_profile(&fa_opts, 48000, 2400, 4, DSD_CH_LPF_PROFILE_6K25, &result), 0);
    rc |= expect_int_eq("retune finalize keeps 2400 sym/s", result.symbol_rate_hz, 2400);
    rc |= expect_int_eq("retune finalize keeps four levels", result.symbol_levels, 4);
    rc |= expect_int_eq("retune finalize keeps ted_sps 20", result.ted_sps, 20);
    rc |= expect_int_eq("retune finalize keeps integer sps flag", result.sps_is_integer, 1);
    rc |= expect_int_eq("retune finalize keeps channel profile", result.channel_lpf_profile, DSD_CH_LPF_PROFILE_6K25);

    DSD_MEMSET(&result, 0, sizeof(result));
    rc |= expect_int_eq(
        "finalize seam accepts ProVoice profile without opts",
        rtl_stream_test_finalize_rate_chain_profile(NULL, 48000, 9600, 2, DSD_CH_LPF_PROFILE_PROVOICE, &result), 0);
    rc |= expect_int_eq("replay reset finalize keeps 9600 sym/s", result.symbol_rate_hz, 9600);
    rc |= expect_int_eq("replay reset finalize keeps two levels", result.symbol_levels, 2);
    rc |= expect_int_eq("replay reset finalize keeps ted_sps 5", result.ted_sps, 5);

    return rc;
}

static int
expect_output_kind(const char* label, const dsd_opts& opts, int want_kind, int want_sym_rate, int want_levels) {
    demod_state* demod = alloc_zeroed_demod();
    output_state output;
    DSD_MEMSET(&output, 0, sizeof(output));
    output.rate = 48000U;
    if (!demod) {
        DSD_FPRINTF(stderr, "%s: allocation failed\n", label);
        return 1;
    }

    rtl_demod_init_for_mode(demod, &output, &opts, 48000);
    int rc = 0;
    /* Every open marks a new stream for the auto squelch's cached floors (issue #899). */
    if (demod->squelch_new_stream != 1) {
        DSD_FPRINTF(stderr, "%s: the open did not mark a new stream for the auto squelch\n", label);
        rc = 1;
    }
    if (demod->output_kind != want_kind) {
        DSD_FPRINTF(stderr, "%s: got output_kind=%d want=%d\n", label, demod->output_kind, want_kind);
        rc = 1;
    }
    if (demod->symbol_rate_hz != want_sym_rate) {
        DSD_FPRINTF(stderr, "%s: got symbol_rate_hz=%d want=%d\n", label, demod->symbol_rate_hz, want_sym_rate);
        rc = 1;
    }
    if (demod->symbol_levels != want_levels) {
        DSD_FPRINTF(stderr, "%s: got symbol_levels=%d want=%d\n", label, demod->symbol_levels, want_levels);
        rc = 1;
    }
    if (is_fsk_output_kind(want_kind)) {
        if (demod->cqpsk_enable != 0 || demod->ted_enabled != 0) {
            DSD_FPRINTF(stderr, "%s: FSK path left CQPSK timing enabled\n", label);
            rc = 1;
        }
    }
    if (want_kind == DSD_DEMOD_OUTPUT_SYMBOL_CQPSK && demod->ted_enabled != 1) {
        DSD_FPRINTF(stderr, "%s: CQPSK symbol path did not force TED on\n", label);
        rc = 1;
    }

    rtl_demod_maybe_update_resampler_after_rate_change(demod, &output, 48000);
    if ((is_fsk_output_kind(want_kind) || want_kind == DSD_DEMOD_OUTPUT_SYMBOL_CQPSK) && output.rate != 48000U) {
        DSD_FPRINTF(stderr, "%s: symbol output changed public output rate to %u\n", label, output.rate.load());
        rc = 1;
    }

    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

static int
expect_configured_channel_profile(const char* label, const dsd_opts& opts, int rtl_dsp_bw_hz, int want_profile) {
    demod_state* demod = alloc_zeroed_demod();
    output_state output;
    DSD_MEMSET(&output, 0, sizeof(output));
    output.rate = static_cast<unsigned int>(rtl_dsp_bw_hz);
    if (!demod) {
        DSD_FPRINTF(stderr, "%s: allocation failed\n", label);
        return 1;
    }

    static dsd_opts mutable_opts;
    mutable_opts = opts;
    rtl_demod_init_for_mode(demod, &output, &mutable_opts, rtl_dsp_bw_hz);
    rtl_demod_config_from_env_and_opts(demod, &mutable_opts);
    rtl_demod_select_defaults_for_mode(demod, &mutable_opts, &output);

    int rc = 0;
    if (demod->channel_lpf_enable != 1) {
        DSD_FPRINTF(stderr, "%s: channel_lpf_enable=%d want=1\n", label, demod->channel_lpf_enable);
        rc = 1;
    }
    if (demod->channel_lpf_profile != want_profile) {
        DSD_FPRINTF(stderr, "%s: got channel_lpf_profile=%d want=%d\n", label, demod->channel_lpf_profile,
                    want_profile);
        rc = 1;
    }

    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

static int
expect_configured_mode(const char* label, const dsd_opts& opts, int rtl_dsp_bw_hz, int want_kind, int want_sym_rate,
                       int want_levels, int want_profile) {
    demod_state* demod = alloc_zeroed_demod();
    output_state output;
    DSD_MEMSET(&output, 0, sizeof(output));
    output.rate = static_cast<unsigned int>(rtl_dsp_bw_hz);
    if (!demod) {
        DSD_FPRINTF(stderr, "%s: allocation failed\n", label);
        return 1;
    }

    static dsd_opts mutable_opts;
    mutable_opts = opts;
    rtl_demod_init_for_mode(demod, &output, &mutable_opts, rtl_dsp_bw_hz);
    rtl_demod_config_from_env_and_opts(demod, &mutable_opts);
    rtl_demod_select_defaults_for_mode(demod, &mutable_opts, &output);
    rtl_demod_maybe_update_resampler_after_rate_change(demod, &output, rtl_dsp_bw_hz);

    int rc = 0;
    if (demod->output_kind != want_kind) {
        DSD_FPRINTF(stderr, "%s: got output_kind=%d want=%d\n", label, demod->output_kind, want_kind);
        rc = 1;
    }
    if (demod->symbol_rate_hz != want_sym_rate) {
        DSD_FPRINTF(stderr, "%s: got symbol_rate_hz=%d want=%d\n", label, demod->symbol_rate_hz, want_sym_rate);
        rc = 1;
    }
    if (demod->symbol_levels != want_levels) {
        DSD_FPRINTF(stderr, "%s: got symbol_levels=%d want=%d\n", label, demod->symbol_levels, want_levels);
        rc = 1;
    }
    if (demod->channel_lpf_enable != 1) {
        DSD_FPRINTF(stderr, "%s: channel_lpf_enable=%d want=1\n", label, demod->channel_lpf_enable);
        rc = 1;
    }
    if (demod->channel_lpf_profile != want_profile) {
        DSD_FPRINTF(stderr, "%s: got channel_lpf_profile=%d want=%d\n", label, demod->channel_lpf_profile,
                    want_profile);
        rc = 1;
    }
    if (is_fsk_output_kind(want_kind)) {
        if (demod->cqpsk_enable != 0 || demod->ted_enabled != 0) {
            DSD_FPRINTF(stderr, "%s: FSK path left CQPSK timing enabled\n", label);
            rc = 1;
        }
    }
    if (want_kind == DSD_DEMOD_OUTPUT_SYMBOL_CQPSK && demod->ted_enabled != 1) {
        DSD_FPRINTF(stderr, "%s: CQPSK symbol path did not force TED on\n", label);
        rc = 1;
    }
    /* CQPSK symbols leave at the DSP rate, and so does an FSK stream at 48 kHz and above; below it auto resamples one. */
    const int want_rate = (is_fsk_output_kind(want_kind) && rtl_dsp_bw_hz < 48000) ? 48000 : rtl_dsp_bw_hz;
    if ((is_fsk_output_kind(want_kind) || want_kind == DSD_DEMOD_OUTPUT_SYMBOL_CQPSK) && output.rate != want_rate) {
        DSD_FPRINTF(stderr, "%s: got public output rate %d want %d\n", label, output.rate.load(), want_rate);
        rc = 1;
    }

    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

static int
expect_live_symbol_status(void) {
    int rc = 0;

    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    demod.symbol_rate_hz = 4800;
    demod.symbol_levels = 4;
    rtl_stream_test_publish_demod_snapshot();

    int cq = -1;
    int timing = -1;
    rtl_stream_get_cqpsk_status(&cq, &timing);
    if (cq != 0 || timing != 0 || demod.ted_enabled != 0) {
        DSD_FPRINTF(stderr, "FSK discriminator output reported CQPSK timing active\n");
        rc = 1;
    }

    DSD_MEMSET(&demod, 0, sizeof(demod));
    rtl_stream_toggle_cqpsk(1);

    cq = -1;
    timing = -1;
    rtl_stream_get_cqpsk_status(&cq, &timing);
    if (cq != 1 || timing != 1 || demod.ted_enabled != 1) {
        DSD_FPRINTF(stderr, "CQPSK symbol output did not force CQPSK timing active\n");
        rc = 1;
    }

    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_AUDIO_MONITOR;
    rtl_stream_test_publish_demod_snapshot();

    cq = -1;
    timing = -1;
    rtl_stream_get_cqpsk_status(&cq, &timing);
    if (cq != 0 || timing != 0) {
        DSD_FPRINTF(stderr, "Audio monitor output reported CQPSK timing active\n");
        rc = 1;
    }

    return rc;
}

static int
expect_cqpsk_toggle_clears_output_contract_backlog(void) {
    int failed = 0;
    rtl_stream_test_cqpsk_toggle_result result = {};

    int rc = rtl_stream_test_cqpsk_toggle_output_clear(0, 1, 1, 11U, 5, &result);
    failed |= expect_int_eq("FSK to CQPSK output clear helper rc", rc, 0);
    failed |= expect_generation_changed("FSK to CQPSK bumps output generation", result.generation_before,
                                        result.generation_after);
    failed |= expect_size_eq("FSK to CQPSK clears queued output", result.used_after, 0U);
    failed |= expect_int_eq("FSK to CQPSK clears cached symbols", result.cache_pending_after, 0);
    failed |=
        expect_int_eq("FSK to CQPSK selects CQPSK symbols", result.output_kind_after, RTL_STREAM_OUTPUT_SYMBOL_CQPSK);
    failed |= expect_int_eq("FSK to CQPSK does not queue FSK reset", result.fsk_reset_pending_after_toggle, 0);
    failed |= expect_int_eq("FSK to CQPSK reset not consumed", result.reset_consumed, 0);
    failed |= expect_int_eq("FSK to CQPSK leaves FSK modem history untouched", result.have_prev_after_consume, 1);
    failed |= expect_int_eq(
        "FSK to CQPSK starts the differential phasor at 1+0i",
        std::fabs(result.cqpsk_prev_r_after - 1.0f) < 1e-6f && std::fabs(result.cqpsk_prev_j_after) < 1e-6f, 1);

    /* Issue #890: a publish that finds CQPSK on already (a frame-sync republish of a tetra-dmo row's chain) keeps the
       previous symbol's phasor: resetting it would measure the next block's first symbol against the wrong phase. */
    result = {};
    rc = rtl_stream_test_cqpsk_toggle_output_clear(1, 1, 1, 9U, 4, &result);
    failed |= expect_int_eq("CQPSK republish helper rc", rc, 0);
    failed |= expect_generation_eq("CQPSK republish keeps output generation", result.generation_before,
                                   result.generation_after);
    failed |= expect_size_eq("CQPSK republish leaves queued output", result.used_after, 9U);
    failed |=
        expect_int_eq("CQPSK republish keeps CQPSK symbols", result.output_kind_after, RTL_STREAM_OUTPUT_SYMBOL_CQPSK);
    failed |= expect_int_eq("CQPSK republish keeps the differential phasor",
                            std::fabs(result.cqpsk_prev_r_after - 0.25f) < 1e-6f
                                && std::fabs(result.cqpsk_prev_j_after + 0.25f) < 1e-6f,
                            1);

    result = {};
    rc = rtl_stream_test_cqpsk_toggle_output_clear(1, 0, 1, 13U, 6, &result);
    failed |= expect_int_eq("CQPSK to FSK output clear helper rc", rc, 0);
    failed |= expect_generation_changed("CQPSK to FSK bumps output generation", result.generation_before,
                                        result.generation_after);
    failed |= expect_size_eq("CQPSK to FSK clears queued output", result.used_after, 0U);
    failed |= expect_int_eq("CQPSK to FSK clears cached symbols", result.cache_pending_after, 0);
    failed |= expect_int_eq("CQPSK to FSK selects FSK discriminator", result.output_kind_after,
                            RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR);
    failed |= expect_int_eq("CQPSK to FSK queues FSK reset", result.fsk_reset_pending_after_toggle, 1);
    failed |= expect_int_eq("CQPSK to FSK reset consumed", result.reset_consumed, 1);
    failed |= expect_int_eq("CQPSK to FSK clears FSK modem history", result.have_prev_after_consume, 0);

    result = {};
    rc = rtl_stream_test_cqpsk_toggle_output_clear(0, 0, 1, 7U, 3, &result);
    failed |= expect_int_eq("FSK no-op CQPSK toggle helper rc", rc, 0);
    failed |= expect_generation_eq("FSK no-op CQPSK toggle keeps output generation", result.generation_before,
                                   result.generation_after);
    failed |= expect_size_eq("FSK no-op CQPSK toggle leaves queued output", result.used_after, 7U);
    failed |= expect_int_eq("FSK no-op CQPSK toggle leaves cached symbols", result.cache_pending_after, 3);
    failed |= expect_int_eq("FSK no-op CQPSK toggle keeps FSK discriminator", result.output_kind_after,
                            RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR);
    failed |= expect_int_eq("FSK no-op CQPSK toggle leaves reset unqueued", result.fsk_reset_pending_after_toggle, 0);
    failed |= expect_int_eq("FSK no-op CQPSK toggle reset not consumed", result.reset_consumed, 0);
    failed |= expect_int_eq("FSK no-op CQPSK toggle keeps FSK modem history", result.have_prev_after_consume, 1);

    return failed;
}

static int
expect_steady_state_watermark_disabled(const char* label, const char* audio_in_dev) {
    int enabled = rtl_stream_test_steady_state_watermark_enabled(audio_in_dev);
    if (enabled != 0) {
        DSD_FPRINTF(stderr, "%s: steady-state watermark enabled=%d want=0\n", label, enabled);
        return 1;
    }
    return 0;
}

static int
expect_cqpsk_toggle_restores_fsk_channel_profile(void) {
    int rc = 0;

    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
    demod.cqpsk_enable = 1;
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_P25_CQPSK;
    demod.symbol_rate_hz = 4800;
    demod.symbol_levels = 4;
    rtl_stream_toggle_cqpsk(0);
    if (demod.channel_lpf_profile != DSD_CH_LPF_PROFILE_12K5) {
        DSD_FPRINTF(stderr, "CQPSK off for 4.8 ksps 4FSK restored profile=%d want 12K5\n", demod.channel_lpf_profile);
        rc = 1;
    }

    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
    demod.cqpsk_enable = 1;
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_P25_CQPSK;
    demod.symbol_rate_hz = 2400;
    demod.symbol_levels = 4;
    rtl_stream_toggle_cqpsk(0);
    if (demod.channel_lpf_profile != DSD_CH_LPF_PROFILE_6K25) {
        DSD_FPRINTF(stderr, "CQPSK off for 2.4 ksps 4FSK restored profile=%d want 6K25\n", demod.channel_lpf_profile);
        rc = 1;
    }

    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
    demod.cqpsk_enable = 1;
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_P25_CQPSK;
    demod.symbol_rate_hz = 9600;
    demod.symbol_levels = 2;
    rtl_stream_toggle_cqpsk(0);
    if (demod.channel_lpf_profile != DSD_CH_LPF_PROFILE_PROVOICE) {
        DSD_FPRINTF(stderr, "CQPSK off for 9.6 ksps binary FSK restored profile=%d want ProVoice\n",
                    demod.channel_lpf_profile);
        rc = 1;
    }

    return rc;
}

/* The CQPSK installs (the CQPSK toggle, the TED setter) give TETRA's symbol rate the TETRA profile, and every other
 * rate the P25 CQPSK one, as before; CQPSK off from TETRA's profile returns to WIDE, the filter TETRA runs on the FSK
 * discriminator, and the symbol-profile setter never stores the TETRA profile there. */
static int
expect_tetra_cqpsk_installs(void) {
    int rc = 0;
    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_WIDE;
    demod.symbol_rate_hz = 18000;
    demod.symbol_levels = 4;
    demod.rate_out = 72000;
    demod.complex_rate = 72000;
    rtl_stream_toggle_cqpsk(1);
    rc |= expect_int_eq("TETRA: CQPSK on installs the TETRA profile", demod.channel_lpf_profile,
                        DSD_CH_LPF_PROFILE_TETRA);
    rtl_stream_toggle_cqpsk(0);
    rc |= expect_int_eq("TETRA: CQPSK off returns to WIDE", demod.channel_lpf_profile, DSD_CH_LPF_PROFILE_WIDE);

    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
    demod.cqpsk_enable = 1;
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_TETRA;
    demod.symbol_rate_hz = 18000;
    demod.symbol_levels = 4;
    demod.rate_out = 72000;
    demod.complex_rate = 72000;
    demod.ted_sps = 4;
    rtl_stream_set_ted_sps(4);
    rc |= expect_int_eq("TETRA: TED sps 4 at 72 kHz keeps the TETRA profile", demod.channel_lpf_profile,
                        DSD_CH_LPF_PROFILE_TETRA);
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_P25_CQPSK;
    rtl_stream_set_ted_sps(4);
    rc |= expect_int_eq("TETRA: TED sps 4 at 72 kHz installs the TETRA profile", demod.channel_lpf_profile,
                        DSD_CH_LPF_PROFILE_TETRA);

    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
    demod.cqpsk_enable = 1;
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_12K5;
    demod.symbol_rate_hz = 4800;
    demod.symbol_levels = 4;
    demod.rate_out = 48000;
    demod.complex_rate = 48000;
    rtl_stream_set_ted_sps(10);
    rc |= expect_int_eq("P25: TED sps 10 at 48 kHz installs the P25 CQPSK profile", demod.channel_lpf_profile,
                        DSD_CH_LPF_PROFILE_P25_CQPSK);
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_12K5;
    rtl_stream_set_ted_sps(8);
    rc |= expect_int_eq("P25: TED sps 8 at 48 kHz installs the P25 CQPSK profile", demod.channel_lpf_profile,
                        DSD_CH_LPF_PROFILE_P25_CQPSK);
    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_12K5;
    demod.symbol_rate_hz = 4800;
    demod.symbol_levels = 4;
    demod.rate_out = 48000;
    demod.complex_rate = 48000;
    rtl_stream_toggle_cqpsk(1);
    rc |= expect_int_eq("P25: CQPSK on installs the P25 CQPSK profile", demod.channel_lpf_profile,
                        DSD_CH_LPF_PROFILE_P25_CQPSK);

    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_WIDE;
    demod.rate_out = 72000;
    demod.complex_rate = 72000;
    rc |= expect_int_eq("TETRA profile on the FSK discriminator",
                        rtl_stream_set_symbol_profile(18000, 4, DSD_CH_LPF_PROFILE_TETRA), 0);
    rc |= expect_int_eq("  stores WIDE", demod.channel_lpf_profile, DSD_CH_LPF_PROFILE_WIDE);
    return rc;
}

static int
expect_rtl_metrics_do_not_nudge_cqpsk_bandedge(void) {
    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.cqpsk_enable = 1;
    demod.rate_out = 48000;
    demod.complex_rate = 48000;
    demod.ted_sps = 10;
    demod.fll_band_edge_state.initialized = 1;
    demod.fll_band_edge_state.min_freq = -1.0f;
    demod.fll_band_edge_state.max_freq = 1.0f;
    demod.fll_band_edge_state.freq = 0.12345f;
    demod.costas_state.initialized = 1;
    demod.ted_state.lock_count = 32;
    demod.ted_state.lock_accum = 32.0f;

    const float want = demod.fll_band_edge_state.freq;
    g_snr_qpsk_db.store(30.0, std::memory_order_relaxed);

    static float iq[2048];
    const float kTwoPi = 6.28318530717958647692f;
    const float tone_hz = 1000.0f;
    const float rate_hz = 48000.0f;
    for (int n = 0; n < 1024; n++) {
        float phase = kTwoPi * tone_hz * (float)n / rate_hz;
        iq[(size_t)(n << 1)] = cosf(phase);
        iq[(size_t)(n << 1) + 1] = sinf(phase);
    }

    rtl_metrics_update_spectrum_from_iq(iq, 2048, 48000);
    g_snr_qpsk_db.store(-100.0, std::memory_order_relaxed);

    if (fabsf(demod.fll_band_edge_state.freq - want) > 1e-7f) {
        DSD_FPRINTF(stderr, "RTL metrics nudged CQPSK band-edge freq=%f want=%f\n", demod.fll_band_edge_state.freq,
                    want);
        return 1;
    }
    return 0;
}

/* Run the metrics block often enough for the lock heuristic's two stable blocks, on a steady loop state. */
static int
rtl_metrics_settled_lock(int rate_hz) {
    static float iq[128];
    for (int n = 0; n < 64; n++) {
        iq[(size_t)(n << 1)] = 1.0f;
        iq[(size_t)(n << 1) + 1] = 0.0f;
    }
    for (int i = 0; i < 4; i++) {
        rtl_metrics_update_spectrum_from_iq(iq, 128, rate_hz);
    }
    return rtl_stream_get_carrier_lock();
}

/* The CFO the metrics publish (NCO total and the band-edge export) is the combined carrier estimate, the TETRA mixer
 * included; the lock heuristic's saturation test reads only the FLL's residual, whose clamp the mixer does not
 * share. */
static int
expect_rtl_metrics_combined_cfo(void) {
    int rc = 0;
    const double kTwoPi = 6.28318530717958647692;
    const int rate_hz = 72000;
    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.cqpsk_enable = 1;
    demod.rate_out = rate_hz;
    demod.complex_rate = rate_hz;
    demod.ted_sps = 4;
    demod.fll_band_edge_state.initialized = 1;
    demod.fll_band_edge_state.min_freq = -1.0f;
    demod.fll_band_edge_state.max_freq = 1.0f;
    demod.fll_band_edge_state.pre_freq = 0.3f;
    demod.fll_band_edge_state.freq = 0.01f;
    demod.costas_state.initialized = 1;
    demod.costas_state.freq = 0.02f;
    demod.ted_state.lock_count = 32;
    demod.ted_state.lock_accum = 32.0f;

    const int locked = rtl_metrics_settled_lock(rate_hz);
    const double combined_rad = 0.3 + 0.01;
    const double total_rad = combined_rad + 0.02 / 4.0;
    rc |= expect_double_near("RTL metrics NCO CFO includes the TETRA mixer", rtl_stream_get_cfo_hz(),
                             total_rad * (double)rate_hz / kTwoPi, 0.05);
    rc |= expect_double_near("RTL metrics band-edge CFO includes the TETRA mixer",
                             rtl_stream_get_fll_band_edge_freq_hz(), combined_rad * (double)rate_hz / kTwoPi, 0.05);
    rc |= expect_int_eq("RTL metrics NCO q15 includes the TETRA mixer", rtl_stream_get_nco_q15(),
                        (int)lrint(total_rad * (32768.0 / kTwoPi)));
    rc |= expect_int_eq("RTL lock with a mixer and a small residual", locked, 1);

    /* A combined estimate beyond the FLL's clamp is not saturation while the residual is small. */
    demod.fll_band_edge_state.pre_freq = 1.2f;
    demod.fll_band_edge_state.freq = 0.01f;
    rc |= expect_int_eq("RTL lock reads the residual, not the combined estimate", rtl_metrics_settled_lock(rate_hz), 1);

    /* A residual at the FLL's clamp is saturation whatever the mixer holds. */
    demod.fll_band_edge_state.pre_freq = 0.2f;
    demod.fll_band_edge_state.freq = 0.97f;
    rc |= expect_int_eq("RTL lock refuses a saturated residual", rtl_metrics_settled_lock(rate_hz), 0);
    demod.fll_band_edge_state.pre_freq = 0.0f;
    rc |= expect_int_eq("RTL lock refuses a saturated residual with no mixer", rtl_metrics_settled_lock(rate_hz), 0);
    return rc;
}

static int
expect_rtl_metrics_exports_and_toggles(void) {
    int rc = 0;
    const double kTwoPi = 6.28318530717958647692;
    const int rate_hz = 48000;

    // Spectrum sizing clamps and rejects malformed snapshots before publishing data.
    rc |= expect_int_eq("RTL spectrum clamps below minimum", rtl_stream_spectrum_set_size(1), 64);
    rc |= expect_int_eq("RTL spectrum reports clamped minimum", rtl_stream_spectrum_get_size(), 64);
    rc |= expect_int_eq("RTL spectrum rounds up to power-of-two", rtl_stream_spectrum_set_size(65), 128);
    rc |= expect_int_eq("RTL spectrum clamps above maximum", rtl_stream_spectrum_set_size(2048), 1024);
    rc |= expect_int_eq("RTL spectrum clamps get size", rtl_stream_spectrum_get_size(), 1024);

    float bins[8] = {};
    int out_rate = -1;
    rc |= expect_int_eq("RTL spectrum rejects null output", rtl_stream_spectrum_get(nullptr, 8, &out_rate), 0);
    rc |= expect_int_eq("RTL spectrum rejects zero bins", rtl_stream_spectrum_get(bins, 0, &out_rate), 0);
    rc |= expect_int_eq("RTL spectrum test size", rtl_stream_spectrum_set_size(64), 64);

    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.cqpsk_enable = 1;
    demod.rate_out = rate_hz;
    demod.complex_rate = rate_hz;
    demod.ted_sps = 5;
    demod.fll_band_edge_state.initialized = 1;
    demod.fll_band_edge_state.max_freq = 1.0f;
    demod.fll_band_edge_state.freq = 0.010f;
    demod.costas_state.initialized = 1;
    demod.costas_state.freq = 0.020f;
    demod.costas_state.phase = 0.75f;
    demod.costas_state.error = -0.25f;
    demod.costas_state.error_smooth = 0.125f;
    demod.ted_state.lock_count = 32;
    demod.ted_state.lock_accum = 32.0f;
    demod.costas_err_avg_q14 = 1234;
    demod.costas_err_raw_avg_q14 = 2345;
    demod.costas_conf_avg_q14 = 12000;
    demod.costas_zero_conf_pct = 7;

    // Populate a stable spectrum and verify demodulator/costas metrics exported from it.
    static float iq[128];
    for (int n = 0; n < 64; n++) {
        double phase = kTwoPi * 1000.0 * (double)n / (double)rate_hz;
        iq[(size_t)(n << 1)] = (float)cos(phase);
        iq[(size_t)(n << 1) + 1] = (float)sin(phase);
    }
    rtl_metrics_update_spectrum_from_iq(iq, 128, rate_hz);

    out_rate = -1;
    rc |= expect_int_eq("RTL spectrum copies requested bins", rtl_stream_spectrum_get(bins, 8, &out_rate), 8);
    rc |= expect_int_eq("RTL spectrum publishes rate", out_rate, rate_hz);
    rc |= expect_int_eq("RTL metrics publishes demod rate", rtl_stream_get_demod_rate_hz(), rate_hz);
    rc |= expect_int_eq("RTL metrics publishes Costas error", rtl_stream_get_costas_err_q14(), 1234);

    rtl_stream_costas_metrics metrics = {};
    rc |= expect_int_eq("RTL Costas metrics reject null", rtl_stream_get_costas_metrics(nullptr), -1);
    rc |= expect_int_eq("RTL Costas metrics snapshot", rtl_stream_get_costas_metrics(&metrics), 0);
    rc |= expect_int_eq("RTL Costas metrics smooth", metrics.err_smooth_avg_q14, 1234);
    rc |= expect_int_eq("RTL Costas metrics raw", metrics.err_raw_avg_q14, 2345);
    rc |= expect_int_eq("RTL Costas metrics confidence", metrics.confidence_avg_q14, 12000);
    rc |= expect_int_eq("RTL Costas metrics zero confidence", metrics.zero_conf_pct, 7);

    const double total_rad = 0.010 + (0.020 / 5.0);
    rc |=
        expect_double_near("RTL metrics NCO CFO", rtl_stream_get_cfo_hz(), total_rad * (double)rate_hz / kTwoPi, 0.05);
    rc |= expect_double_near("RTL metrics FLL band-edge CFO", rtl_stream_get_fll_band_edge_freq_hz(),
                             0.010 * (double)rate_hz / kTwoPi, 0.05);
    rc |= expect_int_eq("RTL metrics NCO q15", rtl_stream_get_nco_q15(), (int)lrint(total_rad * (32768.0 / kTwoPi)));
    int carrier_lock = rtl_stream_get_carrier_lock();
    if (carrier_lock != 0 && carrier_lock != 1) {
        DSD_FPRINTF(stderr, "RTL carrier lock returned non-boolean value=%d\n", carrier_lock);
        rc = 1;
    }

    g_snr_c4fm_db.store(11.25, std::memory_order_relaxed);
    g_snr_qpsk_db.store(12.50, std::memory_order_relaxed);
    g_snr_gfsk_db.store(13.75, std::memory_order_relaxed);
    rc |= expect_double_near("RTL C4FM SNR export", rtl_stream_get_snr_c4fm(), 11.25, 1e-9);
    rc |= expect_double_near("RTL CQPSK SNR export", rtl_stream_get_snr_cqpsk(), 12.50, 1e-9);
    rc |= expect_double_near("RTL GFSK SNR export", rtl_stream_get_snr_gfsk(), 13.75, 1e-9);
    g_snr_c4fm_db.store(-100.0, std::memory_order_relaxed);
    g_snr_qpsk_db.store(-100.0, std::memory_order_relaxed);
    g_snr_gfsk_db.store(-100.0, std::memory_order_relaxed);

    // User-facing tuner toggles should round-trip through the public control wrappers.
    rtl_stream_set_tuner_autogain(1);
    rc |= expect_int_eq("RTL tuner autogain on", rtl_stream_get_tuner_autogain(), 1);
    rtl_stream_set_tuner_autogain(0);
    rc |= expect_int_eq("RTL tuner autogain off", rtl_stream_get_tuner_autogain(), 0);

    rtl_stream_set_auto_ppm(1);
    rc |= expect_int_eq("RTL auto PPM user enable", rtl_stream_get_auto_ppm(), 1);
    /* Switched off, its training and its lock end with it, before another read (issue #1072). */
    g_auto_ppm_enabled.store(1, std::memory_order_relaxed);
    g_auto_ppm_training.store(1, std::memory_order_relaxed);
    g_auto_ppm_locked.store(1, std::memory_order_relaxed);
    rtl_stream_set_auto_ppm(1);
    rc |= expect_int_eq("RTL auto PPM asked for again keeps its lock", g_auto_ppm_locked.load(), 1);
    rtl_stream_set_auto_ppm(0);
    rc |= expect_int_eq("RTL auto PPM user disable", rtl_stream_get_auto_ppm(), 0);
    rc |= expect_int_eq("RTL auto PPM disabled is not locked", g_auto_ppm_locked.load(), 0);
    rc |= expect_int_eq("RTL auto PPM disabled is not training", g_auto_ppm_training.load(), 0);
    rc |= expect_int_eq("RTL auto PPM disabled does not run", g_auto_ppm_enabled.load(), 0);
    /* Off and on again before the next read: the controller starts over. DSD_NEO_AUTO_PPM decides nothing any more. */
    static dsd_opts ppm_opts;
    DSD_MEMSET(&ppm_opts, 0, sizeof(ppm_opts));
    rtl_stream_set_auto_ppm(1);
    rc |= expect_int_eq("RTL auto PPM starts over", g_auto_ppm_start_over.load(), 1);
    rtl_stream_test_auto_ppm_read(&ppm_opts);
    rc |= expect_int_eq("RTL auto PPM started over", g_auto_ppm_start_over.load(), 0);
    rc |= expect_int_eq("RTL auto PPM runs", g_auto_ppm_enabled.load(), 1);
    rtl_stream_set_auto_ppm(0);
    (void)dsd_test_setenv("DSD_NEO_AUTO_PPM", "1", 1);
    dsd_neo_config_init();
    ppm_opts.rtl_auto_ppm = 1;
    rtl_stream_test_auto_ppm_read(&ppm_opts);
    rc |= expect_int_eq("RTL auto PPM switched off stays off", g_auto_ppm_enabled.load(), 0);
    (void)dsd_test_unsetenv("DSD_NEO_AUTO_PPM");
    dsd_neo_config_init();

    /* An earlier session's menu choice is not this one's, whichever way DSD_NEO_TUNER_AUTOGAIN's default goes. */
    for (int env_default = 0; env_default < 2; env_default++) {
        (void)dsd_test_setenv("DSD_NEO_TUNER_AUTOGAIN", env_default ? "1" : "0", 1);
        dsd_neo_config_init();
        rtl_stream_set_tuner_autogain(!env_default);
        rtl_stream_session_reset_tuner_autogain();
        rc |= expect_int_eq("RTL tuner autogain in a new session", rtl_stream_get_tuner_autogain(), env_default);
        rtl_stream_open_tuner_autogain(1);
        rc |= expect_int_eq("RTL tuner autogain at its first open", rtl_stream_get_tuner_autogain(), env_default);
    }
    (void)dsd_test_unsetenv("DSD_NEO_TUNER_AUTOGAIN");
    dsd_neo_config_init();
    rc |= expect_int_eq("RTL tuner autogain steps from the gain a stream opens on",
                        rtl_stream_test_open_forgets_autogain_target(400), 1);
    rtl_stream_test_reset_tuner_autogain();

    int enabled = -1;
    double snr_db = 0.0;
    double df_hz = 0.0;
    double est_ppm = 0.0;
    int last_dir = 99;
    int cooldown = 99;
    int locked = 99;
    // Auto-PPM status and lock snapshots accept optional output pointers.
    rc |=
        expect_int_eq("RTL auto PPM accepts null status outputs",
                      rtl_stream_auto_ppm_get_status(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr), 0);
    rc |= expect_int_eq(
        "RTL auto PPM status snapshot",
        rtl_stream_auto_ppm_get_status(&enabled, &snr_db, &df_hz, &est_ppm, &last_dir, &cooldown, &locked), 0);
    int ppm = 123;
    rc |= expect_int_eq("RTL auto PPM lock snapshot", rtl_stream_auto_ppm_get_lock(&ppm, &snr_db, &df_hz), 0);
    rc |= expect_int_eq("RTL auto PPM accepts null lock outputs",
                        rtl_stream_auto_ppm_get_lock(nullptr, nullptr, nullptr), 0);
    return rc;
}

/* The decoder thread asks while the demod thread takes: whatever block each request lands on, the last one is what the
   demod ends on, and nothing of it is torn or lost (issue #1072). */
static int
expect_front_end_requests_under_way(void) {
    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.iq_dc_shift = 11;
    demod.ted_gain = 0.025f;
    rtl_stream_test_seed_front_end();
    int rc = 0;
    for (int round = 0; round < 200 && rc == 0; round++) {
        std::atomic<int> asked{0};
        std::thread asking([&] {
            for (int i = 0; i < 50 + round; i++) { /* so each round ends on other values than the one before */
                rtl_stream_toggle_iq_balance(i & 1);
                rtl_stream_set_iq_dc((i >> 1) & 1, 6 + (i % 10));
                rtl_stream_set_ted_gain(0.02f + 0.001f * (float)i);
            }
            asked.store(1, std::memory_order_release);
        });
        while (asked.load(std::memory_order_acquire) == 0) {
            rtl_stream_test_take_front_end();
        }
        asking.join();
        rtl_stream_test_take_front_end();
        rc |= expect_int_eq("nothing waits after the last take", rtl_stream_test_front_end_waiting(), 0);
        rc |= expect_int_eq("the last I/Q balance", demod.iqbal_enable, (49 + round) & 1);
        rc |= expect_int_eq("the last DC blocker", demod.iq_dc_block_enable, ((49 + round) >> 1) & 1);
        rc |= expect_int_eq("the last DC shift", demod.iq_dc_shift, 6 + ((49 + round) % 10));
        rc |= expect_double_near("the last timing gain", demod.ted_gain, 0.02 + 0.001 * (double)(49 + round), 1e-5);
    }
    DSD_MEMSET(&demod, 0, sizeof(demod));
    rtl_stream_test_seed_front_end();
    return rc;
}

/* A start takes the shift, the timing gain and the two toggles from the options, whatever an exported variable says. */
static int
expect_front_end_of_the_options(void) {
    (void)dsd_test_setenv("DSD_NEO_IQ_DC_SHIFT", "7", 1);
    (void)dsd_test_setenv("DSD_NEO_TED_GAIN", "0.3", 1);
    (void)dsd_test_setenv("DSD_NEO_IQ_DC_BLOCK", "1", 1);
    (void)dsd_test_setenv("DSD_NEO_IQ_BALANCE", "1", 1);
    int rc = 0;
    for (int set = 0; set < 2; set++) {
        demod_state* d = alloc_zeroed_demod();
        if (!d) {
            return 1;
        }
        static dsd_opts opts;
        DSD_MEMSET(&opts, 0, sizeof opts);
        opts.frame_tetra = 1;
        opts.mod_qpsk = 1;
        opts.rtl_iq_dc_shift = set ? 13 : 0;
        opts.rtl_ted_gain = set ? 0.04f : 0.0f;
        rtl_demod_config_from_env_and_opts(d, &opts);
        rc |= expect_int_eq("the options' DC shift", d->iq_dc_shift, set ? 13 : 11);
        rc |= expect_double_near("the options' timing gain", d->ted_gain, set ? 0.04 : 0.025, 1e-6);
        rc |= expect_int_eq("a timing gain is set only by the options", d->ted_gain_is_set, set);
        rc |= expect_int_eq("the options' DC blocker", d->iq_dc_block_enable, 0);
        rc |= expect_int_eq("the options' I/Q balance", d->iqbal_enable, 0);
        rtl_demod_cleanup(d);
        dsd_neo_aligned_free(d);
    }
    for (const char* name : {"DSD_NEO_IQ_DC_SHIFT", "DSD_NEO_TED_GAIN", "DSD_NEO_IQ_DC_BLOCK", "DSD_NEO_IQ_BALANCE"}) {
        (void)dsd_test_unsetenv(name);
    }
    dsd_neo_config_init();
    return rc;
}

static int
expect_public_control_wrapper_contracts(void) {
    int rc = 0;

    // Null/default wrapper calls must be safe before any demodulator state is active.
    rc |= expect_int_eq("RTL output rate rejects null context", (int)rtl_stream_output_rate(nullptr), 0);
    rc |= expect_int_eq("RTL active state defaults inactive", rtl_stream_is_active(), 0);

    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.ted_state.e_ema = 0.25f;
    rtl_stream_test_publish_demod_snapshot();
    rc |= expect_int_eq("RTL timing bias exports Q14", rtl_stream_cqpsk_timing_bias(nullptr), 4096);
    demod.ted_state.e_ema = -0.5f;
    rtl_stream_test_publish_demod_snapshot();
    rc |= expect_int_eq("RTL timing bias preserves sign", rtl_stream_cqpsk_timing_bias(nullptr), -8192);

    // Symbol profile setters validate input and refresh the dependent demodulator fields.
    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    demod.rate_out = 48000;
    demod.complex_rate = 48000;
    demod.symbol_rate_hz = 4800;
    demod.symbol_levels = 4;
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_12K5;
    demod.ted_sps = 10;

    int symbol_rate = -1;
    int levels = -1;
    int channel_profile = -1;
    rc |= expect_int_eq("RTL symbol profile rejects zero rate", rtl_stream_set_symbol_profile(0, 4, 0), -1);
    rc |= expect_int_eq("RTL symbol profile rejects unsupported levels", rtl_stream_set_symbol_profile(4800, 3, 0), -1);
    rc |= expect_int_eq("RTL symbol profile accepts null outputs",
                        rtl_stream_get_symbol_profile_full(nullptr, nullptr, nullptr), 0);
    rc |= expect_int_eq("RTL symbol profile accepts 2.4 ksps",
                        rtl_stream_set_symbol_profile(2400, 4, DSD_CH_LPF_PROFILE_6K25), 0);
    rc |= expect_int_eq("RTL symbol profile snapshot full",
                        rtl_stream_get_symbol_profile_full(&symbol_rate, &levels, &channel_profile), 0);
    rc |= expect_int_eq("RTL symbol profile rate", symbol_rate, 2400);
    rc |= expect_int_eq("RTL symbol profile levels", levels, 4);
    rc |= expect_int_eq("RTL symbol profile channel", channel_profile, DSD_CH_LPF_PROFILE_6K25);
    rc |= expect_int_eq("RTL symbol profile recalculates FSK SPS", demod.ted_sps, 20);
    rc |= expect_int_eq("RTL symbol profile marks Costas reset", demod.costas_reset_pending, 1);

    channel_profile = -1;
    rc |= expect_int_eq("RTL symbol profile ignores invalid channel profile",
                        rtl_stream_set_symbol_profile(9600, 2, 999), 0);
    rc |= expect_int_eq("RTL symbol profile snapshot after update",
                        rtl_stream_get_symbol_profile_full(&symbol_rate, &levels, nullptr), 0);
    rc |= expect_int_eq("RTL updated profile rate", symbol_rate, 9600);
    rc |= expect_int_eq("RTL updated profile levels", levels, 2);
    rc |= expect_int_eq("RTL invalid channel profile leaves previous channel",
                        rtl_stream_get_symbol_profile_full(nullptr, nullptr, &channel_profile), 0);
    rc |= expect_int_eq("RTL retained channel profile", channel_profile, DSD_CH_LPF_PROFILE_6K25);

    // The TED control clamps the samples per symbol.
    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.rate_out = 48000;
    demod.complex_rate = 48000;
    demod.symbol_levels = 4;
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_12K5;
    demod.ted_sps = 10;
    demod.cqpsk_enable = 1;
    rtl_stream_set_ted_sps(1);
    rc |= expect_int_eq("RTL TED SPS clamps low", rtl_stream_get_ted_sps(), 2);
    rc |= expect_int_eq("RTL TED SPS selects CQPSK LPF", demod.channel_lpf_profile, DSD_CH_LPF_PROFILE_P25_CQPSK);
    rtl_stream_set_ted_sps(99);
    rc |= expect_int_eq("RTL TED SPS clamps high", rtl_stream_get_ted_sps(), 64);

    rtl_stream_set_ted_gain(-1.0f);
    rc |= expect_double_near("RTL TED gain clamps low", rtl_stream_get_ted_gain(), 0.01, 1e-6);
    rtl_stream_set_ted_gain(1.0f);
    rc |= expect_double_near("RTL TED gain clamps high", rtl_stream_get_ted_gain(), 0.50, 1e-6);

    // The front-end settings answer at once and reach the demodulator before its next block, whole (issue #1072).
    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.iq_dc_shift = 11;
    demod.ted_gain = 0.025f;
    static float at_hand[] = {1.0f, -3.0f, 5.0f, 7.0f};
    demod.lowpassed = at_hand;
    demod.lp_len = 4;
    rtl_stream_test_seed_front_end();
    int shift = -1;
    rtl_stream_set_iq_dc(1, 3);
    rtl_stream_set_iq_dc(-1, 99); /* a second change before the block keeps the first */
    rtl_stream_toggle_iq_balance(1);
    rc |= expect_int_eq("RTL IQ DC negative enable keeps state", rtl_stream_get_iq_dc(&shift), 1);
    rc |= expect_int_eq("RTL IQ DC shift clamps high", shift, 15);
    rc |= expect_int_eq("RTL IQ balance enables", rtl_stream_get_iq_balance(), 1);
    rc |= expect_int_eq("the demod's DC blocker waits for its block", demod.iq_dc_block_enable, 0);
    rc |= expect_int_eq("the demod's DC shift waits for its block", demod.iq_dc_shift, 11);
    rc |= expect_int_eq("the demod's IQ balance waits for its block", demod.iqbal_enable, 0);
    rtl_stream_test_take_front_end();
    rc |= expect_int_eq("the demod takes the DC blocker", demod.iq_dc_block_enable, 1);
    rc |= expect_int_eq("the demod starts the DC estimate over", demod.iq_dc_start, 1);
    /* Not from the block at hand, which is neither decimated nor filtered yet and may be dropped. */
    rc |= expect_double_near("the block at hand gives no DC estimate", demod.iq_dc_avg_r, 0.0, 1e-9);
    rc |= expect_int_eq("the demod takes the DC shift", demod.iq_dc_shift, 15);
    rc |= expect_int_eq("the demod takes IQ balance", demod.iqbal_enable, 1);
    rc |= expect_int_eq("a gain nobody set stays automatic", demod.ted_gain_is_set, 0);
    demod.iq_dc_start = 0; /* as the first block it filters leaves it */
    rtl_stream_set_iq_dc(1, 3);
    rc |= expect_int_eq("RTL IQ DC shift clamps low", (rtl_stream_get_iq_dc(&shift), shift), 6);
    rtl_stream_test_take_front_end();
    rc |= expect_int_eq("a new shift keeps the estimate", demod.iq_dc_start, 0);
    rtl_stream_set_ted_gain(0.04f);
    rc |= expect_int_eq("the demod's gain waits for its block", demod.ted_gain_is_set, 0);
    rtl_stream_test_take_front_end();
    rc |= expect_int_eq("the demod takes the set gain", demod.ted_gain_is_set, 1);
    rc |= expect_double_near("the gain it takes", demod.ted_gain, 0.04, 1e-6);
    rtl_stream_set_iq_front_end(0, 0); /* both at once, as a config names them */
    rc |= expect_int_eq("RTL IQ DC disables without changing shift", rtl_stream_get_iq_dc(&shift), 0);
    rc |= expect_int_eq("RTL IQ DC disabled shift snapshot", shift, 6);
    rc |= expect_int_eq("RTL IQ balance disables", rtl_stream_get_iq_balance(), 0);
    /* A stream that opens before the request was taken runs what it opened on. */
    demod.iq_dc_block_enable = 1;
    demod.iq_dc_shift = 12;
    demod.iqbal_enable = 1;
    rtl_stream_test_seed_front_end();
    rtl_stream_test_take_front_end();
    rc |= expect_int_eq("a new stream drops a waiting DC request", demod.iq_dc_block_enable, 1);
    rc |= expect_int_eq("a new stream drops a waiting IQ request", demod.iqbal_enable, 1);
    rc |= expect_int_eq("the getters follow the new stream", rtl_stream_get_iq_dc(&shift), 1);
    rc |= expect_int_eq("the shift getter follows the new stream", shift, 12);
    DSD_MEMSET(&demod, 0, sizeof(demod));
    rtl_stream_test_seed_front_end();

    // Decode health stays invalid while the stream is inactive even after error updates.
    rtl_stream_decode_health health = {};
    rc |= expect_int_eq("RTL decode health rejects null", rtl_stream_get_decode_health(nullptr), -1);
    rtl_stream_p25p1_ber_update(10, 5);
    rtl_stream_p25p2_err_update(1, 2, 3, 4, 5, 6);
    rc |= expect_int_eq("RTL inactive decode health snapshot", rtl_stream_get_decode_health(&health), 0);
    rc |= expect_int_eq("RTL inactive decode health invalid", health.valid, 0);
    rc |= expect_int_eq("RTL inactive P25P1 OK stays zero", (int)health.p25p1_fec_ok, 0);
    rc |= expect_int_eq("RTL inactive P25P2 FACCH OK stays zero", (int)health.p25p2_facch_ok, 0);

    return rc;
}

static int
expect_fsk_snr_sps_uses_active_profile(void) {
    int rc = 0;

    rc |= expect_int_eq("FSK SNR ignores stale TED SPS for ProVoice", rtl_stream_test_fsk_snr_sps(24000, 9600, 10), 3);
    rc |= expect_int_eq("FSK SNR ignores stale low TED SPS for 4.8k", rtl_stream_test_fsk_snr_sps(48000, 4800, 2), 10);
    return rc;
}

static int
expect_direct_output_open_rate_uses_demod_rate(void) {
    int rc = 0;
    unsigned int output_rate_hz = 0U;
    int resamp_enabled = -1;

    int helper_rc = rtl_stream_test_direct_output_rate_after_open_update(DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 24000,
                                                                         48000, &output_rate_hz, &resamp_enabled);
    rc |= expect_int_eq("FSK direct output rate helper rc", helper_rc, 0);
    rc |= expect_int_eq("FSK output below 48 kHz publishes the resampled rate", (int)output_rate_hz, 48000);
    rc |= expect_int_eq("FSK output below 48 kHz runs the resampler", resamp_enabled, 1);

    output_rate_hz = 0U;
    helper_rc = rtl_stream_test_direct_output_rate_after_open_update(DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 72000, 48000,
                                                                     &output_rate_hz, &resamp_enabled);
    rc |= expect_int_eq("FSK direct output at 72 kHz helper rc", helper_rc, 0);
    rc |= expect_int_eq("FSK direct output publishes demod rate", (int)output_rate_hz, 72000);
    rc |= expect_int_eq("FSK direct output disables resampler", resamp_enabled, 0);

    output_rate_hz = 0U;
    resamp_enabled = -1;
    helper_rc = rtl_stream_test_direct_output_rate_after_open_update(DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, 24000, 48000,
                                                                     &output_rate_hz, &resamp_enabled);
    rc |= expect_int_eq("CQPSK direct output rate helper rc", helper_rc, 0);
    rc |= expect_int_eq("CQPSK direct output publishes demod rate", (int)output_rate_hz, 24000);
    rc |= expect_int_eq("CQPSK direct output disables resampler", resamp_enabled, 0);
    return rc;
}

static int
expect_passes_for_device_rate(void) {
    int rc = 0;
    /* SoapySDDC on an RX-888 can only offer 2 MSPS at the stock ADC clock: 2e6 >> 5 = 62500 Hz
       is the closest landing above the requested 48 kHz DSP bandwidth. */
    rc |= expect_int_eq("2 MSPS to 48 kHz picks 5 passes", rtl_stream_test_passes_for_actual_rate(2000000U, 48000), 5);
    rc |= expect_int_eq("2 MSPS to 24 kHz picks 6 passes", rtl_stream_test_passes_for_actual_rate(2000000U, 24000), 6);
    /* With adc_frequency=98304000 the device offers the requested rate exactly. */
    rc |= expect_int_eq("1.536 MSPS to 48 kHz picks 5 passes", rtl_stream_test_passes_for_actual_rate(1536000U, 48000),
                        5);
    rc |=
        expect_int_eq("2.5 MSPS to 48 kHz picks 5 passes", rtl_stream_test_passes_for_actual_rate(2500000U, 48000), 5);
    /* Never decimate below the requested bandwidth. */
    rc |= expect_int_eq("rate below bandwidth keeps every sample",
                        rtl_stream_test_passes_for_actual_rate(32000U, 48000), 0);
    rc |= expect_int_eq("rate equal to bandwidth keeps every sample",
                        rtl_stream_test_passes_for_actual_rate(48000U, 48000), 0);
    rc |= expect_int_eq("zero rate is rejected", rtl_stream_test_passes_for_actual_rate(0U, 48000), 0);
    rc |= expect_int_eq("zero bandwidth is rejected", rtl_stream_test_passes_for_actual_rate(2000000U, 0), 0);
    return rc;
}

/* Every selectable DSP bandwidth plans an RTL-SDR capture rate the dongle runs (225-300 kHz or 900 kHz-3.2 MHz) whose
   half-band passes decimate it to exactly that bandwidth: 72 kHz from 1.152 MHz in 4 passes, a whole 4 samples per
   TETRA symbol, and the 48 kHz default from 1.536 MHz in 5. */
static int
expect_capture_plan_for_every_dsp_bandwidth(void) {
    int rc = 0;
    int planned = 0;
    for (int khz = 1; khz <= DSD_ANALOG_RTL_DSP_BW_MAX_KHZ; khz++) {
        if (!dsd_analog_rtl_dsp_bw_is_selectable(khz)) {
            continue;
        }
        uint32_t capture_hz = 0U;
        int passes = -1;
        int rate_out_hz = 0;
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "%d kHz plans a capture", khz);
        rc |= expect_int_eq(label, rtl_stream_test_capture_plan(khz * 1000, &capture_hz, &passes, &rate_out_hz), 0);
        DSD_SNPRINTF(label, sizeof label, "%d kHz decimates to itself", khz);
        rc |= expect_int_eq(label, rate_out_hz, khz * 1000);
        rc |= expect_int_eq(label, (int)(capture_hz >> passes), khz * 1000);
        DSD_SNPRINTF(label, sizeof label, "%d kHz captures at a rate the dongle runs", khz);
        rc |= expect_int_eq(
            label,
            (capture_hz >= 225001U && capture_hz <= 300000U) || (capture_hz >= 900001U && capture_hz <= 3200000U), 1);
        planned++;
    }
    rc |= expect_int_eq("every selectable bandwidth is planned", planned, 8);

    uint32_t capture_hz = 0U;
    int passes = 0;
    int rate_out_hz = 0;
    rc |= expect_int_eq("72 kHz plan", rtl_stream_test_capture_plan(72000, &capture_hz, &passes, &rate_out_hz), 0);
    rc |= expect_int_eq("72 kHz captures at 1.152 MHz", (int)capture_hz, 1152000);
    rc |= expect_int_eq("72 kHz decimates in 4 passes", passes, 4);
    rc |= expect_int_eq("72 kHz gives TETRA whole samples per symbol", rate_out_hz % 18000, 0);
    rc |= expect_int_eq("48 kHz plan", rtl_stream_test_capture_plan(48000, &capture_hz, &passes, &rate_out_hz), 0);
    rc |= expect_int_eq("48 kHz captures at 1.536 MHz", (int)capture_hz, 1536000);
    rc |= expect_int_eq("48 kHz decimates in 5 passes", passes, 5);
    rc |=
        expect_int_eq("no bandwidth, no plan", rtl_stream_test_capture_plan(0, &capture_hz, &passes, &rate_out_hz), -1);

    /* At 72 kHz TETRA opens on CQPSK with its own channel profile, which runs its receive chain; its CQPSK timing runs
       at 4 samples per symbol, a rate refresh keeps the profile it finds, and the channel filter of an explicit NFM
       or AM width fits. TETRA turned onto the FSK discriminator (-m c) filters with WIDE: the TETRA profile describes
       the CQPSK chain, and no TETRA open stores it on the discriminator. */
    static dsd_opts tetra;
    DSD_MEMSET(&tetra, 0, sizeof(tetra));
    tetra.frame_tetra = 1;
    tetra.mod_qpsk = 1;
    rc |= expect_configured_mode("TETRA at the 72 kHz DSP bandwidth", tetra, 72000, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK,
                                 18000, 4, DSD_CH_LPF_PROFILE_TETRA);
    static dsd_opts tetra_fsk;
    tetra_fsk = tetra;
    tetra_fsk.mod_qpsk = 0;
    tetra_fsk.mod_c4fm = 1;
    rc |= expect_configured_mode("TETRA on the FSK discriminator at 72 kHz", tetra_fsk, 72000,
                                 DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 18000, 4, DSD_CH_LPF_PROFILE_WIDE);
    rc |= expect_sps("TETRA times 4 samples per symbol at 72 kHz", tetra, 72000, 4, DSD_CH_LPF_PROFILE_WIDE);
    rc |=
        expect_int_eq("NFM 25 kHz fits 72 kHz", dsd_analog_width_check(DSD_ANALOG_DEMOD_FM, 25000, 72000, NULL, 0U), 0);
    rc |=
        expect_int_eq("AM 20 kHz fits 72 kHz", dsd_analog_width_check(DSD_ANALOG_DEMOD_AM, 20000, 72000, NULL, 0U), 0);
    return rc;
}

/* The output rate a stream publishes is the rate its samples have (issue #633): a ratio the resampler refuses, or a
   design that fails, leaves the resampler off and publishes the demod rate. INT_MAX is prime, so a DSD_NEO_RESAMP
   target of INT_MAX against 200 MHz reduces to L = INT_MAX, M = 200000000: an expansion of 11, whose L + M - 1 and
   16 x L overflow an int. */
static int
expect_resampler_publishes_the_rate_it_delivers(void) {
    static constexpr int kHugeRate = 200000000;
    int rc = 0;
    int L = 0;
    int M = 0;
    rc |= expect_int_eq("INT_MAX target refused", rtl_demod_resampler_ratio(kHugeRate, INT_MAX, &L, &M), 0);
    rc |= expect_int_eq("INT_MAX target L", L, INT_MAX);
    rc |= expect_int_eq("INT_MAX target M", M, kHugeRate);
    rc |= expect_int_eq("INT_MAX target predicts the demod rate", rtl_demod_monitor_output_rate_for(INT_MAX, kHugeRate),
                        kHugeRate);
    rc |= expect_int_eq("19531 Hz to 48 kHz still designs", rtl_demod_resampler_ratio(19531, 48000, &L, &M), 1);
    rc |= expect_int_eq("19531 Hz to 48 kHz L", L, 48000);
    rc |= expect_int_eq("19531 Hz to 48 kHz M", M, 19531);
    rc |= expect_int_eq("an expansion of 12 runs", rtl_demod_resampler_ratio(4000, 48000, &L, &M), 1);
    rc |= expect_int_eq("an expansion over 12 is refused", rtl_demod_resampler_ratio(3999, 48000, NULL, NULL), 0);

    unsigned int output_rate_hz = 0U;
    int resamp_enabled = -1;
    rc |= expect_int_eq("stream open INT_MAX target helper rc",
                        rtl_stream_test_digital_resample_chain(DSD_DEMOD_OUTPUT_AUDIO_MONITOR, kHugeRate, INT_MAX, 4800,
                                                               DSD_DIGITAL_RESAMPLE_AUTO, 0, &output_rate_hz,
                                                               &resamp_enabled),
                        0);
    rc |= expect_int_eq("stream open INT_MAX target leaves the resampler off", resamp_enabled, 0);
    rc |= expect_int_eq("stream open INT_MAX target publishes the demod rate", (int)output_rate_hz, kHugeRate);

    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        DSD_FPRINTF(stderr, "resampler publication: allocation failed\n");
        return 1;
    }
    output_state output;
    DSD_MEMSET(&output, 0, sizeof(output));
    demod->output_kind = DSD_DEMOD_OUTPUT_AUDIO_MONITOR;
    demod->rate_out = kHugeRate;
    demod->complex_rate = kHugeRate;
    demod->resamp_target_hz = INT_MAX;
    rtl_demod_maybe_update_resampler_after_rate_change(demod, &output, kHugeRate);
    rc |= expect_int_eq("retune INT_MAX target leaves the resampler off", demod->resamp_enabled, 0);
    rc |= expect_int_eq("retune INT_MAX target publishes the demod rate", (int)output.rate.load(), kHugeRate);

#if defined(DSD_NEO_TEST_ALIGNED_MALLOC_WRAP)
    /* A design whose allocation fails: before the fix the resampler was marked on and 48 kHz published while the
       samples passed through at 24 kHz. */
    rtl_demod_cleanup(demod);
    DSD_MEMSET(demod, 0, sizeof(*demod));
    DSD_MEMSET(&output, 0, sizeof(output));
    demod->output_kind = DSD_DEMOD_OUTPUT_AUDIO_MONITOR;
    demod->rate_out = 24000;
    demod->complex_rate = 24000;
    demod->resamp_target_hz = 48000;
    g_fail_aligned_malloc = 1;
    rtl_demod_maybe_update_resampler_after_rate_change(demod, &output, 24000);
    rc |= expect_int_eq("retune failed design leaves the resampler off", demod->resamp_enabled, 0);
    rc |= expect_int_eq("retune failed design publishes the demod rate", (int)output.rate.load(), 24000);
    rc |= expect_int_eq("stream open failed design helper rc",
                        rtl_stream_test_digital_resample_chain(DSD_DEMOD_OUTPUT_AUDIO_MONITOR, 24000, 48000, 4800,
                                                               DSD_DIGITAL_RESAMPLE_AUTO, 0, &output_rate_hz,
                                                               &resamp_enabled),
                        0);
    g_fail_aligned_malloc = 0;
    rc |= expect_int_eq("stream open failed design leaves the resampler off", resamp_enabled, 0);
    rc |= expect_int_eq("stream open failed design publishes the demod rate", (int)output_rate_hz, 24000);

    /* The same ratio designs once the memory is there. */
    rtl_demod_maybe_update_resampler_after_rate_change(demod, &output, 24000);
    rc |= expect_int_eq("retune design runs the resampler", demod->resamp_enabled, 1);
    rc |= expect_int_eq("retune design publishes the target", (int)output.rate.load(), 48000);
#endif
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

/* Issue #806: the live rate chain never hands a consumer a truncated rate. An Airspy R2's 2.5 MS/s at a 24 kHz DSP
   bandwidth halves to 39,062.5 Hz, which the chain ran as a truncated 39,062 Hz: FSK digital_resample and the monitor's
   output resampler then designed 24000/19531 (A-B1, a 1.46 MB filter). The step lands on exactly 24 kHz, so FSK at any
   symbol rate resamples 2/1 and the monitor 2/1. The
   general ratio API keeps its 19531 Hz case above. An RTL-SDR read-back within 100 ppm (1,535,999 Hz, A-B3) plans as
   1,536,000 Hz: not forced, so nothing is resampled; out of tolerance it is refused. */
static int
expect_live_chain_never_truncates(void) {
    static constexpr int kAirspy = DSD_RATE_PLAN_BACKEND_AIRSPY;
    int rc = 0;
    rtl_stream_test_live_chain_result r{};

    static dsd_opts provoice;
    DSD_MEMSET(&provoice, 0, sizeof provoice);
    provoice.frame_provoice = 1;
    rc |= expect_int_eq("Airspy 24 kHz 9600 sym/s helper",
                        rtl_stream_test_live_rate_chain(&provoice, kAirspy, 24000, 2500000U, 0U, &r), 0);
    rc |= expect_int_eq("Airspy 24 kHz 9600 sym/s plans", r.rc, 0);
    rc |= expect_int_eq("Airspy 24 kHz runs 6 passes", r.passes, 6);
    rc |= expect_int_eq("Airspy 24 kHz steps", r.step_enabled, 1);
    rc |= expect_int_eq("Airspy 24 kHz step L", r.step_l, 384);
    rc |= expect_int_eq("Airspy 24 kHz step M", r.step_m, 625);
    rc |= expect_int_eq("Airspy 24 kHz demod rate is exact", r.rate_out_hz, 24000);
    rc |= expect_int_eq("Airspy 24 kHz stays forced", r.forced, 1);
    rc |= expect_int_eq("Airspy 24 kHz 9600 sym/s resamples", r.resamp_enabled, 1);
    rc |= expect_int_eq("Airspy 24 kHz 9600 sym/s ratio L (not 24000)", r.resamp_l, 2);
    rc |= expect_int_eq("Airspy 24 kHz 9600 sym/s ratio M (not 19531)", r.resamp_m, 1);
    rc |= expect_int_eq("Airspy 24 kHz 9600 sym/s output", (int)r.output_rate_hz, 48000);
    rc |= expect_int_eq("Airspy 24 kHz publishes the exact rate", r.published_rate_out_hz, 24000);

    static dsd_opts monitor;
    DSD_MEMSET(&monitor, 0, sizeof monitor);
    monitor.analog_only = 1;
    monitor.monitor_input_audio = 1;
    rc |= expect_int_eq("Airspy 24 kHz monitor helper",
                        rtl_stream_test_live_rate_chain(&monitor, kAirspy, 24000, 2500000U, 0U, &r), 0);
    rc |= expect_int_eq("Airspy 24 kHz monitor plans", r.rc, 0);
    rc |= expect_int_eq("Airspy 24 kHz monitor demod rate", r.rate_out_hz, 24000);
    rc |= expect_int_eq("Airspy 24 kHz monitor resamples", r.resamp_enabled, 1);
    rc |= expect_int_eq("Airspy 24 kHz monitor ratio L (not 24000)", r.resamp_l, 2);
    rc |= expect_int_eq("Airspy 24 kHz monitor ratio M (not 19531)", r.resamp_m, 1);
    rc |= expect_int_eq("Airspy 24 kHz monitor output", (int)r.output_rate_hz, 48000);

    static dsd_opts c4fm;
    DSD_MEMSET(&c4fm, 0, sizeof c4fm);
    c4fm.frame_p25p1 = 1;
    c4fm.mod_c4fm = 1;
    rc |= expect_int_eq("Airspy 24 kHz 4800 sym/s helper",
                        rtl_stream_test_live_rate_chain(&c4fm, kAirspy, 24000, 2500000U, 0U, &r), 0);
    rc |= expect_int_eq("Airspy 24 kHz 4800 sym/s demod rate", r.rate_out_hz, 24000);
    rc |= expect_int_eq("Airspy 24 kHz 4800 sym/s resamples its output", r.resamp_enabled, 1);
    rc |= expect_int_eq("Airspy 24 kHz 4800 sym/s output", (int)r.output_rate_hz, 48000);
    rc |= expect_int_eq("Airspy 24 kHz 4800 sym/s SPS", r.ted_sps, 5);

    rc |= expect_int_eq("RTL 1535999 helper",
                        rtl_stream_test_live_rate_chain(&c4fm, DSD_RATE_PLAN_BACKEND_RTL_USB, 48000, 0U, 1535999U, &r),
                        0);
    rc |= expect_int_eq("RTL 1535999 plans", r.rc, 0);
    rc |= expect_int_eq("RTL 1535999 runs 5 passes", r.passes, 5);
    rc |= expect_int_eq("RTL 1535999 demod rate is 48 kHz", r.rate_out_hz, 48000);
    rc |= expect_int_eq("RTL 1535999 is not forced", r.forced, 0);
    rc |= expect_int_eq("RTL 1535999 never steps", r.step_enabled, 0);
    rc |= expect_int_eq("RTL 1535999 needs no resampler", r.resamp_enabled, 0);
    rc |= expect_int_eq("RTL 1535999 output", (int)r.output_rate_hz, 48000);
    rc |= expect_int_eq("RTL 1535999 SPS", r.ted_sps, 10);

    rc |= expect_int_eq("RTL 1536200 helper",
                        rtl_stream_test_live_rate_chain(&c4fm, DSD_RATE_PLAN_BACKEND_RTL_USB, 48000, 0U, 1536200U, &r),
                        0);
    rc |= expect_int_eq("RTL 1536200 refused", r.rc, DSD_RATE_PLAN_ERR_READBACK);
    rc |= expect_int_eq("rtl_tcp 1536200 helper",
                        rtl_stream_test_live_rate_chain(&c4fm, DSD_RATE_PLAN_BACKEND_RTL_TCP, 48000, 0U, 1536200U, &r),
                        0);
    rc |= expect_int_eq("rtl_tcp 1536200 refused", r.rc, DSD_RATE_PLAN_ERR_READBACK);
    return rc;
}

/* A resampler designed after the last stream's cleanup (an external retune with no stream) goes with the next open, which
   starts with none: LeakSanitizer reports it otherwise. */
static int
expect_open_frees_a_left_resampler(void) {
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        return 1;
    }
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.frame_dmr = 1;
    output_state output;
    DSD_MEMSET(&output, 0, sizeof output);
    output.rate = 48000;
    rtl_demod_init_for_mode(demod, &output, &opts, 24000);
    demod->resamp_target_hz = 48000;
    rtl_demod_maybe_update_resampler_after_rate_change(demod, &output, 24000);
    int rc = expect_int_eq("a left resampler is designed", demod->resamp_taps != NULL && demod->resamp_hist != NULL, 1);
    rtl_demod_init_for_mode(demod, &output, &opts, 24000);
    rc |= expect_int_eq("the next open starts with none", demod->resamp_taps == NULL && demod->resamp_hist == NULL, 1);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

/* auto below 48 kHz resamples every rate to the default target, chosen or forced, whole samples per symbol or not, so
   the rate never follows the hunt's symbol rate; at 48 kHz and above, or toward a target of the user's own, only a
   forced rate that gives no whole number. off never resamples, and no mode does toward a target that gives none. */
static int
expect_auto_resamples_below_48k(void) {
    static constexpr int kFsk = DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    static constexpr int kAuto = DSD_DIGITAL_RESAMPLE_AUTO;
    static const int kSymbolRates[] = {2400, 4800, 6000, 9600};
    static const int kLowRates[] = {4000, 6000, 8000, 12000, 16000, 24000, 47999};
    int rc = 0;
    char label[128];
    for (const int sym : kSymbolRates) {
        for (int forced = 0; forced <= 1; forced++) {
            for (const int rate : kLowRates) {
                DSD_SNPRINTF(label, sizeof label, "auto at %d Hz, %d sym/s, forced %d", rate, sym, forced);
                rc |= expect_int_eq(label, rtl_demod_digital_resample_target_for(kFsk, kAuto, 48000, sym, rate, forced),
                                    48000);
                rc |= expect_int_eq(
                    "off below 48 kHz",
                    rtl_demod_digital_resample_target_for(kFsk, DSD_DIGITAL_RESAMPLE_OFF, 48000, sym, rate, forced), 0);
                rc |= expect_int_eq("CQPSK below 48 kHz",
                                    rtl_demod_digital_resample_target_for(DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, kAuto, 48000,
                                                                          sym, rate, forced),
                                    0);
                rc |= expect_int_eq("no target below 48 kHz",
                                    rtl_demod_digital_resample_target_for(kFsk, kAuto, 0, sym, rate, forced), 0);
            }
            DSD_SNPRINTF(label, sizeof label, "auto at 48 kHz, %d sym/s, forced %d", sym, forced);
            rc |=
                expect_int_eq(label, rtl_demod_digital_resample_target_for(kFsk, kAuto, 48000, sym, 48000, forced), 0);
        }
        DSD_SNPRINTF(label, sizeof label, "auto at a chosen 72 kHz, %d sym/s", sym);
        rc |= expect_int_eq(label, rtl_demod_digital_resample_target_for(kFsk, kAuto, 48000, sym, 72000, 0), 0);
        DSD_SNPRINTF(label, sizeof label, "auto at a forced 72 kHz, %d sym/s", sym);
        rc |= expect_int_eq(label, rtl_demod_digital_resample_target_for(kFsk, kAuto, 48000, sym, 72000, 1),
                            sym == 9600 ? 48000 : 0);
    }
    /* A target of the user's own keeps the forced rule. */
    rc |= expect_int_eq("auto, 96 kHz target, chosen 72 kHz",
                        rtl_demod_digital_resample_target_for(kFsk, kAuto, 96000, 9600, 72000, 0), 0);
    rc |= expect_int_eq("auto, 96 kHz target, forced 72 kHz",
                        rtl_demod_digital_resample_target_for(kFsk, kAuto, 96000, 9600, 72000, 1), 96000);
    rc |= expect_int_eq("auto, 24 kHz target, chosen 16 kHz",
                        rtl_demod_digital_resample_target_for(kFsk, kAuto, 24000, 4800, 16000, 0), 0);
    return rc;
}

static int
expect_digital_resample_policy(void) {
    static constexpr int kModeAuto = DSD_DIGITAL_RESAMPLE_AUTO;
    static constexpr int kModeOn = DSD_DIGITAL_RESAMPLE_ON;
    static constexpr int kModeOff = DSD_DIGITAL_RESAMPLE_OFF;
    static constexpr int kForced = 1;
    static constexpr int kNotForced = 0;

    int rc = expect_auto_resamples_below_48k();
    rc |= expect_open_frees_a_left_resampler();
    unsigned int output_rate_hz = 0U;
    int resamp_enabled = -1;

    /* A device-imposed 62500 Hz gives 13.02 SPS at 4800 sym/s, so auto mode normalizes to 48 kHz. */
    rc |= expect_int_eq("device-forced non-integer SPS helper rc",
                        rtl_stream_test_digital_resample_chain(DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 62500, 48000, 4800,
                                                               kModeAuto, kForced, &output_rate_hz, &resamp_enabled),
                        0);
    rc |= expect_int_eq("device-forced non-integer SPS resamples", resamp_enabled, 1);
    rc |= expect_int_eq("device-forced non-integer SPS publishes target", (int)output_rate_hz, 48000);

    /* The same rate chosen by the user's own DSP bandwidth is left alone. */
    rc |= expect_int_eq("user bandwidth non-integer SPS helper rc",
                        rtl_stream_test_digital_resample_chain(DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 62500, 48000, 4800,
                                                               kModeAuto, kNotForced, &output_rate_hz, &resamp_enabled),
                        0);
    rc |= expect_int_eq("user bandwidth non-integer SPS bypasses", resamp_enabled, 0);
    rc |= expect_int_eq("user bandwidth non-integer SPS keeps demod rate", (int)output_rate_hz, 62500);

    /* An integer SPS never needs the resampler, however the rate was chosen. */
    rc |= expect_int_eq("device-forced integer SPS helper rc",
                        rtl_stream_test_digital_resample_chain(DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 96000, 48000, 4800,
                                                               kModeAuto, kForced, &output_rate_hz, &resamp_enabled),
                        0);
    rc |= expect_int_eq("device-forced integer SPS bypasses", resamp_enabled, 0);
    rc |= expect_int_eq("device-forced integer SPS keeps demod rate", (int)output_rate_hz, 96000);

    /* CQPSK output is one value per symbol already, so it is never resampled; a fractional SPS it cannot time is
       warned about instead (rtl_demod_warn_symbol_timing()). */
    rc |= expect_int_eq("cqpsk helper rc",
                        rtl_stream_test_digital_resample_chain(DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, 62500, 48000, 4800,
                                                               kModeAuto, kForced, &output_rate_hz, &resamp_enabled),
                        0);
    rc |= expect_int_eq("cqpsk symbols are never resampled", resamp_enabled, 0);
    rc |= expect_int_eq("cqpsk keeps demod rate", (int)output_rate_hz, 62500);

    /* Explicit modes override the auto heuristic in both directions. */
    rc |= expect_int_eq("mode off helper rc",
                        rtl_stream_test_digital_resample_chain(DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 62500, 48000, 4800,
                                                               kModeOff, kForced, &output_rate_hz, &resamp_enabled),
                        0);
    rc |= expect_int_eq("mode off bypasses", resamp_enabled, 0);
    rc |= expect_int_eq("mode off keeps demod rate", (int)output_rate_hz, 62500);

    rc |= expect_int_eq("mode on helper rc",
                        rtl_stream_test_digital_resample_chain(DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 24000, 48000, 4800,
                                                               kModeOn, kNotForced, &output_rate_hz, &resamp_enabled),
                        0);
    rc |= expect_int_eq("mode on resamples an integer SPS rate", resamp_enabled, 1);
    rc |= expect_int_eq("mode on publishes target", (int)output_rate_hz, 48000);

    /* A target that cannot produce an integer SPS is not worth the resampler. */
    rc |= expect_int_eq("unhelpful target helper rc",
                        rtl_stream_test_digital_resample_chain(DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 62500, 50000, 4800,
                                                               kModeAuto, kForced, &output_rate_hz, &resamp_enabled),
                        0);
    rc |= expect_int_eq("unhelpful target bypasses", resamp_enabled, 0);
    rc |= expect_int_eq("unhelpful target keeps demod rate", (int)output_rate_hz, 62500);

    /* Even mode on declines a target that cannot yield an integer SPS (documented behavior). */
    rc |= expect_int_eq("mode on unhelpful target helper rc",
                        rtl_stream_test_digital_resample_chain(DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 62500, 50000, 4800,
                                                               kModeOn, kForced, &output_rate_hz, &resamp_enabled),
                        0);
    rc |= expect_int_eq("mode on unhelpful target bypasses", resamp_enabled, 0);
    rc |= expect_int_eq("mode on unhelpful target keeps demod rate", (int)output_rate_hz, 62500);
    return rc;
}

static int
expect_source_policy_matrix(void) {
    static constexpr int kRadioSourceRtlUsb = 0;
    static constexpr int kRadioSourceRtlTcp = 1;
    static constexpr int kRadioSourceSoapy = 2;
    static constexpr int kRadioSourceIqReplay = 3;
    static constexpr int kRadioSourceNetIq = 5;

    int rc = 0;

    int kinds[10] = {};
    int rtltcp[10] = {};
    int soapy[10] = {};
    int replay[10] = {};
    int family[10] = {};
    char names[128] = {};
    char soapy_args[64] = {};
    rc |= expect_int_eq("source policy rejects null kind",
                        rtl_stream_test_source_policy_matrix(NULL, rtltcp, soapy, replay, family,
                                                             sizeof(kinds) / sizeof(kinds[0]), names, sizeof(names),
                                                             soapy_args, sizeof(soapy_args)),
                        -1);
    rc |= expect_int_eq("source policy rejects null rtltcp",
                        rtl_stream_test_source_policy_matrix(kinds, NULL, soapy, replay, family,
                                                             sizeof(kinds) / sizeof(kinds[0]), names, sizeof(names),
                                                             soapy_args, sizeof(soapy_args)),
                        -1);
    rc |= expect_int_eq("source policy rejects null soapy",
                        rtl_stream_test_source_policy_matrix(kinds, rtltcp, NULL, replay, family,
                                                             sizeof(kinds) / sizeof(kinds[0]), names, sizeof(names),
                                                             soapy_args, sizeof(soapy_args)),
                        -1);
    rc |= expect_int_eq("source policy rejects null replay",
                        rtl_stream_test_source_policy_matrix(kinds, rtltcp, soapy, NULL, family,
                                                             sizeof(kinds) / sizeof(kinds[0]), names, sizeof(names),
                                                             soapy_args, sizeof(soapy_args)),
                        -1);
    rc |= expect_int_eq("source policy rejects null family",
                        rtl_stream_test_source_policy_matrix(kinds, rtltcp, soapy, replay, NULL,
                                                             sizeof(kinds) / sizeof(kinds[0]), names, sizeof(names),
                                                             soapy_args, sizeof(soapy_args)),
                        -1);
    rc |= expect_int_eq("source policy rejects short arrays",
                        rtl_stream_test_source_policy_matrix(kinds, rtltcp, soapy, replay, family, 9U, names,
                                                             sizeof(names), soapy_args, sizeof(soapy_args)),
                        -1);
    rc |= expect_int_eq("source policy rejects null names",
                        rtl_stream_test_source_policy_matrix(kinds, rtltcp, soapy, replay, family,
                                                             sizeof(kinds) / sizeof(kinds[0]), NULL, sizeof(names),
                                                             soapy_args, sizeof(soapy_args)),
                        -1);
    rc |= expect_int_eq("source policy rejects empty names",
                        rtl_stream_test_source_policy_matrix(kinds, rtltcp, soapy, replay, family,
                                                             sizeof(kinds) / sizeof(kinds[0]), names, 0U, soapy_args,
                                                             sizeof(soapy_args)),
                        -1);
    rc |= expect_int_eq("source policy rejects null Soapy args",
                        rtl_stream_test_source_policy_matrix(kinds, rtltcp, soapy, replay, family,
                                                             sizeof(kinds) / sizeof(kinds[0]), names, sizeof(names),
                                                             NULL, sizeof(soapy_args)),
                        -1);
    rc |= expect_int_eq("source policy rejects empty Soapy args",
                        rtl_stream_test_source_policy_matrix(kinds, rtltcp, soapy, replay, family,
                                                             sizeof(kinds) / sizeof(kinds[0]), names, sizeof(names),
                                                             soapy_args, 0U),
                        -1);
    rc |= expect_int_eq("source policy matrix helper",
                        rtl_stream_test_source_policy_matrix(kinds, rtltcp, soapy, replay, family,
                                                             sizeof(kinds) / sizeof(kinds[0]), names, sizeof(names),
                                                             soapy_args, sizeof(soapy_args)),
                        0);
    rc |= expect_int_eq("null source defaults RTL USB", kinds[0], kRadioSourceRtlUsb);
    rc |= expect_int_eq("empty source defaults RTL USB", kinds[1], kRadioSourceRtlUsb);
    rc |= expect_int_eq("rtltcp bare source", kinds[2], kRadioSourceRtlTcp);
    rc |= expect_int_eq("rtltcp arg source", kinds[3], kRadioSourceRtlTcp);
    rc |= expect_int_eq("soapy bare source", kinds[4], kRadioSourceSoapy);
    rc |= expect_int_eq("soapy arg source", kinds[5], kRadioSourceSoapy);
    rc |= expect_int_eq("iq replay source", kinds[6], kRadioSourceIqReplay);
    rc |= expect_int_eq("rtl spec source", kinds[7], kRadioSourceRtlUsb);
    rc |= expect_int_eq("iq stream TCP source", kinds[8], kRadioSourceNetIq);
    rc |= expect_int_eq("iq stream UDP source", kinds[9], kRadioSourceNetIq);
    rc |= expect_int_eq("iq stream is no replay", replay[8] + replay[9], 0);
    rc |= expect_int_eq("rtltcp predicate only matches rtltcp", rtltcp[2] + rtltcp[3], 2);
    rc |= expect_int_eq("soapy predicate only matches soapy", soapy[4] + soapy[5], 2);
    rc |= expect_int_eq("replay predicate only matches replay", replay[6], 1);
    for (size_t i = 0U; i < sizeof(family) / sizeof(family[0]); i++) {
        rc |= expect_int_eq("radio-family predicate covers known source", family[i], 1);
    }
    rc |= expect_int_eq("perf source names stable",
                        std::strcmp(names, "rtl|rtl|rtltcp|rtltcp|soapy|soapy|iq_replay|rtl|iq_stream|iq_stream"), 0);
    rc |= expect_int_eq("soapy args extraction stable", std::strcmp(soapy_args, "|||driver=rtlsdr"), 0);
    return rc;
}

static int
expect_mode_policy_matrix(void) {
    int rc = 0;

    int mode_policy[19] = {};
    rc |= expect_int_eq("mode policy rejects null output", rtl_stream_test_mode_policy_matrix(NULL, 19U), -1);
    rc |= expect_int_eq("mode policy rejects short output", rtl_stream_test_mode_policy_matrix(mode_policy, 18U), -1);
    rc |=
        expect_int_eq("mode policy matrix helper",
                      rtl_stream_test_mode_policy_matrix(mode_policy, sizeof(mode_policy) / sizeof(mode_policy[0])), 0);
    rc |= expect_int_eq("null opts are not digital", mode_policy[0], 0);
    for (int i = 1; i <= 11; i++) {
        rc |= expect_int_eq("digital protocol mode detected", mode_policy[i], 1);
    }
    rc |= expect_int_eq("empty opts are not digital", mode_policy[12], 0);
    rc |= expect_int_eq("null opts have no wide four-level mode", mode_policy[13], 0);
    for (int i = 14; i <= 17; i++) {
        rc |= expect_int_eq("wide four-level protocol mode detected", mode_policy[i], 1);
    }
    rc |= expect_int_eq("P25P1 is not wide four-level FSK", mode_policy[18], 0);
    return rc;
}

static int
expect_fsk_profile_policy_matrix(void) {
    int rc = 0;

    int profiles[21] = {};
    rc |= expect_int_eq("FSK profile rejects null output", rtl_stream_test_fsk_profile_policy_matrix(NULL, 21U), -1);
    rc |=
        expect_int_eq("FSK profile rejects short output", rtl_stream_test_fsk_profile_policy_matrix(profiles, 20U), -1);
    rc |= expect_int_eq("FSK profile policy matrix helper",
                        rtl_stream_test_fsk_profile_policy_matrix(profiles, sizeof(profiles) / sizeof(profiles[0])), 0);
    rc |= expect_int_eq("null sym-rate opts reject", profiles[0], -1);
    rc |= expect_int_eq("null frame opts reject", profiles[1], -1);
    rc |= expect_int_eq("ProVoice sym-rate profile", profiles[2], DSD_CH_LPF_PROFILE_PROVOICE);
    rc |= expect_int_eq("NXDN48 sym-rate profile", profiles[3], DSD_CH_LPF_PROFILE_6K25);
    rc |= expect_int_eq("dPMR sym-rate profile", profiles[4], DSD_CH_LPF_PROFILE_6K25);
    /* X2-TDMA runs at 4800 sym/s on the P25 filters (discussion #717): 6000 sym/s picks nothing for it. */
    rc |= expect_int_eq("X2-TDMA has no 6000 sym-rate profile", profiles[5], -1);
    rc |= expect_int_eq("DMR frame profile", profiles[6], DSD_CH_LPF_PROFILE_12K5);
    rc |= expect_int_eq("P25P1 frame profile", profiles[7], DSD_CH_LPF_PROFILE_P25_C4FM);
    rc |= expect_int_eq("P25P2 frame profile", profiles[8], DSD_CH_LPF_PROFILE_P25_C4FM);
    rc |= expect_int_eq("D-STAR frame profile", profiles[9], DSD_CH_LPF_PROFILE_6K25);
    rc |= expect_int_eq("X2-TDMA frame profile", profiles[10], DSD_CH_LPF_PROFILE_P25_C4FM);
    rc |= expect_int_eq("ProVoice frame profile", profiles[11], DSD_CH_LPF_PROFILE_PROVOICE);
    rc |= expect_int_eq("2400 symbol-rate fallback profile", profiles[12], DSD_CH_LPF_PROFILE_6K25);
    rc |= expect_int_eq("9600 symbol-rate fallback profile", profiles[13], DSD_CH_LPF_PROFILE_PROVOICE);
    rc |= expect_int_eq("6000 symbol-rate fallback profile", profiles[14], DSD_CH_LPF_PROFILE_12K5);
    rc |= expect_int_eq("4800 two-level fallback profile", profiles[15], DSD_CH_LPF_PROFILE_6K25);
    rc |= expect_int_eq("4800 four-level fallback profile", profiles[16], DSD_CH_LPF_PROFILE_12K5);
    rc |= expect_int_eq("wide fallback profile", profiles[17], DSD_CH_LPF_PROFILE_WIDE);
    rc |= expect_int_eq("current mode opts profile wins", profiles[18], DSD_CH_LPF_PROFILE_PROVOICE);
    rc |= expect_int_eq("current mode two-level fallback", profiles[19], DSD_CH_LPF_PROFILE_6K25);
    rc |= expect_int_eq("current mode default fallback", profiles[20], DSD_CH_LPF_PROFILE_12K5);
    return rc;
}

static int
expect_private_policy_matrices(void) {
    int rc = 0;

    rc |= expect_source_policy_matrix();
    rc |= expect_mode_policy_matrix();
    rc |= expect_fsk_profile_policy_matrix();
    return rc;
}

/* -fA: the analog preset leaves every digital frame decoder off. */
static void
make_analog_opts(dsd_opts* opts) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
}

/* Stream-open demod configuration at one DSP bandwidth, then the start-time
 * finalize against the (here: unforced) output rate. */
static int
configure_and_finalize(demod_state* demod, dsd_opts* opts, int rtl_dsp_bw_hz, char* err, size_t err_size) {
    output_state output;
    DSD_MEMSET(&output, 0, sizeof(output));
    output.rate = rtl_dsp_bw_hz;
    rtl_demod_init_for_mode(demod, &output, opts, rtl_dsp_bw_hz);
    rtl_demod_config_from_env_and_opts(demod, opts);
    rtl_demod_select_defaults_for_mode(demod, opts, &output);
    return rtl_demod_finalize_analog_channel(demod, opts, err, err_size);
}

static void
set_channel_lpf_env(const char* value) {
    if (value) {
        (void)dsd_test_setenv("DSD_NEO_CHANNEL_LPF", value, 1);
    } else {
        (void)dsd_test_unsetenv("DSD_NEO_CHANNEL_LPF");
    }
    dsd_neo_config_init();
}

/*
 * The unset NFM default keeps today's enable rule bit for bit: the LPF turns on
 * only from a 20 kHz rate_in. Where the 16 kHz default does not fit the rate the
 * legacy WIDE design stays in charge (width 0) instead of failing the start.
 */
static int
expect_analog_legacy_default_enable(void) {
    struct {
        int bw_hz;
        int want_enable;
        int want_width;
    } rows[] = {{12000, 0, 0}, {16000, 0, 0}, {24000, 1, 16000}, {48000, 1, 16000}};

    int rc = 0;
    set_channel_lpf_env(NULL);
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        demod_state* demod = alloc_zeroed_demod();
        if (!demod) {
            DSD_FPRINTF(stderr, "analog default: allocation failed\n");
            return 1;
        }
        static dsd_opts opts;
        make_analog_opts(&opts);
        char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "analog default @%d", rows[i].bw_hz);
        rc |= expect_int_eq(label, configure_and_finalize(demod, &opts, rows[i].bw_hz, err, sizeof err), 0);
        rc |= expect_int_eq("analog default output kind", demod->output_kind, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
        rc |= expect_int_eq("analog default family", demod->analog_family, 1);
        rc |= expect_int_eq("analog default kind", demod->analog_demod, DSD_ANALOG_DEMOD_FM);
        rc |= expect_int_eq("analog default LPF enable", demod->channel_lpf_enable, rows[i].want_enable);
        rc |= expect_int_eq("analog default width", demod->channel_lpf_width_hz, rows[i].want_width);
        rc |= expect_int_eq("analog default profile", demod->channel_lpf_profile, DSD_CH_LPF_PROFILE_WIDE);
        rc |= expect_int_eq("analog default deemph", demod->deemph, 1);
        rtl_demod_cleanup(demod);
        dsd_neo_aligned_free(demod);
    }
    return rc;
}

/*
 * IQ replay rewrites rate_in from the capture after stream configuration. The unset
 * default keeps the enable decision configuration made (the historical behaviour),
 * rather than re-deciding it from the replay's rate_in at finalize.
 */
static int
expect_analog_default_enable_survives_replay_rate(void) {
    int rc = 0;
    set_channel_lpf_env(NULL);
    const int configured_bw[] = {48000, 12000};
    const int replay_rate_in[] = {12000, 48000};
    for (int i = 0; i < 2; i++) {
        demod_state* demod = alloc_zeroed_demod();
        if (!demod) {
            DSD_FPRINTF(stderr, "analog default replay rate: allocation failed\n");
            return 1;
        }
        output_state output;
        DSD_MEMSET(&output, 0, sizeof(output));
        output.rate = configured_bw[i];
        static dsd_opts opts;
        make_analog_opts(&opts);
        rtl_demod_init_for_mode(demod, &output, &opts, configured_bw[i]);
        rtl_demod_config_from_env_and_opts(demod, &opts);
        const int configured_enable = demod->channel_lpf_enable;
        demod->rate_in = replay_rate_in[i];
        demod->rate_out = 48000;
        demod->complex_rate = 48000;
        char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
        rc |= expect_int_eq("replay finalize", rtl_demod_finalize_analog_channel(demod, &opts, err, sizeof err), 0);
        rc |=
            expect_int_eq("replay keeps the configured enable decision", demod->channel_lpf_enable, configured_enable);
        rc |= expect_int_eq("replay default width", demod->channel_lpf_width_hz, 16000);
        rtl_demod_cleanup(demod);
        dsd_neo_aligned_free(demod);
    }
    return rc;
}

/*
 * The stream publishes the enable decision its configuration made, which the unset NFM default keeps at whatever rate
 * the device then delivers, so a frontend that reads the width the monitor returns to (from a CQPSK toggle or a typed
 * digital row) follows it rather than the delivered rate: a device opened at a 16 kHz DSP bandwidth that delivers
 * 31.25 kHz runs no channel filter, and one opened at 48 kHz that delivers 12 kHz still runs it.
 */
static int
expect_channel_lpf_default_published(void) {
    int rc = 0;
    set_channel_lpf_env(NULL);

    const struct {
        int configured_bw;
        int delivered_rate;
        int want;
    } rows[] = {{16000, 31250, 0}, {48000, 12000, 1}};

    for (const auto& row : rows) {
        demod_state* configured = alloc_zeroed_demod();
        if (!configured) {
            DSD_FPRINTF(stderr, "channel LPF default publish: allocation failed\n");
            return 1;
        }
        static dsd_opts opts;
        make_analog_opts(&opts);
        char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
        rc |= expect_int_eq("LPF default: configured",
                            configure_and_finalize(configured, &opts, row.configured_bw, err, sizeof err), 0);
        configured->rate_out = row.delivered_rate;
        configured->complex_rate = row.delivered_rate;
        rc |= expect_int_eq("LPF default: delivered rate settles",
                            rtl_demod_finalize_analog_channel(configured, &opts, err, sizeof err), 0);
        rc |= expect_int_eq("LPF default: the monitor keeps the configured decision", configured->channel_lpf_enable,
                            row.want);

        DSD_MEMSET(&demod, 0, sizeof(demod));
        demod.channel_lpf_default_enable = configured->channel_lpf_default_enable;
        demod.rate_out = row.delivered_rate;
        demod.complex_rate = row.delivered_rate;
        rtl_stream_test_publish_demod_snapshot();
        rc |= expect_int_eq("LPF default: published as configured", rtl_stream_channel_lpf_default(), row.want);
        rtl_demod_cleanup(configured);
        dsd_neo_aligned_free(configured);
    }
    DSD_MEMSET(&demod, 0, sizeof(demod));
    return rc;
}

/* An explicit width, including 16000, turns the channel filter on at any rate that fits it. */
static int
expect_analog_explicit_width_forces_lpf(void) {
    struct {
        int bw_hz;
        int width_hz;
    } rows[] = {{12000, 8000}, {16000, 12500}, {24000, 16000}, {48000, 25000}};

    int rc = 0;
    set_channel_lpf_env(NULL);
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        demod_state* demod = alloc_zeroed_demod();
        if (!demod) {
            DSD_FPRINTF(stderr, "explicit width: allocation failed\n");
            return 1;
        }
        static dsd_opts opts;
        make_analog_opts(&opts);
        opts.analog_nfm_bandwidth_hz = rows[i].width_hz;
        char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
        rc |= expect_int_eq("explicit width accepted",
                            configure_and_finalize(demod, &opts, rows[i].bw_hz, err, sizeof err), 0);
        rc |= expect_int_eq("explicit width forces LPF", demod->channel_lpf_enable, 1);
        rc |= expect_int_eq("explicit width drives the filter", demod->channel_lpf_width_hz, rows[i].width_hz);
        rtl_demod_cleanup(demod);
        dsd_neo_aligned_free(demod);
    }

    /* A width the rate cannot fit fails the start with the validator's text. */
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        DSD_FPRINTF(stderr, "unrealizable explicit width: allocation failed\n");
        return 1;
    }
    static dsd_opts opts;
    make_analog_opts(&opts);
    opts.analog_nfm_bandwidth_hz = 16000;
    char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
    rc |= expect_int_eq("16 kHz at 16 kHz refused", configure_and_finalize(demod, &opts, 16000, err, sizeof err), -1);
    if (!std::strstr(err, "NFM bandwidth 16 kHz")
        || !std::strstr(err, "set the RTL DSP bandwidth to 24, 48 or 72 kHz")) {
        DSD_FPRINTF(stderr, "unrealizable explicit width message: %s\n", err);
        rc = 1;
    }
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

/*
 * A return to the NFM monitor refused where it landed (issue #578): the stream records keeping the analog family, the
 * monitor output or not (@p monitor), and the kind @p kind with the width setting @p width_hz it runs, and publishes
 * the same kind and setting whether or not the monitor output runs (rtl_stream_get_analog_setting()), which is what a
 * leave the front end refused at once reads: off the monitor, rtl_stream_get_analog_profile() publishes no kind.
 */
static int
expect_monitor_return(const char* name, const rtl_stream_test_monitor_return_refusal& r, int monitor, int kind,
                      int width_hz) {
    char label[160];
#define RETURN_EXPECT(text, got, want)                                                                                 \
    do {                                                                                                               \
        DSD_SNPRINTF(label, sizeof label, "%s: %s", name, text);                                                       \
        rc |= expect_int_eq(label, (got), (want));                                                                     \
    } while (0)
    int rc = 0;
    RETURN_EXPECT("analog kept", r.kept_analog, 1);
    RETURN_EXPECT("monitor kept", r.kept_monitor, monitor);
    RETURN_EXPECT("kind kept", r.kept_kind, kind);
    RETURN_EXPECT("setting kept", r.kept_width_hz, width_hz);
    RETURN_EXPECT("published: the analog family", r.published_family, 1);
    RETURN_EXPECT("published: the kind kept", r.published_kind, kind);
    RETURN_EXPECT("published: the setting kept", r.published_width_hz, width_hz);
    RETURN_EXPECT("published: the monitor output", r.published_monitor, monitor);
#undef RETURN_EXPECT
    return rc;
}

/*
 * Issue #525: the decoder tells a receive request the demod thread has taken from one still queued by the request's
 * number, not by the output generation, which moves before the demod thread publishes what it applied and also on a
 * retune that takes no request. An analog width refused where it lands reads as refused, so the decoder can put its
 * configured width back; a stream open, or a request with no pipeline to take the queue, settles what was queued.
 */
static int
expect_rx_request_outcomes(void) {
    set_channel_lpf_env(NULL);
    rtl_stream_test_rx_request_result r{};
    int rc = expect_int_eq("rx request outcomes ran", rtl_stream_test_rx_request_outcomes(&r), 0);
    rc |= expect_int_eq("rx request numbered", r.first_seq != 0U ? 1 : 0, 1);
    rc |= expect_int_eq("rx request numbers follow", r.second_seq_follows, 1);
    rc |= expect_int_eq("rx request queued: pending", r.queued_outcome, RTL_STREAM_RX_REQUEST_PENDING);
    rc |= expect_int_eq("rx request pending across a generation move", r.outcome_across_generation,
                        RTL_STREAM_RX_REQUEST_PENDING);
    rc |= expect_int_eq("rx request pending: stream still publishes CQPSK off", r.published_cqpsk_while_pending, 0);
    rc |= expect_int_eq("rx request taken: settled", r.outcome_after_consume, RTL_STREAM_RX_REQUEST_SETTLED);
    rc |= expect_int_eq("rx request settled: stream publishes CQPSK on", r.published_cqpsk_after_consume, 1);
    rc |= expect_int_eq("rx demod profile replaced by another: settled", r.replaced_outcome,
                        RTL_STREAM_RX_REQUEST_SETTLED);
    rc |= expect_int_eq("rx analog request queued", r.analog_request_rc, 0);
    rc |= expect_int_eq("rx analog request refused where it landed", r.analog_outcome, RTL_STREAM_RX_REQUEST_REFUSED);
    rc |= expect_int_eq("rx request after a refusal: settled", r.after_refused_outcome, RTL_STREAM_RX_REQUEST_SETTLED);
    rc |= expect_int_eq("rx refusal still reads refused", r.refused_outcome_kept, RTL_STREAM_RX_REQUEST_REFUSED);
    rc |= expect_int_eq("rx requested CQPSK: the queued toggle's", r.requested_cqpsk_while_pending, 1);
    rc |= expect_int_eq("rx requested CQPSK: off once the monitor is asked for", r.requested_cqpsk_analog_queued, 0);
    rc |= expect_int_eq("rx requested CQPSK: the stream's once that was refused", r.requested_cqpsk_after_refusal, 1);
    /* Issue #583: the receive family the queued requests leave the stream on, which a digital retune queued meanwhile
       lands after: a demod profile leaves it, a family request names it, and once they settle the stream's says. */
    rc |= expect_int_eq("rx requested family: a symbol profile leaves the digital family",
                        r.requested_family_while_pending, DSD_RX_FAMILY_DIGITAL);
    rc |= expect_int_eq("rx requested family: the analog request's", r.requested_family_analog_queued,
                        DSD_RX_FAMILY_ANALOG);
    rc |= expect_int_eq("rx requested family: the stream's once that was refused", r.requested_family_after_refusal,
                        DSD_RX_FAMILY_ANALOG);
    rc |= expect_int_eq("rx requested family: a switch onto the monitor queued on the digital family",
                        r.requested_family_entry_queued, DSD_RX_FAMILY_ANALOG);
    rc |= expect_int_eq("rx requested family: the digital family the stream kept when that was refused",
                        r.requested_family_entry_kept, DSD_RX_FAMILY_DIGITAL);
    rc |= expect_int_eq("rx requested family: a switch to digital held for its symbol profile",
                        r.requested_family_digital_held, DSD_RX_FAMILY_DIGITAL);
    rc |= expect_int_eq("rx refusal reported", r.refusal_reported, 1);
    rc |= expect_int_eq("rx refusal: the analog family kept", r.kept_analog_family, 1);
    rc |= expect_int_eq("rx refusal: the width the stream kept, not the one refused", r.kept_width_hz, 12500);
    rc |= expect_int_eq("rx refusal: the kind the stream kept, not the one refused (AM, asked for NFM)", r.kept_kind,
                        DSD_ANALOG_DEMOD_AM);
    rc |= expect_int_eq("rx refusal: off the monitor output (CQPSK on)", r.kept_monitor, 0);
    rc |= expect_int_eq("rx settled request: no refusal", r.settled_refusal_reported, 0);
    rc |= expect_int_eq("rx refused switch: the digital family kept", r.entry_kept_analog_family, 0);
    rc |= expect_int_eq("rx refused switch: no monitor output kept", r.entry_kept_monitor, 0);
    /* Issue #578: a return to the monitor refused where it landed says whether the front end kept the monitor output,
       whose width the decoder can take, or a typed row's channel profile, where the width is only the setting. */
    rc |= expect_monitor_return("rx monitor return refused on the monitor", r.monitor_return, 1, DSD_ANALOG_DEMOD_FM,
                                12500);
    rc |= expect_monitor_return("rx monitor return refused under a typed row", r.typed_row_return, 0,
                                DSD_ANALOG_DEMOD_FM, 16000);
    rc |= expect_monitor_return("rx monitor return refused under a typed row over AM", r.am_row_return, 0,
                                DSD_ANALOG_DEMOD_AM, 10000);
    /* Issue #578: an analog request the demod thread never took, because a later family request replaced it in the
       queue, reads replaced, not settled like one it ran; so does a switch to the digital family replaced the same
       way while the demod thread held it for its symbol profile, and the first of the two, replaced before that. */
    rc |= expect_int_eq("rx analog request replaced: pending while its replacement is held",
                        r.analog_replaced_pending_outcome, RTL_STREAM_RX_REQUEST_PENDING);
    rc |= expect_int_eq("rx analog request replaced: replaced", r.analog_replaced_outcome,
                        RTL_STREAM_RX_REQUEST_REPLACED);
    rc |= expect_int_eq("rx digital family request replaced in turn: replaced", r.digital_replaced_outcome,
                        RTL_STREAM_RX_REQUEST_REPLACED);
    rc |= expect_int_eq("rx request that replaced them: taken (refused)", r.analog_replacing_outcome,
                        RTL_STREAM_RX_REQUEST_REFUSED);
    rc |= expect_int_eq("rx request dropped by an open: settled", r.open_outcome, RTL_STREAM_RX_REQUEST_SETTLED);
    rc |= expect_int_eq("rx replaced request forgotten by the next open", r.analog_replaced_outcome_after_open,
                        RTL_STREAM_RX_REQUEST_SETTLED);
    rc |= expect_int_eq("rx refusal forgotten by the next open", r.refused_outcome_after_open,
                        RTL_STREAM_RX_REQUEST_SETTLED);
    rc |= expect_int_eq("rx request stranded without a pipeline: settled", r.no_stream_outcome,
                        RTL_STREAM_RX_REQUEST_SETTLED);
    return rc;
}

/*
 * Where the input is not an RTL-SDR, a width the DSP rate cannot filter fails the start with the fix that rate allows,
 * the fix a running stream's refusal names too: an I/Q replay's rate plan follows the DSP bandwidth (issue #701), and a
 * SoapySDR or Airspy device's capture rate is stepped to it (issue #806; before, it was only decimated toward it, and
 * the fix was "raise the DSP bandwidth or narrow the NFM width"), so both name the bandwidths that fit, as an RTL-SDR
 * does, without calling them RTL's. An RTL-SDR or rtl_tcp input at the same rate names the RTL DSP bandwidths.
 */
static int
expect_forced_rate_refusal_names_the_width(void) {
    struct {
        const char* dev;
        uint8_t replay_active;
        int forced;
        const char* fix;
    } rows[] = {
        {"iqreplay:/tmp/capture24k.iq.json", 1, 1, "; set the DSP bandwidth to 48 or 72 kHz"},
        {"soapy:driver=airspy", 0, 1, "; set the DSP bandwidth to 48 or 72 kHz"},
        {"airspy", 0, 1, "; set the DSP bandwidth to 48 or 72 kHz"},
        {"rtl:0:851.375M:0:0:24", 0, 0, "; set the RTL DSP bandwidth to 48 or 72 kHz"},
        {"rtltcp:127.0.0.1:1234", 0, 0, "; set the RTL DSP bandwidth to 48 or 72 kHz"},
    };

    int rc = 0;
    set_channel_lpf_env(NULL);
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        demod_state* demod = alloc_zeroed_demod();
        if (!demod) {
            DSD_FPRINTF(stderr, "forced-rate refusal: allocation failed\n");
            return 1;
        }
        static dsd_opts opts;
        make_analog_opts(&opts);
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", rows[i].dev);
        opts.iq_replay_active = rows[i].replay_active;
        opts.analog_nfm_bandwidth_hz = 25000;
        char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "25 kHz at 24 kHz on %s refused", rows[i].dev);
        rc |= expect_int_eq(label, configure_and_finalize(demod, &opts, 24000, err, sizeof err), -1);
        if (!std::strstr(err, "NFM bandwidth 25 kHz does not fit the 24 kHz DSP rate (the largest width it fits is "
                              "20.4 kHz)")
            || !std::strstr(err, rows[i].fix)) {
            DSD_FPRINTF(stderr, "forced-rate refusal on %s: %s\n", rows[i].dev, err);
            rc = 1;
        }
        if (rows[i].forced && std::strstr(err, "RTL DSP bandwidth")) {
            DSD_FPRINTF(stderr, "forced-rate refusal on %s names the RTL DSP bandwidth: %s\n", rows[i].dev, err);
            rc = 1;
        }
        rtl_demod_cleanup(demod);
        dsd_neo_aligned_free(demod);
    }
    return rc;
}

/* DSD_NEO_CHANNEL_LPF=0 turns the filter off; an explicit width cannot run without it. */
static int
expect_analog_env_off_conflict(void) {
    int rc = 0;
    set_channel_lpf_env("0");
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        DSD_FPRINTF(stderr, "env-off conflict: allocation failed\n");
        set_channel_lpf_env(NULL);
        return 1;
    }
    static dsd_opts opts;
    make_analog_opts(&opts);
    opts.analog_nfm_bandwidth_hz = 12500;
    char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
    rc |= expect_int_eq("explicit width with LPF env off refused",
                        configure_and_finalize(demod, &opts, 48000, err, sizeof err), -1);
    if (!std::strstr(err, "DSD_NEO_CHANNEL_LPF")) {
        DSD_FPRINTF(stderr, "env-off conflict message does not name the variable: %s\n", err);
        rc = 1;
    }
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);

    /* The unset default simply follows the environment. */
    demod = alloc_zeroed_demod();
    if (!demod) {
        DSD_FPRINTF(stderr, "env-off default: allocation failed\n");
        set_channel_lpf_env(NULL);
        return 1;
    }
    make_analog_opts(&opts);
    rc |= expect_int_eq("default with LPF env off starts", configure_and_finalize(demod, &opts, 48000, err, sizeof err),
                        0);
    rc |= expect_int_eq("default with LPF env off leaves LPF off", demod->channel_lpf_enable, 0);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    set_channel_lpf_env(NULL);
    return rc;
}

/* The M17 encoder shares the analog front end but is not the analog family. */
static int
expect_m17_encoder_unchanged(void) {
    int rc = 0;
    set_channel_lpf_env(NULL);
    const int both[] = {0, 1};
    for (int analog_only : both) {
        demod_state* demod = alloc_zeroed_demod();
        if (!demod) {
            DSD_FPRINTF(stderr, "M17 encoder: allocation failed\n");
            return 1;
        }
        static dsd_opts opts;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        opts.m17encoder = 1;
        opts.analog_only = analog_only;
        opts.analog_nfm_bandwidth_hz = 8000; /* ignored: not the analog family */
        char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
        rc |= expect_int_eq("M17 encoder starts", configure_and_finalize(demod, &opts, 48000, err, sizeof err), 0);
        rc |= expect_int_eq("M17 encoder monitor output", demod->output_kind, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
        rc |= expect_int_eq("M17 encoder not analog family", demod->analog_family, 0);
        rc |= expect_int_eq("M17 encoder keeps profile design", demod->channel_lpf_width_hz, 0);
        rc |= expect_int_eq("M17 encoder WIDE profile", demod->channel_lpf_profile, DSD_CH_LPF_PROFILE_WIDE);
        rc |= expect_int_eq("M17 encoder LPF rule", demod->channel_lpf_enable, 1);
        rc |= expect_int_eq("M17 encoder deemph", demod->deemph, 1);
        rtl_demod_cleanup(demod);
        dsd_neo_aligned_free(demod);
    }
    return rc;
}

/* The options a -fZ session opens with: initOpts()'s digital frame flags and modulation, which are the Auto preset's
   (src/core/util/dsd_init.c) and which -fZ leaves set, and the encoder flag; -fZ clears analog_only and
   monitor_input_audio. Returns non-zero when the preset cannot be applied. */
static int
make_m17_encoder_opts(dsd_opts* opts) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    // dsd_state is multi-megabyte; keep it off the stack.
    dsd_state* state = static_cast<dsd_state*>(calloc(1, sizeof(dsd_state)));
    if (!state) {
        DSD_FPRINTF(stderr, "M17 encoder options: allocation failed\n");
        return 1;
    }
    const int rc = dsd_apply_decode_mode_preset(DSDCFG_MODE_AUTO, DSD_DECODE_PRESET_PROFILE_CLI, opts, state);
    free(state);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "M17 encoder options: the Auto preset did not apply\n");
        return 1;
    }
    opts->m17encoder = 1;
    return 0;
}

/*
 * Issue #625: a real -fZ session (the digital frame flags still set, analog_only cleared) opens the encoder's
 * documented front end: the FM discriminator with de-emphasis on the WIDE channel, monitor output, no CQPSK, whatever
 * -mq or DSD_NEO_CQPSK say. Those frame flags used to pick RO2 (no de-emphasis) and the 12K5 filter.
 */
static int
expect_m17_encoder_real_options(void) {
    int rc = 0;
    set_channel_lpf_env(NULL);
    for (int variant = 0; variant < 3; variant++) {
        if (variant == 2) {
            (void)dsd_test_setenv("DSD_NEO_CQPSK", "1", 1);
            dsd_neo_config_init();
        }
        demod_state* demod = alloc_zeroed_demod();
        if (!demod) {
            DSD_FPRINTF(stderr, "M17 encoder real options: allocation failed\n");
            rc = 1;
            break;
        }
        static dsd_opts opts;
        if (make_m17_encoder_opts(&opts) != 0) {
            rtl_demod_cleanup(demod);
            dsd_neo_aligned_free(demod);
            rc = 1;
            break;
        }
        opts.mod_qpsk = variant == 1 ? 1 : 0;
        char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
        char label[128];
        DSD_SNPRINTF(label, sizeof label, "-fZ front end (%s)",
                     variant == 0 ? "defaults" : (variant == 1 ? "-mq" : "DSD_NEO_CQPSK=1"));
        rc |= expect_int_eq(label, configure_and_finalize(demod, &opts, 48000, err, sizeof err), 0);
        rc |= expect_int_eq("  monitor output", demod->output_kind, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
        rc |= expect_int_eq("  CQPSK off", demod->cqpsk_enable, 0);
        rc |= expect_int_eq("  FM discriminator", demod->mode_demod == &dsd_fm_demod ? 1 : 0, 1);
        rc |= expect_int_eq("  de-emphasis", demod->deemph, 1);
        rc |= expect_int_eq("  WIDE channel", demod->channel_lpf_profile, DSD_CH_LPF_PROFILE_WIDE);
        rc |= expect_int_eq("  not the analog family", demod->analog_family, 0);
        rc |= expect_int_eq("  the encoder's monitor", demod->m17_encoder_monitor, 1);
        rc |= expect_int_eq("  a dynamic squelch path", dsd_demod_dynamic_squelch_path(demod), 1);
        rtl_demod_cleanup(demod);
        dsd_neo_aligned_free(demod);
    }
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    dsd_neo_config_init();

    /* A -fA monitor and a digital open are not the encoder's. */
    static dsd_opts opts;
    const int kinds[2] = {0, 1};
    for (int kind : kinds) {
        demod_state* demod = alloc_zeroed_demod();
        if (!demod) {
            return 1;
        }
        if (kind == 0) {
            make_analog_opts(&opts);
        } else {
            if (make_m17_encoder_opts(&opts) != 0) {
                rtl_demod_cleanup(demod);
                dsd_neo_aligned_free(demod);
                return 1;
            }
            opts.m17encoder = 0;
        }
        char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
        (void)configure_and_finalize(demod, &opts, 48000, err, sizeof err);
        rc |= expect_int_eq(kind == 0 ? "-fA is not the encoder's monitor" : "a digital open is not the encoder's",
                            demod->m17_encoder_monitor, 0);
        rtl_demod_cleanup(demod);
        dsd_neo_aligned_free(demod);
    }

    /* Live: a CQPSK toggle each way and a published digital profile leave the encoder's monitor as it was. */
    rtl_stream_test_encoder_front_end live;
    rc |= expect_int_eq("encoder front end live checks run", rtl_stream_test_encoder_front_end_holds(&live), 0);
    rc |= expect_int_eq("  CQPSK on refused", live.cqpsk_after_on, 0);
    rc |= expect_int_eq("  monitor after CQPSK on", live.output_after_on, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    rc |= expect_int_eq("  WIDE after CQPSK on", live.profile_after_on, DSD_CH_LPF_PROFILE_WIDE);
    rc |= expect_int_eq("  monitor after CQPSK off", live.output_after_off, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    rc |= expect_int_eq("  WIDE after CQPSK off", live.profile_after_off, DSD_CH_LPF_PROFILE_WIDE);
    rc |= expect_int_eq("  monitor after a digital profile", live.output_after_symbol_profile,
                        DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    rc |= expect_int_eq("  WIDE after a digital profile", live.profile_after_symbol_profile, DSD_CH_LPF_PROFILE_WIDE);
    rc |= expect_int_eq("  FM throughout", live.fm_after, 1);
    return rc;
}

/*
 * The CQPSK family a switch out of the analog family lands on (issue #583): a trunk-scan target's own choice (explicit,
 * and a request made) stands whatever DSD_NEO_CQPSK says, as on a retune that stays on the digital family; anything
 * else lands where an open of the mode would, which the override decides when set. With no request made the explicit
 * flag changes nothing.
 */
static int
expect_landing_cqpsk_truth_table(void) {
    static const struct {
        const char* env; /* DSD_NEO_CQPSK, or NULL for unset */
        int requested;
        int is_explicit;
        int want;
    } rows[] = {
        {NULL, -1, 0, -1}, {NULL, 0, 0, 0}, {NULL, 1, 0, 1}, {NULL, -1, 1, -1}, {NULL, 0, 1, 0}, {NULL, 1, 1, 1},
        {"0", -1, 0, 0},   {"0", 0, 0, 0},  {"0", 1, 0, 0},  {"0", -1, 1, 0},   {"0", 0, 1, 0},  {"0", 1, 1, 1},
        {"1", -1, 0, 1},   {"1", 0, 0, 1},  {"1", 1, 0, 1},  {"1", -1, 1, 1},   {"1", 0, 1, 0},  {"1", 1, 1, 1},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        if (rows[i].env) {
            (void)dsd_test_setenv("DSD_NEO_CQPSK", rows[i].env, 1);
        } else {
            (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
        }
        dsd_neo_config_init();
        char label[128];
        DSD_SNPRINTF(label, sizeof label, "landing CQPSK: DSD_NEO_CQPSK=%s, requested %d, explicit %d",
                     rows[i].env ? rows[i].env : "unset", rows[i].requested, rows[i].is_explicit);
        rc |= expect_int_eq(label, rtl_demod_landing_cqpsk(rows[i].requested, rows[i].is_explicit), rows[i].want);
    }
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    dsd_neo_config_init();
    return rc;
}

/*
 * A TETRA stream opened at 72 kHz runs its receive chain from the open: the open evaluates the activation predicate
 * once its configuration is final (dsd_demod_update_tetra_chain()), so the profile it publishes before any block runs
 * is TETRA's and the channel width a frontend draws, twice the protected edge, is the 22.5 kHz TETRA channel rather
 * than WIDE's 16 kHz. The first block's boundary then finds the chain entered and runs no transition again.
 */
static int
expect_tetra_open_publishes_tetra_width(void) {
    int rc = 0;
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.frame_tetra = 1;
    opts.mod_qpsk = 1;
    output_state out;
    DSD_MEMSET(&out, 0, sizeof(out));
    out.rate = 72000U;
    DSD_MEMSET(&demod, 0, sizeof(demod));
    rtl_demod_init_for_mode(&demod, &out, &opts, 72000);
    rtl_demod_config_from_env_and_opts(&demod, &opts);
    rtl_demod_select_defaults_for_mode(&demod, &opts, &out);
    rtl_demod_maybe_update_resampler_after_rate_change(&demod, &out, 72000);
    rtl_stream_test_seed_open_profile(); /* what dsd_rtl_stream_open() publishes before any block runs */
    int running = -1;
    int rate = 0;
    (void)rtl_stream_get_running_symbol_profile(&rate, nullptr, &running);
    rc |= expect_int_eq("TETRA open at 72 kHz: chain runs", demod.tetra_chain, 1);
    rc |= expect_int_eq("TETRA open at 72 kHz: running profile", running, DSD_CH_LPF_PROFILE_TETRA);
    rc |= expect_int_eq("TETRA open at 72 kHz: symbol rate", rate, 18000);
    rc |= expect_int_eq("TETRA open at 72 kHz: channel width (Hz)",
                        (int)lround(2.0 * dsd_channel_lpf_protected_edge_hz(running)), 22500);
    rtl_demod_cleanup(&demod);
    DSD_MEMSET(&demod, 0, sizeof(demod));
    return rc;
}

/* A float's finiteness read from its stored bits: a fast-math build may fold std::isfinite() to true. */
static int
stored_float_is_finite(const float* value) {
    uint32_t bits = 0;
    DSD_MEMCPY(&bits, value, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

/*
 * A stream open starts the Costas loop over, and its first update runs OP25's fixed parameters whatever the state
 * held before and whatever the environment says: DSD_NEO_COSTAS_BW and DSD_NEO_COSTAS_DAMPING are no longer read
 * (issue #1060).
 */
static int
expect_open_restarts_costas_at_op25_parameters(void) {
    int rc = 0;
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    (void)dsd_test_setenv("DSD_NEO_COSTAS_BW", "0.02", 1);
    (void)dsd_test_setenv("DSD_NEO_COSTAS_DAMPING", "0.3", 1);
    dsd_neo_config_init();
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.frame_p25p1 = 1;
    opts.mod_qpsk = 1;
    output_state out;
    DSD_MEMSET(&out, 0, sizeof(out));
    out.rate = 48000U;
    DSD_MEMSET(&demod, 0, sizeof(demod));
    dsd_costas_loop_state_t* c = &demod.costas_state;
    c->phase = 0.5f;
    c->freq = 0.25f;
    c->error = 0.125f;
    c->error_smooth = 0.0625f;
    c->alpha = 0.04f;
    c->beta = 0.0002f;
    c->max_freq = 0.628f;
    c->min_freq = -0.628f;
    c->initialized = 1;
    demod.costas_err_avg_q14 = 100;
    demod.costas_err_raw_avg_q14 = 200;
    demod.costas_conf_avg_q14 = 300;
    demod.costas_zero_conf_pct = 40;
    rtl_demod_init_for_mode(&demod, &out, &opts, 48000);
    rtl_demod_config_from_env_and_opts(&demod, &opts);
    rtl_demod_select_defaults_for_mode(&demod, &opts, &out);
    rc |= expect_int_eq("open: P25 QPSK runs the CQPSK chain", demod.cqpsk_enable, 1);
    rc |= expect_int_eq("open: Costas restarts", c->initialized, 0);
    rc |= expect_int_eq("open: Costas error metric cleared", demod.costas_err_avg_q14, 0);
    rc |= expect_int_eq("open: Costas raw error metric cleared", demod.costas_err_raw_avg_q14, 0);
    rc |= expect_int_eq("open: Costas confidence metric cleared", demod.costas_conf_avg_q14, 0);
    rc |= expect_int_eq("open: Costas zero-confidence metric cleared", demod.costas_zero_conf_pct, 0);
    if (!(stored_float_is_finite(&c->phase) && stored_float_is_finite(&c->freq) && stored_float_is_finite(&c->error)
          && stored_float_is_finite(&c->error_smooth) && fabsf(c->phase) <= 1e-9f && fabsf(c->freq) <= 1e-9f
          && fabsf(c->error) <= 1e-9f && fabsf(c->error_smooth) <= 1e-9f)) {
        DSD_FPRINTF(stderr, "open: Costas phase %g freq %g error %g smooth %g, want all 0\n", c->phase, c->freq,
                    c->error, c->error_smooth);
        rc |= 1;
    }

    /* Static: the global demod must never point into this stack frame, even for the one call. */
    static float buf[8];
    static const float kDiagonal[8] = {0.6f, 0.6f, -0.6f, 0.6f, -0.6f, -0.6f, 0.6f, -0.6f};
    DSD_MEMCPY(buf, kDiagonal, sizeof(buf));
    float* const saved_lowpassed = demod.lowpassed;
    const int saved_lp_len = demod.lp_len;
    demod.lowpassed = buf;
    demod.lp_len = 8;
    op25_costas_loop_cc(&demod);
    demod.lowpassed = saved_lowpassed;
    demod.lp_len = saved_lp_len;

    /* GNU Radio control_loop gains at OP25's loop bandwidth 0.008 and damping sqrt(2)/2. */
    const double loop_bw = 0.008;
    const double damping = std::sqrt(2.0) / 2.0;
    const double denom = 1.0 + 2.0 * damping * loop_bw + loop_bw * loop_bw;
    const double alpha = 4.0 * damping * loop_bw / denom;
    const double beta = 4.0 * loop_bw * loop_bw / denom;
    /* Each check passes only on a finite value inside its tolerance: a NaN fails. */
    if (!c->initialized || !stored_float_is_finite(&c->alpha) || !stored_float_is_finite(&c->beta)
        || !stored_float_is_finite(&c->max_freq) || !stored_float_is_finite(&c->min_freq)
        || !(std::fabs((double)c->alpha - alpha) <= 1e-7) || !(std::fabs((double)c->beta - beta) <= 1e-9)
        || !(std::fabs((double)c->max_freq - 1.0) <= 1e-9) || !(std::fabs((double)c->min_freq + 1.0) <= 1e-9)) {
        DSD_FPRINTF(stderr,
                    "open: Costas first update initialized=%d alpha=%.9g beta=%.9g limits=(%g,%g), want OP25's %.9g "
                    "%.9g (-1,1)\n",
                    c->initialized, c->alpha, c->beta, c->min_freq, c->max_freq, alpha, beta);
        rc |= 1;
    }
    rtl_demod_cleanup(&demod);
    DSD_MEMSET(&demod, 0, sizeof(demod));
    (void)dsd_test_unsetenv("DSD_NEO_COSTAS_BW");
    (void)dsd_test_unsetenv("DSD_NEO_COSTAS_DAMPING");
    dsd_neo_config_init();
    return rc;
}

/*
 * A trunked mode uplink session (--tetra-uplink) at 72 kHz never runs the TETRA chain: its bursts keep the path
 * TETRA ran before the chain, apart from the TETRA channel filter. The open records the session kind, the chain stays
 * off, the running profile and the channel width a frontend draws are the TETRA filter's, and the SNR bias reads that
 * filter's noise bandwidth.
 */
static int
expect_tetra_uplink_open_keeps_channel_only(void) {
    int rc = 0;
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.frame_tetra = 1;
    opts.mod_qpsk = 1;
    opts.tetra_uplink = 1;
    output_state out;
    DSD_MEMSET(&out, 0, sizeof(out));
    out.rate = 72000U;
    DSD_MEMSET(&demod, 0, sizeof(demod));
    rtl_demod_init_for_mode(&demod, &out, &opts, 72000);
    rtl_demod_config_from_env_and_opts(&demod, &opts);
    rtl_demod_select_defaults_for_mode(&demod, &opts, &out);
    rtl_demod_maybe_update_resampler_after_rate_change(&demod, &out, 72000);
    rtl_stream_test_seed_open_profile();
    int running = -1;
    (void)rtl_stream_get_running_symbol_profile(nullptr, nullptr, &running);
    rc |= expect_int_eq("uplink open: session kind", demod.tetra_uplink, 1);
    rc |= expect_int_eq("uplink open: chain off", demod.tetra_chain, 0);
    rc |= expect_int_eq("uplink open: TETRA channel filter", dsd_demod_tetra_channel_runs(&demod), 1);
    rc |= expect_int_eq("uplink open: running profile", running, DSD_CH_LPF_PROFILE_TETRA);
    rc |= expect_int_eq("uplink open: channel width (Hz)",
                        (int)lround(2.0 * dsd_channel_lpf_protected_edge_hz(running)), 22500);
    const double want_bias = dsd_snr_bias_evm_db(72000, 4, DSD_CH_LPF_PROFILE_TETRA, DSD_SNR_TETRA_STAGE_CHANNEL);
    if (!(fabs(rtl_stream_get_snr_bias_evm() - want_bias) <= 1e-9)) {
        DSD_FPRINTF(stderr, "uplink open: SNR bias %.9f, want the TETRA channel filter's %.9f\n",
                    rtl_stream_get_snr_bias_evm(), want_bias);
        rc |= 1;
    }
    rtl_demod_cleanup(&demod);
    DSD_MEMSET(&demod, 0, sizeof(demod));

    /* The next open without --tetra-uplink is a downlink session again: the global demod outlives a session. */
    opts.tetra_uplink = 0;
    rtl_demod_init_for_mode(&demod, &out, &opts, 72000);
    rc |= expect_int_eq("downlink open after an uplink one: session kind", demod.tetra_uplink, 0);
    rtl_demod_cleanup(&demod);
    DSD_MEMSET(&demod, 0, sizeof(demod));
    return rc;
}

/*
 * The channel profile the stream publishes to frontends and decoder labels (the metrics hooks' symbol profile) follows
 * the running chain: a TETRA profile reads TETRA only while the TETRA chain runs, and WIDE, the filter that runs, while
 * it does not. The configured profile, which a restore puts back, stays TETRA either way.
 */
static int
expect_tetra_published_profile_follows_chain(void) {
    int rc = 0;
    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
    demod.cqpsk_enable = 1;
    demod.rate_out = 72000;
    demod.complex_rate = 72000;
    demod.tetra_chain = 0;
    rc |= expect_int_eq("TETRA profile set", rtl_stream_set_symbol_profile(18000, 4, DSD_CH_LPF_PROFILE_TETRA), 0);
    int configured = -1;
    int running = -1;
    int rate = 0;
    int levels = 0;
    (void)rtl_stream_get_symbol_profile_full(nullptr, nullptr, &configured);
    (void)rtl_stream_get_running_symbol_profile(&rate, &levels, &running);
    rc |= expect_int_eq("  chain inactive: configured profile", configured, DSD_CH_LPF_PROFILE_TETRA);
    rc |= expect_int_eq("  chain inactive: running profile", running, DSD_CH_LPF_PROFILE_WIDE);
    rc |= expect_int_eq("  running symbol rate", rate, 18000);
    rc |= expect_int_eq("  running levels", levels, 4);

    demod.tetra_chain = 1; /* as full_demod() sets it at a block boundary, which publishes after the block */
    rc |= expect_int_eq("TETRA profile republished", rtl_stream_set_symbol_profile(18000, 4, DSD_CH_LPF_PROFILE_TETRA),
                        0);
    (void)rtl_stream_get_symbol_profile_full(nullptr, nullptr, &configured);
    (void)rtl_stream_get_running_symbol_profile(nullptr, nullptr, &running);
    rc |= expect_int_eq("  chain active: configured profile", configured, DSD_CH_LPF_PROFILE_TETRA);
    rc |= expect_int_eq("  chain active: running profile", running, DSD_CH_LPF_PROFILE_TETRA);

    demod.tetra_chain = 0;
    rc |= expect_int_eq("P25 profile set", rtl_stream_set_symbol_profile(4800, 4, DSD_CH_LPF_PROFILE_P25_CQPSK), 0);
    (void)rtl_stream_get_running_symbol_profile(nullptr, nullptr, &running);
    rc |= expect_int_eq("  P25: running profile", running, DSD_CH_LPF_PROFILE_P25_CQPSK);
    return rc;
}

/*
 * The TETRA channel profile (6) passes every profile validator, and the first id past it does not: the symbol-profile
 * setter keeps the previous profile and a digital-family switch falls back to WIDE. An open that lands on CQPSK keeps a
 * TETRA filter (the TETRA chain is CQPSK), and one turned onto the FSK discriminator runs WIDE, the filter TETRA had
 * before its own profile existed.
 */
static int
expect_tetra_profile_validators(void) {
    int rc = 0;
    DSD_MEMSET(&demod, 0, sizeof(demod));
    demod.output_kind = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
    demod.rate_out = 72000;
    demod.complex_rate = 72000;
    demod.symbol_rate_hz = 4800;
    demod.symbol_levels = 4;
    demod.channel_lpf_profile = DSD_CH_LPF_PROFILE_P25_CQPSK;
    int channel_profile = -1;
    rc |= expect_int_eq("symbol profile accepts TETRA",
                        rtl_stream_set_symbol_profile(18000, 4, DSD_CH_LPF_PROFILE_TETRA), 0);
    (void)rtl_stream_get_symbol_profile_full(nullptr, nullptr, &channel_profile);
    rc |= expect_int_eq("  TETRA channel profile", channel_profile, DSD_CH_LPF_PROFILE_TETRA);
    rc |= expect_int_eq("  TETRA demod profile", demod.channel_lpf_profile, DSD_CH_LPF_PROFILE_TETRA);
    rc |= expect_int_eq("symbol profile past TETRA", rtl_stream_set_symbol_profile(18000, 4, 7), 0);
    (void)rtl_stream_get_symbol_profile_full(nullptr, nullptr, &channel_profile);
    rc |= expect_int_eq("  keeps TETRA", channel_profile, DSD_CH_LPF_PROFILE_TETRA);

    const int profiles[] = {DSD_CH_LPF_PROFILE_TETRA, 7};
    const int want[] = {DSD_CH_LPF_PROFILE_TETRA, DSD_CH_LPF_PROFILE_WIDE};
    for (int i = 0; i < 2; i++) {
        demod_state* d = alloc_zeroed_demod();
        if (!d) {
            DSD_FPRINTF(stderr, "TETRA digital family: allocation failed\n");
            return 1;
        }
        output_state output;
        DSD_MEMSET(&output, 0, sizeof(output));
        d->rate_out = 72000;
        d->complex_rate = 72000;
        output.rate = 72000U;
        rtl_demod_enter_digital_family(d, &output, profiles[i], 1, 18000, 0);
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "digital family with profile %d", profiles[i]);
        rc |= expect_int_eq(label, d->channel_lpf_profile, want[i]);
        rtl_demod_cleanup(d);
        dsd_neo_aligned_free(d);
    }

    static const struct {
        int landing;
        int requested;
        int profile;
        int symbol_rate_hz;
        int lpf_enabled;
        int want;
    } rows[] = {
        {1, 1, DSD_CH_LPF_PROFILE_TETRA, 18000, 1, DSD_CH_LPF_PROFILE_TETRA},
        {1, 0, DSD_CH_LPF_PROFILE_TETRA, 18000, 1, DSD_CH_LPF_PROFILE_TETRA},
        {1, -1, DSD_CH_LPF_PROFILE_TETRA, 18000, 0, DSD_CH_LPF_PROFILE_TETRA},
        {0, 1, DSD_CH_LPF_PROFILE_TETRA, 18000, 1, DSD_CH_LPF_PROFILE_WIDE},
        {0, 0, DSD_CH_LPF_PROFILE_TETRA, 18000, 0, DSD_CH_LPF_PROFILE_WIDE},
        {0, 0, DSD_CH_LPF_PROFILE_TETRA, 18000, 1, DSD_CH_LPF_PROFILE_WIDE},
        {0, -1, DSD_CH_LPF_PROFILE_TETRA, 18000, 1, DSD_CH_LPF_PROFILE_WIDE},
        /* A switch to TETRA's 18000 sym/s that DSD_NEO_CQPSK lands on CQPSK, whatever filter the request named (WIDE
           for the FSK discriminator, or none chosen), runs the TETRA profile: every CQPSK install shares one rule
           (rtl_demod_cqpsk_channel_profile()). */
        {1, 0, DSD_CH_LPF_PROFILE_WIDE, 18000, 1, DSD_CH_LPF_PROFILE_TETRA},
        {1, -1, DSD_CH_LPF_PROFILE_WIDE, 18000, 1, DSD_CH_LPF_PROFILE_TETRA},
        {1, 0, DSD_CH_LPF_PROFILE_12K5, 4800, 1, DSD_CH_LPF_PROFILE_P25_CQPSK},
        {0, 1, DSD_CH_LPF_PROFILE_P25_CQPSK, 4800, 1, DSD_CH_LPF_PROFILE_P25_C4FM},
    };

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        char label[128];
        DSD_SNPRINTF(label, sizeof label, "open profile: landing %d requested %d profile %d rate %d lpf %d",
                     rows[i].landing, rows[i].requested, rows[i].profile, rows[i].symbol_rate_hz, rows[i].lpf_enabled);
        rc |= expect_int_eq(label,
                            rtl_demod_open_channel_profile(rows[i].landing, rows[i].requested, rows[i].profile,
                                                           rows[i].symbol_rate_hz, rows[i].lpf_enabled),
                            rows[i].want);
    }
    return rc;
}

/*
 * The analog family's monitor audio comes from the FM discriminator. DSD_NEO_CQPSK=1, or a QPSK modulation left on the
 * options, must not put a -fA open on the CQPSK path, which would hand the monitor differential phase symbols instead
 * of audio; a live switch to analog lands on FM the same way. A digital open under the override still runs CQPSK.
 */
static int
expect_analog_open_ignores_cqpsk(void) {
    int rc = 0;
    set_channel_lpf_env(NULL);
    (void)dsd_test_setenv("DSD_NEO_CQPSK", "1", 1);
    dsd_neo_config_init();
    for (int mod_qpsk = 0; mod_qpsk <= 1; mod_qpsk++) {
        demod_state* demod = alloc_zeroed_demod();
        if (!demod) {
            DSD_FPRINTF(stderr, "analog open under DSD_NEO_CQPSK=1: allocation failed\n");
            rc = 1;
            break;
        }
        static dsd_opts opts;
        make_analog_opts(&opts);
        opts.mod_qpsk = mod_qpsk;
        char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
        char label[128];
        DSD_SNPRINTF(label, sizeof label, "-fA under DSD_NEO_CQPSK=1 (mod_qpsk %d)", mod_qpsk);
        rc |= expect_int_eq(label, configure_and_finalize(demod, &opts, 48000, err, sizeof err), 0);
        rc |= expect_int_eq("  monitor output", demod->output_kind, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
        rc |= expect_int_eq("  CQPSK off", demod->cqpsk_enable, 0);
        rc |= expect_int_eq("  FM discriminator", demod->mode_demod == &dsd_fm_demod ? 1 : 0, 1);
        rc |= expect_int_eq("  no symbol timing", demod->ted_enabled, 0);
        rc |= expect_int_eq("  analog channel", demod->channel_lpf_width_hz, DSD_ANALOG_NFM_WIDTH_DEFAULT_HZ);
        rc |= expect_int_eq("  analog profile", demod->channel_lpf_profile, DSD_CH_LPF_PROFILE_WIDE);
        rc |= expect_int_eq("  de-emphasis", demod->deemph, 1);
        rtl_demod_cleanup(demod);
        dsd_neo_aligned_free(demod);
    }

    demod_state* demod = alloc_zeroed_demod();
    if (demod) {
        static dsd_opts opts;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        opts.frame_dmr = 1;
        opts.mod_c4fm = 1;
        char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
        rc |= expect_int_eq("DMR under DSD_NEO_CQPSK=1 starts",
                            configure_and_finalize(demod, &opts, 48000, err, sizeof err), 0);
        rc |= expect_int_eq("  CQPSK symbols", demod->output_kind, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK);
        rc |= expect_int_eq("  CQPSK on", demod->cqpsk_enable, 1);
        rtl_demod_cleanup(demod);
        dsd_neo_aligned_free(demod);
    } else {
        DSD_FPRINTF(stderr, "digital open under DSD_NEO_CQPSK=1: allocation failed\n");
        rc = 1;
    }
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    dsd_neo_config_init();
    return rc;
}

/* The notes the log tap has seen that a configured I/Q DC blocker, or I/Q balance, is bypassed for AM, the stream
   start's warnings that TETRA cannot run at its DSP rate, and every warning's text since the last take_warnings().
   The tap is installed once, by main()'s first test. */
static std::atomic<int> g_iq_dc_bypass_notes{0};
static std::atomic<int> g_iq_balance_bypass_notes{0};
static std::atomic<int> g_tetra_rate_warnings{0};
static std::mutex g_warning_lock;
static std::string g_warning_text;

static std::string
take_warnings(void) {
    std::lock_guard<std::mutex> hold(g_warning_lock);
    std::string out;
    out.swap(g_warning_text);
    return out;
}

static void
count_iq_dc_bypass_notes(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (text && std::strstr(text, "The I/Q DC blocker stays off while AM is demodulated")) {
        g_iq_dc_bypass_notes.fetch_add(1, std::memory_order_relaxed);
    }
    if (text && std::strstr(text, "I/Q balance stays off while AM is demodulated")) {
        g_iq_balance_bypass_notes.fetch_add(1, std::memory_order_relaxed);
    }
    if (level == LOG_LEVEL_WARN && text && std::strstr(text, "TETRA needs a 72 kHz DSP bandwidth, not ")) {
        g_tetra_rate_warnings.fetch_add(1, std::memory_order_relaxed);
    }
    if (level == LOG_LEVEL_WARN && text) {
        std::lock_guard<std::mutex> hold(g_warning_lock);
        g_warning_text += text;
    }
}

/* A stream that opens TETRA at a DSP rate that is no multiple of 18 kHz says so once per rate, naming the fix for its
   input; at 54 or 72 kHz, and for any other mode, it says nothing. */
static int
expect_tetra_rate_warning(void) {
    int rc = 0;
    rtl_stream_test_reset_tetra_rate_warning();
    static dsd_opts tetra;
    DSD_MEMSET(&tetra, 0, sizeof(tetra));
    tetra.frame_tetra = 1;
    tetra.mod_qpsk = 1;
    tetra.rtl_dsp_bw_khz = 48;
    DSD_SNPRINTF(tetra.audio_in_dev, sizeof tetra.audio_in_dev, "%s", "rtl:0:420.1M:30:0:48");
    rc |= expect_int_eq("TETRA at 48 kHz warns", rtl_stream_test_warn_low_dsp_bw(&tetra, 48000, 0), 1);
    rc |= expect_int_eq("TETRA at 48 kHz warns once", rtl_stream_test_warn_low_dsp_bw(&tetra, 48000, 0), 0);
    rc |= expect_int_eq("TETRA warning logged once", g_tetra_rate_warnings.load(std::memory_order_relaxed), 1);
    tetra.rtl_dsp_bw_khz = 72;
    rc |= expect_int_eq("TETRA at 72 kHz runs", rtl_stream_test_warn_low_dsp_bw(&tetra, 72000, 0), 0);
    rc |= expect_int_eq("TETRA at 54 kHz runs", rtl_stream_test_warn_low_dsp_bw(&tetra, 54000, 0), 0);
    /* An Airspy runs at its DSP bandwidth (issue #806), and is told to set it to 72 kHz in its own spec form. */
    DSD_SNPRINTF(tetra.audio_in_dev, sizeof tetra.audio_in_dev, "%s", "airspy");
    tetra.rtl_dsp_bw_khz = 24;
    (void)take_warnings();
    rc |= expect_int_eq("TETRA at another rate warns again", rtl_stream_test_warn_low_dsp_bw(&tetra, 24000, 0), 1);
    rc |= expect_int_eq("TETRA warnings logged", g_tetra_rate_warnings.load(std::memory_order_relaxed), 2);
    rc |= expect_int_eq("the Airspy warning names its own spec",
                        take_warnings().find("not 24 kHz; dsd-neo does not change it on its own, so set it to 72 kHz "
                                             "(-i airspy:freq:72)")
                            != std::string::npos,
                        1);

    static dsd_opts dmr;
    DSD_MEMSET(&dmr, 0, sizeof(dmr));
    dmr.frame_dmr = 1;
    dmr.rtl_dsp_bw_khz = 48;
    rtl_stream_test_reset_tetra_rate_warning();
    rc |= expect_int_eq("DMR at 50 kHz has no TETRA warning", rtl_stream_test_warn_low_dsp_bw(&dmr, 50000, 1), 0);
    rc |= expect_int_eq("no TETRA warning for DMR", g_tetra_rate_warnings.load(std::memory_order_relaxed), 2);
    return rc;
}

static int
expect_warning_text(const char* label, const std::string& got, const char* want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got \"%s\" want \"%s\"\n", label, got.c_str(), want);
        return 1;
    }
    return 0;
}

/* The rate-chain log's derived-SPS line: a TETRA stream at 72 kHz reports TETRA's 4 samples per symbol, every other
   stream the P25 and NXDN48 ones. It is information only. It used to warn that any FSK rate away from about 48 kHz
   "implies atypical SPS" and advise a 48 kHz resampler, at 72 kHz for every digital session, although the symbol
   timing runs at any whole number of samples per symbol there. The warning that matters, a fractional number of
   samples per symbol after digital_resample, is rtl_demod_warn_symbol_timing()'s (expect_symbol_timing_warnings()). */
static int
expect_rate_chain_true(const char* label, bool cond) {
    return expect_int_eq(label, cond ? 1 : 0, 1);
}

static int
expect_rate_chain_sps_lines(void) {
    int rc = 0;
    char info[256];
    (void)take_warnings();
    rtl_stream_test_log_sps_line(72000U, 1, info, sizeof info);
    rc |= expect_rate_chain_true("TETRA at 72 kHz reports its sps",
                                 strstr(info, "Derived SPS (@72000 Hz): TETRA") != NULL && strstr(info, "4.") != NULL
                                     && strstr(info, "P25") == NULL);
    rc |= expect_warning_text("TETRA at 72 kHz warns about nothing", take_warnings(), "");
    static const unsigned int kRates[] = {72000U, 96000U, 60000U, 36000U, 24000U, 62500U, 78125U};
    for (unsigned int hz : kRates) {
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "an FSK stream at %u Hz keeps the derived-SPS line", hz);
        char want[48];
        DSD_SNPRINTF(want, sizeof want, "Derived SPS (@%u Hz): P25P1", hz);
        rtl_stream_test_log_sps_line(hz, 0, info, sizeof info);
        rc |= expect_rate_chain_true(label, strstr(info, want) != NULL);
        DSD_SNPRINTF(label, sizeof label, "an FSK stream at %u Hz gets no atypical-rate warning", hz);
        rc |= expect_warning_text(label, take_warnings(), "");
    }
    rtl_stream_test_log_sps_line(0U, 1, info, sizeof info);
    rc |= expect_rate_chain_true("no output rate, no line", info[0] == '\0');
    rc |= expect_warning_text("no output rate, no warning", take_warnings(), "");
    return rc;
}

/* One symbol timing case: the stream's output kind (CQPSK when cqpsk), symbol rate and landed complex rate, and the
   digital_resample inputs an FSK stream is judged with. */
namespace {
struct TimingWarningCase {
    const char* label;
    int cqpsk;
    int output_kind;
    int symbol_rate_hz;
    int complex_rate_hz;
    int digital_resample_mode;
    int device_forced;
    const char* want; /* the whole warning text, "" for none */
};
} // namespace

/* The timing refresh a rate change runs and the warning once the plan and the profile are final, as stream open and a
   retune run them; returns the warnings logged. */
static std::string
timing_warnings_after_plan(const TimingWarningCase& c) {
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        return "allocation failed";
    }
    demod->cqpsk_enable = c.cqpsk;
    demod->output_kind = c.output_kind;
    demod->symbol_rate_hz = c.symbol_rate_hz;
    demod->symbol_levels = 4;
    demod->complex_rate = c.complex_rate_hz;
    demod->rate_out = c.complex_rate_hz;
    demod->resamp_target_hz = 48000;
    demod->digital_resample_mode = c.digital_resample_mode;
    demod->capture_rate_device_forced = c.device_forced;
    output_state output;
    DSD_MEMSET(&output, 0, sizeof(output));
    output.rate = static_cast<unsigned int>(c.complex_rate_hz);
    (void)take_warnings();
    rtl_demod_maybe_refresh_ted_sps_after_rate_change(demod, NULL, &output, /*preserve_active_profile=*/1);
    rtl_demod_maybe_update_resampler_after_rate_change(demod, &output, c.complex_rate_hz);
    (void)take_warnings(); /* the resampler's own, for a ratio it refuses */
    rtl_demod_warn_symbol_timing(demod);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return take_warnings();
}

/* CQPSK cannot time a fractional number of samples per symbol, or fewer than 2: it slips symbols and decodes nothing
   (P25 Phase 1 at 78.125, 93.75, 16 and 12 kHz). The warning says so and names the DSP bandwidths that give the active
   profile's symbol rate a whole number (P25 Phase 2 at 12 kHz has 2 and runs). TETRA's rate has its own warnings. The
   FSK decoder is judged at the rate digital_resample hands it: a device-forced 78.125 kHz resampled to 48 kHz is
   10 samples per symbol and says nothing. An analog monitor has no symbols to time. */
static int
expect_symbol_timing_warnings(void) {
    const int cq = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
    const int fsk = DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR;
    const int am = DSD_DEMOD_OUTPUT_AUDIO_MONITOR;
    const int automode = DSD_DIGITAL_RESAMPLE_AUTO;
    const int off = DSD_DIGITAL_RESAMPLE_OFF;
    const int on = DSD_DIGITAL_RESAMPLE_ON;
    static const TimingWarningCase kCases[] = {
        {"P1 CQPSK at 48 kHz", 1, cq, 4800, 48000, automode, 0, ""},
        {"P1 CQPSK at 72 kHz", 1, cq, 4800, 72000, automode, 0, ""},
        {"P1 CQPSK at 24 kHz", 1, cq, 4800, 24000, automode, 0, ""},
        {"P1 CQPSK at 78.125 kHz", 1, cq, 4800, 78125, automode, 1,
         "WARNING: CQPSK cannot time symbols at 78125 Hz (16.276 samples per symbol for 4800 sym/s); use a DSP "
         "bandwidth of 24, 48 or 72 kHz.\n"},
        {"P1 CQPSK at 93.75 kHz", 1, cq, 4800, 93750, automode, 1,
         "WARNING: CQPSK cannot time symbols at 93750 Hz (19.531 samples per symbol for 4800 sym/s); use a DSP "
         "bandwidth of 24, 48 or 72 kHz.\n"},
        {"P1 CQPSK at 16 kHz", 1, cq, 4800, 16000, automode, 0,
         "WARNING: CQPSK cannot time symbols at 16000 Hz (3.333 samples per symbol for 4800 sym/s); use a DSP "
         "bandwidth of 24, 48 or 72 kHz.\n"},
        {"P1 CQPSK at 12 kHz", 1, cq, 4800, 12000, automode, 0,
         "WARNING: CQPSK cannot time symbols at 12000 Hz (2.500 samples per symbol for 4800 sym/s); use a DSP "
         "bandwidth of 24, 48 or 72 kHz.\n"},
        {"P2 CQPSK at 12 kHz", 1, cq, 6000, 12000, automode, 0, ""},
        {"P2 CQPSK at 16 kHz", 1, cq, 6000, 16000, automode, 0,
         "WARNING: CQPSK cannot time symbols at 16000 Hz (2.667 samples per symbol for 6000 sym/s); use a DSP "
         "bandwidth of 12, 24, 48 or 72 kHz.\n"},
        {"P2 CQPSK at 6 kHz", 1, cq, 6000, 6000, automode, 0,
         "WARNING: CQPSK cannot time symbols at 6000 Hz (1.000 samples per symbol for 6000 sym/s); use a DSP "
         "bandwidth of 12, 24, 48 or 72 kHz.\n"},
        {"TETRA CQPSK at 48 kHz", 1, cq, 18000, 48000, automode, 0, ""},
        {"FSK forced 78.125 kHz resampled", 0, fsk, 4800, 78125, automode, 1, ""},
        {"FSK forced 62.5 kHz resampled on", 0, fsk, 4800, 62500, on, 1, ""},
        {"FSK forced 78.125 kHz, resampler off", 0, fsk, 4800, 78125, off, 1,
         "WARNING: The decoder gets 78125 Hz, 16.276 samples per symbol for 4800 sym/s; symbol timing works best with "
         "a whole number; use a DSP bandwidth of 24, 48 or 72 kHz.\n"},
        {"FSK at a chosen 62.5 kHz", 0, fsk, 4800, 62500, automode, 0,
         "WARNING: The decoder gets 62500 Hz, 13.021 samples per symbol for 4800 sym/s; symbol timing works best with "
         "a whole number; use a DSP bandwidth of 24, 48 or 72 kHz.\n"},
        {"FSK at 48 kHz", 0, fsk, 4800, 48000, automode, 0, ""},
        /* Below 48 kHz the decoder reads 48 kHz, unless digital_resample is off or the resampler refuses the ratio. */
        {"FSK at a chosen 8 kHz", 0, fsk, 4800, 8000, automode, 0, ""},
        {"FSK at a chosen 24 kHz, 9600 sym/s", 0, fsk, 9600, 24000, automode, 0, ""},
        {"FSK at a chosen 8 kHz, resampler off", 0, fsk, 4800, 8000, off, 0,
         "WARNING: The decoder gets 8000 Hz, 1.667 samples per symbol for 4800 sym/s; symbol timing works best with a "
         "whole number; use a DSP bandwidth of 24, 48 or 72 kHz.\n"},
        {"FSK at 3 kHz, a ratio the resampler refuses", 0, fsk, 4800, 3000, automode, 0,
         "WARNING: The decoder gets 3000 Hz, 0.625 samples per symbol for 4800 sym/s; symbol timing works best with a "
         "whole number; use a DSP bandwidth of 24, 48 or 72 kHz.\n"},
        /* A chosen 72 kHz is a whole number of samples per symbol for the 4800 and 2400 sym/s profiles: no warning,
           whether digital_resample hands the decoder 48 kHz or leaves it at 72. ProVoice's 9600 sym/s is 7.5 there,
           and still warns. */
        {"FSK 4800 sym/s at a chosen 72 kHz", 0, fsk, 4800, 72000, automode, 0, ""},
        {"FSK 2400 sym/s at a chosen 72 kHz", 0, fsk, 2400, 72000, automode, 0, ""},
        {"FSK 2400 sym/s at a chosen 72 kHz, resampler off", 0, fsk, 2400, 72000, off, 0, ""},
        {"FSK 9600 sym/s at a chosen 72 kHz", 0, fsk, 9600, 72000, automode, 0,
         "WARNING: The decoder gets 72000 Hz, 7.500 samples per symbol for 9600 sym/s; symbol timing works best with "
         "a whole number; use a DSP bandwidth of 48 kHz.\n"},
        {"analog monitor at 16 kHz", 0, am, 4800, 16000, automode, 0, ""},
    };
    int rc = 0;
    for (const TimingWarningCase& c : kCases) {
        rc |= expect_warning_text(c.label, timing_warnings_after_plan(c), c.want);
    }
    return rc;
}

/* The defaults a stream opens with run before the rate plan, where a device can still force another rate: they warn
   about nothing. The warning comes after the plan and names the planned rate (an Airspy's 48 kHz request that
   delivered 78.125 kHz), never the request. */
static int
expect_timing_warning_names_planned_rate(void) {
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        return 1;
    }
    static dsd_opts p25;
    DSD_MEMSET(&p25, 0, sizeof(p25));
    p25.frame_p25p1 = 1;
    p25.mod_qpsk = 1;
    output_state output;
    DSD_MEMSET(&output, 0, sizeof(output));
    output.rate = 16000;
    (void)take_warnings();
    rtl_demod_init_for_mode(demod, &output, &p25, 16000);
    rtl_demod_config_from_env_and_opts(demod, &p25);
    rtl_demod_select_defaults_for_mode(demod, &p25, &output);
    int rc = expect_warning_text("defaults before the plan", take_warnings(), "");
    demod->complex_rate = 78125;
    demod->rate_out = 78125;
    output.rate = 78125;
    rtl_demod_maybe_refresh_ted_sps_after_rate_change(demod, &p25, &output, /*preserve_active_profile=*/0);
    rtl_demod_warn_symbol_timing(demod);
    rc |= expect_warning_text("after the plan", take_warnings(),
                              "WARNING: CQPSK cannot time symbols at 78125 Hz (16.276 samples per symbol for 4800 "
                              "sym/s); use a DSP bandwidth of 24, 48 or 72 kHz.\n");
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

/* The low-bandwidth warnings speak for the FSK modes only, and call no bandwidth under 24 kHz usable: on CQPSK the
   symbol timing warning says what runs (P25 Phase 2 at 12 kHz does, Phase 1 at 16 kHz does not). Each is logged once
   per process. */
static int
expect_low_dsp_bw_warnings(void) {
    static dsd_opts p25;
    DSD_MEMSET(&p25, 0, sizeof(p25));
    p25.frame_p25p1 = 1;
    p25.frame_p25p2 = 1;
    p25.mod_qpsk = 1;
    p25.rtl_dsp_bw_khz = 12;
    (void)take_warnings();
    int rc = expect_int_eq("P25 CQPSK at 12 kHz", rtl_stream_test_warn_low_dsp_bw(&p25, 12000, 0), 0);
    p25.rtl_dsp_bw_khz = 16;
    rc |= expect_int_eq("P25 CQPSK at 16 kHz", rtl_stream_test_warn_low_dsp_bw(&p25, 16000, 0), 0);
    rc |= expect_warning_text("CQPSK: no low-bandwidth warning", take_warnings(), "");
    static dsd_opts dmr;
    DSD_MEMSET(&dmr, 0, sizeof(dmr));
    dmr.frame_dmr = 1;
    dmr.rtl_dsp_bw_khz = 12;
    rc |= expect_int_eq("DMR at 12 kHz", rtl_stream_test_warn_low_dsp_bw(&dmr, 12000, 1), 0);
    rc |= expect_warning_text("DMR at 12 kHz: text", take_warnings(),
                              "WARNING: A 12 kHz DSP bandwidth is too narrow for 12.5 kHz digital channels; use 24 or "
                              "48 kHz.\n");
    dmr.rtl_dsp_bw_khz = 16;
    rc |= expect_int_eq("DMR at 16 kHz", rtl_stream_test_warn_low_dsp_bw(&dmr, 16000, 1), 0);
    rc |= expect_warning_text("DMR at 16 kHz: text", take_warnings(),
                              "WARNING: A 16 kHz DSP bandwidth is marginal for DMR and P25 Phase 2; use 24 or 48 kHz "
                              "for more reliable decoding.\n");
    return rc;
}

/* A digital start switched live onto AM (rtl_demod_enter_analog_family(), the decoder picker's AM on a DMR session)
 * notes the bypass of a configured I/Q DC blocker and I/Q balance, as an AM start and a live FM -> AM switch do: the
 * family is off until the analog channel goes in, so the notes have to wait for it. Each note is logged once per
 * process, so main() runs this before any other AM start. */
static int
expect_family_entry_notes_am_iq_dc_bypass(void) {
    dsd_neo_log_set_tap(count_iq_dc_bypass_notes, NULL);
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        return 1;
    }
    static dsd_opts dmr;
    DSD_MEMSET(&dmr, 0, sizeof dmr);
    dmr.frame_dmr = 1;
    dmr.rtl_iq_dc_block = 1;
    dmr.rtl_iq_balance = 1;
    char err[256];
    int rc = expect_int_eq("digital start with the I/Q DC blocker",
                           configure_and_finalize(demod, &dmr, 48000, err, sizeof err), 0);
    rc |= expect_int_eq("digital start notes nothing",
                        g_iq_dc_bypass_notes.load(std::memory_order_relaxed)
                            + g_iq_balance_bypass_notes.load(std::memory_order_relaxed),
                        0);
    output_state output;
    DSD_MEMSET(&output, 0, sizeof(output));
    output.rate = 48000;
    rtl_demod_enter_analog_family(demod, &output, DSD_ANALOG_DEMOD_AM, 0, 48000);
    rc |= expect_int_eq("digital -> AM runs the AM detector", dsd_demod_am_active(demod), 1);
    rc |= expect_int_eq("digital -> AM bypasses the I/Q DC blocker", dsd_demod_iq_dc_block_active(demod), 0);
    rc |= expect_int_eq("digital -> AM notes the bypass", g_iq_dc_bypass_notes.load(std::memory_order_relaxed), 1);
    rc |= expect_int_eq("digital -> AM bypasses I/Q balance", dsd_demod_iq_balance_active(demod), 0);
    rc |= expect_int_eq("digital -> AM notes the I/Q balance bypass",
                        g_iq_balance_bypass_notes.load(std::memory_order_relaxed), 1);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

/* One AM start (issue #524): the detector, no de-emphasis at any rate, and the channel filter on at the width asked for
 * (the AM default counts as asked for, so it never falls back to the legacy enable rule). */
static int
expect_am_open(const char* label, int rtl_dsp_bw_hz, int width_hz, int want_width_hz) {
    int rc = 0;
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        DSD_FPRINTF(stderr, "%s: allocation failed\n", label);
        return 1;
    }
    static dsd_opts opts;
    make_analog_opts(&opts);
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    opts.analog_am_bandwidth_hz = width_hz;
    char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
    char what[128];
    DSD_SNPRINTF(what, sizeof what, "%s start", label);
    rc |= expect_int_eq(what, configure_and_finalize(demod, &opts, rtl_dsp_bw_hz, err, sizeof err), 0);
    if (err[0] != '\0') {
        DSD_FPRINTF(stderr, "%s: unexpected message %s\n", label, err);
        rc = 1;
    }
    rc |= expect_int_eq("AM open runs the AM detector", dsd_demod_am_active(demod), 1);
    rc |= expect_int_eq("AM open kind", demod->analog_demod, DSD_ANALOG_DEMOD_AM);
    rc |= expect_int_eq("AM open output kind", demod->output_kind, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    rc |= expect_int_eq("AM open de-emphasis off", demod->deemph, 0);
    rc |= expect_int_eq("AM open de-emphasis time constant", demod->deemph_tau_us, 0);
    rc |= expect_int_eq("AM open forces the channel filter on", demod->channel_lpf_enable, 1);
    rc |= expect_int_eq("AM open width", demod->channel_lpf_width_hz, want_width_hz);
    rc |= expect_int_eq("AM open width kept for rate changes", demod->analog_width_request_hz, want_width_hz);
    rc |= expect_int_eq("AM open carrier estimate starts cold", demod->am_carrier > 0.0f ? 1 : 0, 0);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

/*
 * Native AM on the radio front end (issue #524). A start installs the AM detector with de-emphasis off and the channel
 * filter forced on at the AM width, including below the 20 kHz rate where the NFM default would leave it off. The I/Q
 * DC blocker stays configured but does not run: it would remove a carrier at 0 Hz. The rate check at start is the
 * authoritative one: a width the DSP rate cannot filter fails the start with the validator's actionable text.
 */
static int
expect_analog_am_open(void) {
    int rc = 0;
    set_channel_lpf_env(NULL);
    rc |= expect_am_open("AM default @48k", 48000, 0, DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    rc |= expect_am_open("AM default @12k", 12000, 0, DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    rc |= expect_am_open("AM default @8k", 8000, 0, DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    rc |= expect_am_open("AM 20 kHz @48k", 48000, 20000, 20000);
    rc |= expect_am_open("AM 5 kHz @16k", 16000, 5000, 5000);

    char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
    rc |= expect_int_eq("AM check at 48k",
                        rtl_demod_check_analog_channel(DSD_ANALOG_DEMOD_AM, 6000, 48000, err, sizeof err), 0);
    rc |= expect_int_eq("unset AM default checked at 48k",
                        rtl_demod_check_analog_channel(DSD_ANALOG_DEMOD_AM, 0, 48000, err, sizeof err), 0);
    rc |= expect_int_eq("unset FM default never refused",
                        rtl_demod_check_analog_channel(DSD_ANALOG_DEMOD_FM, 0, 8000, err, sizeof err), 0);

    /* 20 kHz at a 16 kHz DSP rate: refused at start, never clamped, with the fix named. */
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        DSD_FPRINTF(stderr, "AM rate refusal: allocation failed\n");
        return 1;
    }
    static dsd_opts opts;
    make_analog_opts(&opts);
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    opts.analog_am_bandwidth_hz = 20000;
    rc |=
        expect_int_eq("AM 20 kHz @16k start refused", configure_and_finalize(demod, &opts, 16000, err, sizeof err), -1);
    if (!std::strstr(err, "AM bandwidth 20 kHz does not fit the 16 kHz DSP rate") || !std::strstr(err, "13.2 kHz")
        || !std::strstr(err, "set the RTL DSP bandwidth to 24, 48 or 72 kHz")) {
        DSD_FPRINTF(stderr, "AM rate refusal message: %s\n", err);
        rc = 1;
    }
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    /* The unset AM default at a 6 kHz rate (every AM width is refused there). */
    demod = alloc_zeroed_demod();
    if (!demod) {
        return 1;
    }
    opts.analog_am_bandwidth_hz = 0;
    rc |=
        expect_int_eq("AM default @6k start refused", configure_and_finalize(demod, &opts, 6000, err, sizeof err), -1);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);

    /* The configured I/Q DC blocker and I/Q balance are kept (they come back for FM) but bypassed while AM runs. */
    opts.rtl_iq_dc_block = 1;
    opts.rtl_iq_balance = 1;
    demod = alloc_zeroed_demod();
    if (!demod) {
        return 1;
    }
    rc |= expect_int_eq("AM start with the I/Q DC blocker and I/Q balance",
                        configure_and_finalize(demod, &opts, 48000, err, sizeof err), 0);
    rc |= expect_int_eq("AM keeps the configured I/Q DC blocker", demod->iq_dc_block_enable, 1);
    rc |= expect_int_eq("AM bypasses the I/Q DC blocker", dsd_demod_iq_dc_block_active(demod), 0);
    rc |= expect_int_eq("AM notes the bypass",
                        rtl_demod_note_am_iq_dc_bypass(demod->iq_dc_block_enable, dsd_demod_am_active(demod)), 1);
    rc |= expect_int_eq("AM keeps the configured I/Q balance", demod->iqbal_enable, 1);
    rc |= expect_int_eq("AM bypasses I/Q balance", dsd_demod_iq_balance_active(demod), 0);
    rc |= expect_int_eq("AM notes the I/Q balance bypass",
                        rtl_demod_note_am_iq_balance_bypass(demod->iqbal_enable, dsd_demod_am_active(demod)), 1);
    (void)rtl_demod_set_analog_kind(demod, DSD_ANALOG_DEMOD_FM);
    rc |= expect_int_eq("FM runs the configured I/Q DC blocker", dsd_demod_iq_dc_block_active(demod), 1);
    rc |= expect_int_eq("FM has no bypass to note",
                        rtl_demod_note_am_iq_dc_bypass(demod->iq_dc_block_enable, dsd_demod_am_active(demod)), 0);
    rc |= expect_int_eq("FM runs the configured I/Q balance", dsd_demod_iq_balance_active(demod), 1);
    rc |= expect_int_eq("FM has no I/Q balance bypass to note",
                        rtl_demod_note_am_iq_balance_bypass(demod->iqbal_enable, dsd_demod_am_active(demod)), 0);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

/* The monitor audio reset every retune and family switch runs also puts the AM carrier estimate back to cold, so the
 * next channel warm-starts from its own level instead of being divided by the last one's carrier. */
static int
expect_audio_monitor_reset_clears_am_carrier(void) {
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        return 1;
    }
    demod->am_carrier = 0.75f;
    rtl_demod_reset_audio_monitor_state(demod);
    const int rc = expect_int_eq("monitor reset leaves an AM carrier estimate", demod->am_carrier > 0.0f ? 1 : 0, 0);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

/* A live FM <-> AM switch swaps the detector and the de-emphasis and starts the monitor audio over, the carrier
 * estimate and the frozen I/Q DC and I/Q balance estimates included; asking for the kind already running changes
 * nothing. */
static int
expect_analog_kind_switch(void) {
    int rc = 0;
    set_channel_lpf_env(NULL);
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        return 1;
    }
    static dsd_opts opts;
    make_analog_opts(&opts);
    char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
    rc |=
        expect_int_eq("FM start for the kind switch", configure_and_finalize(demod, &opts, 48000, err, sizeof err), 0);
    rtl_demod_apply_audio_filters_from_config(demod);
    rc |= expect_int_eq("FM start de-emphasis", demod->deemph_tau_us, 75);
    demod->deemph_avg = 0.5f;
    demod->dc_avg = 0.25f;
    demod->iq_dc_avg_r = 0.125f;
    demod->iq_dc_avg_i = -0.125f;
    demod->iqbal_alpha_ema_r = 0.0625f;
    demod->iqbal_alpha_ema_i = -0.0625f;
    demod->fm_demod_history_valid = 1;
    rc |= expect_int_eq("FM -> AM switches", rtl_demod_set_analog_kind(demod, DSD_ANALOG_DEMOD_AM), 1);
    rc |= expect_int_eq("FM -> AM runs the AM detector", dsd_demod_am_active(demod), 1);
    rc |= expect_int_eq("FM -> AM de-emphasis off", demod->deemph, 0);
    rc |= expect_int_eq("FM -> AM de-emphasis time constant", demod->deemph_tau_us, 0);
    rc |= expect_int_eq("FM -> AM clears the de-emphasis state", demod->deemph_avg > 0.0f ? 1 : 0, 0);
    rc |= expect_int_eq("FM -> AM clears the DC state", demod->dc_avg > 0.0f ? 1 : 0, 0);
    rc |= expect_int_eq("FM -> AM clears the I/Q DC estimate",
                        (std::fabs(demod->iq_dc_avg_r) + std::fabs(demod->iq_dc_avg_i)) > 0.0f ? 1 : 0, 0);
    rc |= expect_int_eq("FM -> AM clears the I/Q balance estimate",
                        (std::fabs(demod->iqbal_alpha_ema_r) + std::fabs(demod->iqbal_alpha_ema_i)) > 0.0f ? 1 : 0, 0);
    rc |= expect_int_eq("FM -> AM drops the discriminator history", demod->fm_demod_history_valid, 0);
    demod->am_carrier = 0.5f;
    rc |= expect_int_eq("AM -> AM changes nothing", rtl_demod_set_analog_kind(demod, DSD_ANALOG_DEMOD_AM), 0);
    rc |= expect_int_eq("AM -> AM keeps the carrier estimate", demod->am_carrier > 0.4f ? 1 : 0, 1);
    rc |= expect_int_eq("AM -> FM switches", rtl_demod_set_analog_kind(demod, DSD_ANALOG_DEMOD_FM), 1);
    rc |= expect_int_eq("AM -> FM runs the FM discriminator", demod->mode_demod == &dsd_fm_demod ? 1 : 0, 1);
    rc |= expect_int_eq("AM -> FM restores the de-emphasis", demod->deemph, 1);
    rc |= expect_int_eq("AM -> FM restores the de-emphasis time constant", demod->deemph_tau_us, 75);
    rc |= expect_int_eq("AM -> FM clears the carrier estimate", demod->am_carrier > 0.0f ? 1 : 0, 0);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

static void
set_audio_env(const char* deemph, const char* lpf) {
    (void)(deemph ? dsd_test_setenv("DSD_NEO_DEEMPH", deemph, 1) : dsd_test_unsetenv("DSD_NEO_DEEMPH"));
    (void)(lpf ? dsd_test_setenv("DSD_NEO_AUDIO_LPF", lpf, 1) : dsd_test_unsetenv("DSD_NEO_AUDIO_LPF"));
    dsd_neo_config_init();
}

/* The audio filters followed on a running stream (issue #1183): a filter that stays on keeps its state, one switched on
 * starts from nothing, and each monitor keeps to the filters its open gives it. */
static int
expect_audio_filters_follow_the_config(void) {
    int rc = 0;
    set_channel_lpf_env(NULL);
    set_audio_env(NULL, NULL);
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        return 1;
    }
    static dsd_opts opts;
    make_analog_opts(&opts);
    char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
    rc |= expect_int_eq("follow: FM start", configure_and_finalize(demod, &opts, 48000, err, sizeof err), 0);
    rtl_demod_apply_audio_filters_from_config(demod);

    demod->audio_lpf_state = 0.25f;
    set_audio_env(NULL, "3000");
    rtl_demod_follow_audio_config(demod);
    rc |= expect_int_eq("follow: low-pass on", demod->audio_lpf_enable, 1);
    rc |= expect_int_eq("follow: from nothing", demod->audio_lpf_state > 0.0f ? 1 : 0, 0);
    const float alpha_3k = demod->audio_lpf_alpha;
    demod->audio_lpf_state = 0.25f;
    set_audio_env(NULL, "1000");
    rtl_demod_follow_audio_config(demod);
    rc |=
        expect_int_eq("follow: a lower cutoff", demod->audio_lpf_alpha > 0.0f && demod->audio_lpf_alpha < alpha_3k, 1);
    rc |= expect_int_eq("follow: its state goes on", demod->audio_lpf_state > 0.2f ? 1 : 0, 1);
    set_audio_env(NULL, "off");
    rtl_demod_follow_audio_config(demod);
    rc |= expect_int_eq("follow: low-pass off", demod->audio_lpf_enable, 0);

    /* Off, changed while a CQPSK profile stands in for the monitor, and back. */
    set_audio_env("off", NULL);
    rtl_demod_follow_audio_config(demod);
    rc |= expect_int_eq("follow: de-emphasis off", demod->deemph, 0);
    const double gain_before = dsd_demod_deemph_compensation(demod);
    const double scale_before = demod->deemph_scale;
    demod->cqpsk_enable = 1;
    demod->deemph_avg = 0.25f;
    set_audio_env("nfm", "2000");
    rtl_demod_follow_audio_config(demod);
    rc |= expect_int_eq("follow: nothing moves under CQPSK", demod->deemph, 0);
    rc |= expect_int_eq("follow: ... nor the low-pass", demod->audio_lpf_enable, 0);
    rc |= expect_int_eq("follow: ... nor the scale", std::fabs(demod->deemph_scale - scale_before) < 1e-9 ? 1 : 0, 1);
    demod->cqpsk_enable = 0;
    rtl_demod_follow_audio_config(demod);
    rc |= expect_int_eq("follow: the low-pass after it", demod->audio_lpf_cutoff_hz, 2000);
    rc |= expect_int_eq("follow: the gain after it is the one before",
                        std::fabs(dsd_demod_deemph_compensation(demod) - gain_before) < 1e-6 ? 1 : 0, 1);
    set_audio_env("nfm", NULL);
    rc |= expect_int_eq("follow: on again", demod->deemph, 1);
    rc |= expect_int_eq("follow: 750 us", demod->deemph_tau_us, 750);
    rc |= expect_int_eq("follow: de-emphasis from nothing", demod->deemph_avg > 0.0f ? 1 : 0, 0);
    demod->deemph_avg = 0.25f;
    set_audio_env("50", NULL);
    rtl_demod_follow_audio_config(demod);
    rc |= expect_int_eq("follow: de-emphasis state goes on", demod->deemph_avg > 0.2f ? 1 : 0, 1);
    rc |= expect_int_eq("follow: the audio is scaled", demod->deemph_scale > 0.0 ? 1 : 0, 1);
    /* The audio both filters hold is rescaled for the new scale behind them, around the level an off-centre carrier
       stands at. */
    set_audio_env("50", "2000");
    rtl_demod_follow_audio_config(demod);
    demod->dc_avg = 0.1f;
    demod->deemph_avg = 0.3f;
    demod->audio_lpf_state = -0.2f;
    const double held_scale = demod->deemph_scale;
    set_audio_env("nfm", "2000");
    rtl_demod_follow_audio_config(demod);
    const double held = held_scale / demod->deemph_scale;
    rc |= expect_int_eq("follow: the scale moved", std::fabs(held - 1.0) > 0.1 ? 1 : 0, 1);
    rc |= expect_int_eq("follow: the de-emphasis holds its audio",
                        std::fabs((double)demod->deemph_avg - (0.1 + (0.2 * held))) < 1e-6 ? 1 : 0, 1);
    rc |= expect_int_eq("follow: the low-pass holds its audio",
                        std::fabs((double)demod->audio_lpf_state - (0.1 - (0.3 * held))) < 1e-6 ? 1 : 0, 1);
    demod->dc_avg = 0.0f;
    set_audio_env("50", NULL);
    rtl_demod_follow_audio_config(demod);
    /* A digital scan row on the monitor output (DMR on an -fA -Y session) runs the filters the open loaded. */
    demod->symbol_profile_on_analog = 1;
    rtl_demod_follow_audio_config(demod);
    rc |= expect_int_eq("follow: a digital row runs the open's de-emphasis", demod->deemph_tau_us, 75);
    demod->symbol_profile_on_analog = 0;
    set_audio_env("off", "1000");
    rtl_demod_follow_audio_config(demod);
    rc |= expect_int_eq("follow: the monitor runs the setting", demod->deemph, 0);
    rc |= expect_int_eq("follow: ... and the low-pass", demod->audio_lpf_cutoff_hz, 1000);
    rc |= expect_int_eq("follow: to AM", rtl_demod_set_analog_kind(demod, DSD_ANALOG_DEMOD_AM), 1);
    set_audio_env("75", NULL);
    rtl_demod_follow_audio_config(demod);
    rc |= expect_int_eq("follow: AM runs none", demod->deemph, 0);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);

    static const struct {
        const char* name;
        int encoder;
        int want;
    } kOpens[] = {{"follow: the M17 encoder's monitor", 1, 1}, {"follow: a digital open", 0, 0}};

    for (const auto& open : kOpens) {
        demod_state* d = alloc_zeroed_demod();
        if (!d) {
            return 1;
        }
        DSD_MEMSET(&opts, 0, sizeof(opts));
        opts.m17encoder = open.encoder;
        opts.frame_dmr = open.encoder ? 0 : 1;
        set_audio_env("off", NULL);
        rc |= expect_int_eq(open.name, configure_and_finalize(d, &opts, 48000, err, sizeof err), 0);
        rtl_demod_apply_audio_filters_from_config(d);
        rc |= expect_int_eq(open.name, d->deemph, 0);
        set_audio_env("75", NULL);
        rtl_demod_follow_audio_config(d);
        rc |= expect_int_eq(open.name, d->deemph, open.want);
        rc |= expect_int_eq(open.name, d->voice_lane_tau_us, 75);
        /* The encoder reads its monitor with no gain made up: scaling it would change its level. */
        rc |= expect_int_eq(open.name, open.encoder && d->deemph_scale > 0.0 ? 1 : 0, 0);
        rtl_demod_cleanup(d);
        dsd_neo_aligned_free(d);
    }
    set_audio_env(NULL, NULL);
    return rc;
}

/*
 * Only the unset NFM default keeps the historical enable rule and the legacy WIDE fallback. The unset AM default is a
 * requested width like any explicit one: it forces the channel filter on at the AM default and is validated.
 */
static int
expect_unset_default_rule_keyed_on_nfm(void) {
    int rc = 0;
    set_channel_lpf_env(NULL);
    rc |=
        expect_int_eq("unset NFM default stays unset", rtl_demod_analog_requested_width_hz(DSD_ANALOG_DEMOD_FM, 0), 0);
    rc |= expect_int_eq("unset AM default is requested", rtl_demod_analog_requested_width_hz(DSD_ANALOG_DEMOD_AM, 0),
                        DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    rc |= expect_int_eq("explicit width kept", rtl_demod_analog_requested_width_hz(DSD_ANALOG_DEMOD_AM, 9000), 9000);

    /* 12 kHz DSP bandwidth: rate_in below 20 kHz, so the legacy rule leaves the filter off for the NFM default. */
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        DSD_FPRINTF(stderr, "unset default rule: allocation failed\n");
        return 1;
    }
    static dsd_opts opts;
    make_analog_opts(&opts);
    char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
    rc |= expect_int_eq("12 kHz NFM default start", configure_and_finalize(demod, &opts, 12000, err, sizeof err), 0);
    rc |= expect_int_eq("12 kHz NFM default leaves LPF off", demod->channel_lpf_enable, 0);
    (void)rtl_demod_apply_analog_channel(demod, DSD_ANALOG_DEMOD_AM, 0);
    rc |= expect_int_eq("12 kHz AM default forces LPF on", demod->channel_lpf_enable, 1);
    rc |= expect_int_eq("12 kHz AM default width", demod->channel_lpf_width_hz, DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    rc |= expect_int_eq("AM default kept for rate changes", demod->analog_width_request_hz,
                        DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    /* The setting the request came from is kept apart from it: the unset AM default and an explicit 6000 Hz make the
     * same request, and a refusing stream reports the setting, so the explicit one is not put back as the default. A
     * rate change resolves the channel again from the setting, so the default stays unset across it. */
    rc |= expect_int_eq("AM default setting stays unset", demod->analog_width_setting_hz, 0);
    demod->rate_out = 24000;
    demod->complex_rate = 24000;
    rc |= expect_int_eq("AM default refreshed for a new rate",
                        rtl_demod_refresh_analog_channel_for_rate(demod, err, sizeof err), 0);
    rc |= expect_int_eq("AM default setting stays unset across a rate change", demod->analog_width_setting_hz, 0);
    rc |= expect_int_eq("AM default request across a rate change", demod->analog_width_request_hz,
                        DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    (void)rtl_demod_apply_analog_channel(demod, DSD_ANALOG_DEMOD_AM, DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    rc |= expect_int_eq("explicit AM 6 kHz setting", demod->analog_width_setting_hz, DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    rc |= expect_int_eq("explicit AM 6 kHz request", demod->analog_width_request_hz, DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    (void)rtl_demod_refresh_analog_channel_for_rate(demod, err, sizeof err);
    rc |= expect_int_eq("explicit AM 6 kHz stays explicit across a rate change", demod->analog_width_setting_hz,
                        DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    (void)rtl_demod_apply_analog_channel(demod, DSD_ANALOG_DEMOD_FM, 0);
    rc |= expect_int_eq("back to the NFM default restores the legacy rule", demod->channel_lpf_enable, 0);
    rc |= expect_int_eq("NFM default request stays unset", demod->analog_width_request_hz, 0);
    rc |= expect_int_eq("NFM default setting stays unset", demod->analog_width_setting_hz, 0);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);

    /* With no DSP rate yet (no stream), only the kind, range and environment rules apply. */
    rc |= expect_int_eq("no-rate in-range width accepted",
                        rtl_demod_check_analog_channel(DSD_ANALOG_DEMOD_FM, 25000, 0, err, sizeof err), 0);
    rc |= expect_int_eq("no-rate out-of-range width refused",
                        rtl_demod_check_analog_channel(DSD_ANALOG_DEMOD_FM, 30000, 0, err, sizeof err), -1);
    if (!std::strstr(err, "outside the supported range")) {
        DSD_FPRINTF(stderr, "no-rate range message: %s\n", err);
        rc = 1;
    }
    set_channel_lpf_env("0");
    rc |= expect_int_eq("no-rate explicit width with LPF env off refused",
                        rtl_demod_check_analog_channel(DSD_ANALOG_DEMOD_FM, 12500, 0, err, sizeof err), -1);
    set_channel_lpf_env(NULL);
    return rc;
}

/*
 * Only 0 in the options means "the kind's default": a negative width is refused with an actionable message, both when
 * a stream starts (the finalize against its rate) and by the shared check the live requests use, never treated as the
 * unset default.
 */
static int
expect_negative_width_refused(void) {
    int rc = 0;
    set_channel_lpf_env(NULL);
    char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
    rc |= expect_int_eq("negative NFM width refused at a rate",
                        rtl_demod_check_analog_channel(DSD_ANALOG_DEMOD_FM, -1, 48000, err, sizeof err), -1);
    if (!std::strstr(err, "NFM bandwidth -1 Hz is negative; set 0 for the 16 kHz default or a width from 8000 to "
                          "25000 Hz")) {
        DSD_FPRINTF(stderr, "negative width message: %s\n", err);
        rc = 1;
    }
    rc |= expect_int_eq("negative NFM width refused with no rate",
                        rtl_demod_check_analog_channel(DSD_ANALOG_DEMOD_FM, -12500, 0, err, sizeof err), -1);

    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        DSD_FPRINTF(stderr, "negative width finalize: allocation failed\n");
        return 1;
    }
    static dsd_opts opts;
    make_analog_opts(&opts);
    opts.analog_nfm_bandwidth_hz = -1;
    DSD_MEMSET(err, 0, sizeof err);
    rc |= expect_int_eq("negative NFM width fails the start",
                        configure_and_finalize(demod, &opts, 48000, err, sizeof err), -1);
    if (!std::strstr(err, "NFM bandwidth -1 Hz is negative")) {
        DSD_FPRINTF(stderr, "negative width start message: %s\n", err);
        rc = 1;
    }
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

/*
 * An I/Q replay whose sidecar decimates after the demodulator runs the channel filter ahead of that decimator, at the
 * complex rate (issue #806): the stream-start finalize checks and designs a width there, so a width the complex rate
 * fits runs at the configured width and one it does not is refused with that rate's text. Before, the width was
 * checked and designed at the post-decimated rate_out while the filter ran faster, so every requested width was
 * refused on such a capture.
 */
static int
expect_post_decimation_checks_complex_rate(void) {
    struct post_case {
        const char* name;
        int kind;
        int width_hz;
        int post;
        int complex_hz;
        int want_rc;
        int want_width_hz;
        const char* refusal;
    };

    static const post_case cases[] = {
        {"NFM 12.5 kHz, 16 kHz after post 3", DSD_ANALOG_DEMOD_FM, 12500, 3, 48000, 0, 12500, NULL},
        {"NFM default, 16 kHz after post 3", DSD_ANALOG_DEMOD_FM, 0, 3, 48000, 0, 16000, NULL},
        {"AM default, 16 kHz after post 2", DSD_ANALOG_DEMOD_AM, 0, 2, 32000, 0, 6000, NULL},
        {"NFM 25 kHz, 8 kHz after post 3", DSD_ANALOG_DEMOD_FM, 25000, 3, 24000, -1, 0,
         "NFM bandwidth 25 kHz does not fit the 24 kHz DSP rate"},
    };
    int rc = 0;
    set_channel_lpf_env(NULL);
    for (const post_case& c : cases) {
        demod_state* demod = alloc_zeroed_demod();
        if (!demod) {
            DSD_FPRINTF(stderr, "post decimation finalize: allocation failed\n");
            return 1;
        }
        output_state output;
        DSD_MEMSET(&output, 0, sizeof(output));
        output.rate = 48000;
        static dsd_opts opts;
        make_analog_opts(&opts);
        opts.analog_demod = c.kind;
        opts.analog_nfm_bandwidth_hz = c.kind == DSD_ANALOG_DEMOD_FM ? c.width_hz : 0;
        rtl_demod_init_for_mode(demod, &output, &opts, 48000);
        rtl_demod_config_from_env_and_opts(demod, &opts);
        rtl_demod_select_defaults_for_mode(demod, &opts, &output);
        demod->post_downsample = c.post;
        demod->complex_rate = c.complex_hz;
        demod->rate_out = c.complex_hz / c.post;
        char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
        char label[160];
        DSD_SNPRINTF(label, sizeof label, "%s: finalize", c.name);
        rc |= expect_int_eq(label, rtl_demod_finalize_analog_channel(demod, &opts, err, sizeof err), c.want_rc);
        if (c.want_rc == 0) {
            DSD_SNPRINTF(label, sizeof label, "%s: filter width", c.name);
            rc |= expect_int_eq(label, demod->channel_lpf_width_hz, c.want_width_hz);
            DSD_SNPRINTF(label, sizeof label, "%s: realizable at the complex rate", c.name);
            rc |= expect_int_eq(label, dsd_analog_width_realizable(demod->channel_lpf_width_hz, c.complex_hz), 1);
        } else if (!std::strstr(err, c.refusal) || std::strstr(err, "post_downsample")) {
            DSD_FPRINTF(stderr, "%s: refusal message: %s\n", c.name, err);
            rc = 1;
        }
        rtl_demod_cleanup(demod);
        dsd_neo_aligned_free(demod);
    }
    return rc;
}

/*
 * CQPSK toggled on under -fA keeps the analog family flag but runs the P25 CQPSK profile filter, and a typed digital
 * scan row's symbol profile keeps the monitor output with the row's channel profile. A retune that moves rate_out must
 * not re-apply the analog channel (WIDE) over either; back on the analog channel, it resolves the width again.
 */
static int
expect_rate_refresh_leaves_cqpsk_profile(void) {
    int rc = 0;
    set_channel_lpf_env(NULL);
    demod_state* demod = alloc_zeroed_demod();
    if (!demod) {
        DSD_FPRINTF(stderr, "rate refresh CQPSK profile: allocation failed\n");
        return 1;
    }
    static dsd_opts opts;
    make_analog_opts(&opts);
    opts.analog_nfm_bandwidth_hz = 12500;
    char err[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
    rc |=
        expect_int_eq("analog start for CQPSK toggle", configure_and_finalize(demod, &opts, 48000, err, sizeof err), 0);
    demod->cqpsk_enable = 1;
    demod->output_kind = DSD_DEMOD_OUTPUT_SYMBOL_CQPSK;
    demod->channel_lpf_profile = DSD_CH_LPF_PROFILE_P25_CQPSK;
    const int enable_before = demod->channel_lpf_enable;
    demod->rate_out = 78125;
    demod->complex_rate = 78125;
    rc |=
        expect_int_eq("CQPSK under -fA refresh", rtl_demod_refresh_analog_channel_for_rate(demod, err, sizeof err), 0);
    rc |= expect_int_eq("CQPSK profile kept across the rate change", demod->channel_lpf_profile,
                        DSD_CH_LPF_PROFILE_P25_CQPSK);
    rc |= expect_int_eq("CQPSK filter enable kept", demod->channel_lpf_enable, enable_before);
    rc |= expect_int_eq("analog family still set", demod->analog_family, 1);

    /* CQPSK off again for a typed DMR row: the monitor output, but the row's channel profile, not the analog one. */
    demod->cqpsk_enable = 0;
    demod->output_kind = DSD_DEMOD_OUTPUT_AUDIO_MONITOR;
    demod->channel_lpf_profile = DSD_CH_LPF_PROFILE_12K5;
    rc |= expect_int_eq("typed row refresh", rtl_demod_refresh_analog_channel_for_rate(demod, err, sizeof err), 0);
    rc |= expect_int_eq("typed row profile kept across the rate change", demod->channel_lpf_profile,
                        DSD_CH_LPF_PROFILE_12K5);

    /* Back on the analog channel (an analog request restores WIDE), the refresh resolves the analog width again. */
    demod->channel_lpf_profile = DSD_CH_LPF_PROFILE_WIDE;
    demod->channel_lpf_width_hz = 0;
    rc |= expect_int_eq("monitor refresh", rtl_demod_refresh_analog_channel_for_rate(demod, err, sizeof err), 0);
    rc |= expect_int_eq("monitor refresh keeps WIDE", demod->channel_lpf_profile, DSD_CH_LPF_PROFILE_WIDE);
    rc |= expect_int_eq("monitor refresh resolves the explicit width", demod->channel_lpf_width_hz, 12500);
    rtl_demod_cleanup(demod);
    dsd_neo_aligned_free(demod);
    return rc;
}

int
main(void) {
    /* The caller's own resampler target or CQPSK override is not what these cases expect. */
    (void)dsd_test_unsetenv("DSD_NEO_RESAMP");
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    dsd_neo_config_init();
    /* First: the note it checks is logged once per process. */
    int rc = expect_family_entry_notes_am_iq_dc_bypass();
    /*
     * Walk protocol families through the same demod configuration helper.
     * The assertions check symbol rate, output kind, and channel filter profile
     * so a mode-specific regression is visible without needing live SDR input.
     */
    static dsd_opts p25p2_qpsk;
    DSD_MEMSET(&p25p2_qpsk, 0, sizeof(p25p2_qpsk));
    p25p2_qpsk.frame_p25p2 = 1;
    p25p2_qpsk.mod_qpsk = 1;
    rc |= expect_sps("P25P2-only QPSK uses 6 ksps", p25p2_qpsk, 48000, 8, DSD_CH_LPF_PROFILE_P25_CQPSK);
    rc |= expect_sps("P25P2-only QPSK uses 6 ksps at 24 kHz", p25p2_qpsk, 24000, 4, DSD_CH_LPF_PROFILE_P25_CQPSK);

    static dsd_opts p25p1_qpsk;
    DSD_MEMSET(&p25p1_qpsk, 0, sizeof(p25p1_qpsk));
    p25p1_qpsk.frame_p25p1 = 1;
    p25p1_qpsk.mod_qpsk = 1;
    rc |= expect_sps("P25P1 QPSK uses 4.8 ksps", p25p1_qpsk, 48000, 10, DSD_CH_LPF_PROFILE_P25_CQPSK);
    rc |= expect_sps("P25P1 QPSK uses 4.8 ksps at 24 kHz", p25p1_qpsk, 24000, 5, DSD_CH_LPF_PROFILE_P25_CQPSK);

    static dsd_opts p25_trunk_qpsk;
    DSD_MEMSET(&p25_trunk_qpsk, 0, sizeof(p25_trunk_qpsk));
    p25_trunk_qpsk.frame_p25p1 = 1;
    p25_trunk_qpsk.frame_p25p2 = 1;
    p25_trunk_qpsk.mod_qpsk = 1;
    rc |= expect_sps("P25 trunk QPSK defaults to CC rate", p25_trunk_qpsk, 48000, 10, DSD_CH_LPF_PROFILE_P25_CQPSK);

    static dsd_opts p25_c4fm;
    DSD_MEMSET(&p25_c4fm, 0, sizeof(p25_c4fm));
    p25_c4fm.frame_p25p1 = 1;
    rc |=
        expect_output_kind("P25 C4FM selects FSK discriminator", p25_c4fm, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4);
    rc |= expect_configured_mode("P25 C4FM uses P25 C4FM LPF", p25_c4fm, 48000, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR,
                                 4800, 4, DSD_CH_LPF_PROFILE_P25_C4FM);
    rc |= expect_configured_mode("P25 C4FM keeps profile at 24 kHz", p25_c4fm, 24000,
                                 DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4, DSD_CH_LPF_PROFILE_P25_C4FM);

    rc |= expect_output_kind("P25 QPSK selects CQPSK symbols", p25p1_qpsk, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, 4800, 4);
    rc |= expect_configured_mode("P25 QPSK uses P25 CQPSK LPF", p25p1_qpsk, 48000, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, 4800,
                                 4, DSD_CH_LPF_PROFILE_P25_CQPSK);
    rc |= expect_configured_mode("P25 QPSK keeps CQPSK LPF at 24 kHz", p25p1_qpsk, 24000, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK,
                                 4800, 4, DSD_CH_LPF_PROFILE_P25_CQPSK);
    rc |= expect_configured_mode("P25P2 QPSK uses 6 ksps CQPSK LPF", p25p2_qpsk, 48000, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK,
                                 6000, 4, DSD_CH_LPF_PROFILE_P25_CQPSK);
    rc |= expect_configured_mode("P25P2 QPSK keeps 6 ksps CQPSK LPF at 24 kHz", p25p2_qpsk, 24000,
                                 DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, 6000, 4, DSD_CH_LPF_PROFILE_P25_CQPSK);

    // Narrowband and wideband FSK modes choose different channel LPF profiles.
    static dsd_opts nxdn48;
    DSD_MEMSET(&nxdn48, 0, sizeof(nxdn48));
    nxdn48.frame_nxdn48 = 1;
    rc |= expect_output_kind("NXDN48 selects 2400 FSK discriminator", nxdn48, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 2400,
                             4);
    rc |= expect_configured_mode("NXDN48 uses 6.25 kHz LPF", nxdn48, 48000, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 2400, 4,
                                 DSD_CH_LPF_PROFILE_6K25);
    rc |= expect_configured_mode("NXDN48 keeps 6.25 kHz LPF at 24 kHz", nxdn48, 24000,
                                 DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 2400, 4, DSD_CH_LPF_PROFILE_6K25);

    static dsd_opts nxdn96;
    DSD_MEMSET(&nxdn96, 0, sizeof(nxdn96));
    nxdn96.frame_nxdn96 = 1;
    rc |= expect_configured_mode("NXDN96 uses 12.5 kHz LPF", nxdn96, 48000, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4,
                                 DSD_CH_LPF_PROFILE_12K5);
    rc |= expect_configured_mode("NXDN96 keeps 12.5 kHz LPF at 24 kHz", nxdn96, 24000,
                                 DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4, DSD_CH_LPF_PROFILE_12K5);

    static dsd_opts dmr;
    DSD_MEMSET(&dmr, 0, sizeof(dmr));
    dmr.frame_dmr = 1;
    rc |= expect_output_kind("DMR selects 4800 FSK discriminator", dmr, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4);
    rc |= expect_configured_channel_profile("DMR uses 12.5 kHz FSK channel LPF", dmr, 48000, DSD_CH_LPF_PROFILE_12K5);
    rc |= expect_configured_channel_profile("DMR keeps 12.5 kHz FSK channel LPF at 24 kHz", dmr, 24000,
                                            DSD_CH_LPF_PROFILE_12K5);

    static dsd_opts dstar;
    DSD_MEMSET(&dstar, 0, sizeof(dstar));
    dstar.frame_dstar = 1;
    rc |= expect_output_kind("D-STAR selects binary FSK discriminator", dstar, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800,
                             2);
    rc |= expect_configured_mode("D-STAR uses 6.25 kHz LPF", dstar, 48000, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 2,
                                 DSD_CH_LPF_PROFILE_6K25);
    rc |= expect_configured_mode("D-STAR keeps binary 6.25 kHz LPF at 24 kHz", dstar, 24000,
                                 DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 2, DSD_CH_LPF_PROFILE_6K25);

    static dsd_opts x2tdma;
    DSD_MEMSET(&x2tdma, 0, sizeof(x2tdma));
    x2tdma.frame_x2tdma = 1;
    /* P25 Phase 1 modulation at 9600 bit/s (discussion #717): 4800 sym/s, four levels, the P25 C4FM filter. */
    rc |= expect_configured_mode("X2-TDMA uses 4.8 ksps P25 C4FM LPF", x2tdma, 48000,
                                 DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4, DSD_CH_LPF_PROFILE_P25_C4FM);
    rc |= expect_configured_mode("X2-TDMA keeps 4.8 ksps P25 C4FM LPF at 24 kHz", x2tdma, 24000,
                                 DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4, DSD_CH_LPF_PROFILE_P25_C4FM);

    static dsd_opts ysf;
    DSD_MEMSET(&ysf, 0, sizeof(ysf));
    ysf.frame_ysf = 1;
    rc |= expect_configured_mode("YSF uses 12.5 kHz LPF", ysf, 48000, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4,
                                 DSD_CH_LPF_PROFILE_12K5);
    rc |= expect_configured_mode("YSF keeps 12.5 kHz LPF at 24 kHz", ysf, 24000, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR,
                                 4800, 4, DSD_CH_LPF_PROFILE_12K5);

    static dsd_opts dpmr;
    DSD_MEMSET(&dpmr, 0, sizeof(dpmr));
    dpmr.frame_dpmr = 1;
    rc |= expect_configured_mode("dPMR uses 6.25 kHz LPF", dpmr, 48000, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 2400, 4,
                                 DSD_CH_LPF_PROFILE_6K25);
    rc |= expect_configured_mode("dPMR keeps 6.25 kHz LPF at 24 kHz", dpmr, 24000, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR,
                                 2400, 4, DSD_CH_LPF_PROFILE_6K25);

    static dsd_opts m17;
    DSD_MEMSET(&m17, 0, sizeof(m17));
    m17.frame_m17 = 1;
    rc |= expect_configured_mode("M17 uses 12.5 kHz LPF", m17, 48000, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4,
                                 DSD_CH_LPF_PROFILE_12K5);
    rc |= expect_configured_mode("M17 keeps 12.5 kHz LPF at 24 kHz", m17, 24000, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR,
                                 4800, 4, DSD_CH_LPF_PROFILE_12K5);

    static dsd_opts provoice;
    DSD_MEMSET(&provoice, 0, sizeof(provoice));
    provoice.frame_provoice = 1;
    rc |= expect_configured_mode("ProVoice uses 9.6 ksps binary FSK", provoice, 48000,
                                 DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 9600, 2, DSD_CH_LPF_PROFILE_PROVOICE);
    rc |= expect_configured_mode("ProVoice keeps 9.6 ksps binary FSK at 24 kHz", provoice, 24000,
                                 DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 9600, 2, DSD_CH_LPF_PROFILE_PROVOICE);

    static dsd_opts tetra;
    DSD_MEMSET(&tetra, 0, sizeof(tetra));
    tetra.frame_tetra = 1;
    tetra.mod_qpsk = 1;
    /* TETRA opens on its own profile at any rate; outside 36-144 kHz in steps of 18 kHz its chain cannot run, and it
       then filters and publishes WIDE (dsd_demod_tetra_chain_wanted(), with a warning). */
    rc |= expect_configured_mode("TETRA uses 18 ksps CQPSK symbols", tetra, 48000, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, 18000,
                                 4, DSD_CH_LPF_PROFILE_TETRA);
    rc |= expect_configured_mode("TETRA keeps 18 ksps CQPSK symbols at 96 kHz DSP BW", tetra, 96000,
                                 DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, 18000, 4, DSD_CH_LPF_PROFILE_TETRA);

    static dsd_opts auto_all;
    DSD_MEMSET(&auto_all, 0, sizeof(auto_all));
    auto_all.frame_p25p1 = 1;
    auto_all.frame_p25p2 = 1;
    auto_all.frame_dmr = 1;
    auto_all.frame_nxdn48 = 1;
    auto_all.frame_nxdn96 = 1;
    auto_all.frame_x2tdma = 1;
    auto_all.frame_ysf = 1;
    auto_all.frame_dstar = 1;
    auto_all.frame_dpmr = 1;
    auto_all.frame_provoice = 1;
    auto_all.frame_m17 = 1;
    rc |= expect_configured_mode("AUTO starts on 4.8 ksps wide 4FSK profile", auto_all, 48000,
                                 DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4, DSD_CH_LPF_PROFILE_12K5);

    // Soapy inputs share tuning fields but must preserve the selected digital mode.
    static dsd_opts soapy_p25_c4fm;
    soapy_p25_c4fm = p25_c4fm;
    DSD_SNPRINTF(soapy_p25_c4fm.audio_in_dev, sizeof(soapy_p25_c4fm.audio_in_dev), "%s", "soapy");
    rc |= expect_output_kind("Soapy P25 C4FM selects FSK discriminator", soapy_p25_c4fm,
                             DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4);
    rc |= expect_configured_mode("Soapy P25 C4FM uses P25 C4FM LPF", soapy_p25_c4fm, 48000,
                                 DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 4800, 4, DSD_CH_LPF_PROFILE_P25_C4FM);

    static dsd_opts soapy_p25p1_qpsk;
    soapy_p25p1_qpsk = p25p1_qpsk;
    DSD_SNPRINTF(soapy_p25p1_qpsk.audio_in_dev, sizeof(soapy_p25p1_qpsk.audio_in_dev), "%s", "soapy:driver=test");
    rc |= expect_configured_mode("Soapy P25 QPSK uses 4.8 ksps CQPSK symbols", soapy_p25p1_qpsk, 48000,
                                 DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, 4800, 4, DSD_CH_LPF_PROFILE_P25_CQPSK);

    static dsd_opts soapy_p25p2_qpsk;
    soapy_p25p2_qpsk = p25p2_qpsk;
    DSD_SNPRINTF(soapy_p25p2_qpsk.audio_in_dev, sizeof(soapy_p25p2_qpsk.audio_in_dev), "%s", "soapy");
    rc |= expect_configured_mode("Soapy P25P2 QPSK uses 6 ksps CQPSK symbols", soapy_p25p2_qpsk, 48000,
                                 DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, 6000, 4, DSD_CH_LPF_PROFILE_P25_CQPSK);

    static dsd_opts soapy_analog;
    DSD_MEMSET(&soapy_analog, 0, sizeof(soapy_analog));
    soapy_analog.analog_only = 1;
    DSD_SNPRINTF(soapy_analog.audio_in_dev, sizeof(soapy_analog.audio_in_dev), "%s", "soapy");
    rc |= expect_output_kind("Soapy analog-only stays monitor/audio path", soapy_analog, DSD_DEMOD_OUTPUT_AUDIO_MONITOR,
                             4800, 4);

    rc |= expect_analog_legacy_default_enable();
    rc |= expect_analog_default_enable_survives_replay_rate();
    rc |= expect_channel_lpf_default_published();
    rc |= expect_analog_explicit_width_forces_lpf();
    rc |= expect_forced_rate_refusal_names_the_width();
    rc |= expect_rx_request_outcomes();
    rc |= expect_analog_env_off_conflict();
    rc |= expect_m17_encoder_unchanged();
    rc |= expect_m17_encoder_real_options();
    rc |= expect_analog_open_ignores_cqpsk();
    rc |= expect_landing_cqpsk_truth_table();
    rc |= expect_tetra_profile_validators();
    rc |= expect_tetra_published_profile_follows_chain();
    rc |= expect_tetra_open_publishes_tetra_width();
    rc |= expect_open_restarts_costas_at_op25_parameters();
    rc |= expect_tetra_uplink_open_keeps_channel_only();
    rc |= expect_analog_am_open();
    rc |= expect_audio_monitor_reset_clears_am_carrier();
    rc |= expect_analog_kind_switch();
    rc |= expect_audio_filters_follow_the_config();
    rc |= expect_unset_default_rule_keyed_on_nfm();
    rc |= expect_negative_width_refused();
    rc |= expect_post_decimation_checks_complex_rate();
    rc |= expect_rate_refresh_leaves_cqpsk_profile();

    rc |= expect_live_symbol_status();
    rc |= expect_cqpsk_toggle_clears_output_contract_backlog();
    rc |= expect_cqpsk_toggle_restores_fsk_channel_profile();
    rc |= expect_tetra_cqpsk_installs();
    rc |= expect_rtl_metrics_do_not_nudge_cqpsk_bandedge();
    rc |= expect_rtl_metrics_exports_and_toggles();
    rc |= expect_rtl_metrics_combined_cfo();
    rc |= expect_public_control_wrapper_contracts();
    rc |= expect_front_end_requests_under_way();
    rc |= expect_front_end_of_the_options();
    rc |= expect_fsk_snr_sps_uses_active_profile();
    rc |= expect_retune_preserves_active_profile();
    rc |= expect_retune_keeps_tetra_filter();
    rc |= expect_preserved_profile_keeps_fsk_modem_config();
    rc |= expect_finalize_rate_chain_preserves_profile();
    rc |= expect_direct_output_open_rate_uses_demod_rate();
    rc |= expect_passes_for_device_rate();
    rc |= expect_capture_plan_for_every_dsp_bandwidth();
    rc |= expect_tetra_rate_warning();
    rc |= expect_rate_chain_sps_lines();
    rc |= expect_symbol_timing_warnings();
    rc |= expect_timing_warning_names_planned_rate();
    rc |= expect_low_dsp_bw_warnings();
    rc |= expect_digital_resample_policy();
    rc |= expect_resampler_publishes_the_rate_it_delivers();
    rc |= expect_live_chain_never_truncates();
    rc |= expect_private_policy_matrices();
    rc |= expect_steady_state_watermark_disabled("rtl_tcp keeps demod watermark disabled", "rtltcp:127.0.0.1:1234");
    rc |= expect_steady_state_watermark_disabled("rtlsdr keeps demod watermark disabled", "rtl");
    rc |= expect_steady_state_watermark_disabled("soapy keeps demod watermark disabled", "soapy:driver=test");

    return rc;
}
