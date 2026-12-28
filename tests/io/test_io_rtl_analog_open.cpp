// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The analog channel is settled at stream start against the demod rate the
 * source actually delivers, not the configured DSP bandwidth the options were
 * first applied at. An IQ replay stands in for a device that forces its rate:
 * the sidecar's demod rate differs from its rtl_bw_khz, so the provisional
 * choice made while the pipeline is configured is wrong until the rate chain
 * is final. Like a live device, most fixtures have no post-demod decimation
 * (post_downsample 1).
 *
 * - a sidecar with post_downsample 3: the channel filter runs ahead of that
 *   decimator, at three times the demod rate, and is designed and checked at
 *   that complex rate (issue #806): an explicit width it fits runs at the
 *   configured width, the unset default runs the 16 kHz design, and a width the
 *   complex rate cannot fit fails the start with that rate's text.
 * - demod_rate 16000 with the unset default: 16 kHz does not fit, so the legacy
 *   WIDE design takes over and the channel is published as DSP-limited at the
 *   width the rate leaves (not the 16 kHz picked for the 48 kHz bandwidth).
 * - demod_rate 78125 with the unset default: the 16 kHz design fits and runs.
 * - an explicit 16 kHz width at demod_rate 16000: the start fails with the
 *   validator's text.
 * - a 1 kHz FM tone captured at 78125 Hz: the monitor delivers it at the 48 kHz
 *   output rate once, not resampled a second time (which played it back at
 *   1628 Hz in 0.61 of the capture's duration).
 * - a -fA session switched live to DMR through the stream API: the stream works
 *   from the orchestrator's own copy of the -fA options, which the decoder's mode
 *   change never reaches, and still lands on the FSK discriminator (and back on
 *   the monitor when Analog is picked again).
 * - an M17 encoder (-fZ) session, whose options keep the default digital frame
 *   flags (issue #625): its stream opens the FM monitor on the WIDE channel, runs
 *   the auto squelch's tracker there, and keeps both through a published DMR
 *   profile.
 * - a P25 session started by a restart during a Phase 2 call (issue #1072): the
 *   stream opens and runs on the call's symbol rate and chain, not the options'
 *   default, and takes the next profile as any stream does.
 */

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/dsp/demod_state.h>
#include <dsd-neo/io/iq_capture.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/squelch.h>
#include <memory>
#include <string>
#include <vector>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/io/iq_types.h"
#include "dsd-neo/io/rtl_stream_fwd.h"
#include "test_env.h"
#include "test_support.h"

/* A standalone start (rtl_stream_start(), with no decoder here to write the gate) runs the squelch the options hold
   from the first block (issue #899): an analog open, squelch off or not, is never left closed. */
static int
started_open(const dsd_opts* opts) {
    const dsd_squelch_setting want = dsd_squelch_setting_of_opts(opts);
    dsd_squelch_setting running;
    if (rtl_stream_gate_closed_start() != 0 || rtl_stream_get_squelch_running(&running) != 0
        || dsd_squelch_setting_equal(&running, &want) == 0) {
        DSD_FPRINTF(stderr, "FAIL: the standalone start did not run the options' squelch\n");
        return -1;
    }
    return 0;
}

static int
expect_int(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s got=%d want=%d\n", label, got, want);
        return 1;
    }
    return 0;
}

/* Every error the stream logged since the last reset, concatenated. */
static char g_errors[4096];

static void
capture_errors(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (level != LOG_LEVEL_ERROR || !text) {
        return;
    }
    const size_t used = strlen(g_errors);
    if (used + 1U < sizeof g_errors) {
        DSD_SNPRINTF(g_errors + used, sizeof g_errors - used, "%s", text);
    }
}

namespace {
struct ReplayRate {
    uint32_t sample_rate_hz;
    uint32_t base_decimation;
    uint32_t post_downsample;
    uint32_t demod_rate_hz;
};
} // namespace

static void
fill_capture_cfg(dsd_iq_capture_config* cfg, const char* data_path, const char* metadata_path, const ReplayRate& r) {
    DSD_MEMSET(cfg, 0, sizeof(*cfg));
    DSD_SNPRINTF(cfg->data_path, sizeof(cfg->data_path), "%s", data_path);
    DSD_SNPRINTF(cfg->metadata_path, sizeof(cfg->metadata_path), "%s", metadata_path);
    cfg->format = DSD_IQ_FORMAT_CU8;
    DSD_SNPRINTF(cfg->capture_stage, sizeof(cfg->capture_stage), "%s", "post_mute_pre_widen");
    cfg->sample_rate_hz = r.sample_rate_hz;
    cfg->center_frequency_hz = 460125000ULL;
    cfg->capture_center_frequency_hz = 460125000ULL;
    cfg->ppm = 0;
    cfg->tuner_gain_tenth_db = 270;
    cfg->rtl_dsp_bw_khz = 48;
    cfg->base_decimation = r.base_decimation;
    cfg->post_downsample = r.post_downsample;
    cfg->demod_rate_hz = r.demod_rate_hz;
    /* Not forced, recorded (issue #806): these chains deliver another rate than the 48 kHz bandwidth, which a replay
       would otherwise take for a device-forced chain and re-plan; recorded as the device's own, they run as kept. */
    cfg->rate_chain.has_forced = 1;
    cfg->rate_chain.device_forced = 0;
    cfg->offset_tuning_enabled = 0;
    cfg->fs4_shift_enabled = 1;
    cfg->combine_rotate_enabled = 1;
    cfg->muted_bytes_excluded = 1;
    DSD_SNPRINTF(cfg->source_backend, sizeof(cfg->source_backend), "%s", "rtl");
    DSD_SNPRINTF(cfg->source_args, sizeof(cfg->source_args), "%s", "dev=0");
}

/* The files the capture writer puts in a fixture directory. */
static const char* const kFixtureFiles[] = {"fixture.iq", "fixture.iq.json", nullptr};

/* Every fixture directory made so far, recorded as soon as it exists so that main() removes it whichever way the test
 * that made it returned. */
static std::vector<std::string> g_fixture_dirs;

/* Remove every fixture directory with the files in it. One that is not empty afterwards fails the test. */
static int
remove_fixture_dirs(void) {
    int rc = 0;
    for (const std::string& dir : g_fixture_dirs) {
        if (dsd_test_remove_temp_dir(dir.c_str(), kFixtureFiles) != 0) {
            DSD_FPRINTF(stderr, "FAIL: could not remove fixture directory %s: %s\n", dir.c_str(), std::strerror(errno));
            rc = 1;
        }
    }
    g_fixture_dirs.clear();
    return rc;
}

/* @p centred records the carrier on 0 Hz, as the committed analog fixtures do: no fs/4 shift or rotation for the
 * replay to undo. */
static int
make_replay_fixture_with(const ReplayRate& rate, const char* tag, const std::vector<uint8_t>& payload, int centred,
                         char* out_metadata_path, size_t out_size) {
    char temp_dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(temp_dir, sizeof(temp_dir), tag)) {
        DSD_FPRINTF(stderr, "FAIL: could not create temporary fixture directory\n");
        return 1;
    }
    g_fixture_dirs.emplace_back(temp_dir);
    char data_path[DSD_TEST_PATH_MAX];
    char metadata_path[DSD_TEST_PATH_MAX];
    if (dsd_test_path_join(data_path, sizeof(data_path), temp_dir, "fixture.iq") != 0
        || dsd_test_path_join(metadata_path, sizeof(metadata_path), temp_dir, "fixture.iq.json") != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not construct fixture paths\n");
        return 1;
    }
    dsd_iq_capture_config cfg;
    fill_capture_cfg(&cfg, data_path, metadata_path, rate);
    if (centred) {
        cfg.fs4_shift_enabled = 0;
        cfg.combine_rotate_enabled = 0;
    }
    dsd_iq_capture_writer* writer = NULL;
    char err_buf[256] = {0};
    if (dsd_iq_capture_open(&cfg, &writer, err_buf, sizeof(err_buf)) != DSD_IQ_OK || !writer) {
        DSD_FPRINTF(stderr, "FAIL: could not open IQ capture writer: %s\n", err_buf[0] ? err_buf : "unknown");
        return 1;
    }
    if (dsd_iq_capture_submit(writer, payload.data(), payload.size()) != DSD_IQ_OK) {
        DSD_FPRINTF(stderr, "FAIL: could not submit fixture payload\n");
        dsd_iq_capture_abort(writer);
        return 1;
    }
    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    dsd_iq_capture_close(writer, &stats);
    if (DSD_SNPRINTF(out_metadata_path, out_size, "%s", metadata_path) >= (int)out_size) {
        DSD_FPRINTF(stderr, "FAIL: metadata path overflow\n");
        return 1;
    }
    return 0;
}

static int
make_replay_fixture(const ReplayRate& rate, const char* tag, char* out_metadata_path, size_t out_size) {
    /* Mid-scale cu8 is silence: nothing here depends on the samples. */
    const std::vector<uint8_t> payload(8192U, 127U);
    return make_replay_fixture_with(rate, tag, payload, 0, out_metadata_path, out_size);
}

static constexpr double kToneHz = 1000.0;
static constexpr double kToneDeviationHz = 3000.0;

/* An FM carrier on 0 Hz modulated by a kToneHz tone at kToneDeviationHz deviation, as cu8 at @p rate_hz. */
static std::vector<uint8_t>
fm_tone_cu8(uint32_t rate_hz, double seconds) {
    const size_t count = (size_t)std::lround(seconds * (double)rate_hz);
    std::vector<uint8_t> out(count * 2U);
    const double beta = kToneDeviationHz / kToneHz;
    for (size_t i = 0; i < count; i++) {
        const double phase = beta * std::sin(2.0 * M_PI * kToneHz * (double)i / (double)rate_hz);
        out[2U * i] = (uint8_t)std::lround(127.5 + 114.0 * std::cos(phase));
        out[2U * i + 1U] = (uint8_t)std::lround(127.5 + 114.0 * std::sin(phase));
    }
    return out;
}

static void
prepare_analog_replay_opts(dsd_opts* opts, const char* metadata_path, int nfm_width_hz) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->iq_replay_requested = 1;
    opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_FAST;
    opts->iq_replay_loop = 0;
    DSD_SNPRINTF(opts->iq_replay_path, sizeof(opts->iq_replay_path), "%s", metadata_path);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "iqreplay:%s", metadata_path);
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_nfm_bandwidth_hz = nfm_width_hz;
}

namespace {
struct OpenResult {
    int start_rc;
    int family;
    int kind;
    int width_hz;
    int lpf_on;
};
} // namespace

/* Open the replay, read the analog profile stream start published, and close it again. */
static int
open_analog_replay(const ReplayRate& rate, const char* tag, int nfm_width_hz, OpenResult* out) {
    *out = OpenResult{-1, 0, 0, 0, 0};
    char metadata_path[DSD_TEST_PATH_MAX];
    if (make_replay_fixture(rate, tag, metadata_path, sizeof(metadata_path)) != 0) {
        return 1;
    }
    std::unique_ptr<dsd_opts> opts = std::make_unique<dsd_opts>();
    prepare_analog_replay_opts(opts.get(), metadata_path, nfm_width_hz);
    RtlSdrContext* ctx = NULL;
    if (rtl_stream_create(opts.get(), &ctx) != 0 || !ctx) {
        DSD_FPRINTF(stderr, "FAIL: %s: rtl_stream_create\n", tag);
        if (ctx) {
            rtl_stream_destroy(ctx);
        }
        return 1;
    }
    out->start_rc = rtl_stream_start(ctx);
    if (out->start_rc == 0) {
        out->family = rtl_stream_get_analog_profile(&out->kind, &out->width_hz, &out->lpf_on);
        (void)rtl_stream_stop(ctx);
    }
    (void)rtl_stream_destroy(ctx);
    return 0;
}

namespace {
struct MonitorAudio {
    uint32_t output_rate_hz;
    std::vector<float> samples;
};
} // namespace

/* Replay @p payload through the analog monitor to its end and keep every sample the stream delivered. */
static int
replay_monitor_audio(const ReplayRate& rate, const char* tag, const std::vector<uint8_t>& payload, MonitorAudio* out) {
    out->output_rate_hz = 0;
    out->samples.clear();
    char metadata_path[DSD_TEST_PATH_MAX];
    if (make_replay_fixture_with(rate, tag, payload, 1, metadata_path, sizeof(metadata_path)) != 0) {
        return 1;
    }
    std::unique_ptr<dsd_opts> opts = std::make_unique<dsd_opts>();
    prepare_analog_replay_opts(opts.get(), metadata_path, 0);
    RtlSdrContext* ctx = NULL;
    if (rtl_stream_create(opts.get(), &ctx) != 0 || !ctx || rtl_stream_start(ctx) != 0
        || started_open(opts.get()) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: could not start the replay\n", tag);
        if (ctx) {
            rtl_stream_destroy(ctx);
        }
        return 1;
    }
    out->output_rate_hz = rtl_stream_output_rate(ctx);
    const uint64_t start_ns = dsd_time_monotonic_ns();
    float block[2048];
    int rc = 0;
    for (;;) {
        int got = 0;
        if (rtl_stream_read(ctx, block, sizeof(block) / sizeof(block[0]), &got) != 0) {
            break; /* end of the replay */
        }
        if (got > 0) {
            out->samples.insert(out->samples.end(), block, block + got);
        }
        if (dsd_time_monotonic_ns() - start_ns > 10000ULL * 1000000ULL) {
            DSD_FPRINTF(stderr, "FAIL: %s: timed out draining the replay\n", tag);
            rc = 1;
            break;
        }
    }
    (void)rtl_stream_stop(ctx);
    (void)rtl_stream_destroy(ctx);
    return rc;
}

/* Goertzel power of @p x[first, last) at @p hz. */
static double
goertzel_power(const std::vector<float>& x, size_t first, size_t last, double hz, uint32_t rate_hz) {
    const double coeff = 2.0 * std::cos(2.0 * M_PI * hz / (double)rate_hz);
    double s1 = 0.0;
    double s2 = 0.0;
    for (size_t i = first; i < last; i++) {
        const double s0 = (double)x[i] + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return s1 * s1 + s2 * s2 - coeff * s1 * s2;
}

/* The strongest audio tone between 300 and 3000 Hz (10 Hz steps) in the middle half of @p x. The raw stream still
 * carries the discriminator's wideband noise, which the monitor's voice filters remove later, so a spectral peak is
 * read rather than zero crossings. */
static double
dominant_tone_hz(const std::vector<float>& x, uint32_t rate_hz) {
    const size_t first = x.size() / 4U;
    const size_t last = x.size() - x.size() / 4U;
    if (last <= first || rate_hz == 0U) {
        return 0.0;
    }
    double best_hz = 0.0;
    double best_power = -1.0;
    for (int hz = 300; hz <= 3000; hz += 10) {
        const double power = goertzel_power(x, first, last, (double)hz, rate_hz);
        if (power > best_power) {
            best_power = power;
            best_hz = (double)hz;
        }
    }
    return best_hz;
}

static int
test_forced_rate_monitor_audio_is_resampled_once(void) {
    int rc = 0;
    /* A capture delivered at the 78125 Hz forced rate, already at the demod rate (no decimation). */
    const ReplayRate rate78k = {78125U, 1U, 1U, 78125U};
    const double seconds = 1.0;
    MonitorAudio audio;
    rc |= replay_monitor_audio(rate78k, "dsdneo_analog_open_78k_tone", fm_tone_cu8(rate78k.sample_rate_hz, seconds),
                               &audio);
    rc |= expect_int("78125 Hz tone replay output rate", (int)audio.output_rate_hz, 48000);
    /* Every second of capture is a second of monitor audio at the output rate, give or take the filters' edges. */
    const double expected = seconds * 48000.0;
    const double delivered = (double)audio.samples.size();
    if (delivered < 0.98 * expected || delivered > 1.01 * expected) {
        DSD_FPRINTF(stderr, "FAIL: 78125 Hz tone replay delivered %zu samples, want about %.0f\n", audio.samples.size(),
                    expected);
        rc |= 1;
    }
    const double tone_hz = dominant_tone_hz(audio.samples, audio.output_rate_hz);
    if (std::fabs(tone_hz - kToneHz) > 5.0) {
        DSD_FPRINTF(stderr, "FAIL: 78125 Hz tone replay plays the %.0f Hz tone at %.1f Hz\n", kToneHz, tone_hz);
        rc |= 1;
    }
    return rc;
}

/* Read the running stream until @p done holds for its published state, or give up after five seconds. Reading keeps
 * the demod thread supplied with output space, so it keeps reaching the block boundaries where requests land. */
static int
read_until(RtlSdrContext* ctx, int (*done)(void)) {
    const uint64_t start_ns = dsd_time_monotonic_ns();
    float block[256];
    while (!done()) {
        int got = 0;
        (void)rtl_stream_read(ctx, block, sizeof(block) / sizeof(block[0]), &got);
        if (dsd_time_monotonic_ns() - start_ns > 5000ULL * 1000000ULL) {
            return -1;
        }
    }
    return 0;
}

static int
digital_dmr_profile_published(void) {
    int rate = 0;
    int levels = 0;
    int profile = -1;
    (void)rtl_stream_get_symbol_profile_full(&rate, &levels, &profile);
    return rtl_stream_get_analog_profile(NULL, NULL, NULL) == 0 && rate == 4800 && levels == 4
           && profile == RTL_STREAM_CHANNEL_PROFILE_12K5;
}

static int
analog_profile_published(void) {
    return rtl_stream_get_analog_profile(NULL, NULL, NULL) == 1;
}

/* A session started with -fA on which the operator picks DMR: the decoder's options change, but the stream keeps the
 * copy of the -fA options its orchestrator took, and hears of the change only as the digital family request and the
 * DMR symbol profile svc_publish_symbol_profile() queues. It must land on the FSK discriminator a fresh DMR open runs,
 * and go back to monitor audio when Analog is picked again. The capture loops so the demod thread keeps running. */
static int
test_fa_start_switches_to_digital_through_the_stream(void) {
    const ReplayRate rate48k = {1536000U, 32U, 1U, 48000U};
    char metadata_path[DSD_TEST_PATH_MAX];
    const std::vector<uint8_t> payload(393216U, 127U); /* 128 ms of silence at 1.536 MS/s */
    if (make_replay_fixture_with(rate48k, "dsdneo_analog_open_fa_to_dmr", payload, 0, metadata_path,
                                 sizeof(metadata_path))
        != 0) {
        return 1;
    }
    std::unique_ptr<dsd_opts> opts = std::make_unique<dsd_opts>();
    prepare_analog_replay_opts(opts.get(), metadata_path, 0);
    opts->iq_replay_loop = 1;
    RtlSdrContext* ctx = NULL;
    if (rtl_stream_create(opts.get(), &ctx) != 0 || !ctx || rtl_stream_start(ctx) != 0
        || started_open(opts.get()) != 0) {
        DSD_FPRINTF(stderr, "FAIL: -fA to DMR: could not start the replay\n");
        if (ctx) {
            rtl_stream_destroy(ctx);
        }
        return 1;
    }
    int rc = expect_int("-fA start runs the monitor", rtl_stream_get_output_kind(), RTL_STREAM_OUTPUT_AUDIO_MONITOR);
    rc |= expect_int("-fA start publishes the analog profile", rtl_stream_get_analog_profile(NULL, NULL, NULL), 1);

    rc |= expect_int("digital family request",
                     rtl_stream_request_analog_profile(DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0), 0);
    rc |= expect_int("DMR symbol profile request",
                     rtl_stream_request_demod_profile(0, 4800, 4, RTL_STREAM_CHANNEL_PROFILE_12K5, 10), 0);
    rc |= expect_int("DMR profile lands", read_until(ctx, digital_dmr_profile_published), 0);
    rc |=
        expect_int("DMR runs the FSK discriminator", rtl_stream_get_output_kind(), RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR);

    rc |= expect_int("analog family request",
                     rtl_stream_request_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 0), 0);
    rc |= expect_int("analog profile lands", read_until(ctx, analog_profile_published), 0);
    rc |= expect_int("Analog runs the monitor again", rtl_stream_get_output_kind(), RTL_STREAM_OUTPUT_AUDIO_MONITOR);

    (void)rtl_stream_stop(ctx);
    (void)rtl_stream_destroy(ctx);
    return rc;
}

static int
receive_requests_settled(void) {
    return rtl_stream_receive_request_outcome(rtl_stream_receive_request_seq()) != RTL_STREAM_RX_REQUEST_PENDING;
}

static int
nxdn48_profile_settled(void) {
    int rate = 0;
    int levels = 0;
    int profile = -1;
    (void)rtl_stream_get_symbol_profile_full(&rate, &levels, &profile);
    return receive_requests_settled() && rate == 2400 && levels == 4 && profile == RTL_STREAM_CHANNEL_PROFILE_6K25;
}

static int
phase2_profile_running(void) {
    int rate = 0;
    int levels = 0;
    int profile = -1;
    int cqpsk = 0;
    (void)rtl_stream_get_symbol_profile_full(&rate, &levels, &profile);
    (void)rtl_stream_get_cqpsk_status(&cqpsk, NULL);
    return rate == 6000 && levels == 4 && profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK && cqpsk == 1;
}

static int
c4fm_4800_running(void) {
    int rate = 0;
    (void)rtl_stream_get_symbol_profile_full(&rate, NULL, NULL);
    return receive_requests_settled() && rate == 4800
           && rtl_stream_get_output_kind() == RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR;
}

/* Issue #1072: rtl_stream_start_gated() by a restart during a P25 Phase 2 call, through the whole open: what the stream
 * publishes before its first block, the symbols it delivers, and the C4FM control channel the call goes back to, at the
 * output rate @p policy gives that. */
static int
expect_gated_start_on_p25p2(const char* tag, const ReplayRate& rate, int policy, int ted_sps,
                            unsigned int fsk_rate_hz) {
    char metadata_path[DSD_TEST_PATH_MAX];
    const std::vector<uint8_t> payload(393216U, 127U);
    if (make_replay_fixture_with(rate, tag, payload, 0, metadata_path, sizeof(metadata_path)) != 0) {
        return 1;
    }
    std::unique_ptr<dsd_opts> opts = std::make_unique<dsd_opts>();
    prepare_analog_replay_opts(opts.get(), metadata_path, 0);
    opts->digital_resample_mode = policy;
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    opts->frame_p25p1 = 1;
    opts->frame_p25p2 = 1;
    opts->mod_c4fm = 1;
    opts->iq_replay_loop = 1;
    rtl_stream_start_gate gate = {};
    gate.resolved = 1;
    gate.p25p2 = 1;
    RtlSdrContext* ctx = NULL;
    if (rtl_stream_create(opts.get(), &ctx) != 0 || !ctx || rtl_stream_start_gated(ctx, &gate) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: could not start the replay\n", tag);
        if (ctx) {
            rtl_stream_destroy(ctx);
        }
        return 1;
    }
    int rc = expect_int(tag, phase2_profile_running(), 1);
    rc |= expect_int("a start on a Phase 2 call: TED", rtl_stream_get_ted_sps(), ted_sps);
    float samples[256];
    int got = 0;
    for (int i = 0; i < 8; i++) {
        rc |= expect_int("a start on a Phase 2 call: reads", rtl_stream_read(ctx, samples, 256U, &got), 0);
        rc |= expect_int("a start on a Phase 2 call: samples", got > 0, 1);
    }
    rc |= expect_int("a start on a Phase 2 call: it stays on it", phase2_profile_running(), 1);
    rc |= expect_int("a start on a Phase 2 call: C4FM asked for",
                     rtl_stream_request_demod_profile(0, 4800, 4, RTL_STREAM_CHANNEL_PROFILE_P25_C4FM, 10), 0);
    rc |= expect_int("a start on a Phase 2 call: C4FM lands", read_until(ctx, c4fm_4800_running), 0);
    rc |= expect_int("a start on a Phase 2 call: C4FM output rate", (int)rtl_stream_output_rate(ctx), (int)fsk_rate_hz);
    (void)rtl_stream_stop(ctx);
    (void)rtl_stream_destroy(ctx);
    return rc;
}

static int
test_gated_start_on_p25p2(void) {
    const ReplayRate rate48k = {1536000U, 32U, 1U, 48000U};
    const ReplayRate rate24k = {768000U, 32U, 1U, 24000U};
    int rc = expect_gated_start_on_p25p2("dsdneo_open_on_phase2", rate48k, DSD_DIGITAL_RESAMPLE_AUTO, 8, 48000U);
    rc |= expect_gated_start_on_p25p2("dsdneo_open_on_phase2_24k", rate24k, DSD_DIGITAL_RESAMPLE_OFF, 4, 24000U);
    rc |= expect_gated_start_on_p25p2("dsdneo_open_on_phase2_24k_on", rate24k, DSD_DIGITAL_RESAMPLE_ON, 4, 48000U);
    return rc;
}

/* Issue #834 R5: every queued receive request is numbered, but only one that may change the receive chain moves the
 * change number (rtl_stream_receive_change_seq()), which the scan quiet check snapshots. The frame-sync hunt re-asks for
 * the symbol profile the stream runs about once a visit: that repeat, of the published profile or of the one still
 * queued, is numbered, queued and applied as before and leaves the change number alone. A new profile, another TED
 * and a family request each move it. */
static int
test_repeated_symbol_profile_moves_no_change_number(void) {
    const ReplayRate rate48k = {1536000U, 32U, 1U, 48000U};
    char metadata_path[DSD_TEST_PATH_MAX];
    const std::vector<uint8_t> payload(393216U, 127U);
    if (make_replay_fixture_with(rate48k, "dsdneo_analog_open_repeat_profile", payload, 0, metadata_path,
                                 sizeof(metadata_path))
        != 0) {
        return 1;
    }
    std::unique_ptr<dsd_opts> opts = std::make_unique<dsd_opts>();
    prepare_analog_replay_opts(opts.get(), metadata_path, 0);
    opts->iq_replay_loop = 1;
    RtlSdrContext* ctx = NULL;
    if (rtl_stream_create(opts.get(), &ctx) != 0 || !ctx || rtl_stream_start(ctx) != 0
        || started_open(opts.get()) != 0) {
        DSD_FPRINTF(stderr, "FAIL: repeated profile: could not start the replay\n");
        if (ctx) {
            rtl_stream_destroy(ctx);
        }
        return 1;
    }
    (void)rtl_stream_request_analog_profile(DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0);
    (void)rtl_stream_request_demod_profile(0, 4800, 4, RTL_STREAM_CHANNEL_PROFILE_12K5, 10);
    int rc = expect_int("DMR profile lands", read_until(ctx, digital_dmr_profile_published), 0);
    rc |= expect_int("and settles", read_until(ctx, receive_requests_settled), 0);
    const uint32_t req0 = rtl_stream_receive_request_seq();
    const uint32_t chg0 = rtl_stream_receive_change_seq();

    (void)rtl_stream_request_demod_profile(0, 4800, 4, RTL_STREAM_CHANNEL_PROFILE_12K5, 10);
    rc |=
        expect_int("a repeat of the published profile is numbered", (int)(rtl_stream_receive_request_seq() - req0), 1);
    rc |= expect_int("and moves no change number", (int)(rtl_stream_receive_change_seq() - chg0), 0);
    rc |= expect_int("it settles", read_until(ctx, receive_requests_settled), 0);
    rc |= expect_int("the DMR profile still runs", digital_dmr_profile_published(), 1);

    (void)rtl_stream_request_demod_profile(0, 2400, 4, RTL_STREAM_CHANNEL_PROFILE_6K25, 20);
    rc |= expect_int("a new profile moves the change number", (int)(rtl_stream_receive_change_seq() - chg0), 1);
    (void)rtl_stream_request_demod_profile(0, 2400, 4, RTL_STREAM_CHANNEL_PROFILE_6K25, 20);
    rc |= expect_int("a repeat of the queued one is numbered", (int)(rtl_stream_receive_request_seq() - req0), 3);
    rc |= expect_int("and moves no change number", (int)(rtl_stream_receive_change_seq() - chg0), 1);
    rc |= expect_int("the NXDN48 profile lands and settles", read_until(ctx, nxdn48_profile_settled), 0);
    (void)rtl_stream_request_demod_profile(0, 2400, 4, RTL_STREAM_CHANNEL_PROFILE_6K25, 20);
    rc |= expect_int("a repeat once it runs moves no change number", (int)(rtl_stream_receive_change_seq() - chg0), 1);
    rc |= expect_int("repeats settle", read_until(ctx, receive_requests_settled), 0);

    (void)rtl_stream_request_demod_profile(0, 2400, 4, RTL_STREAM_CHANNEL_PROFILE_6K25, 10);
    rc |= expect_int("another TED moves it", (int)(rtl_stream_receive_change_seq() - chg0), 2);
    rc |= expect_int("it settles too", read_until(ctx, receive_requests_settled), 0);
    (void)rtl_stream_request_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 0);
    rc |= expect_int("a family request moves it", (int)(rtl_stream_receive_change_seq() - chg0), 3);
    rc |= expect_int("every request numbered", (int)(rtl_stream_receive_request_seq() - req0), 6);

    (void)rtl_stream_stop(ctx);
    (void)rtl_stream_destroy(ctx);
    return rc;
}

/* The same repeat on a stream whose FSK output is resampled: the decoder times the profile for the output rate it reads,
 * the front end for its own complex rate, and a request that names the decoder's samples per symbol is still a repeat.
 * So it is where the complex rate gives the symbol rate no whole number of samples. Another TED still is none. */
static int
expect_repeat_on_resampled_output(const char* fixture, ReplayRate rate) {
    char metadata_path[DSD_TEST_PATH_MAX];
    const std::vector<uint8_t> payload(393216U, 127U);
    if (make_replay_fixture_with(rate, fixture, payload, 0, metadata_path, sizeof(metadata_path)) != 0) {
        return 1;
    }
    std::unique_ptr<dsd_opts> opts = std::make_unique<dsd_opts>();
    prepare_analog_replay_opts(opts.get(), metadata_path, 0);
    opts->iq_replay_loop = 1;
    opts->digital_resample_mode = DSD_DIGITAL_RESAMPLE_ON;
    RtlSdrContext* ctx = NULL;
    if (rtl_stream_create(opts.get(), &ctx) != 0 || !ctx || rtl_stream_start(ctx) != 0
        || started_open(opts.get()) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: could not start the replay\n", fixture);
        if (ctx) {
            rtl_stream_destroy(ctx);
        }
        return 1;
    }
    (void)rtl_stream_request_analog_profile(DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0);
    (void)rtl_stream_request_demod_profile(0, 4800, 4, RTL_STREAM_CHANNEL_PROFILE_12K5, 10);
    int rc = expect_int("resampled: the DMR profile lands", read_until(ctx, digital_dmr_profile_published), 0);
    rc |= expect_int("resampled: and settles", read_until(ctx, receive_requests_settled), 0);
    rc |= expect_int("resampled: the output runs at 48 kHz", (int)rtl_stream_output_rate(ctx), 48000);
    const uint32_t chg0 = rtl_stream_receive_change_seq();
    (void)rtl_stream_request_demod_profile(0, 4800, 4, RTL_STREAM_CHANNEL_PROFILE_12K5, 10);
    rc |= expect_int("resampled: the decoder's repeat moves no change number",
                     (int)(rtl_stream_receive_change_seq() - chg0), 0);
    rc |= expect_int("resampled: the repeat settles", read_until(ctx, receive_requests_settled), 0);
    (void)rtl_stream_request_demod_profile(0, 4800, 4, RTL_STREAM_CHANNEL_PROFILE_12K5, 7);
    rc |= expect_int("resampled: another TED moves it", (int)(rtl_stream_receive_change_seq() - chg0), 1);
    (void)rtl_stream_stop(ctx);
    (void)rtl_stream_destroy(ctx);
    return rc;
}

static int
test_repeated_symbol_profile_on_resampled_output(void) {
    int rc = expect_repeat_on_resampled_output("dsdneo_analog_open_repeat_24k", {768000U, 32U, 1U, 24000U});
    rc |= expect_repeat_on_resampled_output("dsdneo_analog_open_repeat_12k", {384000U, 32U, 1U, 12000U});
    return rc;
}

static int
encoder_squelch_active(void) {
    rtl_stream_squelch_status st;
    DSD_MEMSET(&st, 0, sizeof st);
    return rtl_stream_get_squelch_status(&st) == 0 && st.active && st.plan_valid && !st.noise;
}

/* Issue #625: a -fZ session's options keep initOpts()'s digital frame flags (-fZ clears analog_only only). Its stream
 * must open the encoder's FM monitor on the WIDE channel, not the RO2/12K5 front end those flags pick, and under AUTO
 * run the tracker there; a DMR symbol profile published to it (a config apply, say) changes neither. */
static int
test_fz_start_keeps_the_encoder_front_end(void) {
    const ReplayRate rate48k = {1536000U, 32U, 1U, 48000U};
    char metadata_path[DSD_TEST_PATH_MAX];
    const std::vector<uint8_t> payload(393216U, 127U);
    if (make_replay_fixture_with(rate48k, "dsdneo_analog_open_fz", payload, 0, metadata_path, sizeof(metadata_path))
        != 0) {
        return 1;
    }
    std::unique_ptr<dsd_opts> opts = std::make_unique<dsd_opts>();
    prepare_analog_replay_opts(opts.get(), metadata_path, 0);
    opts->iq_replay_loop = 1;
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    opts->m17encoder = 1;
    opts->frame_dstar = 1;
    opts->frame_x2tdma = 1;
    opts->frame_p25p1 = 1;
    opts->frame_p25p2 = 1;
    opts->frame_dmr = 1;
    opts->frame_ysf = 1;
    opts->mod_c4fm = 1;
    opts->rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts->rtl_squelch_margin_db = 10;
    RtlSdrContext* ctx = NULL;
    if (rtl_stream_create(opts.get(), &ctx) != 0 || !ctx || rtl_stream_start(ctx) != 0
        || started_open(opts.get()) != 0) {
        DSD_FPRINTF(stderr, "FAIL: -fZ: could not start the replay\n");
        if (ctx) {
            rtl_stream_destroy(ctx);
        }
        return 1;
    }
    int rate = 0;
    int levels = 0;
    int profile = -1;
    (void)rtl_stream_get_symbol_profile_full(&rate, &levels, &profile);
    int rc = expect_int("-fZ start runs the monitor", rtl_stream_get_output_kind(), RTL_STREAM_OUTPUT_AUDIO_MONITOR);
    rc |= expect_int("-fZ start runs the WIDE channel", profile, RTL_STREAM_CHANNEL_PROFILE_WIDE);
    rc |= expect_int("-fZ is not the analog family", rtl_stream_get_analog_profile(NULL, NULL, NULL), 0);
    rc |= expect_int("-fZ runs the auto squelch's tracker", read_until(ctx, encoder_squelch_active), 0);

    rc |= expect_int("DMR symbol profile request",
                     rtl_stream_request_demod_profile(0, 4800, 4, RTL_STREAM_CHANNEL_PROFILE_12K5, 10), 0);
    float block[256];
    for (int i = 0; i < 400; i++) {
        int got = 0;
        (void)rtl_stream_read(ctx, block, sizeof(block) / sizeof(block[0]), &got);
    }
    (void)rtl_stream_get_symbol_profile_full(&rate, &levels, &profile);
    rc |= expect_int("-fZ keeps the monitor through a DMR profile", rtl_stream_get_output_kind(),
                     RTL_STREAM_OUTPUT_AUDIO_MONITOR);
    rc |= expect_int("-fZ keeps the WIDE channel through a DMR profile", profile, RTL_STREAM_CHANNEL_PROFILE_WIDE);
    rc |= expect_int("-fZ keeps the tracker through a DMR profile", encoder_squelch_active(), 1);
    (void)rtl_stream_stop(ctx);
    (void)rtl_stream_destroy(ctx);
    return rc;
}

int
main(void) {
    /* The caller's own resampler target or CQPSK override is not what these cases expect. */
    (void)dsd_test_unsetenv("DSD_NEO_RESAMP");
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    dsd_neo_log_set_tap(capture_errors, NULL);
    int rc = 0;
    OpenResult r;

    /* 512000 / 32 = 16000 Hz: the options' 48 kHz DSP bandwidth made the historical enable decision (filter on) at
     * configuration time, as it does before a live device settles on a lower rate, but the delivered demod rate
     * cannot fit the 16 kHz default. */
    rc |= test_gated_start_on_p25p2();
    const ReplayRate rate16k = {512000U, 32U, 1U, 16000U};
    rc |= open_analog_replay(rate16k, "dsdneo_analog_open_16k", 0, &r);
    rc |= expect_int("16 kHz default start", r.start_rc, 0);
    rc |= expect_int("16 kHz analog family published", r.family, 1);
    rc |= expect_int("16 kHz FM published", r.kind, DSD_ANALOG_DEMOD_FM);
    rc |= expect_int("16 kHz default runs DSP-limited", r.lpf_on, 0);
    rc |= expect_int("16 kHz legacy WIDE bounds the channel at 13.2 kHz", r.width_hz, 13200);

    /* 2500000 / 32 = 78125 Hz, the Airspy-style forced rate: the 16 kHz default fits the 288-tap capacity. */
    const ReplayRate rate78k = {2500000U, 32U, 1U, 78125U};
    rc |= open_analog_replay(rate78k, "dsdneo_analog_open_78k", 0, &r);
    rc |= expect_int("78125 Hz default start", r.start_rc, 0);
    rc |= expect_int("78125 Hz analog family published", r.family, 1);
    rc |= expect_int("78125 Hz width-driven filter", r.lpf_on, 1);
    rc |= expect_int("78125 Hz default width", r.width_hz, 16000);

    /* An explicit width the delivered rate cannot realize fails the start, with the validator's text. */
    g_errors[0] = '\0';
    rc |= open_analog_replay(rate16k, "dsdneo_analog_open_refused", 16000, &r);
    rc |= expect_int("explicit 16 kHz at 16000 Hz refused", r.start_rc != 0, 1);
    rc |= expect_int("refusal carries the validator text",
                     std::strstr(g_errors, "NFM bandwidth 16 kHz does not fit the 16 kHz DSP rate") != NULL, 1);

    /* 1536000 / 32 / 3 = 16000 Hz after a post-demod decimation of 3: the channel filter runs at 48 kHz, ahead of the
     * decimator, and is designed there (issue #806). Before, it was designed for 16 kHz and ran three times wider, so
     * every explicit width was refused on such a capture and the default published 39.6 kHz. */
    const ReplayRate post3 = {1536000U, 32U, 3U, 16000U};
    g_errors[0] = '\0';
    rc |= open_analog_replay(post3, "dsdneo_analog_open_post3", 12500, &r);
    rc |= expect_int("explicit width with post_downsample 3 starts", r.start_rc, 0);
    rc |= expect_int("explicit width with post_downsample 3 runs its filter", r.lpf_on, 1);
    rc |= expect_int("explicit width with post_downsample 3 is the width it filters", r.width_hz, 12500);
    g_errors[0] = '\0';
    rc |= open_analog_replay(post3, "dsdneo_analog_open_post3_default", 0, &r);
    rc |= expect_int("default with post_downsample 3 still starts", r.start_rc, 0);
    rc |= expect_int("default with post_downsample 3 is the analog family", r.family, 1);
    rc |= expect_int("default with post_downsample 3 runs the 16 kHz design", r.lpf_on, 1);
    rc |= expect_int("default with post_downsample 3 publishes the width it filters", r.width_hz, 16000);
    /* 768000 / 32 / 3 = 8000 Hz after the decimator, 24 kHz ahead of it: 25 kHz does not fit there. */
    const ReplayRate post3_24k = {768000U, 32U, 3U, 8000U};
    g_errors[0] = '\0';
    rc |= open_analog_replay(post3_24k, "dsdneo_analog_open_post3_refused", 25000, &r);
    rc |= expect_int("25 kHz with post_downsample 3 at 24 kHz refused", r.start_rc != 0, 1);
    rc |= expect_int("refusal names the complex rate",
                     std::strstr(g_errors, "NFM bandwidth 25 kHz does not fit the 24 kHz DSP rate") != NULL, 1);

    rc |= test_forced_rate_monitor_audio_is_resampled_once();
    rc |= test_fa_start_switches_to_digital_through_the_stream();
    rc |= test_fz_start_keeps_the_encoder_front_end();
    rc |= test_repeated_symbol_profile_moves_no_change_number();
    rc |= test_repeated_symbol_profile_on_resampled_output();
    rc |= remove_fixture_dirs();

    if (rc == 0) {
        std::printf("IO_RTL_ANALOG_OPEN: OK\n");
    } else {
        DSD_FPRINTF(stderr, "logged errors:\n%s\n", g_errors);
    }
    return rc;
}
