// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/dsp/demod_state.h>
#include <dsd-neo/io/iq_types.h>
#include <dsd-neo/io/rtl_device.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/rtl_stream_io_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <errno.h>
#include <memory>
#include <vector>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "rtl_stream_test_support.h"
#include "test_env.h"

#if defined(DSD_NEO_TEST_SLEEP_WRAP)
/* A Windows-like timer tick: with it set, every dsd_sleep_ms() lasts at least that long, as Sleep(1) lasts a whole
   tick (about 15.6 ms) at Windows' default timer resolution. A wait that counts sleeps instead of real time then runs
   many times its bound. */
static std::atomic<unsigned int> g_sleep_tick_ms{0U};

// GNU ld --wrap requires external linkage and the reserved symbol name.
// NOLINTBEGIN(bugprone-reserved-identifier, misc-use-internal-linkage)
extern "C" void __real_dsd_sleep_ms(unsigned int ms);
extern "C" void __wrap_dsd_sleep_ms(unsigned int ms);

void
__wrap_dsd_sleep_ms(unsigned int ms) {
    const unsigned int tick = g_sleep_tick_ms.load(std::memory_order_relaxed);
    __real_dsd_sleep_ms(ms < tick ? tick : ms);
}

// NOLINTEND(bugprone-reserved-identifier, misc-use-internal-linkage)
#endif

/* NaN and infinity built from their bit patterns: the global fast-math option warns on NAN and INFINITY, and these
 * cases check that the stream's own guards reject the values whatever the build mode. */
static double
nonfinite_double(uint64_t bits) {
    double value = 0.0;
    DSD_MEMCPY(&value, &bits, sizeof value);
    return value;
}

static const uint64_t kQuietNanBits = 0x7ff8000000000000ULL;
static const uint64_t kPosInfBits = 0x7ff0000000000000ULL;
static const uint64_t kNegInfBits = 0xfff0000000000000ULL;

extern "C" uint64_t rtl_device_test_coalesce_capture_mute_duration(uint64_t* pending_bytes, uint64_t duration_bytes,
                                                                   size_t alignment);
extern "C" int rtl_device_test_complete_fragmented_capture_discard(int byte_count, unsigned int partial_byte_count);
extern "C" void rtl_device_test_end_capture_reconfigure_with_odd_carry(int* out_hold, int* out_mute,
                                                                       int* out_mute_byte_phase);
extern "C" int rtl_device_test_begin_capture_reconfigure_without_writer(int* out_hold);
extern "C" int rtl_device_test_usb_reconfigure_discards_samples(size_t input_bytes, size_t* out_ring_used);
extern "C" void rtl_device_test_replay_dispatch_reset_event_state(int* phase, int* have_carry, uint8_t* carry_byte);
extern "C" int rtl_device_test_replay_event_boundary_drained(size_t ring_used, uint64_t submitted_gen,
                                                             uint64_t consumed_gen);
extern "C" int rtl_device_test_usb_apply_retry(int verify_enabled, int attempts, int apply_success_after,
                                               int verify_success_after, int* out_apply_calls, int* out_verify_calls,
                                               int* out_used_attempts);
extern "C" int rtl_device_test_usb_sample_rate_readback(uint32_t requested_rate, uint32_t actual_rate,
                                                        uint32_t* out_actual_rate);
extern "C" int rtl_device_test_u8_odd_carry_bridge(size_t* out_used, int* out_phase, int* out_carry_valid,
                                                   uint8_t* out_carry_byte, int* out_first_status,
                                                   int* out_second_status);
extern "C" int rtl_device_test_u8_full_ring_drop(size_t* out_used, uint64_t* out_drops, uint64_t* out_full_events,
                                                 int* out_phase, int* out_status, size_t* out_gaps,
                                                 uint64_t* out_gap_at);
extern "C" int rtl_device_test_u8_generation_stale_drop(uint64_t* out_drops, int* out_phase, int* out_dev_carry_valid,
                                                        int* out_local_carry_valid, int* out_status);
extern "C" int rtl_device_test_u8_moment_accounting(dsd_input_level_cu8_moments* out, size_t out_count);
extern "C" int rtl_device_test_replay_input_level_snapshot(int format, int backend, const char* capture_stage,
                                                           size_t raw_bytes, size_t scratch_cap_f32, int* out_rc,
                                                           int* out_source, uint64_t* out_count);

// Mirrors the internal RTL replay-conversion test hook request layout.
// NOLINTNEXTLINE(misc-use-internal-linkage)
struct rtl_device_test_replay_convert_block_request {
    int format;
    const char* capture_stage;
    int fs4_shift_enabled;
    int historical_cu8_two_pass;
    const uint8_t* raw_block;
    size_t raw_bytes;
    size_t out_cap_f32;
    int start_phase;
    int start_have_carry;
    uint8_t start_carry_byte;
};

extern "C" int rtl_device_test_replay_convert_block(const rtl_device_test_replay_convert_block_request* request,
                                                    float* out_f32, size_t out_f32_count, int* out_phase,
                                                    int* out_have_carry, uint8_t* out_carry_byte);
extern "C" int rtl_device_test_public_capture_policy(int* out_formats, size_t out_formats_len, uint32_t* out_counts,
                                                     size_t out_counts_len);
extern "C" int rtl_device_test_misc_string_helpers(char* tuner_labels, size_t tuner_labels_size, char* reason_small,
                                                   size_t reason_small_size, char* reason_null, size_t reason_null_size,
                                                   char* trimmed, size_t trimmed_size, size_t* rounded_pages,
                                                   size_t rounded_pages_len);
extern "C" int rtl_device_test_tcp_policy_helpers(size_t* bufsz_out, size_t bufsz_count, int* waitall_out,
                                                  size_t waitall_count, uint64_t* delta_out, size_t delta_count,
                                                  int* agc_out);

static int
expect_int_eq(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s got=%d want=%d\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_size_eq(const char* label, size_t got, size_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s got=%zu want=%zu\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u64_eq(const char* label, uint64_t got, uint64_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s got=%llu want=%llu\n", label, (unsigned long long)got, (unsigned long long)want);
        return 1;
    }
    return 0;
}

static int
expect_cu8_moments(const char* label, const dsd_input_level_cu8_moments* got, const uint8_t* raw, size_t raw_count) {
    dsd_input_level_cu8_moments want;
    dsd_input_level_cu8_moments_reset(&want);
    if (!got || dsd_input_level_cu8_moments_accumulate(&want, raw, raw_count) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s invalid test input\n", label);
        return 1;
    }
    if (got->count != want.count || got->sum != want.sum || got->sum_sq != want.sum_sq || got->clipped != want.clipped
        || got->min_sample != want.min_sample || got->max_sample != want.max_sample) {
        DSD_FPRINTF(stderr, "FAIL: %s got={%llu,%llu,%llu,%llu,%u,%u} want={%llu,%llu,%llu,%llu,%u,%u}\n", label,
                    (unsigned long long)got->count, (unsigned long long)got->sum, (unsigned long long)got->sum_sq,
                    (unsigned long long)got->clipped, (unsigned int)got->min_sample, (unsigned int)got->max_sample,
                    (unsigned long long)want.count, (unsigned long long)want.sum, (unsigned long long)want.sum_sq,
                    (unsigned long long)want.clipped, (unsigned int)want.min_sample, (unsigned int)want.max_sample);
        return 1;
    }
    return 0;
}

namespace {
struct TaggedTuneCompletionState {
    int calls;
    uint64_t request_id;
    rtl_stream_tune_result result;
};

void
tagged_tune_completion(uint64_t request_id, rtl_stream_tune_result result, void* user_data) {
    auto* state = static_cast<TaggedTuneCompletionState*>(user_data);
    state->calls++;
    state->request_id = request_id;
    state->result = result;
}
} // namespace

static int
call_replay_convert_block(int format, const char* capture_stage, int fs4_shift_enabled, int historical_cu8_two_pass,
                          const uint8_t* raw_block, size_t raw_bytes, size_t out_cap_f32, int start_phase,
                          int start_have_carry, uint8_t start_carry_byte, float* out_f32, size_t out_f32_count,
                          int* out_phase, int* out_have_carry, uint8_t* out_carry_byte) {
    rtl_device_test_replay_convert_block_request request{
        format,    capture_stage, fs4_shift_enabled, historical_cu8_two_pass, raw_block,
        raw_bytes, out_cap_f32,   start_phase,       start_have_carry,        start_carry_byte};
    return rtl_device_test_replay_convert_block(&request, out_f32, out_f32_count, out_phase, out_have_carry,
                                                out_carry_byte);
}

static int
expect_generation_eq(const char* label, uint32_t before, uint32_t after) {
    if (before != after) {
        DSD_FPRINTF(stderr, "FAIL: %s before=%u after=%u\n", label, before, after);
        return 1;
    }
    return 0;
}

static int
expect_generation_changed(const char* label, uint32_t before, uint32_t after) {
    if (before == after) {
        DSD_FPRINTF(stderr, "FAIL: %s before=%u after=%u\n", label, before, after);
        return 1;
    }
    return 0;
}

static int
expect_double_near(const char* label, double got, double want, double tolerance) {
    if (std::fabs(got - want) > tolerance) {
        DSD_FPRINTF(stderr, "FAIL: %s got=%.9f want=%.9f tolerance=%.9f\n", label, got, want, tolerance);
        return 1;
    }
    return 0;
}

/* A reset puts the monitor state back to exact start values (0, or 1 for the squelch envelope), so the tolerance
 * only has to separate them from the stale values seeded before the retune, each at least 0.125 away. */
static const double kResetTolerance = 1e-12;

static_assert(sizeof(float) == sizeof(uint32_t), "float bit patterns are compared as uint32_t");

static uint32_t
float_bits(float v) {
    uint32_t bits = 0U;
    DSD_MEMCPY(&bits, &v, sizeof bits);
    return bits;
}

/* Bit identity, not closeness: an unchanged rate must leave a coefficient exactly as it was (the default path stays
 * bit-identical), which a tolerance would not prove. Compares the bit patterns, as DSP_CHANNEL_FILTERS does for taps. */
static int
expect_float_bits_equal(const char* label, float got, float want) {
    if (float_bits(got) != float_bits(want)) {
        DSD_FPRINTF(stderr, "FAIL: %s got=%.9g (0x%08x) want=%.9g (0x%08x)\n", label, (double)got,
                    (unsigned)float_bits(got), (double)want, (unsigned)float_bits(want));
        return 1;
    }
    return 0;
}

/* The one-pole coefficients stream open derives from the output rate. */
static double
expected_deemph_alpha(int rate_hz, double tau_s) {
    const double a = std::exp(-1.0 / ((double)rate_hz * tau_s));
    int q15 = (int)std::lrint((1.0 - a) * 32768.0);
    q15 = q15 < 1 ? 1 : (q15 > 32767 ? 32767 : q15);
    return (double)q15 / 32768.0;
}

static double
expected_audio_lpf_alpha(int rate_hz, int cutoff_hz) {
    return 1.0 - std::exp(-2.0 * 3.14159265358979323846 * (double)cutoff_hz / (double)rate_hz);
}

/*
 * A retune on the analog monitor starts from clean filter state: de-emphasis,
 * DC, audio-LPF and squelch-envelope state, the channel/half-band/resampler
 * histories and a replay's post-demod decimator all return to their fresh-open
 * values (the decimator through dsd_demod_reset_filter_state()), and the rate-dependent
 * coefficients follow the output rate the device actually settled on.
 */
static int
test_audio_monitor_retune_reset(void) {
    int failed = 0;
    rtl_stream_test_audio_reset_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq("audio monitor retune hook", rtl_stream_test_audio_monitor_retune(48000, 78125, 0, &r), 0);
    failed |= expect_double_near("deemph state reset", r.deemph_avg, 0.0, kResetTolerance);
    failed |= expect_double_near("dc state reset", r.dc_avg, 0.0, kResetTolerance);
    failed |= expect_double_near("audio LPF state reset", r.audio_lpf_state, 0.0, kResetTolerance);
    failed |= expect_double_near("squelch envelope reopened", r.squelch_env, 1.0, kResetTolerance);
    failed |= expect_int_eq("channel LPF history cleared", r.channel_hist_cleared, 1);
    failed |= expect_int_eq("half-band history cleared", r.hb_hist_cleared, 1);
    failed |= expect_int_eq("resampler history cleared", r.resamp_hist_cleared, 1);
    failed |= expect_int_eq("post-demod decimator cleared", r.post_decim_cleared, 1);
    failed |=
        expect_double_near("deemph seeded for 48 kHz", r.deemph_a_before, expected_deemph_alpha(48000, 75e-6), 1e-9);
    failed |= expect_double_near("deemph follows the forced 78125 Hz rate", r.deemph_a_after,
                                 expected_deemph_alpha(78125, 75e-6), 1e-9);
    failed |= expect_double_near("audio LPF seeded for 48 kHz", r.audio_lpf_alpha_before,
                                 expected_audio_lpf_alpha(48000, 3000), 1e-6);
    failed |= expect_double_near("audio LPF follows the forced rate", r.audio_lpf_alpha_after,
                                 expected_audio_lpf_alpha(78125, 3000), 1e-6);

    /* An unchanged rate keeps the coefficients exactly (the default path stays bit-identical). At 24 kHz the
     * monitor resamples to 48 kHz with the same ratio before and after, so its history is only clean if the
     * retune reset it. */
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq("same-rate retune hook", rtl_stream_test_audio_monitor_retune(24000, 24000, 0, &r), 0);
    failed |= expect_float_bits_equal("same-rate deemph unchanged", r.deemph_a_after, r.deemph_a_before);
    failed |=
        expect_float_bits_equal("same-rate audio LPF unchanged", r.audio_lpf_alpha_after, r.audio_lpf_alpha_before);
    failed |= expect_int_eq("same-ratio resampler history cleared", r.resamp_hist_cleared, 1);
    failed |= expect_int_eq("same-rate post-demod decimator cleared", r.post_decim_cleared, 1);
    failed |= expect_double_near("same-rate deemph state reset", r.deemph_avg, 0.0, kResetTolerance);
    failed |= expect_double_near("same-rate squelch envelope reopened", r.squelch_env, 1.0, kResetTolerance);
    return failed;
}

/*
 * A retune while AM runs (issue #524) resets what a retune resets for FM and also puts the AM detector's carrier
 * estimate back to cold, so the new channel warm-starts from its own level; the detector stays AM with no de-emphasis,
 * the AM width stays in force at the rate the device settled on, and a width that rate cannot realize is refused as
 * an NFM one is.
 */
static int
test_am_monitor_retune(void) {
    int failed = 0;
    rtl_stream_test_audio_reset_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq("AM retune hook",
                            rtl_stream_test_audio_monitor_retune_kind(DSD_ANALOG_DEMOD_AM, 48000, 24000, 0, &r), 0);
    failed |= expect_int_eq("AM retune accepted", r.retune_refused, 0);
    failed |= expect_double_near("AM carrier estimate cold after the retune", r.am_carrier, 0.0, kResetTolerance);
    failed |= expect_double_near("AM retune deemph state reset", r.deemph_avg, 0.0, kResetTolerance);
    failed |= expect_double_near("AM retune dc state reset", r.dc_avg, 0.0, kResetTolerance);
    failed |= expect_double_near("AM retune squelch envelope reopened", r.squelch_env, 1.0, kResetTolerance);
    failed |= expect_int_eq("AM retune channel history cleared", r.channel_hist_cleared, 1);
    failed |= expect_int_eq("AM retune half-band history cleared", r.hb_hist_cleared, 1);
    failed |= expect_int_eq("AM retune post-demod decimator cleared", r.post_decim_cleared, 1);
    failed |= expect_int_eq("AM retune keeps the AM detector", r.demod_is_am, 1);
    failed |= expect_int_eq("AM retune keeps the AM kind", r.analog_kind, DSD_ANALOG_DEMOD_AM);
    failed |= expect_int_eq("AM retune keeps de-emphasis off", r.deemph_after, 0);
    failed |= expect_int_eq("AM retune keeps the AM default width", r.channel_lpf_width_after,
                            DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    failed |=
        expect_int_eq("AM retune publishes the AM width", r.published_width_after, DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    failed |= expect_int_eq("AM retune keeps the channel filter", r.published_lpf_on_after, 1);

    /* 20 kHz runs at 48 kHz but not at 16 kHz (13.2 kHz at most): the retune is refused and the centre kept. */
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq("AM 20 kHz retune hook",
                            rtl_stream_test_audio_monitor_retune_kind(DSD_ANALOG_DEMOD_AM, 48000, 16000, 20000, &r), 0);
    failed |= expect_int_eq("AM 20 kHz retune onto 16 kHz refused", r.retune_refused, 1);
    failed |= expect_int_eq("AM 20 kHz retune keeps the centre", (int)r.center_after, (int)r.center_before);
    failed |= expect_int_eq("AM 20 kHz retune keeps its width", r.channel_lpf_width_after, 20000);
    failed |= expect_int_eq("AM 20 kHz retune stays AM", r.demod_is_am, 1);
    return failed;
}

/* Last error the stream logged, for the refusal text of a width a new rate cannot realize. */
static char g_last_error[512];

static void
capture_error_log(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (level == LOG_LEVEL_ERROR && text) {
        DSD_SNPRINTF(g_last_error, sizeof g_last_error, "%s", text);
    }
}

/*
 * A retune the device settles on another demod rate resolves the analog channel for that rate: the unset default
 * moves between the 16 kHz design and the legacy WIDE design, published as DSP-limited where the rate cannot fit
 * 16 kHz. An explicit width the new rate cannot realize is never run there without its channel filter: the retune is
 * refused with the validator's text, the capture goes back to the rate the width runs at, and the stream stays on the
 * centre it had, with that width still designed and published as filtered.
 */
static int
test_audio_monitor_retune_resolves_channel(void) {
    int failed = 0;
    rtl_stream_test_audio_reset_result r;

    DSD_MEMSET(&r, 0, sizeof r);
    g_last_error[0] = '\0';
    failed |= expect_int_eq("default 48k -> 16k hook", rtl_stream_test_audio_monitor_retune(48000, 16000, 0, &r), 0);
    failed |= expect_int_eq("default retune lands", r.retune_refused, 0);
    failed |= expect_int_eq("default retune lands on its target", (int)(r.center_after == r.retune_target_hz), 1);
    failed |= expect_int_eq("default retune runs at 16 kHz", r.rate_out_after, 16000);
    failed |= expect_int_eq("default designs 16 kHz at 48 kHz", r.channel_lpf_width_before, 16000);
    failed |= expect_int_eq("default falls back to legacy WIDE at 16 kHz", r.channel_lpf_width_after, 0);
    failed |= expect_int_eq("legacy WIDE keeps the filter on", r.channel_lpf_enable_after, 1);
    failed |= expect_int_eq("legacy WIDE published as DSP-limited", r.published_lpf_on_after, 0);
    failed |= expect_int_eq("legacy WIDE publishes the width 16 kHz fits", r.published_width_after, 13200);
    failed |= expect_int_eq("default retune logs nothing", g_last_error[0] == '\0', 1);

    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq("default 48k -> 78125 hook", rtl_stream_test_audio_monitor_retune(48000, 78125, 0, &r), 0);
    failed |= expect_int_eq("default keeps 16 kHz at a forced 78125 Hz", r.channel_lpf_width_after, 16000);
    failed |= expect_int_eq("16 kHz at 78125 Hz is the width-driven filter", r.published_lpf_on_after, 1);
    failed |= expect_int_eq("16 kHz at 78125 Hz published", r.published_width_after, 16000);

    /* Past the 288-tap capacity (~102.7 kHz) the default takes the legacy WIDE plan again, which there is the 63-tap
     * fallback prototype: cut at a third of the rate, its passband at 128 kHz is 2 x (42667 - 3417) Hz, not the whole
     * 128 kHz DSP span an unfiltered channel would have. */
    DSD_MEMSET(&r, 0, sizeof r);
    failed |=
        expect_int_eq("default 48k -> 128000 hook", rtl_stream_test_audio_monitor_retune(48000, 128000, 0, &r), 0);
    failed |= expect_int_eq("default takes the legacy WIDE plan past the tap capacity", r.channel_lpf_width_after, 0);
    failed |= expect_int_eq("legacy WIDE keeps the filter on at 128000 Hz", r.channel_lpf_enable_after, 1);
    failed |= expect_int_eq("fallback prototype published as DSP-limited", r.published_lpf_on_after, 0);
    failed |= expect_int_eq("fallback prototype publishes the width it passes", r.published_width_after, 78499);

    DSD_MEMSET(&r, 0, sizeof r);
    g_last_error[0] = '\0';
    failed |=
        expect_int_eq("explicit 48k -> 16k hook", rtl_stream_test_audio_monitor_retune(48000, 16000, 16000, &r), 0);
    failed |= expect_int_eq("explicit width designed at 48 kHz", r.channel_lpf_width_before, 16000);
    failed |= expect_int_eq("retune the explicit width does not fit is refused", r.retune_refused, 1);
    failed |= expect_int_eq("refused retune stays on the centre it had", (int)(r.center_after == r.center_before), 1);
    failed |= expect_int_eq("refused retune did not reach its target", (int)(r.center_after != r.retune_target_hz), 1);
    failed |= expect_int_eq("refused retune puts the 48 kHz rate back", r.rate_out_after, 48000);
    failed |= expect_int_eq("explicit width still designed", r.channel_lpf_width_after, 16000);
    failed |= expect_int_eq("explicit width keeps its filter on", r.channel_lpf_enable_after, 1);
    failed |= expect_int_eq("explicit width still published as filtered", r.published_lpf_on_after, 1);
    failed |= expect_int_eq("explicit width still published", r.published_width_after, 16000);
    failed |=
        expect_double_near("refused retune keeps the 48 kHz de-emphasis", r.deemph_a_after, r.deemph_a_before, 1e-9);
    failed |=
        expect_int_eq("refusal logged with the validator text",
                      std::strstr(g_last_error, "NFM bandwidth 16 kHz does not fit the 16 kHz DSP rate") != NULL, 1);
    failed |= expect_int_eq("refusal says the retune is refused",
                            std::strstr(g_last_error, "is refused; the front end stays on") != NULL, 1);
    if (failed != 0) {
        DSD_FPRINTF(stderr, "  logged: \"%s\"\n", g_last_error);
    }

    /* A width the new rate still fits lands with the retune, on the new rate. */
    DSD_MEMSET(&r, 0, sizeof r);
    g_last_error[0] = '\0';
    failed |=
        expect_int_eq("explicit 48k -> 24k hook", rtl_stream_test_audio_monitor_retune(48000, 24000, 12500, &r), 0);
    failed |= expect_int_eq("a width 24 kHz fits lands", r.retune_refused, 0);
    failed |= expect_int_eq("a width 24 kHz fits reaches its target", (int)(r.center_after == r.retune_target_hz), 1);
    failed |= expect_int_eq("a width 24 kHz fits runs at 24 kHz", r.rate_out_after, 24000);
    failed |= expect_int_eq("a width 24 kHz fits stays designed", r.channel_lpf_width_after, 12500);
    failed |= expect_int_eq("a width 24 kHz fits published as filtered", r.published_lpf_on_after, 1);
    failed |= expect_int_eq("a width 24 kHz fits logs nothing", g_last_error[0] == '\0', 1);

    /* An unchanged rate does not re-log or re-resolve anything. */
    DSD_MEMSET(&r, 0, sizeof r);
    g_last_error[0] = '\0';
    failed |=
        expect_int_eq("explicit same-rate hook", rtl_stream_test_audio_monitor_retune(48000, 48000, 12500, &r), 0);
    failed |= expect_int_eq("same-rate retune lands", r.retune_refused, 0);
    failed |= expect_int_eq("same-rate explicit width kept", r.channel_lpf_width_after, 12500);
    failed |= expect_int_eq("same-rate retune logs nothing", g_last_error[0] == '\0', 1);
    return failed;
}

/*
 * A retune profile for the target decides the analog channel the retune lands on, so the running monitor's explicit
 * width is held to the new rate only where the profile leaves the monitor as it is: a switch to the digital family, or
 * to an analog width the new rate fits, lands with the retune; an analog width that does not fit is refused on its own
 * and leaves the monitor's width, which the new rate does not fit either, so the retune is refused.
 */
static int
test_audio_monitor_retune_profile_decides(void) {
    int failed = 0;
    rtl_stream_test_retune_profile_landing_result r;

    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq(
        "digital profile hook",
        rtl_stream_test_audio_monitor_retune_with_profile(48000, 16000, 16000, DSD_RX_FAMILY_DIGITAL, 0, &r), 0);
    failed |= expect_int_eq("a switch to digital lands", r.retune_refused, 0);
    failed |= expect_int_eq("a switch to digital runs at the new rate", r.rate_out_after, 16000);
    failed |= expect_int_eq("a switch to digital leaves the analog family", r.analog_family_after, 0);

    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq(
        "fitting analog profile hook",
        rtl_stream_test_audio_monitor_retune_with_profile(48000, 16000, 16000, DSD_RX_FAMILY_ANALOG, 12500, &r), 0);
    failed |= expect_int_eq("an analog width the new rate fits lands", r.retune_refused, 0);
    failed |= expect_int_eq("that width runs at the new rate", r.rate_out_after, 16000);
    failed |= expect_int_eq("on the monitor", r.monitor_after, 1);
    failed |= expect_int_eq("with the profile's width", r.channel_lpf_width_after, 12500);

    DSD_MEMSET(&r, 0, sizeof r);
    g_last_error[0] = '\0';
    failed |= expect_int_eq(
        "unfitting analog profile hook",
        rtl_stream_test_audio_monitor_retune_with_profile(48000, 16000, 16000, DSD_RX_FAMILY_ANALOG, 25000, &r), 0);
    failed |= expect_int_eq("an analog width the new rate does not fit is refused", r.retune_refused, 1);
    failed |= expect_int_eq("the 48 kHz rate is put back", r.rate_out_after, 48000);
    failed |= expect_int_eq("the monitor keeps running", r.monitor_after, 1);
    failed |= expect_int_eq("with its own width", r.channel_lpf_width_after, 16000);
    failed |=
        expect_int_eq("the refusal names the monitor's width",
                      std::strstr(g_last_error, "NFM bandwidth 16 kHz does not fit the 16 kHz DSP rate") != NULL, 1);
    failed |= expect_int_eq("a retune refused whole refuses no profile of its own", r.profile_refused, 0);

    /* A width the new rate does not fit over a monitor width it does (48 kHz to 24 kHz, a 25 kHz row after a 12.5 kHz
       one): the retune lands with the monitor as it was, and the refusal of its own profile is reported, so the
       retune fails and a scanner does not commit the row it asked for (issue #526). */
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq(
        "profile refused where it lands hook",
        rtl_stream_test_audio_monitor_retune_with_profile(48000, 24000, 12500, DSD_RX_FAMILY_ANALOG, 25000, &r), 0);
    failed |= expect_int_eq("the landing check passes the monitor's width", r.retune_refused, 0);
    failed |= expect_int_eq("the retune's own profile is refused", r.profile_refused, 1);
    failed |= expect_int_eq("at the rate it landed on", r.rate_out_after, 24000);
    failed |= expect_int_eq("the monitor keeps its width", r.channel_lpf_width_after, 12500);

    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq(
        "profile landing hook",
        rtl_stream_test_audio_monitor_retune_with_profile(48000, 24000, 12500, DSD_RX_FAMILY_ANALOG, 16000, &r), 0);
    failed |= expect_int_eq("a profile the rate fits is no refusal", r.profile_refused, 0);
    failed |= expect_int_eq("and runs its width", r.channel_lpf_width_after, 16000);
    return failed;
}

/*
 * A refused retune puts the capture back, but a device can still report another rate once it is reprogrammed. With no
 * receive profile left that runs the explicit width, the stream stops, as a start at that rate fails: the stop is
 * logged with the validator's text and reported as a configuration failure of the input, never run without the
 * channel filter the width asked for.
 */
static int
test_audio_monitor_rate_not_restored_stops(void) {
    int failed = 0;
    rtl_stream_test_rate_not_restored_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    g_last_error[0] = '\0';
    failed |= expect_int_eq("rate not restored hook",
                            rtl_stream_test_audio_monitor_rate_not_restored(48000, 16000, 16000, &r), 0);
    failed |= expect_int_eq("the retune was refused first", r.retune_refused, 1);
    failed |= expect_int_eq("the stream is stopped", r.exit_requested, 1);
    failed |= expect_int_eq("reported as a configuration failure", r.input_failure_kind,
                            (int)DSD_INPUT_FAILURE_CONFIGURATION);
    failed |=
        expect_int_eq("stop logged with the validator text",
                      std::strstr(g_last_error, "NFM bandwidth 16 kHz does not fit the 16 kHz DSP rate") != NULL, 1);
    failed |= expect_int_eq("stop says the stream stops", std::strstr(g_last_error, "the stream stops") != NULL, 1);
    failed |= expect_int_eq("exit request cleared again", (int)dsd_exitflag_load(), 0);
    if (failed != 0) {
        DSD_FPRINTF(stderr, "  logged: \"%s\"\n", g_last_error);
    }
    return failed;
}

/* One refused retune whose device answers the capture put back with @p frequency_rc and @p rate_rc. */
static int
expect_refused_restore(const char* label, int frequency_rc, int rate_rc, int want_stop, int want_code) {
    int failed = 0;
    char what[160];
    rtl_stream_test_restore_failure_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    g_last_error[0] = '\0';
    DSD_SNPRINTF(what, sizeof what, "%s: hook", label);
    failed |= expect_int_eq(
        what, rtl_stream_test_audio_monitor_restore_failure(48000, 16000, 16000, frequency_rc, rate_rc, &r), 0);
    DSD_SNPRINTF(what, sizeof what, "%s: the retune was refused", label);
    failed |= expect_int_eq(what, r.retune_refused, 1);
    DSD_SNPRINTF(what, sizeof what, "%s: the device was asked for the capture it ran", label);
    failed |= expect_int_eq(what, r.program_calls, 1);
    DSD_SNPRINTF(what, sizeof what, "%s: capture frequency put back", label);
    failed |= expect_int_eq(what, r.program_freq_hz == r.capture_freq_before_hz, 1);
    if (frequency_rc == -ECANCELED) {
        /* The stop refused the frequency: the restore writes nothing after it. */
        DSD_SNPRINTF(what, sizeof what, "%s: no rate written after the cancelled frequency", label);
        failed |= expect_int_eq(what, (int)r.program_rate_hz, 0);
    } else {
        DSD_SNPRINTF(what, sizeof what, "%s: capture rate put back", label);
        failed |= expect_int_eq(what, r.program_rate_hz == r.capture_rate_before_hz && r.program_rate_hz > 0U, 1);
    }
    DSD_SNPRINTF(what, sizeof what, "%s: the rate the width runs at is back", label);
    failed |= expect_int_eq(what, r.rate_out_after, 48000);
    DSD_SNPRINTF(what, sizeof what, "%s: stream stop", label);
    failed |= expect_int_eq(what, r.exit_requested, want_stop);
    DSD_SNPRINTF(what, sizeof what, "%s: input failure", label);
    failed |= expect_int_eq(what, r.input_failure_kind,
                            want_stop ? (int)DSD_INPUT_FAILURE_DEVICE : (int)DSD_INPUT_FAILURE_NONE);
    DSD_SNPRINTF(what, sizeof what, "%s: device return code reported", label);
    failed |= expect_int_eq(what, r.input_failure_code, want_code);
    if (want_stop) {
        DSD_SNPRINTF(what, sizeof what, "%s: stop logged", label);
        failed |= expect_int_eq(what,
                                std::strstr(g_last_error, "could not be put back") != NULL
                                    && std::strstr(g_last_error, "the stream stops") != NULL,
                                1);
    }
    DSD_SNPRINTF(what, sizeof what, "%s: exit request cleared again", label);
    failed |= expect_int_eq(what, (int)dsd_exitflag_load(), 0);
    if (failed != 0) {
        DSD_FPRINTF(stderr, "  logged: \"%s\"\n", g_last_error);
    }
    return failed;
}

/*
 * A refused retune has already programmed the device for the retune's capture, so it has to program the capture it
 * ran back. When the device refuses either call, it may still be on the retune's capture while the stream finalizes on
 * the centre and rate it kept, and nothing then holds the monitor's width to what the device delivers: the stream
 * stops, logged and reported as a device failure of the input with the device's return code. A device that takes both
 * back keeps the stream running on the capture it had. A restore the session's stop cancels, whatever failed before
 * it, ends as the stop's: no stream stop and no device failure.
 */
static int
test_audio_monitor_refused_restore_failure_stops(void) {
    int failed = 0;
    failed |= expect_refused_restore("device takes the capture back", 0, 0, 0, 0);
    failed |= expect_refused_restore("device refuses the frequency", -5, 0, 1, -5);
    failed |= expect_refused_restore("device refuses the rate", 0, -7, 1, -7);
    failed |= expect_refused_restore("device refuses both", -5, -7, 1, -5);
    /* #963 D3: a user Stop that latched during the restore wins over a step that failed before it: no device failure. */
    failed |= expect_refused_restore("the frequency fails, then the stop refuses the rate", -5, -ECANCELED, 0, 0);
    failed |= expect_refused_restore("the stop refuses the frequency", -ECANCELED, 0, 0, 0);
    return failed;
}

/*
 * A retune refused for the monitor's explicit width fails, whatever centre it finalized on. A retune whose target is
 * the centre the stream already runs on (or one made before any centre was applied, which the refusal keeps as the
 * target) finalizes on that very centre without its profile, and must not complete as tuned.
 */
static int
test_audio_monitor_refused_retune_completes_failed(void) {
    int failed = 0;
    rtl_stream_test_retune_completion_result r;
    const uint32_t running_hz = 460125000U;
    const uint32_t next_hz = 460150000U;

    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq(
        "same-centre refused retune hook",
        rtl_stream_test_audio_monitor_retune_completion(48000, 16000, 16000, running_hz, running_hz, &r), 0);
    failed |= expect_int_eq("same-centre retune refused", r.retune_refused, 1);
    failed |=
        expect_int_eq("same-centre refusal finalizes on the target centre", (int)(r.center_after == running_hz), 1);
    failed |= expect_int_eq("same-centre refusal completes failed", r.completion_result, RTL_STREAM_TUNE_FAILED);

    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq("no-centre refused retune hook",
                            rtl_stream_test_audio_monitor_retune_completion(48000, 16000, 16000, 0U, next_hz, &r), 0);
    failed |= expect_int_eq("no-centre retune refused", r.retune_refused, 1);
    failed |= expect_int_eq("no-centre refusal keeps the target centre", (int)(r.center_after == next_hz), 1);
    failed |= expect_int_eq("no-centre refusal completes failed", r.completion_result, RTL_STREAM_TUNE_FAILED);

    DSD_MEMSET(&r, 0, sizeof r);
    failed |=
        expect_int_eq("next-centre refused retune hook",
                      rtl_stream_test_audio_monitor_retune_completion(48000, 16000, 16000, running_hz, next_hz, &r), 0);
    failed |= expect_int_eq("next-centre retune refused", r.retune_refused, 1);
    failed |= expect_int_eq("next-centre refusal stays on the running centre", (int)(r.center_after == running_hz), 1);
    failed |= expect_int_eq("next-centre refusal completes failed", r.completion_result, RTL_STREAM_TUNE_FAILED);

    /* A same-centre retune the width still fits lands and completes as tuned. */
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq(
        "same-centre fitting retune hook",
        rtl_stream_test_audio_monitor_retune_completion(48000, 24000, 12500, running_hz, running_hz, &r), 0);
    failed |= expect_int_eq("same-centre fitting retune lands", r.retune_refused, 0);
    failed |= expect_int_eq("same-centre fitting retune completes ok", r.completion_result, RTL_STREAM_TUNE_OK);
    return failed;
}

/* The analog family, kind and width travel with a retune profile bound to its target frequency. */
static int
test_retune_profile_carries_analog_fields(void) {
    int failed = 0;
    rtl_stream_test_retune_analog_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq(
        "analog retune hook",
        rtl_stream_test_retune_analog_profile(853012500U, DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, 0, &r), 0);
    failed |= expect_int_eq("analog profile queued", r.queued_rc, 0);
    failed |= expect_int_eq("analog profile taken for its target", r.taken, 1);
    failed |= expect_int_eq("profile carries the family", r.profile_family, DSD_RX_FAMILY_ANALOG);
    failed |= expect_int_eq("profile carries the kind", r.profile_kind, DSD_ANALOG_DEMOD_FM);
    failed |= expect_int_eq("profile carries the width", r.profile_width_hz, 12500);
    failed |= expect_int_eq("profile bound to its target", (int)r.profile_target_hz, 853012500);
    failed |= expect_int_eq("retune applied the analog family", r.applied_family, 1);
    failed |= expect_int_eq("retune applied the kind", r.applied_kind, DSD_ANALOG_DEMOD_FM);
    failed |= expect_int_eq("retune applied the width", r.applied_width_hz, 12500);
    failed |= expect_int_eq("retune switched to monitor output", r.applied_output_kind, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_int_eq("explicit width enabled the filter", r.applied_lpf_enable, 1);
    failed |= expect_int_eq("profile for another target left alone", r.other_target_left_alone, 1);

    /* An AM row's retune profile (issue #524) lands on the AM detector at the AM default width. */
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq(
        "AM analog retune hook",
        rtl_stream_test_retune_analog_profile(853012500U, DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_AM, 0, 0, &r), 0);
    failed |= expect_int_eq("AM retune profile queued", r.queued_rc, 0);
    failed |= expect_int_eq("AM retune profile taken", r.taken, 1);
    failed |= expect_int_eq("AM retune profile carries the kind", r.profile_kind, DSD_ANALOG_DEMOD_AM);
    failed |= expect_int_eq("AM retune applied the kind", r.applied_kind, DSD_ANALOG_DEMOD_AM);
    failed |=
        expect_int_eq("AM retune applied the AM default width", r.applied_width_hz, DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    failed |= expect_int_eq("AM retune leaves the FM discriminator", r.applied_demod_is_fm, 0);

    /* A width outside the AM range is refused before it is queued. */
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq(
        "refused analog retune hook",
        rtl_stream_test_retune_analog_profile(853012500U, DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_AM, 25000, 0, &r), 0);
    failed |= expect_int_eq("out-of-range AM retune profile refused", r.queued_rc, -1);
    failed |= expect_int_eq("refused profile not queued", r.taken, 0);

    /* A symbol profile queued for the same target first (the documented combined shape) must not pull the analog
     * row back off the monitor: the analog family has no symbol clock, so none of it applies. */
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq(
        "combined analog retune hook",
        rtl_stream_test_retune_analog_profile(853012500U, DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, 1, &r), 0);
    failed |= expect_int_eq("combined profile queued", r.queued_rc, 0);
    failed |= expect_int_eq("combined profile taken", r.taken, 1);
    failed |= expect_int_eq("combined retune ends on the analog family", r.applied_family, 1);
    failed |=
        expect_int_eq("combined retune keeps monitor output", r.applied_output_kind, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_int_eq("combined retune leaves CQPSK off", r.applied_cqpsk_enable, 0);
    failed |= expect_int_eq("combined retune keeps the FM discriminator", r.applied_demod_is_fm, 1);
    failed |= expect_int_eq("combined retune keeps the width", r.applied_width_hz, 12500);

    /* A digital switch bound to the same target still applies its symbol profile after the family change. */
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq(
        "combined digital retune hook",
        rtl_stream_test_retune_analog_profile(853012500U, DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0, 1, &r), 0);
    failed |= expect_int_eq("combined digital profile taken", r.taken, 1);
    failed |= expect_int_eq("digital retune stays off the analog family", r.applied_family, 0);
    failed |= expect_int_eq("digital retune applies the CQPSK profile", r.applied_cqpsk_enable, 1);
    failed |= expect_int_eq("digital retune runs CQPSK output", r.applied_output_kind, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK);
    return failed;
}

/* A retune profile queued with no stream running is checked only against the kind and range rules. When it lands, the
 * demod rate is known: a width that rate cannot realize is refused there with the validator's text, once, and the
 * front end keeps its receive profile instead of running an analog channel with no filter. */
static int
test_retune_profile_width_checked_at_landing_rate(void) {
    int failed = 0;
    rtl_stream_test_retune_analog_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    g_last_error[0] = '\0';
    failed |= expect_int_eq("12 kHz retune hook",
                            rtl_stream_test_retune_analog_profile_at_rate(853012500U, 12000, DSD_RX_FAMILY_ANALOG,
                                                                          DSD_ANALOG_DEMOD_FM, 16000, 0, &r),
                            0);
    failed |= expect_int_eq("no-stream profile queued", r.queued_rc, 0);
    failed |= expect_int_eq("no-stream profile taken", r.taken, 1);
    failed |= expect_int_eq("unrealizable width keeps the digital family", r.applied_family, 0);
    failed |= expect_int_eq("unrealizable width keeps the digital output",
                            r.applied_output_kind != DSD_DEMOD_OUTPUT_AUDIO_MONITOR, 1);
    failed |= expect_int_eq("no analog width installed", r.applied_width_hz, 0);
    failed |=
        expect_int_eq("landing refusal carries the validator text",
                      std::strstr(g_last_error, "NFM bandwidth 16 kHz does not fit the 12 kHz DSP rate") != NULL, 1);

    /* A scanner revisiting the same target does not repeat the message. */
    g_last_error[0] = '\0';
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq("repeat 12 kHz retune hook",
                            rtl_stream_test_retune_analog_profile_at_rate(853012500U, 12000, DSD_RX_FAMILY_ANALOG,
                                                                          DSD_ANALOG_DEMOD_FM, 16000, 0, &r),
                            0);
    failed |= expect_int_eq("repeat refusal keeps the digital family", r.applied_family, 0);
    failed |= expect_int_eq("repeat refusal is not logged again", g_last_error[0] == '\0', 1);

    /* A width the rate fits lands as usual. */
    DSD_MEMSET(&r, 0, sizeof r);
    failed |= expect_int_eq("fitting 12 kHz retune hook",
                            rtl_stream_test_retune_analog_profile_at_rate(853012500U, 12000, DSD_RX_FAMILY_ANALOG,
                                                                          DSD_ANALOG_DEMOD_FM, 8000, 0, &r),
                            0);
    failed |= expect_int_eq("fitting width applies the analog family", r.applied_family, 1);
    failed |= expect_int_eq("fitting width reaches the filter", r.applied_width_hz, 8000);
    return failed;
}

static int
expect_landing(const char* stage, const rtl_stream_test_retune_landing* r, int family, int width_hz, int output_kind) {
    char label[160];
    int failed = 0;
    DSD_SNPRINTF(label, sizeof label, "%s: profile queued", stage);
    failed |= expect_int_eq(label, r->queued_rc, 0);
    DSD_SNPRINTF(label, sizeof label, "%s: profile taken", stage);
    failed |= expect_int_eq(label, r->taken, 1);
    DSD_SNPRINTF(label, sizeof label, "%s: family", stage);
    failed |= expect_int_eq(label, r->applied_family, family);
    DSD_SNPRINTF(label, sizeof label, "%s: output", stage);
    failed |= expect_int_eq(label, r->applied_output_kind, output_kind);
    if (width_hz > 0) {
        DSD_SNPRINTF(label, sizeof label, "%s: channel width", stage);
        failed |= expect_int_eq(label, r->applied_width_hz, width_hz);
    }
    return failed;
}

/* Scan rows retune one after another on one running stream (issue #526), and each lands the receive family and width
 * its own retune profile carries: an nfm row with its own width, a digital row after it (its symbol profile on the
 * digital family), and an nfm row at the default width. */
static int
test_retune_profiles_land_each_rows_family_and_width(void) {
    const rtl_stream_test_retune_step steps[] = {
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, 0, -1, -1, RTL_STREAM_TEST_QUEUED_NONE, 0},
        {DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0, 1, -1, -1, RTL_STREAM_TEST_QUEUED_NONE, 0},
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 0, 0, -1, -1, RTL_STREAM_TEST_QUEUED_NONE, 0},
    };
    rtl_stream_test_retune_landing r[3];
    DSD_MEMSET(r, 0, sizeof r);
    int failed = expect_int_eq("row sequence hook", rtl_stream_test_retune_profile_sequence(steps, 3U, r), 0);
    failed |= expect_landing("nfm row at 12.5 kHz", &r[0], 1, 12500, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_landing("digital row after it", &r[1], 0, 0, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK);
    failed |= expect_int_eq("digital row runs its CQPSK profile", r[1].applied_cqpsk_enable, 1);
    failed |= expect_landing("nfm row at the default width", &r[2], 1, DSD_ANALOG_NFM_WIDTH_DEFAULT_HZ,
                             DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_int_eq("nfm row after a digital row leaves CQPSK off", r[2].applied_cqpsk_enable, 0);
    return failed;
}

/* A live family request made after a row's retune profile was taken, while that retune is still in flight on the
 * device, is newer than the profile: a scanner leaving meanwhile puts the configured family back that way. The retune
 * then lands on its channel without switching the front end to the family the row wanted, and without the symbol
 * profile queued with it. A request made before the profile was queued is older, and the profile lands over it. */
static int
test_retune_family_superseded_by_a_later_live_request(void) {
    /* A digital session leaves -Y while an nfm row's retune is in flight. */
    const rtl_stream_test_retune_step leave_to_digital[] = {
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, 0, -1, DSD_RX_FAMILY_DIGITAL, RTL_STREAM_TEST_QUEUED_NONE,
         0},
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, 0, DSD_RX_FAMILY_DIGITAL, -1, RTL_STREAM_TEST_QUEUED_NONE,
         0},
    };
    rtl_stream_test_retune_landing r[2];
    DSD_MEMSET(r, 0, sizeof r);
    int failed =
        expect_int_eq("leave-to-digital hook", rtl_stream_test_retune_profile_sequence(leave_to_digital, 2U, r), 0);
    failed |=
        expect_landing("nfm retune after a later digital request", &r[0], 0, 0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR);
    failed |=
        expect_landing("nfm retune after an earlier digital request", &r[1], 1, 12500, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);

    /* An -fA session leaves -Y while a digital row's retune (after an nfm row) is in flight. */
    const rtl_stream_test_retune_step leave_to_analog[] = {
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, 0, -1, -1, RTL_STREAM_TEST_QUEUED_NONE, 0},
        {DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0, 1, -1, DSD_RX_FAMILY_ANALOG, RTL_STREAM_TEST_QUEUED_NONE, 0},
    };
    DSD_MEMSET(r, 0, sizeof r);
    failed |= expect_int_eq("leave-to-analog hook", rtl_stream_test_retune_profile_sequence(leave_to_analog, 2U, r), 0);
    failed |= expect_landing("nfm row", &r[0], 1, 12500, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |=
        expect_landing("digital retune after a later analog request", &r[1], 1, 12500, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_int_eq("superseded symbol profile not applied", r[1].applied_cqpsk_enable, 0);
    return failed;
}

/* A retune that carries no receive family (a typed digital row on a -fA or -fM session, whose configured mode is
 * analog) lands its symbol profile over whatever family the front end runs. A live analog request made after its
 * profile was queued is newer, though, and asks for the monitor, which a symbol profile would take away (issue #582: a
 * scanner leaving to Analog or AM while the row's retune is in flight): the retune then lands its centre only. A later
 * digital request does not supersede it (a digital session's republishes and scan leave make one, a no-op on the
 * digital family, around every hop), nor does an analog request made before the profile was queued. */
static int
test_familyless_retune_superseded_by_a_later_analog_request(void) {
    const rtl_stream_test_retune_step dmr_row[] = {
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, RTL_STREAM_TEST_SYMBOL_NONE, -1, -1,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
        {-1, DSD_ANALOG_DEMOD_FM, 0, RTL_STREAM_TEST_SYMBOL_DMR_FSK, -1, DSD_RX_FAMILY_ANALOG,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
    };
    rtl_stream_test_retune_landing r[2];
    DSD_MEMSET(r, 0, sizeof r);
    int failed = expect_int_eq("typed DMR row hook", rtl_stream_test_retune_profile_sequence(dmr_row, 2U, r), 0);
    failed |= expect_landing("nfm row", &r[0], 1, 12500, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_int_eq("typed DMR retune after a later analog request: taken", r[1].taken, 1);
    failed |= expect_int_eq("typed DMR retune after a later analog request: family", r[1].applied_family, 1);
    failed |= expect_int_eq("typed DMR retune after a later analog request: output", r[1].applied_output_kind,
                            DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_int_eq("typed DMR retune after a later analog request: monitor's filter",
                            r[1].applied_channel_profile, DSD_CH_LPF_PROFILE_WIDE);
    failed |=
        expect_int_eq("typed DMR retune after a later analog request: monitor's width", r[1].applied_width_hz, 12500);

    const rtl_stream_test_retune_step p25_row[] = {
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, RTL_STREAM_TEST_SYMBOL_NONE, -1, -1,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
        {-1, DSD_ANALOG_DEMOD_FM, 0, RTL_STREAM_TEST_SYMBOL_P25_CQPSK, -1, DSD_RX_FAMILY_ANALOG,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
    };
    DSD_MEMSET(r, 0, sizeof r);
    failed |= expect_int_eq("typed P25 row hook", rtl_stream_test_retune_profile_sequence(p25_row, 2U, r), 0);
    failed |= expect_int_eq("typed P25 retune after a later analog request: taken", r[1].taken, 1);
    failed |= expect_int_eq("typed P25 retune after a later analog request: output", r[1].applied_output_kind,
                            DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_int_eq("typed P25 retune after a later analog request: CQPSK off", r[1].applied_cqpsk_enable, 0);
    failed |= expect_int_eq("typed P25 retune after a later analog request: monitor's filter",
                            r[1].applied_channel_profile, DSD_CH_LPF_PROFILE_WIDE);

    /* A digital session's hops: a later digital request, or an analog one made before the profile, leaves it landing. */
    const rtl_stream_test_retune_step hops[] = {
        {-1, DSD_ANALOG_DEMOD_FM, 0, RTL_STREAM_TEST_SYMBOL_P25_CQPSK, -1, DSD_RX_FAMILY_DIGITAL,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
        {-1, DSD_ANALOG_DEMOD_FM, 0, RTL_STREAM_TEST_SYMBOL_P25_CQPSK, DSD_RX_FAMILY_ANALOG, -1,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
    };
    DSD_MEMSET(r, 0, sizeof r);
    failed |= expect_int_eq("digital hops hook", rtl_stream_test_retune_profile_sequence(hops, 2U, r), 0);
    failed |= expect_int_eq("P25 hop after a later digital request: taken", r[0].taken, 1);
    failed |= expect_int_eq("P25 hop after a later digital request: output", r[0].applied_output_kind,
                            DSD_DEMOD_OUTPUT_SYMBOL_CQPSK);
    failed |= expect_int_eq("P25 hop after a later digital request: CQPSK", r[0].applied_cqpsk_enable, 1);
    failed |= expect_int_eq("P25 hop after an earlier analog request: taken", r[1].taken, 1);
    failed |= expect_int_eq("P25 hop after an earlier analog request: output", r[1].applied_output_kind,
                            DSD_DEMOD_OUTPUT_SYMBOL_CQPSK);
    failed |= expect_int_eq("P25 hop after an earlier analog request: CQPSK", r[1].applied_cqpsk_enable, 1);
    return failed;
}

/* A width command the decoder drained just before the scanner advanced queues a live analog request the demod thread
 * has not taken when the next row's retune lands (issue #526). That request is older than the retune's family: the
 * retune retires it, so the demod thread's next block boundary does not put the front end back on the analog family
 * over the digital row now on air, and the request reads replaced (issue #578): the demod thread never ran it, and it
 * was not refused either. A symbol profile queued after the retune's profile is newer, and still applies. */
static int
test_retune_family_retires_older_queued_requests(void) {
    const rtl_stream_test_retune_step steps[] = {
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, 0, -1, -1, RTL_STREAM_TEST_QUEUED_NONE, 0},
        {DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0, 1, -1, -1, RTL_STREAM_TEST_QUEUED_NFM_WIDTH, 16000},
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, 0, -1, -1, RTL_STREAM_TEST_QUEUED_NONE, 0},
        {DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0, 1, -1, -1, RTL_STREAM_TEST_QUEUED_SYMBOL_AFTER, 16000},
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 11250, 0, -1, -1, RTL_STREAM_TEST_QUEUED_NFM_WIDTH, 20000},
    };
    rtl_stream_test_retune_landing r[5];
    DSD_MEMSET(r, 0, sizeof r);
    int failed = expect_int_eq("queued request hook", rtl_stream_test_retune_profile_sequence(steps, 5U, r), 0);
    failed |= expect_landing("digital row over a queued width", &r[1], 0, 0, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK);
    failed |= expect_int_eq("still digital after the boundary", r[1].boundary_family, 0);
    failed |= expect_int_eq("still on its CQPSK profile", r[1].boundary_output_kind, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK);
    failed |=
        expect_int_eq("the queued width reads replaced", r[1].queued_request_outcome, RTL_STREAM_RX_REQUEST_REPLACED);

    failed |= expect_landing("digital row with a later symbol profile", &r[3], 0, 0, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK);
    failed |= expect_int_eq("the later profile keeps the digital family", r[3].boundary_family, 0);
    failed |=
        expect_int_eq("and applies at the boundary", r[3].boundary_output_kind, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR);
    failed |=
        expect_int_eq("the older width reads replaced", r[3].queued_request_outcome, RTL_STREAM_RX_REQUEST_REPLACED);

    failed |= expect_landing("nfm row over a queued width", &r[4], 1, 11250, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_int_eq("keeps the row's width after the boundary", r[4].boundary_width_hz, 11250);
    failed |= expect_int_eq("on the monitor", r[4].boundary_output_kind, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_int_eq("the queued width under the nfm row reads replaced", r[4].queued_request_outcome,
                            RTL_STREAM_RX_REQUEST_REPLACED);
    return failed;
}

/* A live request the decoder makes while a row's retune lands (issue #526), after the controller found the retune's
 * family not superseded and before it retired the requests older than that family, is newer than the family all the
 * same: a scan leave back to a digital session, or a width command. The retune lands no family then, as it would for a
 * request made before it landed, and the demod thread's next block boundary applies the request. */
static int
test_retune_family_superseded_while_it_lands(void) {
    const rtl_stream_test_retune_step steps[] = {
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, 0, -1, -1, RTL_STREAM_TEST_QUEUED_NONE, 0},
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 11250, 0, -1, -1, RTL_STREAM_TEST_QUEUED_DIGITAL_AT_LANDING, 0},
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, 0, -1, -1, RTL_STREAM_TEST_QUEUED_NFM_WIDTH_AT_LANDING,
         16000},
    };
    rtl_stream_test_retune_landing r[3];
    DSD_MEMSET(r, 0, sizeof r);
    int failed = expect_int_eq("landing request hook", rtl_stream_test_retune_profile_sequence(steps, 3U, r), 0);
    failed |= expect_landing("nfm row", &r[0], 1, 12500, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);

    failed |= expect_int_eq("leave while landing: the row's width not applied", r[1].applied_width_hz, 12500);
    failed |= expect_int_eq("leave while landing: digital at the boundary", r[1].boundary_family, 0);
    failed |= expect_int_eq("leave while landing: on the session's C4FM profile", r[1].boundary_output_kind,
                            DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR);
    failed |= expect_int_eq("leave while landing: the request settled", r[1].queued_request_outcome,
                            RTL_STREAM_RX_REQUEST_SETTLED);

    failed |= expect_int_eq("width while landing: the row's family not applied", r[2].applied_family, 0);
    failed |= expect_int_eq("width while landing: analog at the boundary", r[2].boundary_family, 1);
    failed |= expect_int_eq("width while landing: at the command's width", r[2].boundary_width_hz, 16000);
    failed |=
        expect_int_eq("width while landing: on the monitor", r[2].boundary_output_kind, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_int_eq("width while landing: the request settled", r[2].queued_request_outcome,
                            RTL_STREAM_RX_REQUEST_SETTLED);
    return failed;
}

/* A DMR target's retune after an analog target's (issue #583): with the digital family attached it leaves the analog
 * family the analog retune landed, and its symbol profile runs the FSK discriminator rather than monitor audio. */
static int
test_dmr_retune_after_an_analog_retune_lands_on_fsk(void) {
    const rtl_stream_test_retune_step steps[] = {
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, RTL_STREAM_TEST_SYMBOL_NONE, -1, -1,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
        {DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0, RTL_STREAM_TEST_SYMBOL_DMR_FSK, -1, -1,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
    };
    rtl_stream_test_retune_landing r[2];
    DSD_MEMSET(r, 0, sizeof r);
    int failed = expect_int_eq("dmr after nfm hook", rtl_stream_test_retune_profile_sequence(steps, 2U, r), 0);
    failed |= expect_landing("nfm target", &r[0], 1, 12500, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_landing("dmr target after it", &r[1], 0, 0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR);
    failed |= expect_int_eq("dmr target runs CQPSK off", r[1].applied_cqpsk_enable, 0);
    return failed;
}

/* The DSP rate the device settles on in these cases: CQPSK runs at it, the FSK discriminator is resampled to 48 kHz. */
static const int kForcedDemodRateHz = 78125;
/* The TED a 4800 sym/s profile lands on at the forced rate, as an open times it: the samples per symbol at the complex
 * rate. The test's symbol profiles queue 10 (rtl_stream_test_retune_profile_sequence()), timed for the 48 kHz output
 * the FSK discriminator is resampled to; every profile without an override lands the complex rate's instead, with the
 * digital family attached or not (issue #806, X11). */
static const int kLandingTedSps = (kForcedDemodRateHz + (4800 / 2)) / 4800;

namespace {
/* One digital target's landing after an nfm target's (issue #583): the symbol profile it queues, and what it must land
 * on under the DSD_NEO_CQPSK value a case sets. */
struct item3_landing {
    const char* name;
    int symbol_profile; /* RTL_STREAM_TEST_SYMBOL_* */
    int cqpsk_enable;
    int output_kind;
    int channel_profile;
    int output_rate;
};
} // namespace

/* Under DSD_NEO_CQPSK=@p cqpsk_env, land each of @p want's digital targets after an nfm target on a stream whose device
 * settled on 78125 Hz (where the FSK discriminator is resampled to 48 kHz and CQPSK is not), and check what it lands
 * on, and that rtl_stream_output_rate_for_family(), asked beforehand with the profile's CQPSK state and whether it is
 * the target's own, predicted the rate it runs at. */
static int
expect_item3_landings(const char* cqpsk_env, const item3_landing* want, size_t count) {
    enum { kMaxTargets = 8 };

    if (count == 0U || count > kMaxTargets) {
        return 1;
    }
    (void)dsd_test_setenv("DSD_NEO_CQPSK", cqpsk_env, 1);
    dsd_neo_config_init();
    rtl_stream_test_retune_step steps[2U * kMaxTargets];
    DSD_MEMSET(steps, 0, sizeof steps);
    for (size_t i = 0; i < count; i++) {
        steps[2U * i] = {DSD_RX_FAMILY_ANALOG,
                         DSD_ANALOG_DEMOD_FM,
                         12500,
                         RTL_STREAM_TEST_SYMBOL_NONE,
                         -1,
                         -1,
                         RTL_STREAM_TEST_QUEUED_NONE,
                         0};
        steps[(2U * i) + 1U] = {DSD_RX_FAMILY_DIGITAL,
                                DSD_ANALOG_DEMOD_FM,
                                0,
                                want[i].symbol_profile,
                                -1,
                                -1,
                                RTL_STREAM_TEST_QUEUED_NONE,
                                0};
    }
    rtl_stream_test_retune_landing r[2U * kMaxTargets];
    DSD_MEMSET(r, 0, sizeof r);
    char label[160];
    DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s: item 3 sequence hook", cqpsk_env);
    int failed = expect_int_eq(label, rtl_stream_test_retune_profile_sequence_at_rate(steps, 2U * count, 78125, r), 0);
    for (size_t i = 0; i < count; i++) {
        const rtl_stream_test_retune_landing* nfm = &r[2U * i];
        const rtl_stream_test_retune_landing* digital = &r[(2U * i) + 1U];
        DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s: nfm target before %s", cqpsk_env, want[i].name);
        failed |= expect_landing(label, nfm, 1, 12500, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
        DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s: %s", cqpsk_env, want[i].name);
        failed |= expect_landing(label, digital, 0, 0, want[i].output_kind);
        DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s: %s CQPSK", cqpsk_env, want[i].name);
        failed |= expect_int_eq(label, digital->applied_cqpsk_enable, want[i].cqpsk_enable);
        DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s: %s channel filter", cqpsk_env, want[i].name);
        failed |= expect_int_eq(label, digital->applied_channel_profile, want[i].channel_profile);
        DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s: %s output rate", cqpsk_env, want[i].name);
        failed |= expect_int_eq(label, digital->applied_output_rate, want[i].output_rate);
        DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s: %s predicted rate", cqpsk_env, want[i].name);
        failed |= expect_int_eq(label, digital->predicted_output_rate, digital->applied_output_rate);
        /* The switch times the profile for the demod rate it lands on, as an open does (rtl_stream_landing_ted_sps()),
           not with the TED queued for 48 kHz. */
        DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s: %s TED", cqpsk_env, want[i].name);
        failed |= expect_int_eq(label, digital->applied_ted_sps, kLandingTedSps);
    }
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    dsd_neo_config_init();
    return failed;
}

/* Item 3 of issue #583 and its GFSK sibling: a trunk-scan target's own CQPSK choice stands over DSD_NEO_CQPSK when its
 * retune leaves the analog family after an nfm target, as it does on a digital-to-digital retune. A P25 target with
 * modulation=cqpsk lands on CQPSK with the P25 CQPSK filter under DSD_NEO_CQPSK=0; one with modulation=c4fm lands on the
 * FSK discriminator with the P25 C4FM filter under =1; a DMR target, which always runs FSK, lands on the discriminator
 * under =1. A profile whose CQPSK state is not the target's own (a -Y row, a P25 target with no modulation) still lands
 * where an open of the mode would, as the override says. */
static int
test_target_cqpsk_choice_stands_after_an_analog_target(void) {
    static const item3_landing cqpsk_off[] = {
        {"explicit cqpsk", RTL_STREAM_TEST_SYMBOL_P25_CQPSK_EXPLICIT, 1, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK,
         DSD_CH_LPF_PROFILE_P25_CQPSK, 78125},
        {"explicit c4fm", RTL_STREAM_TEST_SYMBOL_P25_C4FM_EXPLICIT, 0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR,
         DSD_CH_LPF_PROFILE_P25_C4FM, 48000},
        {"dmr target", RTL_STREAM_TEST_SYMBOL_DMR_FSK_EXPLICIT, 0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR,
         DSD_CH_LPF_PROFILE_12K5, 48000},
        {"-Y dmr row", RTL_STREAM_TEST_SYMBOL_DMR_FSK, 0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, DSD_CH_LPF_PROFILE_12K5,
         48000},
        {"cqpsk not the target's own", RTL_STREAM_TEST_SYMBOL_P25_CQPSK, 0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR,
         DSD_CH_LPF_PROFILE_P25_C4FM, 48000},
    };
    static const item3_landing cqpsk_on[] = {
        {"explicit cqpsk", RTL_STREAM_TEST_SYMBOL_P25_CQPSK_EXPLICIT, 1, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK,
         DSD_CH_LPF_PROFILE_P25_CQPSK, 78125},
        {"explicit c4fm", RTL_STREAM_TEST_SYMBOL_P25_C4FM_EXPLICIT, 0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR,
         DSD_CH_LPF_PROFILE_P25_C4FM, 48000},
        {"dmr target", RTL_STREAM_TEST_SYMBOL_DMR_FSK_EXPLICIT, 0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR,
         DSD_CH_LPF_PROFILE_12K5, 48000},
        {"-Y dmr row", RTL_STREAM_TEST_SYMBOL_DMR_FSK, 1, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, DSD_CH_LPF_PROFILE_P25_CQPSK,
         78125},
        {"cqpsk not the target's own", RTL_STREAM_TEST_SYMBOL_P25_CQPSK, 1, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK,
         DSD_CH_LPF_PROFILE_P25_CQPSK, 78125},
    };
    int failed = expect_item3_landings("0", cqpsk_off, sizeof cqpsk_off / sizeof cqpsk_off[0]);
    failed |= expect_item3_landings("1", cqpsk_on, sizeof cqpsk_on / sizeof cqpsk_on[0]);
    return failed;
}

namespace {
/* What a P25 retune that leaves the CQPSK state to the stream lands on (issue #583). */
struct digital_front_end_landing {
    int cqpsk_enable;
    int output_kind;
    int channel_profile; /* -1: not checked */
    int output_rate;
    int ted_sps;
};
} // namespace

static int
expect_digital_front_end_landing(const char* stage, const rtl_stream_test_retune_landing* r,
                                 const digital_front_end_landing* want) {
    char label[160];
    int failed = expect_landing(stage, r, 0, 0, want->output_kind);
    DSD_SNPRINTF(label, sizeof label, "%s: CQPSK", stage);
    failed |= expect_int_eq(label, r->applied_cqpsk_enable, want->cqpsk_enable);
    if (want->channel_profile >= 0) {
        DSD_SNPRINTF(label, sizeof label, "%s: channel filter", stage);
        failed |= expect_int_eq(label, r->applied_channel_profile, want->channel_profile);
    }
    DSD_SNPRINTF(label, sizeof label, "%s: output rate", stage);
    failed |= expect_int_eq(label, r->applied_output_rate, want->output_rate);
    DSD_SNPRINTF(label, sizeof label, "%s: TED", stage);
    failed |= expect_int_eq(label, r->applied_ted_sps, want->ted_sps);
    return failed;
}

/* Under DSD_NEO_CQPSK=@p cqpsk_env, on a stream already on the digital family at the forced rate, put the front end on
 * @p from_profile (a digital-only retune the controller lands), then land a P25 retune whose profile leaves the CQPSK
 * state to the stream, first with the digital family attached and then, from @p from_profile again, without. With
 * @p external_backend the P25 retunes land as an external backend's do (a rigctl peer that tuned the RTL input, issue
 * #583), from the decoder's thread with no finalize, else as the controller lands them. */
static int
expect_digital_front_end_landings(const char* cqpsk_env, int from_profile, const digital_front_end_landing* attached,
                                  const digital_front_end_landing* unattached, int external_backend) {
    (void)dsd_test_setenv("DSD_NEO_CQPSK", cqpsk_env, 1);
    dsd_neo_config_init();
    const rtl_stream_test_retune_step steps[] = {
        {-1, DSD_ANALOG_DEMOD_FM, 0, from_profile, -1, -1, RTL_STREAM_TEST_QUEUED_NONE, 0},
        {DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0, RTL_STREAM_TEST_SYMBOL_P25_CQPSK_UNSET, -1, -1,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
        {-1, DSD_ANALOG_DEMOD_FM, 0, from_profile, -1, -1, RTL_STREAM_TEST_QUEUED_NONE, 0},
        {-1, DSD_ANALOG_DEMOD_FM, 0, RTL_STREAM_TEST_SYMBOL_P25_CQPSK_UNSET, -1, -1, RTL_STREAM_TEST_QUEUED_NONE, 0},
    };
    rtl_stream_test_retune_landing r[4];
    DSD_MEMSET(r, 0, sizeof r);
    const char* const path = external_backend ? "external backend" : "controller";
    const uint32_t external_steps = external_backend ? ((1U << 1) | (1U << 3)) : 0U;
    char label[160];
    DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s, %s: digital front end sequence hook", cqpsk_env, path);
    int failed = expect_int_eq(
        label, rtl_stream_test_retune_profile_sequence_external(steps, 4U, kForcedDemodRateHz, external_steps, r), 0);
    DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s, %s: the prediction the decoder times the target by", cqpsk_env,
                 path);
    failed |= expect_int_eq(label, r[1].predicted_output_rate, attached->output_rate);
    DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s, %s: P25 target with the digital family attached", cqpsk_env,
                 path);
    failed |= expect_digital_front_end_landing(label, &r[1], attached);
    DSD_SNPRINTF(label, sizeof label, "DSD_NEO_CQPSK=%s, %s: P25 target without a family", cqpsk_env, path);
    failed |= expect_digital_front_end_landing(label, &r[3], unattached);
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    dsd_neo_config_init();
    return failed;
}

/* A retune that carries the digital family lands where the decoder's timing predicted, even when the front end is
 * already on the digital family where it lands (issue #583). The engine attaches the family when the front end runs
 * the analog family or outstanding work lands a family, and the decoder is timed for the switch's landing then
 * (rtl_stream_output_rate_for_family()); an analog retune that fails, or a request replaced, can leave the front end
 * digital when the retune lands. A P25 target with no modulation under -mq and DSD_NEO_CQPSK=0,
 * after a target that put the stream on CQPSK at 78125 Hz, is timed for the FSK discriminator at 48 kHz: it lands
 * there, with the P25 C4FM filter and the TED an open times for the demod rate. Under DSD_NEO_CQPSK=1 from the FSK
 * discriminator it lands on CQPSK at 78125 Hz. The same retune without the family retunes as a digital-only session
 * always has: the profile leaves the CQPSK state, and its TED is timed for the complex rate it lands at (issue #806),
 * not the 48 kHz the queued TED was timed for. */
static int
test_digital_family_lands_where_timed_on_a_digital_front_end(void) {
    const digital_front_end_landing off_attached = {0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, DSD_CH_LPF_PROFILE_P25_C4FM,
                                                    48000, kLandingTedSps};
    const digital_front_end_landing off_unattached = {1, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, DSD_CH_LPF_PROFILE_P25_CQPSK,
                                                      kForcedDemodRateHz, kLandingTedSps};
    const digital_front_end_landing on_attached = {1, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, DSD_CH_LPF_PROFILE_P25_CQPSK,
                                                   kForcedDemodRateHz, kLandingTedSps};
    const digital_front_end_landing on_unattached = {0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, -1, 48000, kLandingTedSps};
    int failed = expect_digital_front_end_landings("0", RTL_STREAM_TEST_SYMBOL_P25_CQPSK_EXPLICIT, &off_attached,
                                                   &off_unattached, 0);
    failed |= expect_digital_front_end_landings("1", RTL_STREAM_TEST_SYMBOL_DMR_FSK_EXPLICIT, &on_attached,
                                                &on_unattached, 0);
    return failed;
}

/* The same landings through an external backend's retune (issue #583): a rigctl peer that tunes an RTL input outside
 * -Y has no controller retune, so the queued profile applies from the decoder's thread
 * (rtl_stream_apply_pending_retune_profile_for_target()) with no finalize to design the output chain. A profile that
 * carries the digital family still lands where the decoder was timed: from CQPSK at 78125 Hz under DSD_NEO_CQPSK=0, a
 * P25 target with no modulation lands the FSK discriminator resampled to 48 kHz with the P25 C4FM filter and the
 * landing TED, and under =1 from the FSK discriminator it lands CQPSK at 78125 Hz. So does a DMR target, whose FSK is
 * its own choice, from CQPSK under =0. A profile without a family applies over the output chain it finds, as a
 * digital-only session's retune always has, timed for the complex rate (issue #806), and an analog target's retune
 * before a DMR target's leaves the analog
 * family on the external path too. */
static int
test_external_backend_retune_lands_where_timed(void) {
    const digital_front_end_landing off_attached = {0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, DSD_CH_LPF_PROFILE_P25_C4FM,
                                                    48000, kLandingTedSps};
    const digital_front_end_landing off_unattached = {1, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, DSD_CH_LPF_PROFILE_P25_CQPSK,
                                                      kForcedDemodRateHz, kLandingTedSps};
    const digital_front_end_landing on_attached = {1, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, DSD_CH_LPF_PROFILE_P25_CQPSK,
                                                   kForcedDemodRateHz, kLandingTedSps};
    const digital_front_end_landing on_unattached = {0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, -1, 48000, kLandingTedSps};
    int failed = expect_digital_front_end_landings("0", RTL_STREAM_TEST_SYMBOL_P25_CQPSK_EXPLICIT, &off_attached,
                                                   &off_unattached, 1);
    failed |= expect_digital_front_end_landings("1", RTL_STREAM_TEST_SYMBOL_DMR_FSK_EXPLICIT, &on_attached,
                                                &on_unattached, 1);

    (void)dsd_test_setenv("DSD_NEO_CQPSK", "0", 1);
    dsd_neo_config_init();
    const rtl_stream_test_retune_step steps[] = {
        {-1, DSD_ANALOG_DEMOD_FM, 0, RTL_STREAM_TEST_SYMBOL_P25_CQPSK_EXPLICIT, -1, -1, RTL_STREAM_TEST_QUEUED_NONE, 0},
        {DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0, RTL_STREAM_TEST_SYMBOL_DMR_FSK_EXPLICIT, -1, -1,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, RTL_STREAM_TEST_SYMBOL_NONE, -1, -1,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
        {DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0, RTL_STREAM_TEST_SYMBOL_DMR_FSK_EXPLICIT, -1, -1,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
    };
    rtl_stream_test_retune_landing r[4];
    DSD_MEMSET(r, 0, sizeof r);
    failed |= expect_int_eq("external backend: dmr sequence hook",
                            rtl_stream_test_retune_profile_sequence_external(steps, 4U, kForcedDemodRateHz,
                                                                             (1U << 1) | (1U << 2) | (1U << 3), r),
                            0);
    const digital_front_end_landing dmr = {0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, DSD_CH_LPF_PROFILE_12K5, 48000,
                                           kLandingTedSps};
    failed |= expect_int_eq("external backend: dmr target predicted rate", r[1].predicted_output_rate, 48000);
    failed |= expect_digital_front_end_landing("external backend: dmr target from CQPSK", &r[1], &dmr);
    failed |= expect_landing("external backend: nfm target", &r[2], 1, 12500, DSD_DEMOD_OUTPUT_AUDIO_MONITOR);
    failed |= expect_int_eq("external backend: dmr target after the nfm target predicted rate",
                            r[3].predicted_output_rate, 48000);
    failed |= expect_digital_front_end_landing("external backend: dmr target after the nfm target", &r[3], &dmr);
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    dsd_neo_config_init();
    return failed;
}

/* An external backend's landing runs on the decoder's thread while the controller thread can be reconfiguring the
 * stream (a PPM correction, issue #583), and both rewrite the demodulator and its output chain. They take turns: a
 * landing that finds a reconfiguration holding the gate waits for it to end instead of treating the closed gate as its
 * own, and a reconfiguration that starts while a landing holds the gate waits for the landing to leave rather than
 * enter beside it and reopen the gate under it. Each landing still lands where it was timed once it had its turn. */
static int
test_external_backend_landing_waits_for_reconfiguration(void) {
    rtl_stream_test_external_landing_race_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    int failed =
        expect_int_eq("external landing race hook", rtl_stream_test_external_landing_against_reconfigure(&r), 0);
    failed |= expect_int_eq("external landing under a reconfiguration: taken", r.landing_taken, 1);
    failed |= expect_int_eq("external landing under a reconfiguration: waits for the gate", r.landing_waited, 1);
    failed |=
        expect_int_eq("external landing under a reconfiguration: lands after it ends", r.landed_during_reconfigure, 0);
    failed |= expect_int_eq("external landing under a reconfiguration: CQPSK output", r.held_output_kind,
                            DSD_DEMOD_OUTPUT_SYMBOL_CQPSK);
    failed |=
        expect_int_eq("external landing under a reconfiguration: output rate", r.held_output_rate, kForcedDemodRateHz);
    failed |= expect_int_eq("reconfiguration during an external landing: landing taken", r.arriving_taken, 1);
    failed |= expect_int_eq("reconfiguration during an external landing: waits for the gate", r.reconfigure_waited, 1);
    failed |= expect_int_eq("reconfiguration during an external landing: enters after the landing left",
                            r.reconfigure_during_landing, 0);
    failed |= expect_int_eq("reconfiguration during an external landing: the gate stays closed under the landing",
                            r.gate_held_through_landing, 1);
    failed |= expect_int_eq("reconfiguration during an external landing: FSK output", r.arriving_output_kind,
                            DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR);
    failed |= expect_int_eq("reconfiguration during an external landing: output rate", r.arriving_output_rate, 48000);
    failed |= expect_int_eq("external landing race: the gate is open again", r.gate_open_after, 1);
    return failed;
}

/* Issue #899, "closed start, no IDs": every new channel on the analog family (a retune landing the decoder marked,
 * through the controller or an external backend, whatever its family did there; a live family request into the analog
 * family or onto another analog kind; a stream open) starts closed, every block muted, until the decoder writes the
 * gate, which applies to the channel the receiver is on. A width change, or a retune nobody marked, keeps the gate. The
 * digital family never starts closed: a landing or switch there, or a write that finds the receiver there, runs the
 * digital gate the decoder gave (round 7: no analog-only default outlives its analog channel). An open starts the
 * closed-start count and duration over. */
static int
test_analog_channel_starts_closed(void) {
    rtl_stream_test_channel_gate_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    int failed = expect_int_eq("channel gate hook", rtl_stream_test_channel_gate(&r), 0);
    failed |= expect_int_eq("analog landing: the channel left keeps its gate meanwhile", r.outstanding_open, 1);
    failed |= expect_int_eq("analog landing: starts closed", r.landing_closed, 1);
    failed |= expect_int_eq("analog landing: reports the closed start", r.landing_reported, 1);
    failed |= expect_int_eq("analog landing: the decoder's write opens it", r.write_opened, 1);
    failed |= expect_int_eq("analog landing: runs the write", r.write_mode, DSD_SQUELCH_MODE_NOISE);
    failed |= expect_int_eq("analog landing: the write's margin", r.write_margin, 10);
    failed |= expect_int_eq("analog landing superseded: closed", r.superseded_closed, 1);
    failed |= expect_int_eq("profile cleared: nothing changes", r.cleared_kept, 1);
    failed |= expect_int_eq("analog landing refused: refused", r.refused, 1);
    failed |= expect_int_eq("analog landing refused: closed, the tuner moved", r.refused_closed, 1);
    failed |= expect_int_eq("new channel alone: closed", r.mark_only_closed, 1);
    failed |= expect_int_eq("new channel alone: symbols and timing stay", r.mark_only_symbols_kept, 1);
    failed |= expect_int_eq("retune nobody marked: the gate stays", r.unmarked_kept, 1);
    failed |= expect_int_eq("external landing: closed", r.external_closed, 1);
    failed |= expect_int_eq("external new channel alone: closed", r.mark_only_external_closed, 1);
    failed |= expect_int_eq("external new channel alone: the family stays", r.mark_only_family_kept, 1);
    failed |= expect_int_eq("external new channel alone: a live request stays queued", r.mark_only_request_kept, 1);
    failed |= expect_int_eq("family into analog: switched", r.family_switched, 1);
    failed |= expect_int_eq("family into analog: the first analog block is closed", r.family_closed, 1);
    failed |= expect_int_eq("analog width change: the gate stays open", r.width_kept, 1);
    failed |= expect_int_eq("analog kind change: closed", r.kind_closed, 1);
    failed |= expect_int_eq("family into digital: switched", r.digital_switched, 1);
    failed |= expect_int_eq("family into digital: the digital gate, not the analog one", r.digital_runs_digital, 1);
    failed |= expect_int_eq("write on digital: the digital gate", r.digital_write_runs_digital, 1);
    failed |= expect_int_eq("digital hunt from analog: the digital gate", r.hunt_runs_digital, 1);
    failed |= expect_int_eq("family refused at once: nothing changes", r.refused_kept, 1);
    failed |= expect_int_eq("family retired by a marked retune: closed", r.retired_closed, 1);
    failed |= expect_int_eq("family retired by a retune: the next symbol request keeps the gate", r.retired_kept, 1);
    failed |= expect_int_eq("analog open: closed-start count and duration start over", r.open_counts_reset, 1);
    failed |= expect_int_eq("analog open: closed", r.open_closed, 1);
    failed |= expect_int_eq("analog open: the decoder's write opens it", r.open_opened, 1);
    failed |= expect_int_eq("analog open: one closed start counted", r.open_counted, 1);
    failed |= expect_int_eq("analog start with a resolved gate: runs it, no closed start", r.resolved_open_runs, 1);
    failed |= expect_int_eq("analog start with none resolved: closed", r.resolved_open_once, 1);
    failed |=
        expect_int_eq("typed digital row on -fA: off the monitor, family flag kept", r.typed_landing_off_monitor, 1);
    failed |= expect_int_eq("typed digital row on -fA: its landing does not start closed", r.typed_landing_open, 1);
    failed |= expect_int_eq("typed digital row on -fA: runs the digital gate (Off) before its commit",
                            r.typed_landing_runs_digital, 1);
    failed |= expect_int_eq("typed row paused in place: the monitor is back", r.typed_pause_monitor, 1);
    failed |= expect_int_eq("typed row paused in place: a new analog channel, closed", r.typed_pause_closed, 1);
    failed |= expect_int_eq("typed row paused in place: the closed start reported", r.typed_pause_reported, 1);
    failed |=
        expect_int_eq("closed start: a block finished after the opening write is counted", r.in_flight_counted, 1);
    failed |= expect_int_eq("monitor: an open block without dynamic squelch is counted", r.monitor_unjudged_counted, 1);
    failed |= expect_int_eq("M17 encoder monitor: no landing telemetry", r.encoder_uncounted, 1);
    failed |= expect_int_eq("AM closed start: blocks before a delayed write are counted", r.am_closed_counted, 1);
    failed |= expect_int_eq("AM under Off: an open block is counted unjudged", r.am_unjudged_counted, 1);
    failed |=
        expect_int_eq("resampled AM: two closed 48-sample blocks produce 24 each", r.am_resampled_closed_produced, 48);
    failed |= expect_int_eq("resampled AM closed start: counted in produced samples", r.am_resampled_closed_counted, 1);
    failed |=
        expect_int_eq("resampled AM under Off: produced samples counted unjudged", r.am_resampled_unjudged_counted, 1);
    failed |= expect_int_eq("direct CQPSK toggle on the monitor: off it", r.cqpsk_toggle_off_monitor, 1);
    failed |=
        expect_int_eq("direct CQPSK toggle: runs the session's Off, not noise +10", r.cqpsk_toggle_runs_session, 1);
    failed |= expect_int_eq("direct CQPSK toggle, a digital request, a write: the digital -40 dB",
                            r.cqpsk_toggle_write_runs_digital, 1);
    failed |=
        expect_int_eq("public level setter Off, then the decoder's noise +10 write runs", r.public_level_then_write, 1);
    failed |= expect_int_eq("public setting setter Off, then the decoder's noise +10 write runs",
                            r.public_setting_then_write, 1);
    failed |= expect_int_eq("public setter on a closed start ends it, counted", r.public_ends_closed, 1);
    failed |= expect_int_eq("digital row: the decoder's write runs its own -40 dB", r.digital_row_runs_own, 1);
    failed |= expect_int_eq("next digital row: its landing runs the session's Off, not the last row's -40 dB",
                            r.digital_landing_runs_session, 1);
    failed |= expect_int_eq("digital grant retune: the running gate stays", r.digital_grant_kept, 1);
    failed |= expect_int_eq("digital symbol re-push: no gate work", r.digital_repush_locks, 0);
    failed |= expect_int_eq("digital symbol re-push: the running gate stays", r.digital_repush_kept, 1);
    failed |= expect_int_eq("digital status polls: no running-setting read", r.digital_poll_running_reads, 0);
    failed |= expect_int_eq("digital running getter: one read", r.digital_getter_running_reads, 1);
    failed |= expect_int_eq("open channel under noise +10: a block publishes it running", r.running_status_active, 1);
    failed |= expect_int_eq("closed start: the produced block is muted, flagged closed", r.closed_block_flagged, 1);
    failed |=
        expect_int_eq("closed start: the produced block publishes no dynamic squelch", r.closed_status_inactive, 1);
    return failed;
}

/* Issue #899, round 8 follow-up: a typed digital row is digital whatever channel filter its profile names. Every typed
 * row profile the -Y and trunk-scan grammar can put in place (the typed classes' symbol profiles, P25 Phase 2's, and
 * TETRA's 18000/4, which on the FSK discriminator filters with WIDE like the monitor) on every modulation (rf_mod 0
 * C4FM, 1 CQPSK, 2 GFSK) with every channel profile dsd_rtl_channel_profile_for() can give, reaching an -fA receiver
 * by a marked retune landing or by a live symbol request: the receiver leaves the monitor and runs no dynamic squelch,
 * the landing does not start closed and runs the digital gate (Off), not the analog default (noise +10), so the row's
 * first samples before its commit pass; the published analog profile says no monitor, and a demod rate change's
 * analog channel refresh leaves the row's profile (both read the same predicate, so main shared the TETRA case); a
 * pause in place then returns to the monitor closed. */
static int
test_typed_digital_rows_are_digital(void) {
    std::unique_ptr<dsd_opts, decltype(&free)> opts(static_cast<dsd_opts*>(calloc(1, sizeof(dsd_opts))), &free);
    if (!opts) {
        return 1;
    }
    std::vector<dsd_decode_mode_profile> profiles;
    for (int mode = DSD_SCAN_MODE_P25; mode <= DSD_SCAN_MODE_LAST; mode++) {
        if (!dsd_scan_mode_is_analog(static_cast<dsd_scan_mode>(mode))) {
            profiles.push_back(dsd_scan_mode_profile(static_cast<dsd_scan_mode>(mode)));
        }
    }
    profiles.push_back(dsd_decode_mode_profile_for(DSDCFG_MODE_P25P2));
    profiles.push_back(dsd_decode_mode_profile_for(DSDCFG_MODE_TETRA));
    int failed = 0;
    int cases = 0;
    for (const dsd_decode_mode_profile& profile : profiles) {
        for (int rf_mod = 0; rf_mod <= 2; rf_mod++) {
            std::vector<int> channel_profiles;
            for (int chan = DSD_CH_LPF_PROFILE_WIDE; chan <= DSD_CH_LPF_PROFILE_TETRA; chan++) {
                channel_profiles.push_back(chan);
            }
            /* The profile the grammar's own mapping gives, first, so a failure names it. */
            channel_profiles.insert(
                channel_profiles.begin(),
                dsd_rtl_channel_profile_for(opts.get(), profile.symbol_rate_hz, profile.levels, rf_mod));
            for (const int chan : channel_profiles) {
                for (int by_request = 0; by_request <= 1; by_request++) {
                    const rtl_stream_test_typed_row_profile p = {rf_mod == 1 ? 1 : 0, profile.symbol_rate_hz,
                                                                 profile.levels, chan, by_request};
                    rtl_stream_test_typed_row_gate_result r;
                    DSD_MEMSET(&r, 0, sizeof r);
                    const int rc = rtl_stream_test_typed_row_gate(&p, &r);
                    cases++;
                    if (rc != 0 || !r.family_kept || !r.off_monitor || !r.landing_open || !r.runs_digital
                        || !r.published_off_monitor || !r.refresh_kept || !r.pause_monitor || !r.pause_closed) {
                        DSD_FPRINTF(stderr,
                                    "FAIL: typed row %d/%d rf_mod %d channel profile %d by %s: rc %d family kept %d "
                                    "off monitor %d landing open %d digital gate %d published off monitor %d refresh "
                                    "kept %d pause monitor %d pause closed %d\n",
                                    profile.symbol_rate_hz, profile.levels, rf_mod, chan,
                                    by_request ? "request" : "retune", rc, r.family_kept, r.off_monitor, r.landing_open,
                                    r.runs_digital, r.published_off_monitor, r.refresh_kept, r.pause_monitor,
                                    r.pause_closed);
                        failed = 1;
                    }
                }
            }
        }
    }
    failed |= expect_int_eq("typed digital rows: cases run", cases >= 8 * 3 * 8 * 2 ? 1 : 0, 1);
    return failed;
}

/* Issue #899, round 8 follow-up 2: a typed digital row paused in place puts the monitor back with its FM request, and a
 * frame-sync hunt's symbol request (no digital decode's) never takes it away again, in either order and whether the
 * demod thread takes the two at one block boundary or at two: the restored monitor starts closed, and the decoder's
 * write then runs the analog gate (noise +10), not the digital one. */
static int
test_pause_against_hunt(void) {
    static const char* const kOrders[4] = {"FM then hunt, one boundary", "FM, then hunt at the next boundary",
                                           "hunt then FM, one boundary", "hunt, then FM at the next boundary"};
    int failed = 0;
    for (int order = 0; order < 4; order++) {
        rtl_stream_test_pause_hunt_result r;
        DSD_MEMSET(&r, 0, sizeof r);
        const int rc = rtl_stream_test_pause_against_hunt(order, &r);
        if (rc != 0 || !r.row_off_monitor || !r.monitor || !r.closed || !r.analog_gate) {
            DSD_FPRINTF(stderr,
                        "FAIL: pause against a hunt request (%s): rc %d row off monitor %d monitor %d closed %d "
                        "analog gate %d\n",
                        kOrders[order], rc, r.row_off_monitor, r.monitor, r.closed, r.analog_gate);
            failed = 1;
        }
    }
    return failed;
}

/* Issue #899, round 8: the decoder's gate write reads only what the gate keeps under its own lock, never the
 * demodulator's family, which the controller changes at a landing on its thread. Run under TSan (tsan-debug), a write
 * that read the family would be reported here. The two threads meet at every round before its write and its landing
 * (round 10), so neither runs ahead on a single core either (taskset -c 0), and each round's write races its landing. */
static int
test_gate_write_during_landings(void) {
    rtl_stream_test_gate_write_race_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    int failed = expect_int_eq("gate write race hook", rtl_stream_test_gate_write_during_landings(40, &r), 0);
    failed |= expect_int_eq("gate write race: every landing ran", r.landings, 40);
    failed |= expect_int_eq("gate write race: the decoder wrote once in each landing's round", r.writes, r.landings);
    failed |= expect_int_eq("gate write race: the last write opens the analog channel", r.final_open, 1);
    return failed;
}

/* An external backend's retune (a rigctl peer that tuned an RTL input) has no finalize, so no retune reset of the
 * stream's own: its landing starts the half-band and channel filters over itself whenever it lands on a new frequency,
 * whatever the width, since what they hold is the old channel's. A landing on the frequency already tuned that only
 * changes the width is a live width edit, seamless (issue #572): the filter state stays and only the plan is
 * redesigned. */
static int
test_external_backend_landing_filter_state(void) {
    rtl_stream_test_external_landing_filter_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    int failed = expect_int_eq("external landing filter hook", rtl_stream_test_external_landing_filter_state(&r), 0);
    failed |= expect_int_eq("external landing on A: taken", r.first_taken, 1);
    failed |= expect_int_eq("external landing on a new frequency with a new width: taken", r.new_freq_width_taken, 1);
    failed |= expect_int_eq("external landing on a new frequency with a new width: filters start over",
                            r.new_freq_width_cleared, 1);
    failed |= expect_int_eq("external landing on a new frequency, same width: taken", r.new_freq_same_width_taken, 1);
    failed |= expect_int_eq("external landing on a new frequency, same width: filters start over",
                            r.new_freq_same_width_cleared, 1);
    failed |= expect_int_eq("external landing on the same frequency, new width: taken", r.same_freq_width_taken, 1);
    failed |= expect_int_eq("external landing on the same frequency, new width: filter state kept",
                            r.same_freq_width_kept, 1);
    failed |= expect_int_eq("external landing on the same frequency, new width: width applied", r.same_freq_width_after,
                            16000);
    failed |=
        expect_int_eq("external landing on the same frequency, new width: plan dropped", r.same_freq_plan_dropped, 1);
    /* What the last external retune landed on stops counting once anything else resets the demod: a controller retune
       or a stream open. A landing that took no profile applied nothing, so it does not count either. */
    failed |= expect_int_eq("external landing after a controller retune away: taken", r.retuned_between_taken, 1);
    failed |= expect_int_eq("external landing after a controller retune away: filters start over",
                            r.retuned_between_cleared, 1);
    failed |= expect_int_eq("external landing with no profile queued: nothing taken", r.profileless_taken, 0);
    failed |= expect_int_eq("external landing after a profile-less landing there: taken", r.after_profileless_taken, 1);
    failed |= expect_int_eq("external landing after a profile-less landing there: filters start over",
                            r.after_profileless_cleared, 1);
    failed |= expect_int_eq("external landing after a stream open: taken", r.reopened_taken, 1);
    failed |= expect_int_eq("external landing after a stream open: filters start over", r.reopened_cleared, 1);
    /* D, then C with no profile, then D: the landing on C applied nothing, but the filters ran on C's samples since. */
    failed |= expect_int_eq("external landing away with no profile queued: nothing taken", r.profileless_away_taken, 0);
    failed |= expect_int_eq("external landing back after a profile-less landing away: taken",
                            r.back_after_profileless_taken, 1);
    failed |= expect_int_eq("external landing back after a profile-less landing away: filters start over",
                            r.back_after_profileless_cleared, 1);
    /* What the output and the decoder's symbol cache hold from before a landing on a new frequency is the old
       channel's: the landing flushes the output, so its generation moves and the decoder drops its cached symbols. A
       width-only landing on the same frequency keeps it. */
    failed |= expect_int_eq("external landing on a new frequency: output flushed", r.new_freq_flushed, 1);
    failed |= expect_int_eq("external landing on the same frequency, new width: output kept", r.same_freq_flushed, 0);
    failed |=
        expect_int_eq("external landing away with no profile queued: output flushed", r.profileless_away_flushed, 1);
    /* The peer asked again for the channel it is on: no new channel, so the output and the symbol cache stay. */
    failed |=
        expect_int_eq("repeated external landing with no profile queued: nothing taken", r.profileless_repeat_taken, 0);
    failed |=
        expect_int_eq("repeated external landing with no profile queued: output kept", r.profileless_repeat_flushed, 0);
    /* The engine saw the peer move (another leg sent it elsewhere and no landing followed): the output is flushed. */
    failed |=
        expect_int_eq("external landing after the peer moved with no landing: output flushed", r.moved_back_flushed, 1);
    return failed;
}

/* A landing with no profile queued (a rigctl peer's DMR or NXDN voice-channel tune) flushes the output the demod thread
 * writes. It parks the demod thread first, as a landing with a profile does: a block's output write that loaded the
 * ring's head before the flush would otherwise publish it after, putting the old channel's samples back under the new
 * generation. It purges the queued input with it, so only I/Q from after the move feeds the output a repeated tune
 * keeps. A repeated tune with nothing to flush parks nothing: raising the flag would drop or cut the block's output. */
static int
test_external_profileless_landing_waits_for_block(void) {
    rtl_stream_test_external_profileless_block_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    int failed = expect_int_eq("profile-less landing race hook",
                               rtl_stream_test_external_profileless_landing_against_block(&r), 0);
    failed |= expect_int_eq("profile-less landing during a block: waits for it", r.moved.landing_waited, 1);
    failed |=
        expect_int_eq("profile-less landing during a block: no flush before it ends", r.moved.flushed_during_block, 0);
    failed |= expect_int_eq("profile-less landing during a block: its output flushed", r.moved.block_output_left, 0);
    failed |= expect_int_eq("profile-less landing during a block: output flushed", r.moved.flushed, 1);
    /* The input queued before the move holds the old channel too: the landing purges it, as a controller retune does. */
    failed |= expect_int_eq("profile-less landing during a block: input purged", r.moved.input_purged, 1);
    /* So is an rtl_tcp reader's staged half slice, and the filter samples held back for look-ahead. */
    failed |= expect_int_eq("profile-less landing during a block: staged slice dropped", r.moved.staged_discarded, 1);
    failed |= expect_int_eq("profile-less landing during a block: filters start over", r.moved.filters_cleared, 1);
    failed |=
        expect_int_eq("profile-less landing during a block: discriminator starts over", r.moved.discriminator_reset, 1);
    failed |= expect_int_eq("profile-less landing during a block: resampler starts over", r.moved.resampler_reset, 1);
    failed |=
        expect_int_eq("profile-less landing during a block: CQPSK history starts over", r.moved.cqpsk_history_reset, 1);
    failed |= expect_int_eq("profile-less landing during a block: voice lane starts over", r.moved.voice_lane_reset, 1);
    /* A repeat with nothing to flush or apply leaves the block running and its whole output in place. */
    failed |= expect_int_eq("repeated landing during a block: does not park it", r.repeat.landing_waited, 0);
    failed |= expect_int_eq("repeated landing during a block: done while it runs", r.repeat.done_during_block, 1);
    failed |= expect_int_eq("repeated landing during a block: output kept", r.repeat.block_output_left, 64);
    failed |= expect_int_eq("repeated landing during a block: nothing flushed", r.repeat.flushed, 0);
    failed |= expect_int_eq("repeated landing during a block: input kept", r.repeat.input_purged, 0);
    failed |= expect_int_eq("repeated landing during a block: staged slice kept", r.repeat.staged_discarded, 0);
    failed |= expect_int_eq("repeated landing during a block: filters kept", r.repeat.filters_cleared, 0);
    failed |= expect_int_eq("repeated landing during a block: discriminator kept", r.repeat.discriminator_reset, 0);
    failed |= expect_int_eq("repeated landing during a block: resampler kept", r.repeat.resampler_reset, 0);
    failed |= expect_int_eq("repeated landing during a block: CQPSK history kept", r.repeat.cqpsk_history_reset, 0);
    failed |= expect_int_eq("repeated landing during a block: voice lane kept", r.repeat.voice_lane_reset, 0);
    /* On the CQPSK chain the Gardner delay line and the band-edge FLL's history start over on a move, and stay on a
       repeat. */
    failed |= expect_int_eq("CQPSK move: Gardner delay line starts over", r.cqpsk_moved.gardner_reset, 1);
    failed |= expect_int_eq("CQPSK move: band-edge history starts over", r.cqpsk_moved.band_edge_reset, 1);
    failed |= expect_int_eq("CQPSK move: differential symbol starts over", r.cqpsk_moved.cqpsk_history_reset, 1);
    failed |= expect_int_eq("CQPSK repeat: Gardner delay line kept", r.cqpsk_repeat.gardner_reset, 0);
    failed |= expect_int_eq("CQPSK repeat: band-edge history kept", r.cqpsk_repeat.band_edge_reset, 0);
    /* The reader's side: half a slice from the channel left never completes a slice with the landed channel's bytes. */
    int old_reached = -1;
    failed |= expect_int_eq("staged slice hook", rtl_device_test_tcp_staged_slice_across_discard(1, &old_reached), 0);
    failed |= expect_int_eq("staged slice across a discard: only the new channel's bytes", old_reached, 0);
    failed |= expect_int_eq("staged slice hook", rtl_device_test_tcp_staged_slice_across_discard(0, &old_reached), 0);
    failed |= expect_int_eq("staged slice with no discard: the old bytes go through", old_reached, 1);
    /* The reader's real chunk path, held between its restart check and its writes while a flush posts its request: the
       flush waits for the chunk to land, so the purge after it takes it; a wait that runs out poisons the chunk, so
       nothing of it survives the purge either way. */
    for (int expire = 0; expire <= 1; expire++) {
        int returned_mid_chunk = -1;
        int ring_floats = -1;
        int poison_cleared = -1;
        failed |= expect_int_eq(
            "chunk race hook",
            rtl_device_test_tcp_reader_chunk_race(expire, &returned_mid_chunk, &ring_floats, &poison_cleared), 0);
        failed |= expect_int_eq(expire ? "flush past its wait: returns while the chunk is held"
                                       : "flush during a chunk: waits for it",
                                returned_mid_chunk, expire ? 1 : 0);
        failed |= expect_int_eq(expire ? "flush past its wait: none of the chunk survives the purge"
                                       : "flush during a chunk: none of it survives the purge",
                                ring_floats, 0);
        failed |= expect_int_eq("chunk race: the chunk's end clears its poison", poison_cleared, 1);
    }
    /* A retune of the device's own drops the I byte the reader held and the Q that completes it. */
    int held_ring = -1;
    int held_first = -2;
    int held_after = -1;
    failed |= expect_int_eq("held pair hook",
                            rtl_device_test_tcp_staged_restart_held_pair(1, &held_ring, &held_first, &held_after), 0);
    failed |= expect_int_eq("device retune: no pair straddles the retune", held_ring, 0);
    failed |= expect_int_eq("device retune: the next pair starts on an I", held_first, 2);
    failed |= expect_int_eq("device retune: an odd byte held for its Q", held_after, 1);
    failed |= expect_int_eq("held pair hook",
                            rtl_device_test_tcp_staged_restart_held_pair(0, &held_ring, &held_first, &held_after), 0);
    failed |= expect_int_eq("no retune: the held I pairs with its Q", held_ring, 4);
    failed |= expect_int_eq("profile-less landing during a block: the gate is open again", r.gate_open_after, 1);
    return failed;
}

/* Whether a digital retune queued now lands on a receive family's landing (issue #583): the union of the published
 * analog family, an outstanding retune that lands a family, and the live requests still unsettled. The engine attaches
 * the digital family to a digital retune by it, and times the decoder for that landing, so each has to count: a width
 * edit queued behind an NFM target's retune, the NFM retune itself while the controller holds it queued or in flight,
 * the analog family it lands, and a digital-family retune queued or in flight on a front end already digital, which
 * lands where the digital family's prediction says, not at the live rate. A digital retune in flight does not hide the
 * analog family the stream still runs, and a plain retune beside one that lands a family does not hide it; a retune a
 * later live request superseded lands no family, and a profile a coalesced retune left behind for another target never
 * applies. */
static int
test_family_landing_after_pending(void) {
    rtl_stream_test_family_landing_after_pending_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    int failed = expect_int_eq("after-pending hook", rtl_stream_test_family_landing_after_pending(&r), 0);
    failed |= expect_int_eq("after-pending: digital only", r.digital_only, 0);
    failed |= expect_int_eq("after-pending: a queued NFM width request", r.width_queued, 1);
    failed |= expect_int_eq("after-pending: the public query sees the queued width", r.width_queued_public, 1);
    failed |=
        expect_int_eq("after-pending: the width still queued behind a digital retune in flight", r.width_retiring, 1);
    failed |= expect_int_eq("after-pending: retired by the digital retune's family", r.width_retired, 0);
    failed |= expect_int_eq("after-pending: the retired width reads replaced", r.width_outcome,
                            RTL_STREAM_RX_REQUEST_REPLACED);
    failed |= expect_int_eq("after-pending: a digital-family retune queued on a digital stream", r.digital_queued, 1);
    failed |= expect_int_eq("after-pending: a digital-family retune taken on a digital stream", r.digital_taken, 1);
    failed |= expect_int_eq("after-pending: that retune landed", r.digital_landed_on_digital, 0);
    failed |= expect_int_eq("after-pending: a queued digital-family retune superseded", r.digital_superseded_queued, 0);
    failed |= expect_int_eq("after-pending: a digital-family retune superseded after the take",
                            r.digital_superseded_taken, 0);
    failed |= expect_int_eq("after-pending: a stale queued digital-family profile", r.digital_stale_queued, 0);
    failed |= expect_int_eq("after-pending: an analog retune queued", r.analog_queued, 1);
    failed |= expect_int_eq("after-pending: an analog retune taken", r.analog_taken, 1);
    failed |= expect_int_eq("after-pending: an analog retune landed", r.analog_landed, 1);
    failed |= expect_int_eq("after-pending: a digital retune landed after it", r.digital_landed, 0);
    failed |= expect_int_eq("after-pending: back on the analog family", r.analog_live, 1);
    /* With no stream running no controller is read, but the published family is, which a stream closed on the analog
       family keeps: the answer rtl_stream_analog_family_active() gives. */
    failed |= expect_int_eq("after-pending: no stream, the analog family published", r.analog_live_public, 1);
    failed |= expect_int_eq("after-pending: live analog under a digital retune in flight", r.digital_in_flight, 1);
    failed |= expect_int_eq("after-pending: that digital retune landed", r.digital_left_analog, 0);
    failed |= expect_int_eq("after-pending: an analog retune superseded after the take", r.superseded_taken, 0);
    failed |= expect_int_eq("after-pending: the superseded retune landed", r.superseded_landed, 0);
    /* A union, not the newest word: the retune queued behind the one in flight does not hide it, and each lands a
       family. Two digital-family retunes each land where the digital family's prediction says. */
    failed |= expect_int_eq("after-pending: an analog retune in flight, a digital one queued behind it",
                            r.analog_in_flight_digital_queued, 1);
    failed |= expect_int_eq("after-pending: a digital retune in flight, an analog one queued behind it",
                            r.digital_in_flight_analog_queued, 1);
    failed |= expect_int_eq("after-pending: two digital retunes outstanding on a digital stream",
                            r.digital_in_flight_digital_queued, 1);
    /* A plain retune (no family) beside one that lands a family hides it neither queued nor in flight. */
    failed |= expect_int_eq("after-pending: a digital retune in flight, a plain one queued behind it",
                            r.digital_in_flight_plain_queued, 1);
    failed |= expect_int_eq("after-pending: a plain retune in flight, a digital one queued behind it",
                            r.plain_in_flight_digital_queued, 1);
    failed |= expect_int_eq("after-pending: an analog retune in flight, a plain one queued behind it",
                            r.analog_in_flight_plain_queued, 1);
    failed |= expect_int_eq("after-pending: a stale queued profile for another target", r.stale_queued, 0);
    failed |= expect_int_eq("after-pending: the stream ends on the digital family", r.landed_family, 0);
    return failed;
}

namespace {
/* Where a live republish lands on a stream already on the digital family (issue #583). */
struct live_landing_want {
    int cqpsk_enable;
    int output_kind;
    int channel_profile;
    int output_rate;
    int ted_sps;
};
} // namespace

/* Run @p c under DSD_NEO_CQPSK=@p cqpsk_env and check where it lands: @p want, on the digital family with no family
 * switch recorded, the request settled (or replaced, @p outcome), and nothing left outstanding. With @p predicted, the
 * landing is the prediction the decoder was timed for (rtl_stream_output_rate_for_family()). */
static int
expect_live_landing(const char* stage, const char* cqpsk_env, const rtl_stream_test_live_landing_case* c,
                    const live_landing_want* want, int predicted, int outcome,
                    rtl_stream_test_live_landing_result* out) {
    (void)dsd_test_setenv("DSD_NEO_CQPSK", cqpsk_env, 1);
    dsd_neo_config_init();
    DSD_MEMSET(out, 0, sizeof *out);
    char label[192];
    DSD_SNPRINTF(label, sizeof label, "%s: hook", stage);
    int failed = expect_int_eq(label, rtl_stream_test_live_digital_landing(c, out), 0);
    DSD_SNPRINTF(label, sizeof label, "%s: output kind", stage);
    failed |= expect_int_eq(label, out->output_kind, want->output_kind);
    DSD_SNPRINTF(label, sizeof label, "%s: CQPSK", stage);
    failed |= expect_int_eq(label, out->cqpsk_enable, want->cqpsk_enable);
    DSD_SNPRINTF(label, sizeof label, "%s: channel filter", stage);
    failed |= expect_int_eq(label, out->channel_profile, want->channel_profile);
    DSD_SNPRINTF(label, sizeof label, "%s: output rate", stage);
    failed |= expect_int_eq(label, out->output_rate, want->output_rate);
    DSD_SNPRINTF(label, sizeof label, "%s: TED", stage);
    failed |= expect_int_eq(label, out->ted_sps, want->ted_sps);
    if (predicted) {
        DSD_SNPRINTF(label, sizeof label, "%s: lands the predicted rate", stage);
        failed |= expect_int_eq(label, out->output_rate, out->predicted_output_rate);
    }
    DSD_SNPRINTF(label, sizeof label, "%s: stays on the digital family", stage);
    failed |= expect_int_eq(label, out->analog_family, 0);
    /* The stream opened digital: no switch is recorded, so its FSK channel profile still comes from its options. */
    DSD_SNPRINTF(label, sizeof label, "%s: no family switch recorded", stage);
    failed |= expect_int_eq(label, out->family_switch_noted, 0);
    DSD_SNPRINTF(label, sizeof label, "%s: request outcome", stage);
    failed |= expect_int_eq(label, out->request_outcome, outcome);
    DSD_SNPRINTF(label, sizeof label, "%s: nothing outstanding once landed", stage);
    failed |= expect_int_eq(label, out->outstanding_after, 0);
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    dsd_neo_config_init();
    return failed;
}

/* A live republish that the decoder timed for the digital family's landing lands there on a front end already on the
 * digital family, whichever order it and an outstanding retune that carries that family land in (issue #583). Under
 * DSD_NEO_CQPSK=0, with the device settled on 78125 Hz and the stream left on CQPSK by a P25 target with
 * modulation=cqpsk, a P25 target with no modulation under -mq is timed for the FSK discriminator at 48 kHz (10 samples
 * per symbol): the marked request lands there, with the P25 C4FM filter and the TED an open times for the demod rate,
 * alone; taken before the retune, which it superseded and which then lands only its centre; taken after that
 * superseded retune kept the stream on CQPSK; and after the retune itself landed the same prediction. While it is
 * queued the stream counts it as outstanding work that lands a family. A plain request, or a marked one a plain one
 * replaced in the queue, keeps today's behaviour: the profile's CQPSK state over the output chain the stream runs, its
 * TED timed for the complex rate (issue #806). A target whose CQPSK is its own choice keeps it over the override; under DSD_NEO_CQPSK=1 a landing from the
 * FSK discriminator drops the 48 kHz resampler for CQPSK at the demod rate. */
static int
test_live_republish_lands_where_it_was_timed(void) {
    const live_landing_want fsk_48k = {0, DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, DSD_CH_LPF_PROFILE_P25_C4FM, 48000,
                                       kLandingTedSps};
    const live_landing_want cqpsk_queued = {1, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, DSD_CH_LPF_PROFILE_P25_CQPSK,
                                            kForcedDemodRateHz, kLandingTedSps};
    const live_landing_want cqpsk_landed = {1, DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, DSD_CH_LPF_PROFILE_P25_CQPSK,
                                            kForcedDemodRateHz, kLandingTedSps};

    /* Where the stream stands once the retune has landed, before the republish does: a retune the republish superseded
       lands its centre only and keeps CQPSK at the demod rate; one that landed before it lands the prediction itself.
       0: the republish lands first, or there is no retune. */
    static const struct {
        const char* stage;
        int order;
        int retune_output_kind;
        int retune_output_rate;
    } orders[] = {
        {"marked landing alone", RTL_STREAM_TEST_LANDING_ALONE, 0, 0},
        {"marked landing before the retune", RTL_STREAM_TEST_LANDING_BEFORE_RETUNE, 0, 0},
        {"marked landing after the superseded retune", RTL_STREAM_TEST_LANDING_AFTER_SUPERSEDED,
         DSD_DEMOD_OUTPUT_SYMBOL_CQPSK, kForcedDemodRateHz},
        {"marked landing after the retune landed", RTL_STREAM_TEST_LANDING_AFTER_RETUNE,
         DSD_DEMOD_OUTPUT_FSK_DISCRIMINATOR, 48000},
    };

    rtl_stream_test_live_landing_result r;
    char label[192];
    int failed = 0;
    for (size_t i = 0; i < sizeof orders / sizeof orders[0]; i++) {
        const rtl_stream_test_live_landing_case c = {kForcedDemodRateHz, 1, 1, 1, 0, orders[i].order};
        failed |= expect_live_landing(orders[i].stage, "0", &c, &fsk_48k, 1, RTL_STREAM_RX_REQUEST_SETTLED, &r);
        DSD_SNPRINTF(label, sizeof label, "%s: the prediction", orders[i].stage);
        failed |= expect_int_eq(label, r.predicted_output_rate, 48000);
        DSD_SNPRINTF(label, sizeof label, "%s: counted while queued", orders[i].stage);
        failed |= expect_int_eq(label, r.outstanding_queued, 1);
        if (orders[i].retune_output_rate > 0) {
            DSD_SNPRINTF(label, sizeof label, "%s: output kind once the retune landed", orders[i].stage);
            failed |= expect_int_eq(label, r.retune_output_kind, orders[i].retune_output_kind);
            DSD_SNPRINTF(label, sizeof label, "%s: output rate once the retune landed", orders[i].stage);
            failed |= expect_int_eq(label, r.retune_output_rate, orders[i].retune_output_rate);
        }
    }

    /* A plain request keeps today's behaviour on a digital front end, and is not counted as outstanding. */
    const rtl_stream_test_live_landing_case plain = {kForcedDemodRateHz, 1, 1, 0, 0, RTL_STREAM_TEST_LANDING_ALONE};
    failed |= expect_live_landing("plain request", "0", &plain, &cqpsk_queued, 0, RTL_STREAM_RX_REQUEST_SETTLED, &r);
    failed |= expect_int_eq("plain request: not counted while queued", r.outstanding_queued, 0);
    /* A marked request a plain one replaced in the queue lands nothing of its own. */
    const rtl_stream_test_live_landing_case replaced = {
        kForcedDemodRateHz, 1, 1, 1, 0, RTL_STREAM_TEST_LANDING_REPLACED};
    failed |= expect_live_landing("replaced marked request", "0", &replaced, &cqpsk_queued, 0,
                                  RTL_STREAM_RX_REQUEST_REPLACED, &r);
    failed |= expect_int_eq("replaced marked request: not counted while queued", r.outstanding_queued, 0);

    /* modulation=cqpsk: the target's own CQPSK stands over DSD_NEO_CQPSK=0, timed for the demod rate. */
    const rtl_stream_test_live_landing_case own = {kForcedDemodRateHz, 1, 1, 1, 1, RTL_STREAM_TEST_LANDING_ALONE};
    failed |= expect_live_landing("target's own cqpsk", "0", &own, &cqpsk_landed, 1, RTL_STREAM_RX_REQUEST_SETTLED, &r);
    /* DSD_NEO_CQPSK=1 from the FSK discriminator at 48 kHz: CQPSK at the demod rate, without the resampler. */
    const rtl_stream_test_live_landing_case to_cqpsk = {kForcedDemodRateHz, 0, 0, 1, 0, RTL_STREAM_TEST_LANDING_ALONE};
    failed |=
        expect_live_landing("override onto cqpsk", "1", &to_cqpsk, &cqpsk_landed, 1, RTL_STREAM_RX_REQUEST_SETTLED, &r);
    failed |= expect_int_eq("override onto cqpsk: the prediction", r.predicted_output_rate, kForcedDemodRateHz);
    return failed;
}

/* The live family requests the stream accepts are counted, running stream or not, and a refused one is not (issue
 * #526): the -Y scanner compares the count across a row's outstanding retune, whose family a request counted meanwhile
 * has superseded. */
static int
test_live_family_request_count(void) {
    const uint32_t before = rtl_stream_live_family_request_count();
    int failed = expect_int_eq("digital request accepted",
                               rtl_stream_request_analog_profile(DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0), 0);
    failed |= expect_int_eq("accepted request counted", (int)(rtl_stream_live_family_request_count() - before), 1);
    failed |= expect_int_eq("width below the NFM range refused",
                            rtl_stream_request_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 1000), -1);
    failed |= expect_int_eq("refused request not counted", (int)(rtl_stream_live_family_request_count() - before), 1);
    const rtl_stream_test_retune_step supersede[] = {
        {DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500, 0, DSD_RX_FAMILY_DIGITAL, DSD_RX_FAMILY_DIGITAL,
         RTL_STREAM_TEST_QUEUED_NONE, 0},
    };
    rtl_stream_test_retune_landing r[1];
    DSD_MEMSET(r, 0, sizeof r);
    failed |= expect_int_eq("supersede hook", rtl_stream_test_retune_profile_sequence(supersede, 1U, r), 0);
    failed |=
        expect_int_eq("requests around a retune counted", (int)(rtl_stream_live_family_request_count() - before), 3);
    return failed;
}

/* The supersedes of a retune queued with no family are counted apart (issue #582): every accepted live analog request
 * and every scan leave (rtl_stream_supersede_familyless_retunes()). The -Y scanner compares the count across a row's
 * retune that carries no family, whose symbol profile an analog request counted meanwhile has superseded. A digital
 * request, the marked digital landing included, and a refused analog one are not counted. */
static int
test_familyless_retune_supersede_count(void) {
    const uint32_t before = rtl_stream_familyless_retune_supersedes();
    int failed = expect_int_eq("digital request accepted",
                               rtl_stream_request_analog_profile(DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0), 0);
    failed |= expect_int_eq("digital landing accepted", rtl_stream_request_digital_family_landing(0), 0);
    failed |=
        expect_int_eq("digital requests not counted", (int)(rtl_stream_familyless_retune_supersedes() - before), 0);
    failed |= expect_int_eq("width below the NFM range refused",
                            rtl_stream_request_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 1000), -1);
    failed |= expect_int_eq("refused analog request not counted",
                            (int)(rtl_stream_familyless_retune_supersedes() - before), 0);
    failed |= expect_int_eq("analog request accepted",
                            rtl_stream_request_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_AM, 0), 0);
    failed |= expect_int_eq("analog request counted", (int)(rtl_stream_familyless_retune_supersedes() - before), 1);
    rtl_stream_supersede_familyless_retunes();
    failed |= expect_int_eq("scan leave counted", (int)(rtl_stream_familyless_retune_supersedes() - before), 2);
    return failed;
}

static int
expect_waited(const char* label, uint64_t waited_ms, uint64_t min_ms, uint64_t max_ms) {
    if (waited_ms < min_ms || waited_ms >= max_ms) {
        DSD_FPRINTF(stderr, "FAIL: %s waited %llu ms, want [%llu, %llu)\n", label, (unsigned long long)waited_ms,
                    (unsigned long long)min_ms, (unsigned long long)max_ms);
        return 1;
    }
    return 0;
}

/* A Signal search visit bounds the decoder's radio read: an output that delivers nothing for 100 ms fails the read,
 * which the symbol readers take as an interruption, so a stalled input (an RTL-TCP stall, say) cannot hold the decoder
 * past the visit's deadlines and commands. The orchestrator reads with no decoder state, so the bound follows the
 * search's ownership of the tuner. Outside a search the read waits for the producer as it always has. */
static int
test_search_live_read_bound(void) {
    int got = 0;
    uint64_t waited_ms = 0U;
    static dsd_opts digital;
    static dsd_opts nfm;
    static dsd_opts am;
    DSD_MEMSET(&digital, 0, sizeof digital);
    digital.audio_in_type = AUDIO_IN_RTL;
    nfm = digital;
    nfm.analog_only = 1;
    nfm.monitor_input_audio = 1;
    nfm.analog_demod = DSD_ANALOG_DEMOD_FM;
    am = nfm;
    am.analog_demod = DSD_ANALOG_DEMOD_AM;
    int failed = expect_int_eq("search read hook",
                               rtl_stream_test_search_live_read_bound(7U, &digital, 3000, &got, &waited_ms), 0);
    failed |= expect_int_eq("a search's read gives up on a silent producer", got, -1);
    failed |= expect_waited("a search's read", waited_ms, 100U, 2000U);

    failed |= expect_int_eq("read hook outside a search",
                            rtl_stream_test_search_live_read_bound(0U, &digital, 300, &got, &waited_ms), 0);
    failed |= expect_int_eq("outside a search the read waits for the producer", got, 1);
    failed |= expect_waited("a read outside a search", waited_ms, 250U, 60000U);
    failed |=
        expect_int_eq("NFM read hook", rtl_stream_test_search_live_read_bound(0U, &nfm, 3000, &got, &waited_ms), 0);
    failed |= expect_int_eq("an idle NFM monitor yields without ending the stream", got, 0);
    failed |= expect_waited("an idle NFM read", waited_ms, 100U, 2000U);
    /* Issue #667 D8: an AM monitor's calls expire as NFM ones do, so it yields alike. The mode in force still decides
     * (issue #637): the same session with its monitor off waits for its producer again. */
    failed |= expect_int_eq("AM read hook", rtl_stream_test_search_live_read_bound(0U, &am, 3000, &got, &waited_ms), 0);
    failed |= expect_int_eq("an idle AM monitor yields without ending the stream", got, 0);
    failed |= expect_waited("an idle AM read", waited_ms, 100U, 2000U);
    static dsd_opts monitor_off;
    monitor_off = am;
    monitor_off.monitor_input_audio = 0;
    failed |= expect_int_eq("monitor-off read hook",
                            rtl_stream_test_search_live_read_bound(0U, &monitor_off, 300, &got, &waited_ms), 0);
    failed |= expect_int_eq("with the monitor off the read waits for the producer", got, 1);
    failed |= expect_waited("a monitor-off read", waited_ms, 250U, 60000U);
    return failed;
}

/* Issue #518 D4: the queued commands the live read asks after (dsd_runtime_controls_pending()), and the producer-side
 * events that change them or the device's stream while a read waits. */
static std::atomic<int> g_live_commands_pending{0};

static int
live_commands_pending(void) {
    return g_live_commands_pending.load();
}

static void
live_queue_command(void* ctx) {
    (void)ctx;
    g_live_commands_pending.store(1);
}

/* The recovery finished: the device has its stream again (the sample follows). */
static void
live_stream_back(void* ctx) {
    rtl_device_test_set_recovering(static_cast<struct rtl_device*>(ctx), 0);
}

static int
live_read(struct rtl_device* dev, uint64_t search_owner, const dsd_opts* live_opts, int want_no_stream,
          int event_after_ms, void (*event)(void*), void* event_ctx, int feed, int* got, uint64_t* waited_ms) {
    rtl_stream_test_live_read_request req = {};
    req.dev = dev;
    req.search_owner = search_owner;
    req.live_opts = live_opts;
    req.want_no_stream = want_no_stream;
    req.event_after_ms = event_after_ms;
    req.event = event;
    req.event_ctx = event_ctx;
    req.feed = feed;
    return rtl_stream_test_live_read(&req, got, waited_ms);
}

/* A live read for a hunt (issue #834): live_read() with the idle bound asked for, and DSD_RTL_READ_NO_STREAM too when
 * @p want_no_stream. The producer delivers one sample after @p feed_after_ms. */
static int
hunt_read(struct rtl_device* dev, uint64_t search_owner, const dsd_opts* live_opts, int want_no_stream,
          int feed_after_ms, int* got, uint64_t* waited_ms) {
    rtl_stream_test_live_read_request req = {};
    req.dev = dev;
    req.search_owner = search_owner;
    req.live_opts = live_opts;
    req.want_no_stream = want_no_stream;
    req.want_idle_bound = 1;
    req.event_after_ms = feed_after_ms;
    req.feed = 1;
    return rtl_stream_test_live_read(&req, got, waited_ms);
}

/* A read's first wait that lasts past the 100 ms bound, as on a host too busy to run the reader. */
static void
outlast_idle_bound(void) {
    const uint64_t until_ms = dsd_realtime_mono_ms() + 150U;
    while (dsd_realtime_mono_ms() < until_ms) {
        dsd_sleep_ms(1);
    }
}

static void
outlast_idle_bound_and_queue_command(void) {
    outlast_idle_bound();
    g_live_commands_pending.store(1);
}

/* One wait of a read on a device with no stream outlasts the idle bound, so the next poll finds both. The missing
 * stream is reported first: DSD_RTL_READ_NO_STREAM to a reader that asks for both, and a command queued meanwhile
 * yields. With neither, or on a stream, the hunt read comes back idle; a search's and an analog monitor's own bounds
 * still win. Leaves the device with no stream and no command queued. */
static int
test_no_stream_read_outlasting_idle_bound(struct rtl_device* dev, const dsd_opts* digital, const dsd_opts* nfm) {
    struct outlast_case {
        const char* label;
        const dsd_opts* live_opts;
        uint64_t search_owner;
        int no_stream;
        int want_no_stream;
        void (*after_wait)(void);
        int want;
    };

    const std::array<outlast_case, 6> cases = {{
        {"a long wait, no stream, a reader that asks for both", digital, 0U, 1, 1, outlast_idle_bound,
         DSD_RTL_READ_NO_STREAM},
        {"a long wait, no stream, a command queued during it", digital, 0U, 1, 0, outlast_idle_bound_and_queue_command,
         DSD_RTL_READ_YIELD},
        {"a long wait, no stream, no command", digital, 0U, 1, 0, outlast_idle_bound, DSD_RTL_READ_IDLE},
        {"a long wait on a stream, a reader that asks for both", digital, 0U, 0, 1, outlast_idle_bound,
         DSD_RTL_READ_IDLE},
        {"a long wait, no stream, a search's read", digital, 7U, 1, 1, outlast_idle_bound, -1},
        {"a long wait, no stream, an analog monitor's read", nfm, 0U, 1, 1, outlast_idle_bound, 0},
    }};
    int failed = 0;
    for (const outlast_case& c : cases) {
        rtl_device_test_set_recovering(dev, c.no_stream);
        rtl_stream_test_live_read_request req = {};
        req.dev = dev;
        req.search_owner = c.search_owner;
        req.live_opts = c.live_opts;
        req.want_no_stream = c.want_no_stream;
        req.want_idle_bound = 1;
        req.event_after_ms = 60000;
        req.after_wait = c.after_wait;
        int got = 1;
        uint64_t waited_ms = 0U;
        failed |= expect_int_eq(c.label, rtl_stream_test_live_read(&req, &got, &waited_ms), 0);
        failed |= expect_int_eq(c.label, got, c.want);
        g_live_commands_pending.store(0);
    }
    rtl_device_test_set_recovering(dev, 1);
    return failed;
}

/* Issue #834 (B2): a connected stream that stops delivering held the decoder's hunt read for as long as the stream
 * lasted, so neither queued commands nor a scan's service ran. A hunt read asks for the idle bound: after 100 ms with
 * no samples it returns DSD_RTL_READ_IDLE, the stream still running, a command queued or not (the decoder decides what
 * the idle read gives way to). A read that finds samples inside the bound takes them. Frame reads (no ask) keep waiting
 * for the producer, as test_search_live_read_bound() pins. The bounds beside it win: a Signal search's read still fails
 * (-1), an idle analog monitor's still returns 0 samples; with no stream a queued command still yields at once, and a
 * reader that asks for both takes DSD_RTL_READ_NO_STREAM first. */
static int
test_hunt_live_read_idle_bound(void) {
    auto digital_storage = std::make_unique<dsd_opts>();
    dsd_opts& digital = *digital_storage;
    auto nfm_storage = std::make_unique<dsd_opts>();
    dsd_opts& nfm = *nfm_storage;
    DSD_MEMSET(&digital, 0, sizeof digital);
    digital.audio_in_type = AUDIO_IN_RTL;
    nfm = digital;
    nfm.analog_only = 1;
    nfm.monitor_input_audio = 1;
    nfm.analog_demod = DSD_ANALOG_DEMOD_FM;
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    int failed = expect_int_eq("idle-bound device", dev != nullptr ? 1 : 0, 1);
    if (dev == nullptr) {
        return failed;
    }
    dsd_runtime_set_controls_pending(live_commands_pending);
    g_live_commands_pending.store(0);
    int got = 0;
    uint64_t waited_ms = 0U;

    failed |= expect_int_eq("stalled hunt read", hunt_read(dev, 0U, &digital, 0, 3000, &got, &waited_ms), 0);
    failed |= expect_int_eq("a hunt read on a connected stream that delivers nothing comes back idle", got,
                            DSD_RTL_READ_IDLE);
    failed |= expect_waited("a stalled hunt read", waited_ms, 100U, 2000U);

    failed |= expect_int_eq("prompt hunt read", hunt_read(dev, 0U, &digital, 0, 30, &got, &waited_ms), 0);
    failed |= expect_int_eq("a hunt read whose samples come inside the bound takes them", got, 1);

    g_live_commands_pending.store(1);
    failed |=
        expect_int_eq("stalled hunt read with a command", hunt_read(dev, 0U, &digital, 0, 3000, &got, &waited_ms), 0);
    failed |= expect_int_eq("with a stream a queued command meets the bound, and the read comes back idle", got,
                            DSD_RTL_READ_IDLE);
    failed |= expect_waited("a stalled hunt read with a command", waited_ms, 100U, 2000U);
    g_live_commands_pending.store(0);

    failed |=
        expect_int_eq("frame read", live_read(dev, 0U, &digital, 0, 300, nullptr, nullptr, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("a frame read (no ask) still waits for the producer", got, 1);
    failed |= expect_waited("a frame read", waited_ms, 250U, 60000U);

    failed |= expect_int_eq("search hunt read", hunt_read(dev, 7U, &digital, 0, 3000, &got, &waited_ms), 0);
    failed |= expect_int_eq("a search's read keeps its failed-read contract", got, -1);
    failed |= expect_int_eq("NFM hunt read", hunt_read(dev, 0U, &nfm, 0, 3000, &got, &waited_ms), 0);
    failed |= expect_int_eq("an idle analog monitor's read keeps its 0-sample contract", got, 0);

    rtl_device_test_set_recovering(dev, 1);
    failed |= expect_int_eq("no-stream hunt read", hunt_read(dev, 0U, &digital, 0, 3000, &got, &waited_ms), 0);
    failed |= expect_int_eq("no stream and no command: the hunt read comes back idle", got, DSD_RTL_READ_IDLE);
    failed |= expect_waited("a no-stream hunt read", waited_ms, 100U, 2000U);
    g_live_commands_pending.store(1);
    failed |=
        expect_int_eq("no-stream hunt read with a command", hunt_read(dev, 0U, &digital, 0, 3000, &got, &waited_ms), 0);
    failed |= expect_int_eq("no stream and a queued command: the hunt read yields at once", got, DSD_RTL_READ_YIELD);
    failed |= expect_waited("a yielding hunt read", waited_ms, 0U, 100U);
    g_live_commands_pending.store(0);
    failed |= expect_int_eq("no-stream reader's hunt read", hunt_read(dev, 0U, &digital, 1, 3000, &got, &waited_ms), 0);
    failed |=
        expect_int_eq("a reader that asks for both gets DSD_RTL_READ_NO_STREAM first", got, DSD_RTL_READ_NO_STREAM);
    failed |= test_no_stream_read_outlasting_idle_bound(dev, &digital, &nfm);

    /* The hunt's first read also asks to hear of an empty output before it waits (DSD_RTL_READ_EMPTY), to service a
       P25 watchdog beat. A queued command keeps its priority over that while the device has no stream: the read
       yields at once, so the decoder applies the command and starts no tune on the receiver being replaced. */
    rtl_stream_test_live_read_request empty_req = {};
    empty_req.dev = dev;
    empty_req.live_opts = &digital;
    empty_req.want_idle_bound = 1;
    empty_req.want_empty_return = 1;
    empty_req.event_after_ms = 3000;
    empty_req.feed = 1;
    g_live_commands_pending.store(1);
    failed |= expect_int_eq("no-stream empty-return read with a command",
                            rtl_stream_test_live_read(&empty_req, &got, &waited_ms), 0);
    failed |=
        expect_int_eq("no stream and a queued command: the empty-return read yields first", got, DSD_RTL_READ_YIELD);
    g_live_commands_pending.store(0);
    failed |= expect_int_eq("no-stream empty-return read", rtl_stream_test_live_read(&empty_req, &got, &waited_ms), 0);
    failed |=
        expect_int_eq("no stream and no command: the empty-return read says empty at once", got, DSD_RTL_READ_EMPTY);
    /* EMPTY is the first empty poll's answer, before any wait. The ring stays empty (the producer delivers nothing),
       and the read's own wait count says whether it waited, whatever the scheduler does. */
    rtl_device_test_set_recovering(dev, 0);
    empty_req.feed = 0;
    failed |=
        expect_int_eq("empty-return read on a stream", rtl_stream_test_live_read(&empty_req, &got, &waited_ms), 0);
    failed |=
        expect_int_eq("a stream with nothing buffered: the empty-return read says empty", got, DSD_RTL_READ_EMPTY);
    failed |= expect_int_eq("and says it at the first empty poll, before any wait",
                            static_cast<int>(rtl_stream_test_last_live_read_waits()), 0);

    dsd_runtime_set_controls_pending(nullptr);
    rtl_device_test_usb_gain_device_free(dev);
    return failed;
}

/* A block the signal search drops (it takes over the tuner) also forgets what a TETRA uplink look-ahead held: pushed
 * out later, those symbols would reach the decoder after the gap, spliced to whatever follows it. A block the search
 * does not drop leaves the look-ahead as it was. */
static int
test_signal_search_drop_forgets_uplink_lookahead(void) {
    int failed = 0;
    int dropped = -1;
    int live = -1;
    int dc_start = -1;
    rtl_stream_test_signal_search_drop(1, &dropped, &live, &dc_start);
    failed |= expect_int_eq("signal search drop: the DC blocker still waits for a block it filters", dc_start, 1);
    failed |= expect_int_eq("signal search drop: block dropped", dropped, 1);
    failed |= expect_int_eq("signal search drop: uplink look-ahead forgotten", live, 0);
    rtl_stream_test_signal_search_drop(0, &dropped, &live, &dc_start);
    failed |= expect_int_eq("no signal search: block kept", dropped, 0);
    failed |= expect_int_eq("no signal search: uplink look-ahead kept", live, 1);
    return failed;
}

/* A live read on an input with no stream at all (a USB stall recovery runs: the read sees the device recovering) gives
 * way to a queued command with DSD_RTL_READ_YIELD, at once or as soon as one is queued while it waits, so commands
 * apply during the outage (B3). It never yields without a command: then it waits for the stream as it always has. A
 * stream that is only delayed is still a stream: a queued command never cuts its read, which takes the sample when it
 * comes, as a read with no command does (delayed_stream_never_yields). A reader that asks for DSD_RTL_READ_NO_STREAM
 * (the EDACS analog call loop) gets it once per wait slice while there is no stream, and never a yield. The contracts
 * beside it hold with no stream as with one: a Signal search's read fails after 100 ms of nothing, and an idle NFM
 * monitor's returns 0 samples after 100 ms (search_failure_contract_kept, analog_zero_read_contract_kept); with a
 * command queued, a search's read with no stream yields at once like any other, and with a stream still fails. */
static int
test_live_read_without_stream(void) {
    auto digital_storage = std::make_unique<dsd_opts>();
    dsd_opts& digital = *digital_storage;
    auto nfm_storage = std::make_unique<dsd_opts>();
    dsd_opts& nfm = *nfm_storage;
    DSD_MEMSET(&digital, 0, sizeof digital);
    digital.audio_in_type = AUDIO_IN_RTL;
    nfm = digital;
    nfm.analog_only = 1;
    nfm.monitor_input_audio = 1;
    nfm.analog_demod = DSD_ANALOG_DEMOD_FM;
    /* Heap-held: the device keeps the fake's address in a global while it is installed. */
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    int failed = expect_int_eq("no-stream device", dev != nullptr ? 1 : 0, 1);
    if (dev == nullptr) {
        return failed;
    }
    dsd_runtime_set_controls_pending(live_commands_pending);
    int got = 0;
    uint64_t waited_ms = 0U;

    failed |= expect_int_eq("a device that is not recovering has a stream", rtl_device_has_stream(dev), 1);
    rtl_device_test_set_recovering(dev, 1);
    failed |= expect_int_eq("a recovering device has no stream", rtl_device_has_stream(dev), 0);
    failed |= expect_int_eq("no device, no stream", rtl_device_has_stream(nullptr), 0);

    g_live_commands_pending.store(1);
    failed |=
        expect_int_eq("yield read", live_read(dev, 0U, &digital, 0, 3000, nullptr, nullptr, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("no stream and a queued command: the read yields", got, DSD_RTL_READ_YIELD);
    failed |= expect_waited("a yielding read", waited_ms, 0U, 1000U);

    g_live_commands_pending.store(0);
    failed |= expect_int_eq("late command read",
                            live_read(dev, 0U, &digital, 0, 150, live_queue_command, nullptr, 0, &got, &waited_ms), 0);
    failed |= expect_int_eq("a command queued while the read waits with no stream: it yields", got, DSD_RTL_READ_YIELD);
    failed |= expect_waited("a read that yields to a later command", waited_ms, 140U, 2000U);

    g_live_commands_pending.store(0);
    failed |= expect_int_eq("no command read",
                            live_read(dev, 0U, &digital, 0, 300, live_stream_back, dev, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("no stream and no command: the read waits for the stream", got, 1);
    failed |= expect_waited("a read with no stream and no command", waited_ms, 250U, 60000U);

    /* delayed_stream_never_yields */
    g_live_commands_pending.store(1);
    failed |=
        expect_int_eq("delayed read", live_read(dev, 0U, &digital, 0, 300, nullptr, nullptr, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("a delayed stream with a queued command: the read takes the sample", got, 1);
    failed |= expect_waited("a delayed stream's read", waited_ms, 250U, 60000U);
    failed |= expect_int_eq("no device read",
                            live_read(nullptr, 0U, &digital, 0, 300, nullptr, nullptr, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("no device to say the stream is missing: the read takes the sample", got, 1);

    /* NO_STREAM to the reader that asks for it, with or without a command; never to a reader with a stream. */
    rtl_device_test_set_recovering(dev, 1);
    failed |= expect_int_eq("no-stream read",
                            live_read(dev, 0U, &digital, 1, 3000, nullptr, nullptr, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("a reader that asks gets DSD_RTL_READ_NO_STREAM, not a yield", got, DSD_RTL_READ_NO_STREAM);
    failed |= expect_waited("a no-stream read (one wait slice)", waited_ms, 5U, 1000U);
    const uint64_t slice_start = rtl_stream_no_stream_since_ms();
    const uint64_t slice_end = dsd_realtime_mono_ms();
    failed |= expect_int_eq("no-stream slice carries its start",
                            slice_start > 0U && slice_start <= slice_end && slice_end - slice_start >= 5U
                                && slice_end - slice_start < 2000U,
                            1);
    g_live_commands_pending.store(0);
    failed |= expect_int_eq("no-stream read without a command",
                            live_read(dev, 0U, &digital, 1, 3000, nullptr, nullptr, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("DSD_RTL_READ_NO_STREAM needs no command", got, DSD_RTL_READ_NO_STREAM);
    rtl_device_test_set_recovering(dev, 0);
    failed |= expect_int_eq("asking reader with a stream",
                            live_read(dev, 0U, &digital, 1, 300, nullptr, nullptr, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("with a stream the asking reader waits for the sample", got, 1);
    failed |= expect_waited("an asking reader's read with a stream", waited_ms, 250U, 60000U);

    /* search_failure_contract_kept, analog_zero_read_contract_kept */
    rtl_device_test_set_recovering(dev, 1);
    failed |= expect_int_eq("no-stream search read",
                            live_read(dev, 7U, &digital, 0, 3000, nullptr, nullptr, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("a search's read with no stream and no command still fails", got, -1);
    failed |= expect_waited("a search's read with no stream", waited_ms, 100U, 2000U);
    /* A search visit's read with no stream and a queued command yields at once, as any read does: the command applies
     * now (the decoder's yield outranks the search's interruption, and the engine loop runs the visit's deadlines on
     * the same pass), rather than after the visit's 100 ms bound. With a stream, a queued command changes nothing: the
     * search's read still fails after 100 ms of nothing. */
    g_live_commands_pending.store(1);
    failed |= expect_int_eq("no-stream search read with a command",
                            live_read(dev, 7U, &digital, 0, 3000, nullptr, nullptr, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("a search's read with no stream and a queued command yields", got, DSD_RTL_READ_YIELD);
    failed |= expect_waited("a search's yielding read", waited_ms, 0U, 100U);
    rtl_device_test_set_recovering(dev, 0);
    g_live_commands_pending.store(1);
    failed |= expect_int_eq("search read with a stream and a command",
                            live_read(dev, 7U, &digital, 0, 3000, nullptr, nullptr, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("a search's read with a stream and a queued command still fails", got, -1);
    failed |= expect_waited("a search's read with a stream and a command", waited_ms, 100U, 2000U);
    g_live_commands_pending.store(0);
    rtl_device_test_set_recovering(dev, 1);
    failed |= expect_int_eq("no-stream NFM read",
                            live_read(dev, 0U, &nfm, 0, 3000, nullptr, nullptr, 1, &got, &waited_ms), 0);
    failed |= expect_int_eq("an idle NFM monitor with no stream and no command still returns 0 samples", got, 0);
    failed |= expect_waited("an idle NFM read with no stream", waited_ms, 100U, 2000U);

    g_live_commands_pending.store(0);
    dsd_runtime_set_controls_pending(nullptr);
    rtl_device_test_usb_gain_device_free(dev);
    return failed;
}

/*
 * USB gain controls against a fake dongle that holds what the hardware would (B9, B10, compound rollback): demod
 * register 0x19, the tuner's gain mode and gain. Test mode and the digital AGC share register 0x19, and librtlsdr's
 * setter for each writes it whole.
 */
static const int kAutoGain = -100; /* RTL_AUTO_GAIN */
static const int kReg19Plain = 0x05;
static const int kReg19DigitalAgc = 0x25;
static const int kReg19TestMode = 0x03;
static const int kR82xxGains[] = {0,   9,   14,  27,  37,  77,  87,  125, 144, 157, 166, 197, 207, 229, 254,
                                  280, 297, 328, 338, 364, 372, 386, 402, 421, 434, 439, 445, 480, 496};
static const int kE4000Gains[] = {-10, 15, 40, 65, 90, 115, 140, 165, 190, 215, 240, 290, 340, 420};
static const int kFc0012Gains[] = {-99, -40, 71, 179, 192};

/* A dongle fresh from librtlsdr's baseband init (register 0x19 plain, tuner automatic) with @p gains as its table. */
static void
usb_gain_fake_init(rtl_device_test_usb_gain_fake* fake, const int* gains, size_t count) {
    DSD_MEMSET(fake, 0, sizeof *fake);
    fake->reg19 = kReg19Plain;
    for (size_t i = 0; i < count && i < sizeof fake->gains / sizeof fake->gains[0]; i++) {
        fake->gains[i] = gains[i];
    }
    fake->gain_count = (int)count;
}

/* The runtime config's RTL digital AGC under automatic gain. */
static void
usb_gain_set_digital_agc(int on) {
    (void)dsd_test_setenv("DSD_NEO_RTL_AGC", on ? "1" : "0", 1);
    dsd_neo_config_init();
}

/* The dongle holds @p reg19 and @p manual mode, and @p gain when manual. */
static int
expect_dongle(const char* label, const rtl_device_test_usb_gain_fake* fake, int reg19, int manual, int gain) {
    char what[192];
    int failed = 0;
    DSD_SNPRINTF(what, sizeof what, "%s: register 0x19", label);
    failed |= expect_int_eq(what, fake->reg19, reg19);
    DSD_SNPRINTF(what, sizeof what, "%s: tuner gain mode", label);
    failed |= expect_int_eq(what, fake->manual, manual);
    if (manual) {
        DSD_SNPRINTF(what, sizeof what, "%s: tuner gain", label);
        failed |= expect_int_eq(what, fake->gain, gain);
    }
    return failed;
}

/* The device reports @p manual mode, and @p gain when manual, as the dongle holds them. */
static int
expect_reported_gain(const char* label, struct rtl_device* dev, int manual, int gain) {
    char what[192];
    int failed = 0;
    DSD_SNPRINTF(what, sizeof what, "%s: reported auto", label);
    failed |= expect_int_eq(what, rtl_device_is_auto_gain(dev), manual ? 0 : 1);
    if (manual) {
        int got = 12345;
        DSD_SNPRINTF(what, sizeof what, "%s: gain read", label);
        failed |= expect_int_eq(what, rtl_device_get_tuner_gain(dev, &got), 0);
        DSD_SNPRINTF(what, sizeof what, "%s: reported gain", label);
        failed |= expect_int_eq(what, got, gain);
    }
    return failed;
}

/* The tuner gain one of the stream's callers left published: @p want_rc (0 a reading, -1 none), auto, or @p gain. */
static int
expect_published_gain(const char* label, int published_rc, int published_gain, int published_auto, int want_rc,
                      int want_auto, int want_gain) {
    char what[192];
    int failed = 0;
    DSD_SNPRINTF(what, sizeof what, "%s: published reading", label);
    failed |= expect_int_eq(what, published_rc, want_rc);
    if (want_rc == 0) {
        DSD_SNPRINTF(what, sizeof what, "%s: published auto", label);
        failed |= expect_int_eq(what, published_auto, want_auto);
        if (!want_auto) {
            DSD_SNPRINTF(what, sizeof what, "%s: published gain", label);
            failed |= expect_int_eq(what, published_gain, want_gain);
        }
    }
    return failed;
}

static int
test_usb_testmode_survives_gain_writes(void) {
    usb_gain_set_digital_agc(1);
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    usb_gain_fake_init(&fake, kR82xxGains, sizeof kR82xxGains / sizeof kR82xxGains[0]);
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        return expect_int_eq("testmode survives: device", 0, 1);
    }
    int failed = expect_int_eq("testmode on rc", rtl_device_set_testmode(dev, 1), 0);
    failed |= expect_dongle("testmode on", &fake, kReg19TestMode, 0, 0);
    failed |= expect_int_eq("auto gain under testmode rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_dongle("auto gain under testmode", &fake, kReg19TestMode, 0, 0);
    failed |= expect_int_eq("manual gain under testmode rc", rtl_device_set_gain(dev, 270), 0);
    failed |= expect_dongle("manual gain under testmode", &fake, kReg19TestMode, 1, 280);
    int selected = 0;
    failed |= expect_int_eq("nearest gain under testmode rc", rtl_device_set_gain_nearest(dev, 200, &selected), 0);
    failed |= expect_int_eq("nearest gain under testmode selected", selected, 197);
    failed |= expect_dongle("nearest gain under testmode", &fake, kReg19TestMode, 1, 197);
    rtl_device_test_usb_gain_device_free(dev);
    return failed;
}

static int
test_usb_testmode_off_keeps_digital_agc(void) {
    usb_gain_set_digital_agc(1);
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    usb_gain_fake_init(&fake, kR82xxGains, sizeof kR82xxGains / sizeof kR82xxGains[0]);
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        return expect_int_eq("testmode off: device", 0, 1);
    }
    /* A configured DSD_NEO_RTL_TESTMODE=0 asserts test mode off at every start. */
    int failed = expect_int_eq("auto gain rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_dongle("auto gain", &fake, kReg19DigitalAgc, 0, 0);
    failed |= expect_int_eq("testmode off under auto rc", rtl_device_set_testmode(dev, 0), 0);
    failed |= expect_dongle("testmode off under auto keeps digital AGC", &fake, kReg19DigitalAgc, 0, 0);
    failed |= expect_reported_gain("testmode off under auto", dev, 0, 0);

    failed |= expect_int_eq("manual gain rc", rtl_device_set_gain(dev, 197), 0);
    failed |= expect_int_eq("testmode off under manual rc", rtl_device_set_testmode(dev, 0), 0);
    failed |= expect_dongle("testmode off under manual", &fake, kReg19Plain, 1, 197);

    usb_gain_set_digital_agc(0);
    failed |= expect_int_eq("auto gain, digital AGC configured off rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_int_eq("testmode off, digital AGC configured off rc", rtl_device_set_testmode(dev, 0), 0);
    failed |= expect_dongle("testmode off, digital AGC configured off", &fake, kReg19Plain, 0, 0);
    usb_gain_set_digital_agc(1);
    rtl_device_test_usb_gain_device_free(dev);
    return failed;
}

static int
test_usb_testmode_turned_off_restores_agc(void) {
    usb_gain_set_digital_agc(1);
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    usb_gain_fake_init(&fake, kR82xxGains, sizeof kR82xxGains / sizeof kR82xxGains[0]);
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        return expect_int_eq("testmode turned off: device", 0, 1);
    }
    int failed = expect_int_eq("auto gain rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_int_eq("testmode on rc", rtl_device_set_testmode(dev, 1), 0);
    failed |= expect_int_eq("auto gain again rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_dongle("auto gain again under testmode", &fake, kReg19TestMode, 0, 0);
    failed |= expect_int_eq("testmode turned off rc", rtl_device_set_testmode(dev, 0), 0);
    failed |= expect_dongle("testmode turned off under auto", &fake, kReg19DigitalAgc, 0, 0);

    failed |= expect_int_eq("testmode on again rc", rtl_device_set_testmode(dev, 1), 0);
    failed |= expect_int_eq("manual gain under testmode rc", rtl_device_set_gain(dev, 197), 0);
    failed |= expect_int_eq("testmode turned off under manual rc", rtl_device_set_testmode(dev, 0), 0);
    failed |= expect_dongle("testmode turned off under manual", &fake, kReg19Plain, 1, 197);

    /* A refused test-mode write changes nothing, so the next gain change does not resolve register 0x19 to it. */
    failed |= expect_int_eq("auto gain before refusal rc", rtl_device_set_gain(dev, kAutoGain), 0);
    fake.reg19_fault.fail_value_set = 1;
    fake.reg19_fault.fail_value = kReg19TestMode;
    failed |= expect_int_eq("refused testmode on fails", rtl_device_set_testmode(dev, 1) < 0 ? 1 : 0, 1);
    failed |= expect_dongle("refused testmode on", &fake, kReg19DigitalAgc, 0, 0);
    fake.reg19_fault.fail_value_set = 0;
    failed |= expect_int_eq("auto gain after refusal rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_dongle("auto gain after refused testmode", &fake, kReg19DigitalAgc, 0, 0);
    rtl_device_test_usb_gain_device_free(dev);
    return failed;
}

static int
test_usb_nearest_gain_accepts_negative_e4000_gain(void) {
    usb_gain_set_digital_agc(1);
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    usb_gain_fake_init(&fake, kE4000Gains, sizeof kE4000Gains / sizeof kE4000Gains[0]);
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        return expect_int_eq("negative nearest: device", 0, 1);
    }
    int failed = expect_int_eq("auto gain rc", rtl_device_set_gain(dev, kAutoGain), 0);
    int selected = 12345;
    failed |= expect_int_eq("nearest -2.0 dB rc", rtl_device_set_gain_nearest(dev, -20, &selected), 0);
    failed |= expect_int_eq("nearest -2.0 dB selects the E4K's -1.0 dB", selected, -10);
    failed |= expect_dongle("nearest -2.0 dB", &fake, kReg19Plain, 1, -10);
    failed |= expect_reported_gain("nearest -2.0 dB", dev, 1, -10);

    /* Both of the stream's nearest-gain callers, from automatic gain each time. */
    int published_rc = 0;
    int published_gain = 0;
    int published_auto = 0;
    const int callers[] = {RTL_STREAM_TEST_GAIN_RETUNE_MANUAL, RTL_STREAM_TEST_GAIN_AUTOGAIN};
    const char* names[] = {"retune", "autogain"};
    for (size_t i = 0; i < sizeof callers / sizeof callers[0]; i++) {
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "%s caller from auto", names[i]);
        failed |= expect_int_eq(label,
                                rtl_stream_test_apply_gain(dev, RTL_STREAM_TEST_GAIN_RETUNE_AUTO, 0, &published_rc,
                                                           &published_gain, &published_auto),
                                0);
        failed |= expect_published_gain(label, published_rc, published_gain, published_auto, 0, 1, 0);
        DSD_SNPRINTF(label, sizeof label, "%s caller -2.0 dB", names[i]);
        failed |= expect_int_eq(
            label, rtl_stream_test_apply_gain(dev, callers[i], -20, &published_rc, &published_gain, &published_auto),
            0);
        failed |= expect_published_gain(label, published_rc, published_gain, published_auto, 0, 0, -10);
        failed |= expect_dongle(label, &fake, kReg19Plain, 1, -10);
    }
    rtl_device_test_usb_gain_device_free(dev);
    return failed;
}

static int
test_usb_nearest_gain_lookup_failure_is_error(void) {
    usb_gain_set_digital_agc(1);
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    usb_gain_fake_init(&fake, kR82xxGains, sizeof kR82xxGains / sizeof kR82xxGains[0]);
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        return expect_int_eq("lookup failure: device", 0, 1);
    }
    int failed = expect_int_eq("auto gain rc", rtl_device_set_gain(dev, kAutoGain), 0);
    const int tables[] = {-1, 0}; /* the lookup fails; the table is empty */
    for (size_t i = 0; i < sizeof tables / sizeof tables[0]; i++) {
        char label[96];
        fake.gain_count = tables[i];
        const int mode_calls = fake.mode_calls;
        const int gain_calls = fake.gain_calls;
        int selected = 12345;
        DSD_SNPRINTF(label, sizeof label, "nearest with gain table %d fails", tables[i]);
        failed |= expect_int_eq(label, rtl_device_set_gain_nearest(dev, 197, &selected) < 0 ? 1 : 0, 1);
        failed |= expect_int_eq(label, selected, 12345);
        DSD_SNPRINTF(label, sizeof label, "manual gain with gain table %d fails", tables[i]);
        failed |= expect_int_eq(label, rtl_device_set_gain(dev, 197) < 0 ? 1 : 0, 1);
        int published_rc = 0;
        int published_gain = 0;
        int published_auto = 0;
        DSD_SNPRINTF(label, sizeof label, "retune caller with gain table %d", tables[i]);
        failed |= expect_int_eq(label,
                                rtl_stream_test_apply_gain(dev, RTL_STREAM_TEST_GAIN_RETUNE_MANUAL, 197, &published_rc,
                                                           &published_gain, &published_auto)
                                        < 0
                                    ? 1
                                    : 0,
                                1);
        failed |= expect_published_gain(label, published_rc, published_gain, published_auto, 0, 1, 0);
        DSD_SNPRINTF(label, sizeof label, "autogain caller with gain table %d", tables[i]);
        failed |= expect_int_eq(label,
                                rtl_stream_test_apply_gain(dev, RTL_STREAM_TEST_GAIN_AUTOGAIN, 197, &published_rc,
                                                           &published_gain, &published_auto)
                                        < 0
                                    ? 1
                                    : 0,
                                1);
        failed |= expect_published_gain(label, published_rc, published_gain, published_auto, 0, 1, 0);
        DSD_SNPRINTF(label, sizeof label, "gain table %d: nothing written", tables[i]);
        failed |= expect_int_eq(label, fake.mode_calls - mode_calls + fake.gain_calls - gain_calls, 0);
        failed |= expect_dongle(label, &fake, kReg19DigitalAgc, 0, 0);
        failed |= expect_reported_gain(label, dev, 0, 0);
    }
    rtl_device_test_usb_gain_device_free(dev);
    return failed;
}

static int
test_usb_manual_gain_partial_failure_rolls_back(void) {
    usb_gain_set_digital_agc(1);
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    usb_gain_fake_init(&fake, kR82xxGains, sizeof kR82xxGains / sizeof kR82xxGains[0]);
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        return expect_int_eq("rollback: device", 0, 1);
    }
    /* From automatic gain: the digital AGC write and the manual mode take, the tuner refuses 28.0 dB. With two verified
     * attempts, each writes register 0x19, the mode and the gain; the rollback then writes the mode and register 0x19
     * once more. */
    (void)dsd_test_setenv("DSD_NEO_RTL_VERIFY_ATTEMPTS", "2", 1);
    dsd_neo_config_init();
    int failed = expect_int_eq("auto gain rc", rtl_device_set_gain(dev, kAutoGain), 0);
    fake.gain_fault.fail_value_set = 1;
    fake.gain_fault.fail_value = 280;
    const int reg19_calls = fake.reg19_calls;
    const int mode_calls = fake.mode_calls;
    const int gain_calls = fake.gain_calls;
    int selected = 12345;
    failed |= expect_int_eq("refused gain from auto fails", rtl_device_set_gain_nearest(dev, 270, &selected) < 0, 1);
    failed |= expect_int_eq("refused gain from auto: register 0x19 writes", fake.reg19_calls - reg19_calls, 3);
    failed |= expect_int_eq("refused gain from auto: mode writes", fake.mode_calls - mode_calls, 3);
    failed |= expect_int_eq("refused gain from auto: gain writes", fake.gain_calls - gain_calls, 2);
    (void)dsd_test_unsetenv("DSD_NEO_RTL_VERIFY_ATTEMPTS");
    dsd_neo_config_init();
    failed |= expect_dongle("refused gain from auto rolled back", &fake, kReg19DigitalAgc, 0, 0);
    failed |= expect_reported_gain("refused gain from auto", dev, 0, 0);
    failed |= expect_int_eq("refused gain from auto: state known", rtl_device_test_usb_gain_unknown(dev), 0);

    /* From a manual gain: the previous gain comes back. */
    failed |= expect_int_eq("manual 19.7 dB rc", rtl_device_set_gain_nearest(dev, 197, &selected), 0);
    failed |= expect_int_eq("refused gain from manual fails", rtl_device_set_gain(dev, 270) < 0, 1);
    failed |= expect_dongle("refused gain from manual rolled back", &fake, kReg19Plain, 1, 197);
    failed |= expect_reported_gain("refused gain from manual", dev, 1, 197);

    /* Under test mode the rollback keeps register 0x19 on test mode. */
    failed |= expect_int_eq("auto gain again rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_int_eq("testmode on rc", rtl_device_set_testmode(dev, 1), 0);
    failed |=
        expect_int_eq("refused gain under testmode fails", rtl_device_set_gain_nearest(dev, 270, &selected) < 0, 1);
    failed |= expect_dongle("refused gain under testmode rolled back", &fake, kReg19TestMode, 0, 0);
    failed |= expect_int_eq("testmode off rc", rtl_device_set_testmode(dev, 0), 0);
    failed |= expect_dongle("testmode off after rollback", &fake, kReg19DigitalAgc, 0, 0);

    /* The stream's callers publish the rolled-back gain. */
    int published_rc = 0;
    int published_gain = 0;
    int published_auto = 0;
    failed |= expect_int_eq("retune caller refused gain fails",
                            rtl_stream_test_apply_gain(dev, RTL_STREAM_TEST_GAIN_RETUNE_MANUAL, 270, &published_rc,
                                                       &published_gain, &published_auto)
                                < 0,
                            1);
    failed |=
        expect_published_gain("retune caller after rollback", published_rc, published_gain, published_auto, 0, 1, 0);
    failed |= expect_int_eq("manual 19.7 dB again rc", rtl_device_set_gain_nearest(dev, 197, &selected), 0);
    failed |= expect_int_eq("autogain caller refused gain fails",
                            rtl_stream_test_apply_gain(dev, RTL_STREAM_TEST_GAIN_AUTOGAIN, 270, &published_rc,
                                                       &published_gain, &published_auto)
                                < 0,
                            1);
    failed |= expect_published_gain("autogain caller after rollback", published_rc, published_gain, published_auto, 0,
                                    0, 197);
    failed |= expect_dongle("autogain caller rolled back", &fake, kReg19Plain, 1, 197);

    /* An earlier step refused: the digital AGC write fails the change like the others (it is no longer a warning to
     * continue past), and so does the manual mode, each rolled back to automatic gain. */
    fake.gain_fault.fail_value_set = 0;
    failed |= expect_int_eq("auto gain before step refusals rc", rtl_device_set_gain(dev, kAutoGain), 0);
    fake.reg19_fault.fail_value_set = 1;
    fake.reg19_fault.fail_value = kReg19Plain;
    failed |= expect_int_eq("refused digital AGC off fails", rtl_device_set_gain(dev, 197) < 0, 1);
    failed |= expect_dongle("refused digital AGC off", &fake, kReg19DigitalAgc, 0, 0);
    failed |= expect_reported_gain("refused digital AGC off", dev, 0, 0);
    fake.reg19_fault.fail_value_set = 0;
    fake.mode_fault.fail_value_set = 1;
    fake.mode_fault.fail_value = 1;
    failed |= expect_int_eq("refused manual mode fails", rtl_device_set_gain(dev, 197) < 0, 1);
    failed |= expect_dongle("refused manual mode rolled back", &fake, kReg19DigitalAgc, 0, 0);
    failed |= expect_reported_gain("refused manual mode", dev, 0, 0);
    rtl_device_test_usb_gain_device_free(dev);
    return failed;
}

static int
test_usb_rollback_failure_marks_unknown(void) {
    usb_gain_set_digital_agc(1);
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    usb_gain_fake_init(&fake, kR82xxGains, sizeof kR82xxGains / sizeof kR82xxGains[0]);
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        return expect_int_eq("rollback failure: device", 0, 1);
    }
    int published_rc = 0;
    int published_gain = 0;
    int published_auto = 0;
    int failed = expect_int_eq("auto gain rc",
                               rtl_stream_test_apply_gain(dev, RTL_STREAM_TEST_GAIN_RETUNE_AUTO, 0, &published_rc,
                                                          &published_gain, &published_auto),
                               0);
    /* The tuner refuses 28.0 dB, and then refuses going back to automatic. */
    fake.gain_fault.fail_value_set = 1;
    fake.gain_fault.fail_value = 280;
    fake.mode_fault.fail_value_set = 1;
    fake.mode_fault.fail_value = 0;
    failed |= expect_int_eq("refused gain and rollback fails",
                            rtl_stream_test_apply_gain(dev, RTL_STREAM_TEST_GAIN_RETUNE_MANUAL, 270, &published_rc,
                                                       &published_gain, &published_auto)
                                < 0,
                            1);
    failed |= expect_int_eq("failed rollback marks the gain unknown", rtl_device_test_usb_gain_unknown(dev), 1);
    failed |= expect_published_gain("failed rollback publishes no reading", published_rc, published_gain,
                                    published_auto, -1, 0, 0);
    failed |= expect_int_eq("unknown gain mode is not reported", rtl_device_is_auto_gain(dev), -1);
    int got = 12345;
    failed |= expect_int_eq("unknown gain is not read", rtl_device_get_tuner_gain(dev, &got) < 0, 1);
    failed |= expect_int_eq("unknown gain leaves the value alone", got, 12345);

    /* The next change that takes makes the state known again. */
    fake.gain_fault.fail_value_set = 0;
    fake.mode_fault.fail_value_set = 0;
    failed |= expect_int_eq("gain after unknown rc",
                            rtl_stream_test_apply_gain(dev, RTL_STREAM_TEST_GAIN_RETUNE_MANUAL, 200, &published_rc,
                                                       &published_gain, &published_auto),
                            0);
    failed |= expect_int_eq("gain after unknown: state known", rtl_device_test_usb_gain_unknown(dev), 0);
    failed |= expect_published_gain("gain after unknown", published_rc, published_gain, published_auto, 0, 0, 197);
    failed |= expect_dongle("gain after unknown", &fake, kReg19Plain, 1, 197);
    failed |= expect_reported_gain("gain after unknown", dev, 1, 197);
    rtl_device_test_usb_gain_device_free(dev);

    /* A fresh device's first gain change has no earlier state to go back to. */
    usb_gain_fake_init(&fake, kR82xxGains, sizeof kR82xxGains / sizeof kR82xxGains[0]);
    dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        return failed | expect_int_eq("fresh device", 0, 1);
    }
    fake.gain_fault.fail_value_set = 1;
    fake.gain_fault.fail_value = 280;
    int selected = 12345;
    failed |= expect_int_eq("fresh device refused gain fails", rtl_device_set_gain_nearest(dev, 270, &selected) < 0, 1);
    failed |= expect_int_eq("fresh device refused gain: unknown", rtl_device_test_usb_gain_unknown(dev), 1);
    failed |= expect_int_eq("fresh device refused gain: mode not reported", rtl_device_is_auto_gain(dev), -1);
    rtl_device_test_usb_gain_device_free(dev);
    return failed;
}

/* Issue #963: the digital AGC flag a USB device stamps on its levels is what this process last wrote to register 0x19:
 * 1 after a write of it took with the digital AGC on, 0 after one with it off or one that failed; a control that never
 * reached the write leaves it as it was. The tuner's automatic gain alone does not set it. */
static int
expect_level_digital_agc(const char* label, const struct rtl_device* dev, int want) {
    char what[192];
    DSD_SNPRINTF(what, sizeof what, "%s: published digital AGC flag", label);
    return expect_int_eq(what, rtl_device_test_level_digital_agc(dev), want);
}

static int
usb_level_digital_agc_failures(rtl_device_test_usb_gain_fake& fake, struct rtl_device* dev) {
    /* A refused manual gain whose rollback took: the automatic gain from before stays in effect. */
    int failed = expect_int_eq("level: auto gain rc", rtl_device_set_gain(dev, kAutoGain), 0);
    fake.gain_fault.fail_value_set = 1;
    fake.gain_fault.fail_value = 280;
    failed |= expect_int_eq("level: refused gain fails", rtl_device_set_gain(dev, 270) < 0, 1);
    failed |= expect_dongle("level: refused gain rolled back", &fake, kReg19DigitalAgc, 0, 0);
    failed |= expect_level_digital_agc("refused gain rolled back", dev, 1);
    fake.gain_fault.fail_value_set = 0;

    /* A refused test-mode write: the last write failed, so 0 until a write of it takes. */
    fake.reg19_fault.fail_value_set = 1;
    fake.reg19_fault.fail_value = kReg19TestMode;
    failed |= expect_int_eq("level: refused testmode fails", rtl_device_set_testmode(dev, 1) < 0, 1);
    failed |= expect_int_eq("level: refused testmode left the AGC on", fake.reg19, kReg19DigitalAgc);
    failed |= expect_level_digital_agc("refused testmode", dev, 0);
    fake.reg19_fault.fail_value_set = 0;
    failed |= expect_int_eq("level: testmode off after refused testmode rc", rtl_device_set_testmode(dev, 0), 0);
    failed |= expect_level_digital_agc("testmode off after refused testmode", dev, 1);
    fake.reg19_fault.fail_value_set = 1;
    fake.reg19_fault.fail_value = kReg19TestMode;
    failed |= expect_int_eq("level: refused testmode again fails", rtl_device_set_testmode(dev, 1) < 0, 1);
    failed |= expect_level_digital_agc("refused testmode again", dev, 0);
    fake.reg19_fault.fail_value_set = 0;
    failed |= expect_int_eq("level: auto gain after refused testmode rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_level_digital_agc("auto gain after refused testmode", dev, 1);

    /* A refused manual gain whose rollback to automatic is refused too. */
    fake.gain_fault.fail_value_set = 1;
    fake.gain_fault.fail_value = 280;
    fake.mode_fault.fail_value_set = 1;
    fake.mode_fault.fail_value = 0;
    failed |= expect_int_eq("level: refused gain and rollback fails", rtl_device_set_gain(dev, 270) < 0, 1);
    failed |= expect_int_eq("level: failed rollback marks the gain unknown", rtl_device_test_usb_gain_unknown(dev), 1);
    /* The request wrote the digital AGC off before its tuner gain was refused; the rollback was refused at the tuner,
       before its register step: the flag is what was last written. */
    failed |= expect_int_eq("level: failed rollback leaves the AGC off", fake.reg19, kReg19Plain);
    failed |= expect_level_digital_agc("failed rollback", dev, 0);
    fake.gain_fault.fail_value_set = 0;
    fake.mode_fault.fail_value_set = 0;
    /* A test-mode write that takes puts register 0x19 as the record says, whatever the tuner's gain state: the digital
       AGC wanted, so 1, and the tuner's gain stays unknown. */
    failed |= expect_int_eq("level: testmode off while unknown rc", rtl_device_set_testmode(dev, 0), 0);
    failed |= expect_int_eq("level: testmode off while unknown writes the AGC", fake.reg19, kReg19DigitalAgc);
    failed |= expect_level_digital_agc("testmode off while the gain is unknown", dev, 1);
    failed |= expect_int_eq("level: the gain stays unknown", rtl_device_test_usb_gain_unknown(dev), 1);
    failed |= expect_int_eq("level: auto gain after unknown rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_level_digital_agc("auto gain after unknown", dev, 1);

    /* Automatic gain with the digital AGC on, then another automatic request whose tuner write and rollback are both
       refused: neither reached register 0x19, which still holds the digital AGC, and the flag stays 1. */
    fake.mode_fault.fail_value_set = 1;
    fake.mode_fault.fail_value = 0;
    failed |= expect_int_eq("level: refused auto gain fails", rtl_device_set_gain(dev, kAutoGain) < 0, 1);
    failed |=
        expect_int_eq("level: refused auto gain leaves the gain unknown", rtl_device_test_usb_gain_unknown(dev), 1);
    failed |= expect_int_eq("level: refused auto gain leaves the AGC on", fake.reg19, kReg19DigitalAgc);
    failed |= expect_level_digital_agc("refused auto gain and rollback", dev, 1);
    fake.mode_fault.fail_value_set = 0;
    return failed;
}

static int
test_usb_level_digital_agc(void) {
    usb_gain_set_digital_agc(1);
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    usb_gain_fake_init(&fake, kR82xxGains, sizeof kR82xxGains / sizeof kR82xxGains[0]);
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        return expect_int_eq("level digital AGC: device", 0, 1);
    }
    /* Nothing wrote register 0x19 yet: the dongle's state is its own. */
    int failed = expect_level_digital_agc("fresh device", dev, 0);
    failed |= expect_int_eq("level: auto gain rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_level_digital_agc("automatic gain, digital AGC", dev, 1);
    /* Test mode holds register 0x19. */
    failed |= expect_int_eq("level: testmode on rc", rtl_device_set_testmode(dev, 1), 0);
    failed |= expect_level_digital_agc("test mode on", dev, 0);
    failed |= expect_int_eq("level: manual gain under testmode rc", rtl_device_set_gain(dev, 197), 0);
    failed |= expect_level_digital_agc("manual gain under test mode", dev, 0);
    failed |= expect_int_eq("level: auto gain under testmode rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_level_digital_agc("auto gain under test mode", dev, 0);
    failed |= expect_int_eq("level: testmode off rc", rtl_device_set_testmode(dev, 0), 0);
    failed |= expect_level_digital_agc("test mode off", dev, 1);
    int selected = 0;
    failed |= expect_int_eq("level: nearest gain rc", rtl_device_set_gain_nearest(dev, 200, &selected), 0);
    failed |= expect_level_digital_agc("nearest manual gain", dev, 0);
    /* The tuner's automatic gain alone (DSD_NEO_RTL_AGC=0) is not looked at. */
    usb_gain_set_digital_agc(0);
    failed |= expect_int_eq("level: auto gain, digital AGC off rc", rtl_device_set_gain(dev, kAutoGain), 0);
    failed |= expect_level_digital_agc("automatic gain, digital AGC off", dev, 0);
    failed |= expect_int_eq("level: testmode off, digital AGC off rc", rtl_device_set_testmode(dev, 0), 0);
    failed |= expect_level_digital_agc("test mode off, digital AGC off", dev, 0);
    failed |= expect_int_eq("level: manual gain again rc", rtl_device_set_gain(dev, 197), 0);
    failed |= expect_level_digital_agc("manual gain again", dev, 0);
    usb_gain_set_digital_agc(1);
    failed |= usb_level_digital_agc_failures(fake, dev);
    rtl_device_test_usb_gain_device_free(dev);

    /* A fresh device's failed first change: nothing was written, so the flag stays at its initial 0. */
    usb_gain_fake_init(&fake, kR82xxGains, sizeof kR82xxGains / sizeof kR82xxGains[0]);
    dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        return failed | expect_int_eq("level: fresh device", 0, 1);
    }
    fake.mode_fault.fail_value_set = 1;
    fake.mode_fault.fail_value = 0;
    failed |= expect_int_eq("level: fresh device refused auto gain fails", rtl_device_set_gain(dev, kAutoGain) < 0, 1);
    failed |= expect_level_digital_agc("fresh device refused change", dev, 0);
    rtl_device_test_usb_gain_device_free(dev);
    return failed;
}

static int
test_autogain_target_commits_applied_gain(void) {
    usb_gain_set_digital_agc(1);
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    usb_gain_fake_init(&fake, kR82xxGains, sizeof kR82xxGains / sizeof kR82xxGains[0]);
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        return expect_int_eq("supervisor device", 0, 1);
    }
    int failed = 0;
    for (int stage = 0; stage < 3; stage++) {
        fake.gain_fault.fail_value_set = 1;
        fake.gain_fault.fail_value = 280;
        const int initial = stage == 2 ? 330 : 197;
        const int seed = stage == 1 ? 280 : 330;
        failed |= expect_int_eq("refused supervisor gain keeps target",
                                rtl_stream_test_autogain_target(dev, stage, initial, seed), initial);
        fake.gain_fault.fail_value_set = 0;
        failed |= expect_int_eq("supervisor keeps the target it requested",
                                rtl_stream_test_autogain_target(dev, stage, 250, stage == 1 ? 200 : 250), 200);
        int gain = 0;
        failed |= expect_int_eq("supervisor gain reading", rtl_device_get_tuner_gain(dev, &gain), 0);
        failed |= expect_int_eq("supervisor applies the quantized gain", gain, 197);
    }
    rtl_device_test_usb_gain_device_free(dev);
    return failed;
}

/* The gain in @p gains nearest @p target, as the device picks it (the first of two equally near). */
static int
nearest_table_gain(const int* gains, size_t count, int target) {
    int nearest = gains[0];
    for (size_t i = 1; i < count; i++) {
        if (llabs((long long)target - gains[i]) < llabs((long long)target - nearest)) {
            nearest = gains[i];
        }
    }
    return nearest;
}

/* The supervisor's manual steps on a tuner with @p gains, from manual gain @p start: @p steps of them on clipping
 * (stage 2, 5 dB down) or on low input (stage 3, 3 dB up), each from the target the one before left. Each step's gain
 * must be main's: the supervisor's target accumulates the requested steps, clamped to 0..49 dB, and the device sets
 * the gain nearest it. Returns the gain after the last step (-1000 without a device); a step off main's fails *failed. */
static int
autogain_steps(const char* name, const int* gains, size_t count, int start, int stage, int steps, int* failed) {
    const auto fake_owner = std::make_unique<rtl_device_test_usb_gain_fake>();
    rtl_device_test_usb_gain_fake& fake = *fake_owner;
    usb_gain_fake_init(&fake, gains, count);
    struct rtl_device* dev = rtl_device_test_usb_gain_device(&fake);
    if (!dev) {
        *failed |= expect_int_eq(name, 0, 1);
        return -1000;
    }
    int selected = 0;
    int gain = -1000;
    *failed |= expect_int_eq(name, rtl_device_set_gain_nearest(dev, start, &selected), 0);
    int target = start;
    int model = start;
    for (int i = 0; i < steps; i++) {
        model += stage == 2 ? -50 : 30;
        model = model < 0 ? 0 : (model > 490 ? 490 : model);
        target = rtl_stream_test_autogain_target(dev, stage, target, 300);
        char label[160];
        DSD_SNPRINTF(label, sizeof label, "%s: step %d target", name, i + 1);
        *failed |= expect_int_eq(label, target, model);
        DSD_SNPRINTF(label, sizeof label, "%s: step %d gain", name, i + 1);
        *failed |= expect_int_eq(label, rtl_device_get_tuner_gain(dev, &gain), 0);
        *failed |= expect_int_eq(label, gain, nearest_table_gain(gains, count, model));
    }
    rtl_device_test_usb_gain_device_free(dev);
    return gain;
}

/* A coarse gain table rounds a single step back to the gain already set; the supervisor's accumulating target still
 * reaches the next entry, both ways, as on main. A fine table (R820T) steps exactly as on main. */
static int
test_autogain_steps_reach_coarse_entries(void) {
    usb_gain_set_digital_agc(1);
    const size_t e4000 = sizeof kE4000Gains / sizeof kE4000Gains[0];
    const size_t fc0012 = sizeof kFc0012Gains / sizeof kFc0012Gains[0];
    const size_t r82xx = sizeof kR82xxGains / sizeof kR82xxGains[0];
    int failed = 0;
    /* E4000, low input at 34 dB: 37 rounds to 34, 40 reaches 42. */
    failed |=
        expect_int_eq("E4000 rises to 42 dB", autogain_steps("E4000 up", kE4000Gains, e4000, 340, 3, 2, &failed), 420);
    /* E4000, clipping at 42 dB: 37 rounds to 34. */
    failed |= expect_int_eq("E4000 falls to 34 dB",
                            autogain_steps("E4000 down", kE4000Gains, e4000, 420, 2, 1, &failed), 340);
    /* FC0012, clipping at 17.9 dB: 12.9 rounds to 17.9, 7.9 reaches 7.1. */
    failed |= expect_int_eq("FC0012 falls to 7.1 dB",
                            autogain_steps("FC0012 down", kFc0012Gains, fc0012, 179, 2, 2, &failed), 71);
    /* FC0012, low input at 7.1 dB: 10.1 rounds to 7.1, 13.1 reaches 17.9. */
    failed |= expect_int_eq("FC0012 rises to 17.9 dB",
                            autogain_steps("FC0012 up", kFc0012Gains, fc0012, 71, 3, 2, &failed), 179);
    /* R820T: every step lands where main's does. */
    failed |=
        expect_int_eq("R820T rises as on main", autogain_steps("R820T up", kR82xxGains, r82xx, 197, 3, 8, &failed),
                      nearest_table_gain(kR82xxGains, r82xx, 197 + (8 * 30)));
    failed |=
        expect_int_eq("R820T falls as on main", autogain_steps("R820T down", kR82xxGains, r82xx, 480, 2, 8, &failed),
                      nearest_table_gain(kR82xxGains, r82xx, 480 - (8 * 50)));
    return failed;
}

static int
test_soapy_gain_readback(void) {
    int failed = 0;
    for (int named = 0; named < 2; named++) {
        rtl_device_test_soapy_gain_fake fake{};
        fake.gain_db = 19.7;
        fake.selected_db = 28.0;
        struct rtl_device* dev = rtl_device_test_soapy_gain_device(&fake, named);
        if (!dev) {
            return failed; /* SoapySDR is optional. */
        }
        const int expected = named ? 197 : 280;
        int selected = -999;
        failed |= expect_int_eq("Soapy nearest result", rtl_device_set_gain_nearest(dev, 270, &selected), 0);
        failed |= expect_int_eq("Soapy nearest actual gain", selected, expected);
        failed |= expect_int_eq("Soapy explicit stages preserved", fake.writes, named ? 0 : 1);
        int published_rc = -1;
        int published_gain = 0;
        int published_auto = -1;
        failed |= expect_int_eq("Soapy manual retune result",
                                rtl_stream_test_apply_gain(dev, RTL_STREAM_TEST_GAIN_RETUNE_MANUAL, 270, &published_rc,
                                                           &published_gain, &published_auto),
                                0);
        failed |= expect_published_gain("Soapy retune readback", published_rc, published_gain, published_auto, 0, 0,
                                        expected);
        if (!named) {
            fake.refuse = 1;
            selected = -999;
            failed |=
                expect_int_eq("Soapy refused gain status", rtl_device_set_gain_nearest(dev, 300, &selected) < 0, 1);
            failed |= expect_int_eq("Soapy refused gain leaves output", selected, -999);
        }
        rtl_device_test_soapy_gain_device_free(dev);
    }
    return failed;
}

/* The TETRA mixer bound at a DSP rate, 2*pi*8000/rate rad/sample. */
static double
tetra_pre_limit(int rate_hz) {
    return 2.0 * 3.14159265358979323846 * 8000.0 / (double)rate_hz;
}

static double
clamp_double(double x, double lo, double hi) {
    return x > hi ? hi : (x < lo ? lo : x);
}

/* Every frequency decision a retune reset makes applies to the combined estimate pre_freq + freq, by the existing
 * reset plan: a hop with no seed and a PPM correction or a rate jump of 4x clear both parts; a stream gap, a CQPSK
 * reacquire, a retune that stays on its centre and rate (where a refused retune finalizes) and a moderate rate change
 * keep the combined value (rescaled to the new rate) and split it again: up to the bound at the new rate in the
 * mixer, the rest in the FLL. Off the TETRA chain the whole value goes to the FLL. Every reset but a CQPSK reacquire
 * restarts the mixer phasor. */
static int
expect_fll_mixer_retune_policy(void) {
    int failed = 0;
    const uint32_t kCc = 770418750U;
    const uint32_t kVc = 769668750U;
    const double tol = 1e-6;

    struct clear_case {
        const char* label;
        const char* reason;
        uint32_t next_center;
        int previous_rate;
        int next_rate;
    };

    const clear_case clears[] = {
        {"TETRA uncached hop clears both", "frequency", kVc, 72000, 72000},
        {"TETRA PPM correction clears both", "ppm-correction", kCc, 72000, 72000},
        {"TETRA fresh stream clears both", "fresh-stream", kCc, 72000, 72000},
        {"TETRA rate x4 up clears both", "frequency", kCc, 36000, 144000},
        {"TETRA rate x4 down clears both", "frequency", kCc, 144000, 36000},
    };
    for (const clear_case& c : clears) {
        rtl_stream_test_fll_mixer_retune_result r = {};
        const int rc = rtl_stream_test_fll_mixer_retune(c.reason, 1, 0.5f, 0.4f, kCc, c.next_center, c.previous_rate,
                                                        c.next_rate, &r);
        char label[160];
        DSD_SNPRINTF(label, sizeof label, "%s: helper rc", c.label);
        failed |= expect_int_eq(label, rc, 0);
        DSD_SNPRINTF(label, sizeof label, "%s: plan resets", c.label);
        failed |= expect_int_eq(label, r.reset_retained_fll, 1);
        DSD_SNPRINTF(label, sizeof label, "%s: mixer", c.label);
        failed |= expect_double_near(label, r.pre_after, 0.0, 0.0);
        DSD_SNPRINTF(label, sizeof label, "%s: FLL", c.label);
        failed |= expect_double_near(label, r.freq_after, 0.0, 0.0);
        DSD_SNPRINTF(label, sizeof label, "%s: phasor", c.label);
        failed |=
            expect_double_near(label, std::fabs(r.phasor_re_after - 1.0) + std::fabs(r.phasor_im_after), 0.0, 0.0);
    }

    struct keep_case {
        const char* label;
        const char* reason;
        int tetra_chain;
        int previous_rate;
        int next_rate;
        int phasor_kept;
    };

    const keep_case keeps[] = {
        {"TETRA stream gap keeps the combined estimate", RTL_STREAM_GAP_REASON_USB_RECOVERY, 1, 72000, 72000, 0},
        {"TETRA same-centre same-rate retune keeps the combined estimate", "frequency", 1, 72000, 72000, 0},
        {"TETRA CQPSK reacquire keeps the combined estimate", "cqpsk-reacquire", 1, 72000, 72000, 1},
        {"TETRA rate change rescales and splits at the new rate", "frequency", 1, 72000, 36000, 0},
        {"TETRA rate change up rescales and splits", "frequency", 1, 72000, 144000, 0},
        {"inactive stream gap puts the whole estimate in the FLL", RTL_STREAM_GAP_REASON_TCP_RECONNECT, 0, 72000, 72000,
         0},
    };
    for (const keep_case& c : keeps) {
        rtl_stream_test_fll_mixer_retune_result r = {};
        const float pre = c.tetra_chain ? 0.5f : 0.3f;
        const float freq = c.tetra_chain ? 0.4f : 0.2f;
        const int rc = rtl_stream_test_fll_mixer_retune(c.reason, c.tetra_chain, pre, freq, kCc, kCc, c.previous_rate,
                                                        c.next_rate, &r);
        const double total = ((double)pre + (double)freq) * (double)c.previous_rate / (double)c.next_rate;
        const double limit = c.tetra_chain ? tetra_pre_limit(c.next_rate) : 0.0;
        const double want_pre = clamp_double(total, -limit, limit);
        const double want_freq = clamp_double(total - want_pre, -1.0, 1.0);
        char label[160];
        DSD_SNPRINTF(label, sizeof label, "%s: helper rc", c.label);
        failed |= expect_int_eq(label, rc, 0);
        DSD_SNPRINTF(label, sizeof label, "%s: plan keeps", c.label);
        failed |= expect_int_eq(label, r.reset_retained_fll, 0);
        DSD_SNPRINTF(label, sizeof label, "%s: total before", c.label);
        failed |= expect_double_near(label, r.total_before, (double)pre + (double)freq, tol);
        DSD_SNPRINTF(label, sizeof label, "%s: mixer", c.label);
        failed |= expect_double_near(label, r.pre_after, want_pre, tol);
        DSD_SNPRINTF(label, sizeof label, "%s: FLL", c.label);
        failed |= expect_double_near(label, r.freq_after, want_freq, tol);
        DSD_SNPRINTF(label, sizeof label, "%s: phasor", c.label);
        if (c.phasor_kept) {
            failed |= expect_double_near(label, std::fabs(r.phasor_re_after - 0.6) + std::fabs(r.phasor_im_after - 0.8),
                                         0.0, tol);
        } else {
            failed |=
                expect_double_near(label, std::fabs(r.phasor_re_after - 1.0) + std::fabs(r.phasor_im_after), 0.0, 0.0);
        }
    }

    /* The seed cache holds the combined estimate: leave the control channel, hop to a voice channel with no seed (both
     * parts clear), and come back at another DSP rate to the control channel's combined value, split at that rate. */
    struct cache_case {
        const char* label;
        int tetra_chain;
        float pre;
        float freq;
        int cc_rate;
        int return_rate;
    };

    const cache_case caches[] = {
        {"TETRA cached hop, same rate", 1, 0.5f, 0.4f, 72000, 72000},
        {"TETRA cached hop, half rate", 1, 0.5f, 0.4f, 72000, 36000},
        {"TETRA cached hop, double rate", 1, 0.5f, 0.4f, 72000, 144000},
        {"inactive cached hop", 0, 0.0f, 0.3f, 48000, 48000},
    };
    for (const cache_case& c : caches) {
        rtl_stream_test_fll_mixer_cache_result r = {};
        const int rc =
            rtl_stream_test_fll_mixer_cache_round_trip(c.tetra_chain, c.pre, c.freq, c.cc_rate, c.return_rate, &r);
        const double total = ((double)c.pre + (double)c.freq) * (double)c.cc_rate / (double)c.return_rate;
        const double limit = c.tetra_chain ? tetra_pre_limit(c.return_rate) : 0.0;
        const double want_pre = clamp_double(total, -limit, limit);
        const double want_freq = clamp_double(total - want_pre, -1.0, 1.0);
        char label[160];
        DSD_SNPRINTF(label, sizeof label, "%s: helper rc", c.label);
        failed |= expect_int_eq(label, rc, 0);
        DSD_SNPRINTF(label, sizeof label, "%s: uncached hop resets", c.label);
        failed |= expect_int_eq(label, r.hop_reset, 1);
        DSD_SNPRINTF(label, sizeof label, "%s: uncached hop clears the mixer", c.label);
        failed |= expect_double_near(label, r.hop_pre_after, 0.0, 0.0);
        DSD_SNPRINTF(label, sizeof label, "%s: uncached hop clears the FLL", c.label);
        failed |= expect_double_near(label, r.hop_freq_after, 0.0, 0.0);
        DSD_SNPRINTF(label, sizeof label, "%s: return restores the seed", c.label);
        failed |= expect_int_eq(label, r.return_restored, 1);
        DSD_SNPRINTF(label, sizeof label, "%s: restored mixer", c.label);
        failed |= expect_double_near(label, r.return_pre_after, want_pre, tol);
        DSD_SNPRINTF(label, sizeof label, "%s: restored FLL", c.label);
        failed |= expect_double_near(label, r.return_freq_after, want_freq, tol);
    }
    return failed;
}

/* A retune's drain wait is bounded in real time: on an output no reader takes it waits the 50 ms default and clears
 * what is left, never a count of sleeps a coarse timer tick stretches. */
static int
test_retune_drain_wait_bound(void) {
    /* Pinned, so an exported override (an immediate clear, another drain time) cannot change what is measured. */
    (void)dsd_test_setenv("DSD_NEO_OUTPUT_CLEAR_ON_RETUNE", "0", 1);
    (void)dsd_test_setenv("DSD_NEO_RETUNE_DRAIN_MS", "50", 1);
    dsd_neo_config_init();
    uint64_t waited_ms = 0U;
    size_t used_after = 1U;
    int failed = expect_int_eq("drain wait ran", rtl_stream_test_retune_drain_wait(64U, &waited_ms, &used_after), 0);
    failed |= expect_waited("a retune's drain wait on an output no reader takes", waited_ms, 45U, 500U);
    failed |= expect_int_eq("a drain that timed out clears the output", (int)used_after, 0);
    (void)dsd_test_unsetenv("DSD_NEO_OUTPUT_CLEAR_ON_RETUNE");
    (void)dsd_test_unsetenv("DSD_NEO_RETUNE_DRAIN_MS");
    dsd_neo_config_init();
    return failed;
}

/* The waits again with a Windows-like 15 ms timer tick (IO_RTL_RETUNE_PREPARE failed on the Windows runner when a
 * 150 ms delay counted as 150 one-millisecond sleeps took 2 s). Only where the linker wraps dsd_sleep_ms. */
static int
test_waits_under_coarse_timer_tick(void) {
#if defined(DSD_NEO_TEST_SLEEP_WRAP)
    g_sleep_tick_ms.store(15U, std::memory_order_relaxed);
    int failed = test_retune_drain_wait_bound();
    failed |= test_live_read_without_stream();
    failed |= test_hunt_live_read_idle_bound();
    g_sleep_tick_ms.store(0U, std::memory_order_relaxed);
    return failed;
#else
    DSD_FPRINTF(stderr, "SKIP: coarse timer tick cases need GNU ld --wrap\n");
    return 0;
#endif
}

int
main(void) {
    dsd_neo_log_set_tap(capture_error_log, NULL);
    size_t used_after = 0U;
    size_t ring_pending = 0U;
    int cache_pending = 0;
    int drained = 0;
    uint32_t generation_before = 0U;
    uint32_t generation_after = 0U;

    /*
     * Retune preparation is split between output drain state, cached symbols,
     * and replay event boundaries. The helper calls below cover each state
     * transition without starting a live RTL worker thread.
     */
    int rc = rtl_stream_test_prepare_reconfigure_input(8U, &used_after, &generation_before, &generation_after);

    int failed = test_autogain_target_commits_applied_gain() | test_autogain_steps_reach_coarse_entries()
                 | test_soapy_gain_readback();
    failed |= expect_int_eq("prepare reconfigure input rc", rc, 0);
    failed |= expect_size_eq("retune gate clears queued output", used_after, 0U);
    failed |= expect_generation_changed("retune gate bumps output generation", generation_before, generation_after);

    rc = rtl_stream_test_retune_output_pending(0U, 3, &ring_pending, &cache_pending, &drained);
    failed |= expect_int_eq("retune pending helper rc", rc, 0);
    failed |= expect_size_eq("retune drain sees empty ring", ring_pending, 0U);
    failed |= expect_int_eq("retune drain sees cached symbols", cache_pending, 3);
    failed |= expect_int_eq("cached symbols do not block retune drain", drained, 1);

    rc = rtl_stream_test_retune_output_pending(5U, 0, &ring_pending, &cache_pending, &drained);
    failed |= expect_int_eq("retune ring pending helper rc", rc, 0);
    failed |= expect_size_eq("retune drain sees queued ring", ring_pending, 5U);
    failed |= expect_int_eq("retune drain sees empty cache", cache_pending, 0);
    failed |= expect_int_eq("queued ring keeps retune drain open", drained, 0);

    rc = rtl_stream_test_retune_output_pending(0U, 0, &ring_pending, &cache_pending, &drained);
    failed |= expect_int_eq("retune drained helper rc", rc, 0);
    failed |= expect_size_eq("retune drain sees drained ring", ring_pending, 0U);
    failed |= expect_int_eq("retune drain sees drained cache", cache_pending, 0);
    failed |= expect_int_eq("retune drain reports drained", drained, 1);

    cache_pending = -1;
    rc = rtl_stream_test_tune_result_output_drain(RTL_STREAM_TUNE_TIMEOUT, 5U, 3, &used_after, &cache_pending,
                                                  &generation_before, &generation_after);
    failed |= expect_int_eq("timeout tune drain helper rc", rc, 0);
    failed |= expect_size_eq("timeout tune leaves output for controller boundary", used_after, 5U);
    failed |= expect_int_eq("timeout tune leaves cache for controller boundary", cache_pending, 3);
    failed |= expect_generation_eq("timeout tune defers output generation", generation_before, generation_after);

    int read_while_pending = -1;
    int read_after_failed_completion = -1;
    int read_after_recovery = -1;
    size_t used_while_pending = 0U;
    generation_before = 0U;
    generation_after = 0U;
    rc = rtl_stream_test_tune_timeout_read_gate(5U, &read_while_pending, &used_while_pending,
                                                &read_after_failed_completion, &read_after_recovery, &generation_before,
                                                &generation_after);
    failed |= expect_int_eq("tune timeout read gate helper rc", rc, 0);
    failed |= expect_int_eq("tune timeout blocks queued output", read_while_pending, 0);
    failed |= expect_size_eq("tune timeout preserves queued output", used_while_pending, 5U);
    failed |=
        expect_generation_changed("tune timeout invalidates handed-off samples", generation_before, generation_after);
    failed |= expect_int_eq("failed completion reopens recovered output", read_after_failed_completion, 1);
    failed |= expect_int_eq("successful recovery reopens queued output", read_after_recovery, 1);

    cache_pending = -1;
    rc = rtl_stream_test_tune_result_output_drain(RTL_STREAM_TUNE_DEFERRED, 5U, 3, &used_after, &cache_pending,
                                                  &generation_before, &generation_after);
    failed |= expect_int_eq("deferred tune drain helper rc", rc, 0);
    failed |= expect_size_eq("deferred tune leaves queued output", used_after, 5U);
    failed |= expect_int_eq("deferred tune leaves cached symbols", cache_pending, 3);
    failed |= expect_generation_eq("deferred tune keeps output generation", generation_before, generation_after);
    failed |= expect_int_eq("ok completion result keeps tune ok",
                            dsd_rtl_stream_test_tune_completion_result(RTL_STREAM_TUNE_OK, RTL_STREAM_TUNE_OK),
                            RTL_STREAM_TUNE_OK);
    failed |= expect_int_eq("failed completion result maps tune failed",
                            dsd_rtl_stream_test_tune_completion_result(RTL_STREAM_TUNE_OK, RTL_STREAM_TUNE_FAILED),
                            RTL_STREAM_TUNE_FAILED);
    failed |= expect_int_eq("timeout completion result keeps timeout",
                            dsd_rtl_stream_test_tune_completion_result(RTL_STREAM_TUNE_TIMEOUT, RTL_STREAM_TUNE_FAILED),
                            RTL_STREAM_TUNE_TIMEOUT);
    failed |= expect_int_eq("committed retune failure reports tune ok",
                            dsd_rtl_stream_test_manual_retune_completion_result(-5, 1, 0, 855000000U, 855000000U),
                            RTL_STREAM_TUNE_OK);
    failed |= expect_int_eq("uncommitted retune failure reports tune failed",
                            dsd_rtl_stream_test_manual_retune_completion_result(-5, 1, 0, 855000000U, 851000000U),
                            RTL_STREAM_TUNE_FAILED);
    failed |= expect_int_eq("failed retune without reconfigure reports tune failed",
                            dsd_rtl_stream_test_manual_retune_completion_result(-5, 0, 0, 855000000U, 855000000U),
                            RTL_STREAM_TUNE_FAILED);
    failed |= expect_int_eq("retune refused for its analog width on its own centre reports tune failed",
                            dsd_rtl_stream_test_manual_retune_completion_result(-1, 1, 1, 855000000U, 855000000U),
                            RTL_STREAM_TUNE_FAILED);

    /*
     * Failed tune and capture-setting paths reconcile staged frequency/rate state
     * back to the applied RTL configuration, while accepted PPM changes survive a
     * later retune failure.
     */
    long int reconciled_opts_freq = 0;
    uint32_t reconciled_capture_freq = 0U;
    rc = dsd_rtl_stream_test_tune_failure_reconciles_applied(855000000U, 851000000U, &reconciled_opts_freq,
                                                             &reconciled_capture_freq);
    failed |= expect_int_eq("failed tune reconcile helper rc", rc, 0);
    failed |= expect_int_eq("failed tune rolls caller freq back to applied", (int)reconciled_opts_freq, 851000000);
    failed |= expect_int_eq("failed tune restores applied capture center", (int)reconciled_capture_freq, 851240000);

    int first_completion_result = -1;
    int second_completion_result = -1;
    rc = dsd_rtl_stream_test_retune_completion_result_binding(&first_completion_result, &second_completion_result);
    failed |= expect_int_eq("retune completion result binding helper rc", rc, 0);
    failed |= expect_int_eq("first completion keeps failed result", first_completion_result, RTL_STREAM_TUNE_FAILED);
    failed |= expect_int_eq("second completion keeps ok result", second_completion_result, RTL_STREAM_TUNE_OK);

    TaggedTuneCompletionState tagged_completion = {};
    uint32_t owner_freq_hz = 0U;
    uint32_t owner_profile_freq_hz = 0U;
    uint64_t owner_token = 0U;
    int owner_completion_result = RTL_STREAM_TUNE_OK;
    const uint64_t expected_owner_token = UINT64_C(0x1111222233334444);
    rtl_stream_register_tune_completion_callback(tagged_tune_completion, &tagged_completion);
    rc = rtl_stream_test_tagged_retune_ownership(expected_owner_token, 0U, RTL_STREAM_TUNE_FAILED, &owner_freq_hz,
                                                 &owner_profile_freq_hz, &owner_token, &owner_completion_result);
    rtl_stream_register_tune_completion_callback(nullptr, nullptr);
    failed |= expect_int_eq("tagged retune ownership helper rc", rc, 0);
    failed |= expect_int_eq("untagged contender preserves owner frequency", (int)owner_freq_hz, 855000000);
    failed |= expect_int_eq("untagged contender preserves owner profile", (int)owner_profile_freq_hz, 855000000);
    failed |= expect_u64_eq("untagged contender preserves owner token", owner_token, expected_owner_token);
    failed |= expect_int_eq("failed owner completion is retained", owner_completion_result, RTL_STREAM_TUNE_FAILED);
    failed |= expect_int_eq("failed owner completion is published once", tagged_completion.calls, 1);
    failed |= expect_u64_eq("failed owner completion keeps request token", tagged_completion.request_id,
                            expected_owner_token);
    failed |=
        expect_int_eq("failed owner callback keeps terminal result", tagged_completion.result, RTL_STREAM_TUNE_FAILED);

    failed |= expect_int_eq("retune without controller is rejected",
                            dsd_rtl_stream_test_retune_without_controller_rejected(), 1);

    uint32_t full_restore_freq_hz = 0U;
    uint32_t full_restore_rate_hz = 0U;
    int full_restore_rate_out_hz = 0;
    uint32_t partial_restore_freq_hz = 0U;
    uint32_t partial_restore_rate_hz = 0U;
    int partial_restore_rate_out_hz = 0;
    rc = dsd_rtl_stream_test_capture_settings_failure_restore(&full_restore_freq_hz, &full_restore_rate_hz,
                                                              &full_restore_rate_out_hz, &partial_restore_freq_hz,
                                                              &partial_restore_rate_hz, &partial_restore_rate_out_hz);
    failed |= expect_int_eq("capture settings restore helper rc", rc, 0);
    failed |= expect_int_eq("frequency failure restores applied frequency", (int)full_restore_freq_hz, 851000000);
    failed |= expect_int_eq("frequency failure restores staged rate", (int)full_restore_rate_hz, 960000);
    failed |= expect_int_eq("frequency failure restores demod rate", full_restore_rate_out_hz, 48000);
    failed |= expect_int_eq("partial retune keeps applied frequency", (int)partial_restore_freq_hz, 855000000);
    failed |= expect_int_eq("partial retune restores prior rate", (int)partial_restore_rate_hz, 960000);
    failed |= expect_int_eq("partial retune restores demod rate", partial_restore_rate_out_hz, 48000);

    int ppm_after_failure = 0;
    failed |= expect_int_eq("accepted ppm store helper rc",
                            dsd_rtl_stream_test_ppm_store_if_applied(0, -7, &ppm_after_failure), 0);
    failed |= expect_int_eq("accepted ppm survives retune failure", ppm_after_failure, -7);
    failed |= expect_int_eq("failed ppm store helper rc",
                            dsd_rtl_stream_test_ppm_store_if_applied(-5, 11, &ppm_after_failure), 0);
    failed |= expect_int_eq("failed ppm keeps previous runtime ppm", ppm_after_failure, 3);

    /*
     * Clear-output and reacquire helpers coordinate the sample ring, cached
     * symbol count, FSK modem history, and generation counters used by the
     * demodulator thread.
     */
    cache_pending = -1;
    rc = rtl_stream_test_clear_output(7U, 3, &used_after, &cache_pending, &generation_before, &generation_after);
    failed |= expect_int_eq("clear output helper rc", rc, 0);
    failed |= expect_generation_changed("clear output bumps generation", generation_before, generation_after);
    failed |= expect_size_eq("clear output clears queued ring", used_after, 0U);
    failed |= expect_int_eq("clear output resets cached symbols", cache_pending, 0);

    int have_prev_after_clear = -1;
    int reset_consumed = -1;
    int have_prev_after_consume = -1;
    rc = rtl_stream_test_clear_output_fsk_reset(7U, &have_prev_after_clear, &reset_consumed, &have_prev_after_consume);
    failed |= expect_int_eq("clear output fsk reset helper rc", rc, 0);
    failed |= expect_int_eq("clear output leaves fsk modem for demod thread", have_prev_after_clear, 1);
    failed |= expect_int_eq("clear output fsk reset consumed", reset_consumed, 1);
    failed |= expect_int_eq("clear output fsk reset clears modem history", have_prev_after_consume, 0);

    double fsk_cfo_hz = 0.0;
    int fsk_cfo_after_generation_bump = -1;
    int fsk_cfo_after_reset = -1;
    const double fsk_dc_rad_per_sample = 0.0125;
    rc = rtl_stream_test_fsk_cfo_snapshot(fsk_dc_rad_per_sample, 48000, &fsk_cfo_hz, &fsk_cfo_after_generation_bump,
                                          &fsk_cfo_after_reset);
    failed |= expect_int_eq("fsk cfo snapshot helper rc", rc, 0);
    failed |= expect_double_near(
        "fsk cfo snapshot conversion", fsk_cfo_hz,
        -static_cast<double>(static_cast<float>(fsk_dc_rad_per_sample)) * 48000.0 / 6.28318530717958647692, 1e-6);
    failed |= expect_int_eq("fsk cfo snapshot generation bump invalidates estimate", fsk_cfo_after_generation_bump, 0);
    failed |= expect_int_eq("fsk cfo snapshot reset invalidates estimate", fsk_cfo_after_reset, 0);
    {
        const uint64_t bad_dc[] = {kQuietNanBits, kPosInfBits, kNegInfBits};
        for (uint64_t bits : bad_dc) {
            double bad_cfo_hz = 0.0;
            int bad_after_bump = -1;
            int bad_after_reset = -1;
            rc = rtl_stream_test_fsk_cfo_snapshot(nonfinite_double(bits), 48000, &bad_cfo_hz, &bad_after_bump,
                                                  &bad_after_reset);
            failed |= expect_int_eq("fsk cfo snapshot rejects a non-finite dc estimate", rc, -2);
        }
    }

    int request_rc = -1;
    int consumed = -1;
    cache_pending = -1;
    rc = rtl_stream_test_fsk_reacquire(RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR, 9U, 4, &used_after, &cache_pending,
                                       &generation_before, &generation_after, &request_rc, &consumed);
    failed |= expect_int_eq("fsk discriminator reacquire helper rc", rc, 0);
    failed |= expect_int_eq("fsk discriminator reacquire request queued", request_rc, 1);
    failed |= expect_int_eq("fsk discriminator reacquire consumed", consumed, 1);
    failed |=
        expect_generation_changed("fsk discriminator reacquire bumps generation", generation_before, generation_after);
    failed |= expect_size_eq("fsk discriminator reacquire clears queued ring", used_after, 0U);
    failed |= expect_int_eq("fsk discriminator reacquire resets cached symbols", cache_pending, 0);

    request_rc = -1;
    consumed = -1;
    cache_pending = -1;
    rc = rtl_stream_test_fsk_reacquire(RTL_STREAM_OUTPUT_AUDIO_MONITOR, 9U, 4, &used_after, &cache_pending,
                                       &generation_before, &generation_after, &request_rc, &consumed);
    failed |= expect_int_eq("inactive fsk reacquire helper rc", rc, 0);
    failed |= expect_int_eq("inactive fsk reacquire no-op", request_rc, 0);
    failed |= expect_int_eq("inactive fsk reacquire not consumed", consumed, 0);
    failed |= expect_generation_eq("inactive fsk reacquire keeps generation", generation_before, generation_after);
    failed |= expect_size_eq("inactive fsk reacquire leaves queued ring", used_after, 9U);
    failed |= expect_int_eq("inactive fsk reacquire leaves cached symbols", cache_pending, 4);

    rtl_stream_test_cqpsk_reacquire_result cqpsk_reacquire = {};
    rc = rtl_stream_test_cqpsk_reacquire(1, 4800, 10, 11U, 5, &cqpsk_reacquire);
    failed |= expect_int_eq("cqpsk reacquire helper rc", rc, 0);
    failed |= expect_int_eq("cqpsk reacquire request queued", cqpsk_reacquire.request_rc, 1);
    failed |= expect_int_eq("cqpsk reacquire duplicate coalesced", cqpsk_reacquire.second_request_rc, 1);
    failed |= expect_int_eq("cqpsk reacquire consumed", cqpsk_reacquire.consumed, 1);
    failed |= expect_int_eq("cqpsk reacquire consumed once", cqpsk_reacquire.second_consumed, 0);
    failed |= expect_generation_changed("cqpsk reacquire bumps generation", cqpsk_reacquire.generation_before,
                                        cqpsk_reacquire.generation_after);
    failed |= expect_size_eq("cqpsk reacquire clears queued ring", cqpsk_reacquire.used_after, 0U);
    failed |= expect_int_eq("cqpsk reacquire resets cached symbols", cqpsk_reacquire.cache_pending_after, 0);
    failed |= expect_double_near("cqpsk reacquire preserves coarse fll frequency", cqpsk_reacquire.fll_freq_after,
                                 cqpsk_reacquire.fll_freq_before, 1e-7);
    failed |= expect_double_near("cqpsk reacquire resets fll phase", cqpsk_reacquire.fll_phase_after, 0.0, 1e-7);
    failed |=
        expect_double_near("cqpsk reacquire resets costas frequency", cqpsk_reacquire.costas_freq_after, 0.0, 1e-7);
    failed |= expect_double_near("cqpsk reacquire resets costas phase", cqpsk_reacquire.costas_phase_after, 0.0, 1e-7);
    failed |= expect_double_near("cqpsk reacquire resets costas error", cqpsk_reacquire.costas_error_after, 0.0, 1e-7);
    failed |= expect_double_near("cqpsk reacquire resets ted delay", cqpsk_reacquire.ted_delay_after, 0.0, 1e-7);
    failed |= expect_double_near("cqpsk reacquire re-arms ted phase", cqpsk_reacquire.ted_mu_after, 21.0, 1e-7);
    failed |=
        expect_double_near("cqpsk reacquire resets differential real", cqpsk_reacquire.diff_prev_r_after, 1.0, 1e-7);
    failed |=
        expect_double_near("cqpsk reacquire resets differential imag", cqpsk_reacquire.diff_prev_j_after, 0.0, 1e-7);
    failed |= expect_double_near("cqpsk reacquire preserves agc", cqpsk_reacquire.cqpsk_agc_after,
                                 cqpsk_reacquire.cqpsk_agc_before, 1e-7);
    failed |= expect_int_eq("cqpsk reacquire resets filters", cqpsk_reacquire.histories_cleared, 1);
    failed |= expect_int_eq("cqpsk reacquire resets resampler phase", cqpsk_reacquire.resamp_phase_after, 0);
    failed |= expect_int_eq("cqpsk reacquire preserves output kind", cqpsk_reacquire.output_kind_after,
                            RTL_STREAM_OUTPUT_SYMBOL_CQPSK);
    failed |= expect_int_eq("cqpsk reacquire preserves symbol rate", cqpsk_reacquire.symbol_rate_after, 4800);
    failed |= expect_int_eq("cqpsk reacquire preserves channel profile", cqpsk_reacquire.channel_profile_after,
                            RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    failed |= expect_int_eq("cqpsk reacquire preserves ted sps", cqpsk_reacquire.ted_sps_after, 10);

    cqpsk_reacquire = {};
    rc = rtl_stream_test_cqpsk_reacquire(1, 6000, 8, 7U, 3, &cqpsk_reacquire);
    failed |= expect_int_eq("P25P2 cqpsk reacquire helper rc", rc, 0);
    failed |= expect_int_eq("P25P2 cqpsk reacquire request queued", cqpsk_reacquire.request_rc, 1);
    failed |= expect_int_eq("P25P2 cqpsk reacquire consumed", cqpsk_reacquire.consumed, 1);
    failed |= expect_generation_changed("P25P2 cqpsk reacquire bumps generation", cqpsk_reacquire.generation_before,
                                        cqpsk_reacquire.generation_after);
    failed |= expect_size_eq("P25P2 cqpsk reacquire clears queued ring", cqpsk_reacquire.used_after, 0U);
    failed |= expect_int_eq("P25P2 cqpsk reacquire resets cached symbols", cqpsk_reacquire.cache_pending_after, 0);
    failed |= expect_double_near("P25P2 cqpsk reacquire re-arms ted phase", cqpsk_reacquire.ted_mu_after, 17.0, 1e-7);
    failed |= expect_int_eq("P25P2 cqpsk reacquire preserves symbol rate", cqpsk_reacquire.symbol_rate_after, 6000);
    failed |= expect_int_eq("P25P2 cqpsk reacquire preserves channel profile", cqpsk_reacquire.channel_profile_after,
                            RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    failed |= expect_int_eq("P25P2 cqpsk reacquire preserves ted sps", cqpsk_reacquire.ted_sps_after, 8);

    rtl_stream_test_fll_retune_result fll_retune = {};
    rc = rtl_stream_test_fll_retune_policy(770418750U, 769668750U, 48000, 48000, &fll_retune);
    failed |= expect_int_eq("near RF retune FLL policy helper rc", rc, 0);
    failed |= expect_int_eq("near RF retune resets prior-channel FLL", fll_retune.reset_retained_fll, 1);
    failed |= expect_int_eq("near RF retune has no cold target seed", fll_retune.restored_cached_fll, 0);
    failed |= expect_int_eq("near RF retune keeps normal frequency reason", fll_retune.distant_frequency_reason, 0);
    failed |= expect_double_near("near RF retune clears prior-channel FLL", fll_retune.fll_freq_after, 0.0, 1e-7);
    failed |= expect_double_near("near RF retune leaves the mixer off", fll_retune.fll_pre_after, 0.0, 0.0);
    failed |=
        expect_int_eq("near RF retune drops a stream open's auto squelch mark", fll_retune.new_stream_mark_after, 0);

    fll_retune = {};
    rc = rtl_stream_test_fll_retune_policy(769668750U, 770418750U, 48000, 48000, &fll_retune);
    failed |= expect_int_eq("return RF retune FLL policy helper rc", rc, 0);
    failed |= expect_int_eq("return RF retune resets voice-channel FLL", fll_retune.reset_retained_fll, 1);
    failed |= expect_double_near("return RF retune clears voice-channel FLL", fll_retune.fll_freq_after, 0.0, 1e-7);

    fll_retune = {};
    rc = rtl_stream_test_fll_retune_policy(770418750U, 770418750U, 48000, 60000, &fll_retune);
    failed |= expect_int_eq("same RF rate-change FLL policy helper rc", rc, 0);
    failed |= expect_int_eq("same RF rate change retains FLL", fll_retune.reset_retained_fll, 0);
    failed |= expect_int_eq("same RF rate change keeps a stream open's auto squelch mark",
                            fll_retune.new_stream_mark_after, 1);
    failed |= expect_double_near("same RF rate change scales FLL", fll_retune.fll_freq_after,
                                 fll_retune.fll_freq_before * 0.8, 1e-7);
    failed |=
        expect_double_near("same RF rate change off TETRA leaves the mixer off", fll_retune.fll_pre_after, 0.0, 0.0);

    /* Issue #899: whatever names the reset, a move to another centre drops the stream open's auto squelch mark, and only
       the open itself or a reset on the same centre keeps it (a PPM correction carried by a hop, a replayed gap after a
       retune). */
    struct mark_case {
        const char* reason;
        uint32_t previous_center;
        uint32_t next_center;
        int want_mark;
    };

    const mark_case marks[] = {
        {"ppm-correction", 770418750U, 769668750U, 0},
        {"ppm-correction", 770418750U, 770418750U, 1},
        {RTL_STREAM_GAP_REASON_USB_RECOVERY, 770418750U, 769668750U, 0},
        {RTL_STREAM_GAP_REASON_USB_RECOVERY, 770418750U, 770418750U, 1},
        {"cqpsk-reacquire", 770418750U, 770418750U, 1},
        {"distant-frequency", 770418750U, 154430000U, 0},
        {"fresh-stream", 0U, 770418750U, 1},
    };
    for (const mark_case& c : marks) {
        rtl_stream_test_fll_mixer_retune_result r = {};
        const int mark_rc = rtl_stream_test_fll_mixer_retune(c.reason, 0, 0.0f, 0.1f, c.previous_center, c.next_center,
                                                             48000, 48000, &r);
        char label[160];
        DSD_SNPRINTF(label, sizeof label, "%s reset %u -> %u Hz: helper rc", c.reason, c.previous_center,
                     c.next_center);
        failed |= expect_int_eq(label, mark_rc, 0);
        DSD_SNPRINTF(label, sizeof label, "%s reset %u -> %u Hz: the stream open's auto squelch mark", c.reason,
                     c.previous_center, c.next_center);
        failed |= expect_int_eq(label, r.new_stream_mark_after, c.want_mark);
    }

    rtl_stream_test_fll_retune_cache_result fll_cache = {};
    rc = rtl_stream_test_fll_retune_cache_round_trip(&fll_cache);
    failed |= expect_int_eq("frequency-specific FLL cache helper rc", rc, 0);
    failed |= expect_int_eq("cold VC hop resets FLL", fll_cache.first_hop_reset, 1);
    failed |= expect_double_near("cold VC hop starts from zero", fll_cache.first_hop_fll_after, 0.0, 1e-7);
    failed |= expect_int_eq("return to CC restores CC-specific FLL", fll_cache.cc_restore_used_cache, 1);
    failed |= expect_double_near("return to CC uses prior CC FLL", fll_cache.cc_restore_fll_after,
                                 fll_cache.expected_cc_fll, 1e-7);
    failed |= expect_int_eq("return to VC restores VC-specific FLL", fll_cache.vc_restore_used_cache, 1);
    failed |= expect_double_near("return to VC uses prior VC FLL", fll_cache.vc_restore_fll_after,
                                 fll_cache.expected_vc_fll, 1e-7);

    failed |= expect_fll_mixer_retune_policy();

    {
        int restored = -1;
        rc = rtl_stream_test_fll_retune_cache_stores(-0.0625f, &restored);
        failed |= expect_int_eq("finite FLL cache helper rc", rc, 0);
        failed |= expect_int_eq("finite FLL seed is cached", restored, 1);
        const uint64_t bad_freq[] = {kQuietNanBits, kPosInfBits, kNegInfBits};
        for (uint64_t bits : bad_freq) {
            restored = -1;
            rc = rtl_stream_test_fll_retune_cache_stores(static_cast<float>(nonfinite_double(bits)), &restored);
            failed |= expect_int_eq("non-finite FLL cache helper rc", rc, 0);
            failed |= expect_int_eq("non-finite FLL seed is not cached", restored, 0);
        }
        restored = -1;
        rc = rtl_stream_test_fll_retune_cache_stores(1.0e38f, &restored);
        failed |= expect_int_eq("overflowing FLL cache helper rc", rc, 0);
        failed |= expect_int_eq("FLL seed whose offset overflows is not cached", restored, 0);
    }

    {
        int c4fm_published = -1;
        int qpsk_published = -1;
        rc = rtl_stream_test_snr_publish(12.0, 100.0, &c4fm_published, &qpsk_published);
        failed |= expect_int_eq("finite snr publish helper rc", rc, 0);
        failed |= expect_int_eq("finite c4fm snr is published", c4fm_published, 1);
        failed |= expect_int_eq("finite qpsk ratio is published", qpsk_published, 1);
        const uint64_t bad_snr[] = {kQuietNanBits, kPosInfBits, kNegInfBits};
        for (uint64_t bits : bad_snr) {
            c4fm_published = -1;
            qpsk_published = -1;
            rc = rtl_stream_test_snr_publish(nonfinite_double(bits), nonfinite_double(bits), &c4fm_published,
                                             &qpsk_published);
            failed |= expect_int_eq("non-finite snr publish helper rc", rc, 0);
            failed |= expect_int_eq("non-finite c4fm snr is not published", c4fm_published, 0);
            failed |= expect_int_eq("non-finite qpsk ratio is not published", qpsk_published, 0);
        }
    }

    cqpsk_reacquire = {};
    rc = rtl_stream_test_cqpsk_reacquire(0, 4800, 10, 9U, 4, &cqpsk_reacquire);
    failed |= expect_int_eq("inactive cqpsk reacquire helper rc", rc, 0);
    failed |= expect_int_eq("inactive cqpsk reacquire no-op", cqpsk_reacquire.request_rc, 0);
    failed |= expect_int_eq("inactive cqpsk reacquire not consumed", cqpsk_reacquire.consumed, 0);
    failed |= expect_generation_eq("inactive cqpsk reacquire keeps generation", cqpsk_reacquire.generation_before,
                                   cqpsk_reacquire.generation_after);
    failed |= expect_size_eq("inactive cqpsk reacquire leaves queued ring", cqpsk_reacquire.used_after, 9U);
    failed |= expect_int_eq("inactive cqpsk reacquire leaves cached symbols", cqpsk_reacquire.cache_pending_after, 4);

    int first_profile = -1;
    int second_profile = -1;
    uint32_t first_freq_hz = 0U;
    uint32_t second_freq_hz = 0U;
    uint32_t first_request_id = 0U;
    uint32_t second_request_id = 0U;
    rc = rtl_stream_test_retune_profile_request_binding(&first_profile, &second_profile, &first_freq_hz,
                                                        &second_freq_hz, &first_request_id, &second_request_id);
    failed |= expect_int_eq("retune profile request binding helper rc", rc, 0);
    failed |= expect_int_eq("first retune keeps CQPSK profile", first_profile, RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    failed |= expect_int_eq("second retune keeps C4FM profile", second_profile, RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);
    failed |= expect_int_eq("first retune profile keeps frequency", (int)first_freq_hz, 855000000);
    failed |= expect_int_eq("second retune profile keeps frequency", (int)second_freq_hz, 851000000);
    failed |= expect_int_eq("first retune profile keeps request id", (int)first_request_id, 1);
    failed |= expect_int_eq("second retune profile keeps request id", (int)second_request_id, 2);

    /*
     * Retune requests also preserve profile-specific gain, autogain, and Soapy
     * settings fields so a coalesced manual retune cannot silently discard user
     * capture preferences.
     */
    int coalesced_profile = -1;
    uint32_t coalesced_profile_freq_hz = 0U;
    uint32_t coalesced_manual_freq_hz = 0U;
    uint32_t coalesced_request_id = 0U;
    uint32_t coalesced_returned_request_id = 0U;
    rc = rtl_stream_test_retune_profile_coalesced_no_profile(&coalesced_profile, &coalesced_profile_freq_hz,
                                                             &coalesced_manual_freq_hz, &coalesced_request_id,
                                                             &coalesced_returned_request_id);
    failed |= expect_int_eq("coalesced retune profile helper rc", rc, 0);
    failed |= expect_int_eq("coalesced no-profile retune keeps profile", coalesced_profile,
                            RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    failed |=
        expect_int_eq("coalesced no-profile retune keeps profile frequency", (int)coalesced_profile_freq_hz, 855000000);
    failed |=
        expect_int_eq("coalesced no-profile retune keeps manual frequency", (int)coalesced_manual_freq_hz, 855000000);
    failed |= expect_int_eq("coalesced no-profile retune keeps request id", (int)coalesced_request_id, 1);
    failed |= expect_int_eq("coalesced no-profile retune returns coalesced request id",
                            (int)coalesced_returned_request_id, 1);

    int gain_is_set = -1;
    int gain_tenth_db = -1;
    int gain_is_auto = -1;
    int autogain_is_set = -1;
    int autogain_on = -1;
    rc = rtl_stream_test_retune_profile_gain_binding(&gain_is_set, &gain_tenth_db, &gain_is_auto, &autogain_is_set,
                                                     &autogain_on);
    failed |= expect_int_eq("retune gain profile helper rc", rc, 0);
    failed |= expect_int_eq("retune gain profile keeps gain-is-set", gain_is_set, 1);
    failed |= expect_int_eq("retune gain profile keeps manual gain", gain_tenth_db, 270);
    failed |= expect_int_eq("retune gain profile keeps manual mode", gain_is_auto, 0);
    failed |= expect_int_eq("retune gain profile keeps autogain-is-set", autogain_is_set, 1);
    failed |= expect_int_eq("retune gain profile keeps autogain off", autogain_on, 0);

    /* Issue #518 follow-up: a trunk-scan retune under AGC that lands after an explicit autogain setting (the operator's
     * toggle while it was in flight past its timeout) leaves that newer setting in force; without one it applies its
     * own, and under a manual gain it turns the supervisor off whenever it lands. */
    int landed = -1;
    failed |= expect_int_eq("autogain landing rc", rtl_stream_test_retune_autogain_landing(0, 1, 0, 0, &landed), 0);
    failed |= expect_int_eq("auto-gain retune applies its own autogain", landed, 1);
    failed |= expect_int_eq("autogain landing rc after toggle",
                            rtl_stream_test_retune_autogain_landing(0, 1, 1, 0, &landed), 0);
    failed |= expect_int_eq("auto-gain retune keeps a newer toggle", landed, 0);
    failed |= expect_int_eq("autogain landing rc after toggle on",
                            rtl_stream_test_retune_autogain_landing(0, 0, 1, 1, &landed), 0);
    failed |= expect_int_eq("auto-gain retune keeps a newer toggle on", landed, 1);
    failed |= expect_int_eq("manual landing rc", rtl_stream_test_retune_autogain_landing(1, 0, 1, 1, &landed), 0);
    failed |= expect_int_eq("manual-gain retune still turns the supervisor off", landed, 0);
    rtl_stream_set_tuner_autogain(0);

    /* Issue #518 follow-up: the supervisor's on/off is set when the stream opens, before its workers run. Its first
     * block no longer loads the environment default over a setting made since; an explicit setting survives a reopen
     * until the default changes (the terminal toggles it while no stream runs); a source it cannot drive opens off. */
    (void)dsd_test_setenv("DSD_NEO_TUNER_AUTOGAIN", "1", 1);
    dsd_neo_config_init();
    int flag = -1;
    failed |= expect_int_eq("first block rc", rtl_stream_test_autogain_first_block_keeps_flag(0, &flag), 0);
    failed |= expect_int_eq("first block keeps an explicit off", flag, 0);
    rtl_stream_test_reset_tuner_autogain();
    failed |= expect_int_eq("open rc", rtl_stream_test_open_tuner_autogain(1, &flag), 0);
    failed |= expect_int_eq("open takes the environment default", flag, 1);
    rtl_stream_set_tuner_autogain(0);
    failed |= expect_int_eq("reopen rc", rtl_stream_test_open_tuner_autogain(1, &flag), 0);
    failed |= expect_int_eq("reopen keeps the explicit off", flag, 0);
    failed |= expect_int_eq("replay open rc", rtl_stream_test_open_tuner_autogain(0, &flag), 0);
    failed |= expect_int_eq("a replay or Airspy opens off", flag, 0);
    rtl_stream_set_tuner_autogain(1);
    (void)rtl_stream_test_open_tuner_autogain(0, &flag);
    failed |= expect_int_eq("back on a tuner rc", rtl_stream_test_open_tuner_autogain(1, &flag), 0);
    failed |= expect_int_eq("back on a tuner the explicit on returns", flag, 1);
    (void)dsd_test_setenv("DSD_NEO_TUNER_AUTOGAIN", "0", 1);
    dsd_neo_config_init();
    failed |= expect_int_eq("changed default rc", rtl_stream_test_open_tuner_autogain(1, &flag), 0);
    failed |= expect_int_eq("a changed default replaces the explicit setting", flag, 0);
    /* A scan's enforcement is not the operator's setting: the next open goes back to the default or to the operator's
     * last explicit setting. */
    rtl_stream_test_reset_tuner_autogain();
    (void)dsd_test_setenv("DSD_NEO_TUNER_AUTOGAIN", "1", 1);
    dsd_neo_config_init();
    rtl_stream_enforce_tuner_autogain(0);
    failed |= expect_int_eq("enforced off is in force", rtl_stream_get_tuner_autogain(), 0);
    (void)rtl_stream_test_open_tuner_autogain(1, &flag);
    failed |= expect_int_eq("an open after the scan's off takes the default", flag, 1);
    rtl_stream_set_tuner_autogain(0);
    rtl_stream_enforce_tuner_autogain(1);
    (void)rtl_stream_test_open_tuner_autogain(1, &flag);
    failed |= expect_int_eq("an open after the scan's on keeps the operator's off", flag, 0);
    (void)dsd_test_unsetenv("DSD_NEO_TUNER_AUTOGAIN");
    dsd_neo_config_init();
    rtl_stream_test_reset_tuner_autogain();

    /*
     * USB apply/readback checks keep retry behavior explicit: apply failures are
     * retried, readback failures are retried only when verification is enabled,
     * and zero readback remains invalid.
     */
    int apply_calls = -1;
    int verify_calls = -1;
    int used_attempts = -1;
    rc = rtl_device_test_usb_apply_retry(1, 10, 1, 1, &apply_calls, &verify_calls, &used_attempts);
    failed |= expect_int_eq("rtl usb retry first-attempt rc", rc, 0);
    failed |= expect_int_eq("rtl usb retry first-attempt apply calls", apply_calls, 1);
    failed |= expect_int_eq("rtl usb retry first-attempt verify calls", verify_calls, 1);
    failed |= expect_int_eq("rtl usb retry first-attempt used attempts", used_attempts, 1);

    rc = rtl_device_test_usb_apply_retry(1, 10, 3, 1, &apply_calls, &verify_calls, &used_attempts);
    failed |= expect_int_eq("rtl usb retry apply succeeds late rc", rc, 0);
    failed |= expect_int_eq("rtl usb retry apply succeeds late apply calls", apply_calls, 3);
    failed |= expect_int_eq("rtl usb retry apply succeeds late verify calls", verify_calls, 1);
    failed |= expect_int_eq("rtl usb retry apply succeeds late used attempts", used_attempts, 3);

    rc = rtl_device_test_usb_apply_retry(1, 10, 1, 3, &apply_calls, &verify_calls, &used_attempts);
    failed |= expect_int_eq("rtl usb retry verify succeeds late rc", rc, 0);
    failed |= expect_int_eq("rtl usb retry verify succeeds late apply calls", apply_calls, 3);
    failed |= expect_int_eq("rtl usb retry verify succeeds late verify calls", verify_calls, 3);
    failed |= expect_int_eq("rtl usb retry verify succeeds late used attempts", used_attempts, 3);

    rc = rtl_device_test_usb_apply_retry(1, 10, 11, 1, &apply_calls, &verify_calls, &used_attempts);
    failed |= expect_int_eq("rtl usb retry exhausted rc", rc, -1);
    failed |= expect_int_eq("rtl usb retry exhausted apply calls", apply_calls, 10);
    failed |= expect_int_eq("rtl usb retry exhausted verify calls", verify_calls, 0);
    failed |= expect_int_eq("rtl usb retry exhausted used attempts", used_attempts, 10);

    rc = rtl_device_test_usb_apply_retry(0, 10, 1, 10, &apply_calls, &verify_calls, &used_attempts);
    failed |= expect_int_eq("rtl usb retry disabled rc", rc, 0);
    failed |= expect_int_eq("rtl usb retry disabled apply calls", apply_calls, 1);
    failed |= expect_int_eq("rtl usb retry disabled verify calls", verify_calls, 0);
    failed |= expect_int_eq("rtl usb retry disabled used attempts", used_attempts, 1);

    uint32_t actual_rate = 0U;
    rc = rtl_device_test_usb_sample_rate_readback(960000U, 960000U, &actual_rate);
    failed |= expect_int_eq("rtl sample-rate readback exact rc", rc, 0);
    failed |= expect_int_eq("rtl sample-rate readback exact actual", (int)actual_rate, 960000);
    actual_rate = 99U;
    rc = rtl_device_test_usb_sample_rate_readback(1024000U, 960000U, &actual_rate);
    failed |= expect_int_eq("rtl sample-rate readback accepts quantized rc", rc, 0);
    failed |= expect_int_eq("rtl sample-rate readback returns quantized actual", (int)actual_rate, 960000);
    rc = rtl_device_test_usb_sample_rate_readback(1024000U, 0U, &actual_rate);
    failed |= expect_int_eq("rtl sample-rate readback rejects zero rc", rc, -1);

    failed |= test_usb_testmode_survives_gain_writes();
    failed |= test_usb_testmode_off_keeps_digital_agc();
    failed |= test_usb_testmode_turned_off_restores_agc();
    failed |= test_usb_nearest_gain_accepts_negative_e4000_gain();
    failed |= test_usb_nearest_gain_lookup_failure_is_error();
    failed |= test_usb_manual_gain_partial_failure_rolls_back();
    failed |= test_usb_rollback_failure_marks_unknown();
    failed |= test_usb_level_digital_agc();
    (void)dsd_test_unsetenv("DSD_NEO_RTL_AGC");
    dsd_neo_config_init();

    // Fragmented mute spans are coalesced so capture metadata stays IQ-pair aligned.
    uint64_t pending_mute = 0U;
    uint64_t emitted = rtl_device_test_coalesce_capture_mute_duration(&pending_mute, 1U, 2U);
    failed |= expect_size_eq("odd mute fragment held", (size_t)emitted, 0U);
    failed |= expect_size_eq("odd mute pending byte", (size_t)pending_mute, 1U);
    emitted = rtl_device_test_coalesce_capture_mute_duration(&pending_mute, 1U, 2U);
    failed |= expect_size_eq("second odd mute completes pair", (size_t)emitted, 2U);
    failed |= expect_size_eq("completed mute clears pending", (size_t)pending_mute, 0U);
    emitted = rtl_device_test_coalesce_capture_mute_duration(&pending_mute, 3U, 2U);
    failed |= expect_size_eq("larger odd mute emits aligned part", (size_t)emitted, 2U);
    failed |= expect_size_eq("larger odd mute retains one byte", (size_t)pending_mute, 1U);
    emitted = rtl_device_test_coalesce_capture_mute_duration(&pending_mute, 5U, 2U);
    failed |= expect_size_eq("fragmented mute coalesces with prior pending", (size_t)emitted, 6U);
    failed |= expect_size_eq("fragmented mute pending clears", (size_t)pending_mute, 0U);

    failed |= expect_int_eq("odd reconfigure hold completes empty mute",
                            rtl_device_test_complete_fragmented_capture_discard(0, 1U), 1);
    failed |= expect_int_eq("odd reconfigure hold extends even mute",
                            rtl_device_test_complete_fragmented_capture_discard(4, 1U), 5);
    failed |= expect_int_eq("odd reconfigure hold keeps odd mute",
                            rtl_device_test_complete_fragmented_capture_discard(5, 1U), 5);
    failed |= expect_int_eq("aligned reconfigure hold leaves mute",
                            rtl_device_test_complete_fragmented_capture_discard(4, 0U), 4);

    int hold = -1;
    int mute = -1;
    int mute_byte_phase = -1;
    rtl_device_test_end_capture_reconfigure_with_odd_carry(&hold, &mute, &mute_byte_phase);
    failed |= expect_int_eq("end reconfigure clears hold after completion", hold, 0);
    failed |= expect_int_eq("end reconfigure schedules odd carry mute byte", mute, 1);
    failed |= expect_int_eq("end reconfigure preserves carry until scheduled mute drains", mute_byte_phase, 1);

    hold = -1;
    failed |= expect_int_eq("begin reconfigure without writer helper",
                            rtl_device_test_begin_capture_reconfigure_without_writer(&hold), 0);
    failed |= expect_int_eq("begin reconfigure without writer activates hold", hold, 1);

    int native_formats[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    uint32_t capture_counts[5] = {99U, 99U, 99U, 99U, 99U};
    rc = rtl_device_test_public_capture_policy(native_formats, 8U, capture_counts, 5U);
    failed |= expect_int_eq("public capture policy helper rc", rc, 0);
    failed |= expect_int_eq("native format null", native_formats[0], DSD_IQ_FORMAT_UNKNOWN);
    failed |= expect_int_eq("native format usb", native_formats[1], DSD_IQ_FORMAT_CU8);
    failed |= expect_int_eq("native format tcp", native_formats[2], DSD_IQ_FORMAT_CU8);
    failed |= expect_int_eq("native format Soapy CF32", native_formats[3], DSD_IQ_FORMAT_CF32);
    failed |= expect_int_eq("native format Soapy CS16", native_formats[4], DSD_IQ_FORMAT_CS16);
    failed |= expect_int_eq("native format Soapy none", native_formats[5], DSD_IQ_FORMAT_UNKNOWN);
    failed |= expect_int_eq("native format replay", native_formats[6], DSD_IQ_FORMAT_CS16);
    failed |= expect_int_eq("native format unknown backend", native_formats[7], DSD_IQ_FORMAT_UNKNOWN);
    failed |= expect_int_eq("capture count null", (int)capture_counts[0], 0);
    failed |= expect_int_eq("capture count starts zero", (int)capture_counts[1], 0);
    failed |= expect_int_eq("capture count ignores missing writer", (int)capture_counts[2], 0);
    failed |= expect_int_eq("capture count increments with writer", (int)capture_counts[3], 2);
    failed |= expect_int_eq("capture count detach resets", (int)capture_counts[4], 0);

    size_t held_ring_used = 99U;
    failed |= expect_int_eq("usb reconfigure discard helper",
                            rtl_device_test_usb_reconfigure_discards_samples(16U, &held_ring_used), 0);
    failed |= expect_size_eq("usb reconfigure discards samples", held_ring_used, 0U);

    // Replay RESET events clear phase/carry state only after pending output drains.
    int replay_phase = 3;
    int replay_have_carry = 1;
    uint8_t replay_carry_byte = 42U;
    rtl_device_test_replay_dispatch_reset_event_state(&replay_phase, &replay_have_carry, &replay_carry_byte);
    failed |= expect_int_eq("reset event clears replay fs4 phase", replay_phase, 0);
    failed |= expect_int_eq("reset event clears replay cu8 carry", replay_have_carry, 0);
    failed |= expect_int_eq("reset event clears replay carry byte", (int)replay_carry_byte, 0);
    failed |= expect_int_eq("reset event waits for queued ring samples",
                            rtl_device_test_replay_event_boundary_drained(2U, 3U, 3U), 0);
    failed |= expect_int_eq("reset event waits for reserved demod generation",
                            rtl_device_test_replay_event_boundary_drained(0U, 3U, 2U), 0);
    uint64_t discarded_span_consumed = rtl_stream_test_replay_acknowledge_discarded_span(3U, 2U);
    failed |= expect_u64_eq("discarded replay span acknowledges submit generation", discarded_span_consumed, 3U);
    failed |= expect_int_eq("rewind boundary accepts acknowledged discarded span",
                            rtl_device_test_replay_event_boundary_drained(0U, 3U, discarded_span_consumed), 1);
    failed |= expect_u64_eq("discarded replay acknowledgment remains monotonic",
                            rtl_stream_test_replay_acknowledge_discarded_span(3U, 4U), 4U);
    failed |=
        expect_int_eq("reset event boundary drained", rtl_device_test_replay_event_boundary_drained(0U, 3U, 3U), 1);

    /*
     * Replay input-level snapshots preserve source identity for USB/TCP CU8 and
     * accept CF32 only from the post-driver capture stage with aligned input and
     * sufficient scratch space.
     */
    const int rtl_test_backend_usb = 0;
    const int rtl_test_backend_tcp = 1;
    int input_level_rc = -99;
    int input_level_source = -99;
    uint64_t input_level_count = 0U;
    rc = rtl_device_test_replay_input_level_snapshot(DSD_IQ_FORMAT_CU8, rtl_test_backend_usb, "", 8U, 0U,
                                                     &input_level_rc, &input_level_source, &input_level_count);
    failed |= expect_int_eq("replay CU8 USB snapshot helper rc", rc, 0);
    failed |= expect_int_eq("replay CU8 USB snapshot rc", input_level_rc, 0);
    failed |= expect_int_eq("replay CU8 USB source", input_level_source, DSD_INPUT_LEVEL_SOURCE_RTL_CU8);
    failed |= expect_size_eq("replay CU8 USB sample count", (size_t)input_level_count, 8U);

    rc = rtl_device_test_replay_input_level_snapshot(DSD_IQ_FORMAT_CU8, rtl_test_backend_tcp, "", 8U, 0U,
                                                     &input_level_rc, &input_level_source, &input_level_count);
    failed |= expect_int_eq("replay CU8 TCP snapshot helper rc", rc, 0);
    failed |= expect_int_eq("replay CU8 TCP snapshot rc", input_level_rc, 0);
    failed |= expect_int_eq("replay CU8 TCP source", input_level_source, DSD_INPUT_LEVEL_SOURCE_RTL_TCP_CU8);

    rc = rtl_device_test_replay_input_level_snapshot(DSD_IQ_FORMAT_CF32, rtl_test_backend_usb,
                                                     "post_driver_cf32_pre_ring", 16U, 4U, &input_level_rc,
                                                     &input_level_source, &input_level_count);
    failed |= expect_int_eq("replay CF32 snapshot helper rc", rc, 0);
    failed |= expect_int_eq("replay CF32 snapshot rc", input_level_rc, 0);
    failed |= expect_int_eq("replay CF32 source", input_level_source, DSD_INPUT_LEVEL_SOURCE_SOAPY_CF32);
    failed |= expect_size_eq("replay CF32 sample count", (size_t)input_level_count, 4U);

    rc = rtl_device_test_replay_input_level_snapshot(DSD_IQ_FORMAT_CS16, rtl_test_backend_usb, "", 8U, 0U,
                                                     &input_level_rc, &input_level_source, &input_level_count);
    failed |= expect_int_eq("replay CS16 snapshot helper rc", rc, 0);
    failed |= expect_int_eq("replay CS16 snapshot rc", input_level_rc, 0);
    failed |= expect_int_eq("replay CS16 source", input_level_source, DSD_INPUT_LEVEL_SOURCE_SOAPY_CS16);
    failed |= expect_size_eq("replay CS16 sample count", (size_t)input_level_count, 4U);

    rc = rtl_device_test_replay_input_level_snapshot(DSD_IQ_FORMAT_CS16, rtl_test_backend_usb, "", 6U, 0U,
                                                     &input_level_rc, &input_level_source, &input_level_count);
    failed |= expect_int_eq("replay CS16 rejects misaligned helper rc", rc, 0);
    failed |= expect_int_eq("replay CS16 rejects misaligned bytes", input_level_rc, -1);

    rc = rtl_device_test_replay_input_level_snapshot(DSD_IQ_FORMAT_CF32, rtl_test_backend_usb, "pre_ring", 16U, 4U,
                                                     &input_level_rc, &input_level_source, &input_level_count);
    failed |= expect_int_eq("replay CF32 rejects wrong stage helper rc", rc, 0);
    failed |= expect_int_eq("replay CF32 rejects wrong stage", input_level_rc, -1);
    failed |= expect_int_eq("replay CF32 wrong stage clears source", input_level_source, -1);
    failed |= expect_size_eq("replay CF32 wrong stage clears count", (size_t)input_level_count, 0U);

    rc = rtl_device_test_replay_input_level_snapshot(DSD_IQ_FORMAT_CF32, rtl_test_backend_usb,
                                                     "post_driver_cf32_pre_ring", 10U, 4U, &input_level_rc,
                                                     &input_level_source, &input_level_count);
    failed |= expect_int_eq("replay CF32 rejects misaligned helper rc", rc, 0);
    failed |= expect_int_eq("replay CF32 rejects misaligned bytes", input_level_rc, -1);

    rc = rtl_device_test_replay_input_level_snapshot(DSD_IQ_FORMAT_CF32, rtl_test_backend_usb,
                                                     "post_driver_cf32_pre_ring", 16U, 3U, &input_level_rc,
                                                     &input_level_source, &input_level_count);
    failed |= expect_int_eq("replay CF32 rejects small scratch helper rc", rc, 0);
    failed |= expect_int_eq("replay CF32 rejects small scratch", input_level_rc, -1);

    /*
     * Replay sample conversion is stateful across chunks: CU8 preserves odd
     * carry bytes, while CF32 post-driver blocks optionally apply J/4 rotation.
     */
    float converted[8] = {};
    int convert_phase = -1;
    int convert_have_carry = -1;
    uint8_t convert_carry_byte = 0U;
    const uint8_t cu8_with_carry[] = {128U, 130U, 132U};
    rc = call_replay_convert_block(DSD_IQ_FORMAT_CU8, "", 0, 0, cu8_with_carry, sizeof(cu8_with_carry), 8U, 2, 1, 126U,
                                   converted, sizeof(converted) / sizeof(converted[0]), &convert_phase,
                                   &convert_have_carry, &convert_carry_byte);
    failed |= expect_int_eq("replay CU8 carry conversion count", rc, 4);
    failed |= expect_double_near("replay CU8 carried I sample", converted[0], (126.0 - 127.5) / 127.5, 1e-6);
    failed |= expect_double_near("replay CU8 carried Q sample", converted[1], (128.0 - 127.5) / 127.5, 1e-6);
    failed |= expect_double_near("replay CU8 aligned I sample", converted[2], (130.0 - 127.5) / 127.5, 1e-6);
    failed |= expect_double_near("replay CU8 aligned Q sample", converted[3], (132.0 - 127.5) / 127.5, 1e-6);
    failed |= expect_int_eq("replay CU8 no-rotate preserves phase", convert_phase, 2);
    failed |= expect_int_eq("replay CU8 carry consumed", convert_have_carry, 0);
    failed |= expect_int_eq("replay CU8 consumed carry byte unchanged", (int)convert_carry_byte, 126);

    const uint8_t cu8_odd_tail[] = {127U, 128U, 129U};
    rc = call_replay_convert_block(DSD_IQ_FORMAT_CU8, "", 0, 0, cu8_odd_tail, sizeof(cu8_odd_tail), 8U, 0, 0, 0U,
                                   converted, sizeof(converted) / sizeof(converted[0]), &convert_phase,
                                   &convert_have_carry, &convert_carry_byte);
    failed |= expect_int_eq("replay CU8 odd tail conversion count", rc, 2);
    failed |= expect_int_eq("replay CU8 odd tail retained", convert_have_carry, 1);
    failed |= expect_int_eq("replay CU8 odd tail byte", (int)convert_carry_byte, 129);

    const uint8_t historical_cu8[] = {10U, 11U, 20U, 21U};
    rc = call_replay_convert_block(DSD_IQ_FORMAT_CU8, "", 1, 1, historical_cu8, sizeof(historical_cu8), 8U, 0, 0, 0U,
                                   converted, sizeof(converted) / sizeof(converted[0]), &convert_phase,
                                   &convert_have_carry, &convert_carry_byte);
    failed |= expect_int_eq("historical CU8 conversion count", rc, 4);
    failed |= expect_double_near("historical CU8 phase0 I", converted[0], (10.0 - 128.0) / 127.5, 1e-6);
    failed |= expect_double_near("historical CU8 phase0 Q", converted[1], (11.0 - 128.0) / 127.5, 1e-6);
    failed |= expect_double_near("historical CU8 phase1 I", converted[2], (234.0 - 128.0) / 127.5, 1e-6);
    failed |= expect_double_near("historical CU8 phase1 Q", converted[3], (20.0 - 128.0) / 127.5, 1e-6);
    failed |= expect_int_eq("historical CU8 phase advance", convert_phase, 2);

    float cf32_samples[] = {1.0f, 2.0f, 3.0f, 4.0f};
    uint8_t cf32_raw[sizeof(cf32_samples)] = {};
    DSD_MEMCPY(cf32_raw, cf32_samples, sizeof(cf32_samples));
    rc = call_replay_convert_block(DSD_IQ_FORMAT_CF32, "post_driver_cf32_pre_ring", 1, 0, cf32_raw, sizeof(cf32_raw),
                                   8U, 1, 0, 0U, converted, sizeof(converted) / sizeof(converted[0]), &convert_phase,
                                   &convert_have_carry, &convert_carry_byte);
    failed |= expect_int_eq("replay CF32 rotated conversion count", rc, 4);
    failed |= expect_double_near("replay CF32 phase1 rotated I", converted[0], -2.0, 1e-6);
    failed |= expect_double_near("replay CF32 phase1 rotated Q", converted[1], 1.0, 1e-6);
    failed |= expect_double_near("replay CF32 phase2 rotated I", converted[2], -3.0, 1e-6);
    failed |= expect_double_near("replay CF32 phase2 rotated Q", converted[3], -4.0, 1e-6);
    failed |= expect_int_eq("replay CF32 rotation advances phase", convert_phase, 3);
    failed |= expect_int_eq("replay CF32 leaves carry clear", convert_have_carry, 0);

    rc = call_replay_convert_block(DSD_IQ_FORMAT_CF32, "pre_ring", 1, 0, cf32_raw, sizeof(cf32_raw), 8U, 1, 0, 0U,
                                   converted, sizeof(converted) / sizeof(converted[0]), &convert_phase,
                                   &convert_have_carry, &convert_carry_byte);
    failed |= expect_int_eq("replay CF32 rejects wrong stage conversion", rc, -1);

    const int16_t cs16_samples[] = {8192, -16384, 32767, -32768};
    uint8_t cs16_raw[sizeof(cs16_samples)] = {};
    DSD_MEMCPY(cs16_raw, cs16_samples, sizeof(cs16_samples));
    rc = call_replay_convert_block(DSD_IQ_FORMAT_CS16, "post_mute_pre_widen", 0, 0, cs16_raw, sizeof(cs16_raw), 8U, 0,
                                   0, 0U, converted, sizeof(converted) / sizeof(converted[0]), &convert_phase,
                                   &convert_have_carry, &convert_carry_byte);
    failed |= expect_int_eq("replay CS16 conversion count", rc, 4);
    failed |= expect_double_near("replay CS16 I0", converted[0], 0.25, 1e-6);
    failed |= expect_double_near("replay CS16 Q0", converted[1], -0.5, 1e-6);
    failed |= expect_double_near("replay CS16 I1", converted[2], 32767.0 / 32768.0, 1e-6);
    failed |= expect_double_near("replay CS16 Q1", converted[3], -1.0, 1e-6);
    failed |= expect_int_eq("replay CS16 preserves phase", convert_phase, 0);

    rc = call_replay_convert_block(DSD_IQ_FORMAT_CS16, "post_mute_pre_widen", 0, 0, cs16_raw, sizeof(cs16_raw) - 1U, 8U,
                                   0, 0, 0U, converted, sizeof(converted) / sizeof(converted[0]), &convert_phase,
                                   &convert_have_carry, &convert_carry_byte);
    failed |= expect_int_eq("replay CS16 rejects partial complex sample", rc, -1);

    rc = call_replay_convert_block(DSD_IQ_FORMAT_CS16, "post_driver_cf32_pre_ring", 0, 0, cs16_raw, sizeof(cs16_raw),
                                   8U, 0, 0, 0U, converted, sizeof(converted) / sizeof(converted[0]), &convert_phase,
                                   &convert_have_carry, &convert_carry_byte);
    failed |= expect_int_eq("replay CS16 rejects wrong capture stage", rc, -1);

    /*
     * CU8 callback chunking must preserve odd trailing bytes between callbacks,
     * and full-ring drops must keep both drop accounting and FS/4 phase aligned.
     */
    size_t u8_used = 0U;
    int u8_phase = -1;
    int u8_carry_valid = -1;
    uint8_t u8_carry_byte = 0U;
    int first_status = -1;
    int second_status = -1;
    rc = rtl_device_test_u8_odd_carry_bridge(&u8_used, &u8_phase, &u8_carry_valid, &u8_carry_byte, &first_status,
                                             &second_status);
    failed |= expect_int_eq("u8 odd-carry helper rc", rc, 0);
    failed |= expect_int_eq("u8 odd-carry first chunk accepted", first_status, 0);
    failed |= expect_int_eq("u8 odd-carry second chunk accepted", second_status, 0);
    failed |= expect_size_eq("u8 odd-carry bridges one IQ pair", u8_used, 2U);
    failed |= expect_int_eq("u8 odd-carry advances one FS/4 pair", u8_phase, 1);
    failed |= expect_int_eq("u8 odd-carry retains final byte", u8_carry_valid, 1);
    failed |= expect_int_eq("u8 odd-carry byte preserved", (int)u8_carry_byte, 126);

    uint64_t u8_drops = 0U;
    uint64_t full_events = 0U;
    int full_status = -1;
    size_t full_gaps = 0U;
    uint64_t full_gap_at = 0U;
    rc = rtl_device_test_u8_full_ring_drop(&u8_used, &u8_drops, &full_events, &u8_phase, &full_status, &full_gaps,
                                           &full_gap_at);
    failed |= expect_int_eq("u8 full-ring helper rc", rc, 0);
    failed |= expect_int_eq("u8 full-ring reports exhaustion", full_status, 1);
    failed |= expect_size_eq("u8 full-ring keeps one pair", u8_used, 2U);
    failed |= expect_size_eq("u8 full-ring drops aligned remainder", (size_t)u8_drops, 4U);
    failed |= expect_size_eq("u8 full-ring counts reserve exhaustion", (size_t)full_events, 1U);
    failed |= expect_int_eq("u8 full-ring advances phase over committed and dropped pairs", u8_phase, 3);
    /* Issue #806 X12: the next transfer does not follow the pair the ring took; a gap mark sits right after it. */
    failed |= expect_size_eq("u8 full-ring marks one gap", full_gaps, 1U);
    failed |= expect_size_eq("u8 full-ring gap after the committed pair", (size_t)full_gap_at, 2U);

    int stale_dev_carry_valid = -1;
    int stale_local_carry_valid = -1;
    rc = rtl_device_test_u8_generation_stale_drop(&u8_drops, &u8_phase, &stale_dev_carry_valid,
                                                  &stale_local_carry_valid, &full_status);
    failed |= expect_int_eq("u8 stale-generation helper rc", rc, 0);
    failed |= expect_int_eq("u8 stale-generation reports stale", full_status, 1);
    failed |= expect_size_eq("u8 stale-generation drops produced and aligned remainder", (size_t)u8_drops, 6U);
    failed |= expect_int_eq("u8 stale-generation advances phase over aligned remainder", u8_phase, 1);
    failed |= expect_int_eq("u8 stale-generation clears device carry", stale_dev_carry_valid, 0);
    failed |= expect_int_eq("u8 stale-generation clears local carry", stale_local_carry_valid, 0);

    dsd_input_level_cu8_moments path_moments[9] = {};
    rc = rtl_device_test_u8_moment_accounting(path_moments, sizeof(path_moments) / sizeof(path_moments[0]));
    failed |= expect_int_eq("u8 moment accounting helper rc", rc, 0);
    const uint8_t common_raw[] = {0U, 1U, 2U, 128U, 254U, 255U};
    const uint8_t odd_first_raw[] = {3U};
    const uint8_t odd_second_raw[] = {4U, 5U};
    const uint8_t tcp_raw[] = {0U, 255U, 1U, 2U, 3U, 4U, 254U, 253U, 128U};
    const uint8_t replay_raw[] = {0U, 1U, 254U, 255U};
    if (rc == 0) {
        failed |= expect_cu8_moments("u8 contiguous ring moments", &path_moments[0], common_raw, sizeof(common_raw));
        failed |= expect_cu8_moments("u8 wrapped ring moments", &path_moments[1], common_raw, sizeof(common_raw));
        failed |=
            expect_cu8_moments("u8 odd first-block moments", &path_moments[2], odd_first_raw, sizeof(odd_first_raw));
        failed |= expect_cu8_moments("u8 odd second-block excludes old carry", &path_moments[3], odd_second_raw,
                                     sizeof(odd_second_raw));
        failed |=
            expect_cu8_moments("u8 full-ring dropped tail moments", &path_moments[4], common_raw, sizeof(common_raw));
        failed |= expect_cu8_moments("u8 stale-generation skipped tail moments", &path_moments[5], common_raw,
                                     sizeof(common_raw));
        failed |=
            expect_cu8_moments("rtl-tcp pending/direct/remainder moments", &path_moments[6], tcp_raw, sizeof(tcp_raw));
        failed |= expect_cu8_moments("modern replay excludes old carry and includes tail", &path_moments[7], replay_raw,
                                     sizeof(replay_raw));
        failed |= expect_cu8_moments("legacy replay uses raw pre-rotation bytes", &path_moments[8], replay_raw,
                                     sizeof(replay_raw));
    }

    /*
     * Miscellaneous RTL helper contracts are pure formatting/alignment rules:
     * tuner-type labels stay stable, capture event reasons are bounded, Soapy
     * setting text is trimmed, and rtl_tcp buffers are page-aligned upward.
     */
    char tuner_labels[96] = {};
    char reason_small[8] = {};
    char reason_null[4] = {'x', 'x', 'x', '\0'};
    char trimmed[32] = {};
    size_t rounded_pages[4] = {};
    rc = rtl_device_test_misc_string_helpers(tuner_labels, sizeof(tuner_labels), reason_small, sizeof(reason_small),
                                             reason_null, sizeof(reason_null), trimmed, sizeof(trimmed), rounded_pages,
                                             sizeof(rounded_pages) / sizeof(rounded_pages[0]));
    failed |= expect_int_eq("rtl misc string helper rc", rc, 0);
    if (std::strcmp(tuner_labels, "E4000|FC0012|FC0013|FC2580|R820T|R828D|unknown") != 0) {
        DSD_FPRINTF(stderr, "FAIL: tuner labels got='%s'\n", tuner_labels);
        failed = 1;
    }
    if (std::strcmp(reason_small, "capture") != 0) {
        DSD_FPRINTF(stderr, "FAIL: truncated reason got='%s'\n", reason_small);
        failed = 1;
    }
    if (std::strcmp(reason_null, "") != 0) {
        DSD_FPRINTF(stderr, "FAIL: null reason got='%s'\n", reason_null);
        failed = 1;
    }
    if (std::strcmp(trimmed, "gain = 12.5") != 0) {
        DSD_FPRINTF(stderr, "FAIL: trimmed setting got='%s'\n", trimmed);
        failed = 1;
    }
    failed |= expect_size_eq("round zero page", rounded_pages[0], 0U);
    failed |= expect_size_eq("round one page", rounded_pages[1], 4096U);
    failed |= expect_size_eq("round exact page", rounded_pages[2], 4096U);
    failed |= expect_size_eq("round next page", rounded_pages[3], 8192U);
    failed |= expect_int_eq("rtl misc helper rejects short arrays",
                            rtl_device_test_misc_string_helpers(tuner_labels, sizeof(tuner_labels), reason_small,
                                                                sizeof(reason_small), reason_null, sizeof(reason_null),
                                                                trimmed, sizeof(trimmed), rounded_pages, 3U),
                            -1);

    size_t tcp_bufsz[8] = {};
    int tcp_waitall[4] = {};
    uint64_t tcp_deltas[2] = {};
    int agc_want = -1;
    rc = rtl_device_test_tcp_policy_helpers(tcp_bufsz, sizeof(tcp_bufsz) / sizeof(tcp_bufsz[0]), tcp_waitall,
                                            sizeof(tcp_waitall) / sizeof(tcp_waitall[0]), tcp_deltas,
                                            sizeof(tcp_deltas) / sizeof(tcp_deltas[0]), &agc_want);
    failed |= expect_int_eq("rtl tcp policy helper rc", rc, 0);
    failed |= expect_size_eq("rtl tcp null default buffer", tcp_bufsz[0], 65536U);
    failed |= expect_size_eq("rtl tcp backend default buffer", tcp_bufsz[1], 16384U);
    failed |= expect_size_eq("rtl usb zero-rate default buffer", tcp_bufsz[2], 65536U);
    failed |= expect_size_eq("rtl low-rate minimum buffer", tcp_bufsz[3], 16384U);
    failed |= expect_size_eq("rtl rate-scaled buffer", tcp_bufsz[4], 38400U);
    failed |= expect_size_eq("rtl high-rate capped buffer", tcp_bufsz[5], 262144U);
    failed |= expect_size_eq("rtl config buffer override", tcp_bufsz[6], 12345U);
    failed |= expect_size_eq("rtl invalid config buffer falls back", tcp_bufsz[7], 262144U);
    failed |= expect_int_eq("rtl null waitall default", tcp_waitall[0], 1);
    failed |= expect_int_eq("rtl tcp waitall default", tcp_waitall[1], 0);
    failed |= expect_int_eq("rtl waitall explicit enable", tcp_waitall[2], 1);
    failed |= expect_int_eq("rtl waitall explicit disable", tcp_waitall[3], 0);
    failed |= expect_size_eq("rtl counter delta monotonic", (size_t)tcp_deltas[0], 60U);
    failed |= expect_size_eq("rtl counter delta clamps wrap/reorder", (size_t)tcp_deltas[1], 0U);
    failed |= expect_int_eq("rtl default agc config", agc_want, 1);

    failed |= expect_int_eq("rtl tcp policy helper rejects short buffers",
                            rtl_device_test_tcp_policy_helpers(tcp_bufsz, 7U, tcp_waitall,
                                                               sizeof(tcp_waitall) / sizeof(tcp_waitall[0]), tcp_deltas,
                                                               sizeof(tcp_deltas) / sizeof(tcp_deltas[0]), &agc_want),
                            -1);

    failed |= test_audio_monitor_retune_reset();
    failed |= test_am_monitor_retune();
    failed |= test_audio_monitor_retune_resolves_channel();
    failed |= test_audio_monitor_retune_profile_decides();
    failed |= test_audio_monitor_rate_not_restored_stops();
    failed |= test_audio_monitor_refused_restore_failure_stops();
    failed |= test_audio_monitor_refused_retune_completes_failed();
    failed |= test_retune_profile_carries_analog_fields();
    failed |= test_retune_profile_width_checked_at_landing_rate();
    failed |= test_retune_profiles_land_each_rows_family_and_width();
    failed |= test_retune_family_superseded_by_a_later_live_request();
    failed |= test_retune_family_retires_older_queued_requests();
    failed |= test_retune_family_superseded_while_it_lands();
    failed |= test_familyless_retune_superseded_by_a_later_analog_request();
    failed |= test_live_family_request_count();
    failed |= test_familyless_retune_supersede_count();
    failed |= test_dmr_retune_after_an_analog_retune_lands_on_fsk();
    failed |= test_target_cqpsk_choice_stands_after_an_analog_target();
    failed |= test_digital_family_lands_where_timed_on_a_digital_front_end();
    failed |= test_external_backend_retune_lands_where_timed();
    failed |= test_external_backend_landing_waits_for_reconfiguration();
    failed |= test_external_backend_landing_filter_state();
    failed |= test_analog_channel_starts_closed();
    failed |= test_gate_write_during_landings();
    failed |= test_typed_digital_rows_are_digital();
    failed |= test_pause_against_hunt();
    failed |= test_external_profileless_landing_waits_for_block();
    failed |= test_family_landing_after_pending();
    failed |= test_live_republish_lands_where_it_was_timed();
    failed |= test_search_live_read_bound();
    failed |= test_live_read_without_stream();
    failed |= test_hunt_live_read_idle_bound();
    failed |= test_retune_drain_wait_bound();
    failed |= test_waits_under_coarse_timer_tick();
    failed |= test_signal_search_drop_forgets_uplink_lookahead();

    return failed ? 1 : 0;
}
