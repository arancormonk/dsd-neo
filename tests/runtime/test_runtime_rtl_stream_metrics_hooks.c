// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <dsd-neo/core/input_level.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>

#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>

static int g_output_rate_calls = 0;
static int g_output_kind_calls = 0;
static int g_symbol_profile_calls = 0;
static int g_stream_generation_calls = 0;
static int g_stream_active_calls = 0;
static int g_apply_demod_profile_calls = 0;
static int g_cqpsk_status_calls = 0;
static int g_cqpsk_reacquire_calls = 0;
static int g_cqpsk_timing_bias_calls = 0;
static int g_snr_bias_calls = 0;
static int g_snr_c4fm_calls = 0;
static int g_snr_c4fm_eye_calls = 0;
static int g_snr_cqpsk_calls = 0;
static int g_snr_gfsk_calls = 0;
static int g_snr_gfsk_eye_calls = 0;
static int g_snr_qpsk_const_calls = 0;
static int g_p25p1_ber_calls = 0;
static int g_p25p2_err_calls = 0;
static int g_input_level_calls = 0;

static int g_p25p1_ok_delta = 0;
static int g_p25p1_err_delta = 0;

static int g_apply_cqpsk_enable = 0;
static int g_apply_symbol_rate_hz = 0;
static int g_apply_symbol_levels = 0;
static int g_apply_symbol_channel_profile = 0;
static int g_apply_ted_sps = 0;

static int g_p25p2_slot = 0;
static int g_p25p2_facch_ok_delta = 0;
static int g_p25p2_facch_err_delta = 0;
static int g_p25p2_sacch_ok_delta = 0;
static int g_p25p2_sacch_err_delta = 0;
static int g_p25p2_voice_err_delta = 0;

static unsigned int
fake_output_rate_hz(void) {
    g_output_rate_calls++;
    return 24000U;
}

static int
fake_output_kind(void) {
    g_output_kind_calls++;
    return 1;
}

static int
fake_symbol_profile(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile) {
    g_symbol_profile_calls++;
    if (out_symbol_rate_hz) {
        *out_symbol_rate_hz = 4800;
    }
    if (out_levels) {
        *out_levels = 4;
    }
    if (out_channel_profile) {
        *out_channel_profile = 5;
    }
    return -5;
}

static uint32_t
fake_stream_generation(void) {
    g_stream_generation_calls++;
    return 1234U;
}

static int
fake_stream_active(void) {
    g_stream_active_calls++;
    return 1;
}

static int
fake_apply_demod_profile(int cqpsk_enable, int cqpsk_explicit, int symbol_rate_hz, int levels, int channel_profile,
                         int ted_sps) {
    (void)cqpsk_explicit;
    g_apply_demod_profile_calls++;
    g_apply_cqpsk_enable = cqpsk_enable;
    g_apply_symbol_rate_hz = symbol_rate_hz;
    g_apply_symbol_levels = levels;
    g_apply_symbol_channel_profile = channel_profile;
    g_apply_ted_sps = ted_sps;
    return 8;
}

static int g_set_channel_squelch_calls = 0;
static double g_set_channel_squelch_level = -1.0;

static void
fake_set_channel_squelch(double mean_power) {
    g_set_channel_squelch_calls++;
    g_set_channel_squelch_level = mean_power;
}

static int
fake_cqpsk_status(int* out_cqpsk_enable, int* out_cqpsk_timing_active) {
    g_cqpsk_status_calls++;
    if (out_cqpsk_enable) {
        *out_cqpsk_enable = 1;
    }
    if (out_cqpsk_timing_active) {
        *out_cqpsk_timing_active = 3;
    }
    return -7;
}

static int
fake_cqpsk_reacquire(void) {
    g_cqpsk_reacquire_calls++;
    return 17;
}

static int
fake_cqpsk_timing_bias(void) {
    g_cqpsk_timing_bias_calls++;
    return 123;
}

static double
fake_snr_bias_evm(void) {
    g_snr_bias_calls++;
    return 9.87;
}

static double
fake_snr_c4fm_db(void) {
    g_snr_c4fm_calls++;
    return 12.34;
}

static double
fake_snr_c4fm_eye_db(void) {
    g_snr_c4fm_eye_calls++;
    return 56.78;
}

static double
fake_snr_cqpsk_db(void) {
    g_snr_cqpsk_calls++;
    return 23.45;
}

static double
fake_snr_gfsk_db(void) {
    g_snr_gfsk_calls++;
    return 34.56;
}

static double
fake_snr_gfsk_eye_db(void) {
    g_snr_gfsk_eye_calls++;
    return 43.21;
}

static double
fake_snr_qpsk_const_db(void) {
    g_snr_qpsk_const_calls++;
    return 45.67;
}

static void
fake_p25p1_ber_update(int ok_delta, int err_delta) {
    g_p25p1_ber_calls++;
    g_p25p1_ok_delta = ok_delta;
    g_p25p1_err_delta = err_delta;
}

static void
fake_p25p2_err_update(int slot, int facch_ok_delta, int facch_err_delta, int sacch_ok_delta, int sacch_err_delta,
                      int voice_err_delta) {
    g_p25p2_err_calls++;
    g_p25p2_slot = slot;
    g_p25p2_facch_ok_delta = facch_ok_delta;
    g_p25p2_facch_err_delta = facch_err_delta;
    g_p25p2_sacch_ok_delta = sacch_ok_delta;
    g_p25p2_sacch_err_delta = sacch_err_delta;
    g_p25p2_voice_err_delta = voice_err_delta;
}

static int
fake_input_level(dsd_input_level_snapshot* out) {
    g_input_level_calls++;
    if (out) {
        out->status = DSD_INPUT_LEVEL_HOT;
        out->source = DSD_INPUT_LEVEL_SOURCE_RTL_CU8;
        out->rms_dbfs = -18.0;
        out->peak_dbfs = -0.5;
        out->clip_pct = 0.0;
        out->sample_count = 4096U;
        out->updated_ms = 12345U;
        out->digital_agc = 1U;
    }
    return -9;
}

/* An analog profile hook that fills its outputs even when it reports no analog family. */
static int g_analog_profile_result = 0;

static int
fake_analog_profile(int* out_kind, int* out_width_hz, int* out_lpf_on) {
    if (out_kind) {
        *out_kind = 7;
    }
    if (out_width_hz) {
        *out_width_hz = 12500;
    }
    if (out_lpf_on) {
        *out_lpf_on = 1;
    }
    return g_analog_profile_result;
}

static void
test_analog_profile_outputs(void) {
    int kind = -1;
    int width_hz = -1;
    int lpf_on = -1;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    assert(dsd_rtl_stream_metrics_hook_analog_profile(&kind, &width_hz, &lpf_on) == 0);
    assert(kind == 0 && width_hz == 0 && lpf_on == 0);

    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.analog_profile = fake_analog_profile;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_analog_profile_result = 1;
    assert(dsd_rtl_stream_metrics_hook_analog_profile(&kind, &width_hz, &lpf_on) == 1);
    assert(kind == 7 && width_hz == 12500 && lpf_on == 1);
    /* A hook reporting no analog family leaves nothing behind in the outputs. */
    g_analog_profile_result = 0;
    assert(dsd_rtl_stream_metrics_hook_analog_profile(&kind, &width_hz, &lpf_on) == 0);
    assert(kind == 0 && width_hz == 0 && lpf_on == 0);
    g_analog_profile_result = -3;
    kind = width_hz = lpf_on = -1;
    assert(dsd_rtl_stream_metrics_hook_analog_profile(&kind, &width_hz, &lpf_on) == 0);
    assert(kind == 0 && width_hz == 0 && lpf_on == 0);
    assert(dsd_rtl_stream_metrics_hook_analog_profile(NULL, NULL, NULL) == 0);
    dsd_rtl_stream_metrics_hooks_set(NULL);
}

static double g_deemph_gain_result = 0.0;

static double
fake_deemph_gain(void) {
    return g_deemph_gain_result;
}

/* The monitor audio's de-emphasis gain (issue #518): none (1.0) with no stream installed, as on PCM input, in tests and
   in radio-off builds; the stream's own gain when it is positive, none when it is not. */
static void
test_monitor_deemph_gain(void) {
    dsd_rtl_stream_metrics_hooks_set(NULL);
    assert(fabs(dsd_rtl_stream_metrics_hook_monitor_deemph_gain() - 1.0) < 1e-12);
    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.monitor_deemph_gain = fake_deemph_gain;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_deemph_gain_result = 4.8123;
    assert(fabs(dsd_rtl_stream_metrics_hook_monitor_deemph_gain() - 4.8123) < 1e-12);
    g_deemph_gain_result = 0.0;
    assert(fabs(dsd_rtl_stream_metrics_hook_monitor_deemph_gain() - 1.0) < 1e-12);
    g_deemph_gain_result = -1.1;
    assert(fabs(dsd_rtl_stream_metrics_hook_monitor_deemph_gain() - 1.0) < 1e-12);
    /* And what a de-emphasis changed on the running stream left on the audio, by the same rules (issue #1183). */
    assert(fabs(dsd_rtl_stream_metrics_hook_monitor_deemph_scale() - 1.0) < 1e-12);
    hooks.monitor_deemph_scale = fake_deemph_gain;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    assert(fabs(dsd_rtl_stream_metrics_hook_monitor_deemph_scale() - 1.0) < 1e-12);
    g_deemph_gain_result = 4.3561;
    assert(fabs(dsd_rtl_stream_metrics_hook_monitor_deemph_scale() - 4.3561) < 1e-12);
    dsd_rtl_stream_metrics_hooks_set(NULL);
}

static int g_family_active_result = 0;
static int g_rate_for_family_family = -1;
static int g_rate_for_family_cqpsk = -1;
static int g_rate_for_family_symbol_rate = -1;
static int g_rate_for_family_explicit = -1;

static int
fake_analog_family_active(void) {
    return g_family_active_result;
}

static unsigned int
fake_output_rate_for_family(int family, int cqpsk_enable, int symbol_rate_hz, int cqpsk_explicit) {
    g_rate_for_family_family = family;
    g_rate_for_family_cqpsk = cqpsk_enable;
    g_rate_for_family_symbol_rate = symbol_rate_hz;
    g_rate_for_family_explicit = cqpsk_explicit;
    return 24000U;
}

/* The receive-family readback and the landing-rate prediction: 0 with no RTL front end installed, forwarded when one
 * is, with the family readback folded to 0/1. */
static void
test_family_hooks(void) {
    dsd_rtl_stream_metrics_hooks_set(NULL);
    assert(dsd_rtl_stream_metrics_hook_analog_family_active() == 0);
    assert(dsd_rtl_stream_metrics_hook_output_rate_for_family(0, 0, 4800, 0) == 0U);
    assert(dsd_rtl_stream_metrics_hook_output_rate_for_family(0, 1, 4800, 1) == 0U);

    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.analog_family_active = fake_analog_family_active;
    hooks.output_rate_for_family = fake_output_rate_for_family;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_family_active_result = 1;
    assert(dsd_rtl_stream_metrics_hook_analog_family_active() == 1);
    g_family_active_result = 5;
    assert(dsd_rtl_stream_metrics_hook_analog_family_active() == 1);
    g_family_active_result = -2;
    assert(dsd_rtl_stream_metrics_hook_analog_family_active() == 0);
    g_family_active_result = 0;
    assert(dsd_rtl_stream_metrics_hook_analog_family_active() == 0);
    assert(dsd_rtl_stream_metrics_hook_output_rate_for_family(0, 1, 6000, 0) == 24000U);
    assert(g_rate_for_family_family == 0 && g_rate_for_family_cqpsk == 1 && g_rate_for_family_symbol_rate == 6000);
    assert(g_rate_for_family_explicit == 0);
    /* A trunk-scan target's own CQPSK choice is forwarded with the rest (issue #583). */
    assert(dsd_rtl_stream_metrics_hook_output_rate_for_family(0, 0, 4800, 1) == 24000U);
    assert(g_rate_for_family_cqpsk == 0 && g_rate_for_family_symbol_rate == 4800 && g_rate_for_family_explicit == 1);
    dsd_rtl_stream_metrics_hooks_set(NULL);
}

static int g_family_landing_after_pending_result = 0;
static int g_family_landing_after_pending_calls = 0;

static int
fake_family_landing_after_pending(void) {
    ++g_family_landing_after_pending_calls;
    return g_family_landing_after_pending_result;
}

/* Whether a digital retune queued now lands on a family's landing (issue #583): 0 with no RTL front end installed,
 * forwarded and folded to 0/1 when its hook is installed, and the live family's answer from a table that installs only
 * that one (the decoder's timing then follows the live family, as before the hook existed). */
static void
test_family_landing_after_pending_hook(void) {
    dsd_rtl_stream_metrics_hooks_set(NULL);
    assert(dsd_rtl_stream_metrics_hook_family_landing_after_pending() == 0);

    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.analog_family_active = fake_analog_family_active;
    hooks.family_landing_after_pending = fake_family_landing_after_pending;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_family_active_result = 0;
    g_family_landing_after_pending_calls = 0;
    g_family_landing_after_pending_result = 1;
    assert(dsd_rtl_stream_metrics_hook_family_landing_after_pending() == 1);
    g_family_landing_after_pending_result = 7;
    assert(dsd_rtl_stream_metrics_hook_family_landing_after_pending() == 1);
    g_family_landing_after_pending_result = -1;
    assert(dsd_rtl_stream_metrics_hook_family_landing_after_pending() == 0);
    g_family_active_result = 1;
    g_family_landing_after_pending_result = 0;
    assert(dsd_rtl_stream_metrics_hook_family_landing_after_pending() == 0);
    assert(g_family_landing_after_pending_calls == 4);

    hooks.family_landing_after_pending = NULL;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_family_active_result = 1;
    assert(dsd_rtl_stream_metrics_hook_family_landing_after_pending() == 1);
    g_family_active_result = 0;
    assert(dsd_rtl_stream_metrics_hook_family_landing_after_pending() == 0);
    assert(g_family_landing_after_pending_calls == 4);
    dsd_rtl_stream_metrics_hooks_set(NULL);
}

static int g_plain_family_calls = 0;
static int g_plain_family_family = -1;
static int g_plain_family_kind = -1;
static int g_plain_family_width_hz = -1;
static int g_landing_calls = 0;
static int g_landing_explicit = -1;

static int
fake_apply_analog_profile(int family, int kind, int width_hz) {
    ++g_plain_family_calls;
    g_plain_family_family = family;
    g_plain_family_kind = kind;
    g_plain_family_width_hz = width_hz;
    return 0;
}

static int
fake_request_digital_family_landing(int cqpsk_explicit) {
    ++g_landing_calls;
    g_landing_explicit = cqpsk_explicit;
    return 5;
}

/* The digital family request that lands the digital family's landing whichever family the front end runs (issue
 * #583): refused with no RTL front end, forwarded with its explicit flag when its hook is installed, and the plain
 * digital family request from a table that installs only that one (a fake front end from before the hook existed). */
static void
test_digital_family_landing_hook(void) {
    dsd_rtl_stream_metrics_hooks_set(NULL);
    assert(dsd_rtl_stream_metrics_hook_request_digital_family_landing(0) == -1);

    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.apply_analog_profile = fake_apply_analog_profile;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    assert(dsd_rtl_stream_metrics_hook_request_digital_family_landing(1) == 0);
    assert(g_plain_family_calls == 1 && g_plain_family_family == DSD_RX_FAMILY_DIGITAL);
    assert(g_plain_family_kind == DSD_ANALOG_DEMOD_FM && g_plain_family_width_hz == 0);

    hooks.request_digital_family_landing = fake_request_digital_family_landing;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    assert(dsd_rtl_stream_metrics_hook_request_digital_family_landing(1) == 5);
    assert(g_landing_calls == 1 && g_landing_explicit == 1);
    assert(dsd_rtl_stream_metrics_hook_request_digital_family_landing(0) == 5);
    assert(g_landing_calls == 2 && g_landing_explicit == 0);
    assert(g_plain_family_calls == 1);
    dsd_rtl_stream_metrics_hooks_set(NULL);
}

/* A replay batch hook that fills its output even when it reports no batch. */
static int g_replay_batch_result = 0;
static int g_replay_batch_calls = 0;

static uint32_t g_replay_batch_first_index = 0U;

static int
fake_replay_batch(dsd_rtl_stream_replay_batch* out) {
    ++g_replay_batch_calls;
    out->generation = 77U;
    out->output_kind = 1;
    out->channel_profile = 2;
    out->symbol_rate_hz = 4800;
    out->levels = 4;
    out->media_start_ns = 9000000000ULL;
    out->media_duration_ns = 21333333ULL;
    out->output_count = 512U;
    out->first_index = g_replay_batch_first_index;
    out->center_frequency_hz = 851012500U;
    out->boundary_seq = 4U;
    return g_replay_batch_result;
}

static int g_gap_seq_calls;

static uint64_t
fake_discontinuity_seq(void) {
    ++g_gap_seq_calls;
    return 5U;
}

/* An unchanged stream count never needs a replay tag. Once it moves, the batch the reader actually consumed decides
 * where the gap belongs; a live read has no batch and takes the stream's count. */
static void
test_read_discontinuity_seq(void) {
    dsd_rtl_stream_metrics_hooks_set(NULL);
    uint64_t seq = dsd_rtl_stream_metrics_hook_read_discontinuity_seq(7U);
    assert(seq == 0U);

    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.discontinuity_seq = fake_discontinuity_seq;
    hooks.replay_batch = fake_replay_batch;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_gap_seq_calls = 0;
    g_replay_batch_calls = 0;
    g_replay_batch_result = 1;
    seq = dsd_rtl_stream_metrics_hook_read_discontinuity_seq(5U);
    assert(seq == 5U && g_gap_seq_calls == 1 && g_replay_batch_calls == 0);
    seq = dsd_rtl_stream_metrics_hook_read_discontinuity_seq(3U);
    assert(seq == 4U && g_gap_seq_calls == 2 && g_replay_batch_calls == 1);
    seq = dsd_rtl_stream_metrics_hook_read_discontinuity_seq(4U);
    assert(seq == 4U && g_gap_seq_calls == 3 && g_replay_batch_calls == 2);
    g_replay_batch_result = 0;
    seq = dsd_rtl_stream_metrics_hook_read_discontinuity_seq(4U);
    assert(seq == 5U && g_gap_seq_calls == 4 && g_replay_batch_calls == 3);
    g_replay_batch_calls = 0;
    dsd_rtl_stream_metrics_hooks_set(NULL);
}

/* The I/Q replay batch the decoder's last read took its samples from: none with no RTL front end installed, forwarded
 * when its hook reports one, and none, with nothing left in the output, whenever the hook reports anything else. */
static void
test_replay_batch_hook(void) {
    dsd_rtl_stream_replay_batch batch = {.generation = 9U, .output_kind = 9, .levels = 9, .center_frequency_hz = 9U};
    dsd_rtl_stream_metrics_hooks_set(NULL);
    assert(dsd_rtl_stream_metrics_hook_replay_batch(&batch) == 0);
    assert(batch.generation == 0U && batch.output_kind == 0 && batch.channel_profile == 0);
    assert(batch.symbol_rate_hz == 0 && batch.levels == 0 && batch.center_frequency_hz == 0U);
    assert(dsd_rtl_stream_metrics_hook_replay_batch(NULL) == 0);

    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.replay_batch = fake_replay_batch;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_replay_batch_result = 1;
    assert(dsd_rtl_stream_metrics_hook_replay_batch(&batch) == 1);
    assert(batch.generation == 77U && batch.output_kind == 1 && batch.channel_profile == 2);
    assert(batch.symbol_rate_hz == 4800 && batch.levels == 4);
    assert(batch.media_start_ns == 9000000000ULL && batch.media_duration_ns == 21333333ULL);
    assert(batch.output_count == 512U && batch.first_index == 0U);
    assert(batch.center_frequency_hz == 851012500U && batch.boundary_seq == 4U);
    const int results[] = {0, -1, 2};
    for (size_t i = 0; i < sizeof(results) / sizeof(results[0]); i++) {
        g_replay_batch_result = results[i];
        assert(dsd_rtl_stream_metrics_hook_replay_batch(&batch) == 0);
        assert(batch.generation == 0U && batch.output_kind == 0 && batch.channel_profile == 0);
        assert(batch.symbol_rate_hz == 0 && batch.levels == 0);
        assert(batch.media_start_ns == 0U && batch.media_duration_ns == 0U);
        assert(batch.output_count == 0U && batch.first_index == 0U && batch.center_frequency_hz == 0U);
        assert(batch.boundary_seq == 0U);
    }
    /* A NULL output never reaches the hook. */
    assert(dsd_rtl_stream_metrics_hook_replay_batch(NULL) == 0);
    assert(g_replay_batch_calls == 4);
    dsd_rtl_stream_metrics_hooks_set(NULL);
}

/* Issue #572: a reader that takes one replay sample at a time runs the decode clock's media time to that sample's
 * capture time, the read's batch span at its index; a live read (no batch) runs nothing. Issue #575: it also reports the
 * centre the batch was captured on, which a live read leaves where it was; a reader that wants no centre passes NULL. */
static void
test_replay_advance_decode_clock(void) {
    const int64_t anchor_s = 1788245497LL;
    const uint64_t anchor_ns = (uint64_t)anchor_s * 1000000000ULL;
    dsd_decode_clock_use_replay(anchor_s);
    uint32_t center_hz = 7U;

    dsd_rtl_stream_metrics_hooks_set(NULL);
    assert(dsd_rtl_stream_metrics_hook_replay_advance_decode_clock(&center_hz) == 0);
    assert(dsd_decode_now_mono_ns() == anchor_ns);
    assert(center_hz == 7U);

    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.replay_batch = fake_replay_batch;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_replay_batch_result = 0;
    assert(dsd_rtl_stream_metrics_hook_replay_advance_decode_clock(&center_hz) == 0);
    assert(dsd_decode_now_mono_ns() == anchor_ns);
    assert(center_hz == 7U);

    g_replay_batch_result = 1;
    g_replay_batch_first_index = 0U;
    assert(dsd_rtl_stream_metrics_hook_replay_advance_decode_clock(&center_hz) == 1);
    assert(dsd_decode_now_mono_ns() == anchor_ns + 9000000000ULL);
    assert(center_hz == 851012500U);
    g_replay_batch_first_index = 3U;
    assert(dsd_rtl_stream_metrics_hook_replay_advance_decode_clock(NULL) == 1);
    assert(dsd_decode_now_mono_ns() == anchor_ns + 9000000000ULL + (21333333ULL * 3ULL) / 512ULL);
    g_replay_batch_first_index = 511U;
    center_hz = 0U;
    assert(dsd_rtl_stream_metrics_hook_replay_advance_decode_clock(&center_hz) == 1);
    assert(dsd_decode_now_mono_ns() == anchor_ns + 9000000000ULL + (21333333ULL * 511ULL) / 512ULL);
    assert(center_hz == 851012500U);

    g_replay_batch_first_index = 0U;
    g_replay_batch_result = 0;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_decode_clock_use_system();
}

int
main(void) {
    /*
     * First verify wrapper defaults with no hook table installed, including the
     * built-in symbol-cache counter. Then install a full fake hook table and
     * assert that every wrapper forwards calls, return values, and out-params.
     */

    test_analog_profile_outputs();
    test_monitor_deemph_gain();
    test_family_hooks();
    test_family_landing_after_pending_hook();
    test_digital_family_landing_hook();
    test_replay_batch_hook();
    test_replay_advance_decode_clock();
    test_read_discontinuity_seq();

    // Default behavior with hooks unset.
    dsd_rtl_stream_metrics_hooks_set(NULL);

    assert(dsd_rtl_stream_metrics_hook_output_rate_hz() == 0U);
    assert(dsd_rtl_stream_metrics_hook_output_kind() == 0);

    int symbol_rate_hz = -1;
    int symbol_levels = -1;
    int channel_profile = -1;
    assert(dsd_rtl_stream_metrics_hook_symbol_profile(&symbol_rate_hz, &symbol_levels, &channel_profile) == 0);
    assert(symbol_rate_hz == 0);
    assert(symbol_levels == 0);
    assert(channel_profile == 0);
    assert(dsd_rtl_stream_metrics_hook_stream_generation() == 0U);
    assert(dsd_rtl_stream_metrics_hook_stream_active() == 0);
    dsd_input_level_snapshot input_level = {
        .status = DSD_INPUT_LEVEL_CLIPPING,
        .source = DSD_INPUT_LEVEL_SOURCE_RTL_CU8,
        .rms_dbfs = -1.0,
        .peak_dbfs = 0.0,
        .clip_pct = 50.0,
        .sample_count = 99U,
        .updated_ms = 77U,
        .digital_agc = 1U,
    };
    assert(dsd_rtl_stream_metrics_hook_input_level(&input_level) == 0);
    assert(input_level.status == DSD_INPUT_LEVEL_UNKNOWN);
    assert(input_level.source == DSD_INPUT_LEVEL_SOURCE_UNKNOWN);
    assert(input_level.sample_count == 0U);
    assert(input_level.digital_agc == 0U);
    assert(dsd_rtl_stream_metrics_hook_apply_demod_profile(1, 0, 6000, 4, 5, 8) == -1);
    /* A scan row's squelch has nowhere to go without an installed demodulator (issue #521). */
    assert(dsd_rtl_stream_metrics_hook_set_channel_squelch(1e-6) == -1);
    assert(g_set_channel_squelch_calls == 0);

    int cqpsk = -1;
    int timing = -1;
    assert(dsd_rtl_stream_metrics_hook_cqpsk_status(&cqpsk, &timing) == 0);
    assert(cqpsk == 0);
    assert(timing == 0);
    assert(dsd_rtl_stream_metrics_hook_request_cqpsk_reacquire() == -1);

    assert(dsd_rtl_stream_metrics_hook_cqpsk_timing_bias() == 0);

    assert(dsd_rtl_stream_metrics_hook_snr_bias_evm() == 2.43);

    assert(dsd_rtl_stream_metrics_hook_snr_c4fm_db() == -100.0);
    assert(dsd_rtl_stream_metrics_hook_snr_c4fm_eye_db() == -100.0);
    assert(dsd_rtl_stream_metrics_hook_snr_cqpsk_db() == -100.0);
    assert(dsd_rtl_stream_metrics_hook_snr_gfsk_db() == -100.0);
    assert(dsd_rtl_stream_metrics_hook_snr_gfsk_eye_db() == -100.0);
    assert(dsd_rtl_stream_metrics_hook_snr_qpsk_const_db() == -100.0);

    dsd_rtl_stream_metrics_hook_p25p1_ber_update(1, 0);
    dsd_rtl_stream_metrics_hook_p25p2_err_update(0, 1, 0, 0, 0, 0);

    dsd_rtl_stream_metrics_hook_symbol_cache_pending_reset();
    assert(dsd_rtl_stream_metrics_hook_symbol_cache_pending() == 0);
    dsd_rtl_stream_metrics_hook_symbol_cache_pending_delta(3);
    assert(dsd_rtl_stream_metrics_hook_symbol_cache_pending() == 3);
    dsd_rtl_stream_metrics_hook_symbol_cache_pending_delta(-1);
    assert(dsd_rtl_stream_metrics_hook_symbol_cache_pending() == 2);
    dsd_rtl_stream_metrics_hook_symbol_cache_pending_delta(-5);
    assert(dsd_rtl_stream_metrics_hook_symbol_cache_pending() == 0);

    // Installed hooks should be invoked through wrappers.
    g_output_rate_calls = 0;
    g_output_kind_calls = 0;
    g_symbol_profile_calls = 0;
    g_stream_generation_calls = 0;
    g_stream_active_calls = 0;
    g_apply_demod_profile_calls = 0;
    g_cqpsk_status_calls = 0;
    g_cqpsk_reacquire_calls = 0;
    g_cqpsk_timing_bias_calls = 0;
    g_snr_bias_calls = 0;
    g_snr_c4fm_calls = 0;
    g_snr_c4fm_eye_calls = 0;
    g_snr_cqpsk_calls = 0;
    g_snr_gfsk_calls = 0;
    g_snr_gfsk_eye_calls = 0;
    g_snr_qpsk_const_calls = 0;
    g_p25p1_ber_calls = 0;
    g_p25p2_err_calls = 0;
    g_input_level_calls = 0;
    g_apply_cqpsk_enable = 0;
    g_apply_symbol_rate_hz = 0;
    g_apply_symbol_levels = 0;
    g_apply_symbol_channel_profile = 0;
    g_apply_ted_sps = 0;

    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.output_rate_hz = fake_output_rate_hz;
    hooks.output_kind = fake_output_kind;
    hooks.symbol_profile = fake_symbol_profile;
    hooks.stream_generation = fake_stream_generation;
    hooks.stream_active = fake_stream_active;
    hooks.apply_demod_profile = fake_apply_demod_profile;
    hooks.set_channel_squelch = fake_set_channel_squelch;
    hooks.cqpsk_status = fake_cqpsk_status;
    hooks.request_cqpsk_reacquire = fake_cqpsk_reacquire;
    hooks.cqpsk_timing_bias = fake_cqpsk_timing_bias;
    hooks.snr_bias_evm = fake_snr_bias_evm;
    hooks.snr_c4fm_db = fake_snr_c4fm_db;
    hooks.snr_c4fm_eye_db = fake_snr_c4fm_eye_db;
    hooks.snr_cqpsk_db = fake_snr_cqpsk_db;
    hooks.snr_gfsk_db = fake_snr_gfsk_db;
    hooks.snr_gfsk_eye_db = fake_snr_gfsk_eye_db;
    hooks.snr_qpsk_const_db = fake_snr_qpsk_const_db;
    hooks.p25p1_ber_update = fake_p25p1_ber_update;
    hooks.p25p2_err_update = fake_p25p2_err_update;
    hooks.input_level = fake_input_level;
    dsd_rtl_stream_metrics_hooks_set(&hooks);

    assert(dsd_rtl_stream_metrics_hook_output_rate_hz() == 24000U);
    assert(g_output_rate_calls == 1);
    assert(dsd_rtl_stream_metrics_hook_output_kind() == 1);
    assert(g_output_kind_calls == 1);

    symbol_rate_hz = 0;
    symbol_levels = 0;
    channel_profile = 0;
    assert(dsd_rtl_stream_metrics_hook_symbol_profile(&symbol_rate_hz, &symbol_levels, &channel_profile) == -5);
    assert(g_symbol_profile_calls == 1);
    assert(symbol_rate_hz == 4800);
    assert(symbol_levels == 4);
    assert(channel_profile == 5);
    assert(dsd_rtl_stream_metrics_hook_stream_generation() == 1234U);
    assert(g_stream_generation_calls == 1);
    assert(dsd_rtl_stream_metrics_hook_stream_active() == 1);
    assert(g_stream_active_calls == 1);
    input_level = (dsd_input_level_snapshot){0};
    assert(dsd_rtl_stream_metrics_hook_input_level(&input_level) == -9);
    assert(g_input_level_calls == 1);
    assert(input_level.status == DSD_INPUT_LEVEL_HOT);
    assert(input_level.source == DSD_INPUT_LEVEL_SOURCE_RTL_CU8);
    assert(input_level.sample_count == 4096U);
    assert(input_level.updated_ms == 12345U);
    /* Issue #963: the digital AGC flag passes through with the reading. */
    assert(input_level.digital_agc == 1U);

    assert(dsd_rtl_stream_metrics_hook_apply_demod_profile(1, 0, 6000, 4, 5, 8) == 8);
    assert(g_apply_demod_profile_calls == 1);
    assert(g_apply_cqpsk_enable == 1);
    assert(g_apply_symbol_rate_hz == 6000);
    assert(g_apply_symbol_levels == 4);
    assert(g_apply_symbol_channel_profile == 5);
    assert(g_apply_ted_sps == 8);

    assert(dsd_rtl_stream_metrics_hook_set_channel_squelch(1e-6) == 0);
    assert(g_set_channel_squelch_calls == 1);
    assert(fabs(g_set_channel_squelch_level - 1e-6) < 1e-12);

    // Out-parameter hooks must report both call counts and returned values.
    cqpsk = timing = 0;
    assert(dsd_rtl_stream_metrics_hook_cqpsk_status(&cqpsk, &timing) == -7);
    assert(g_cqpsk_status_calls == 1);
    assert(cqpsk == 1);
    assert(timing == 3);
    assert(dsd_rtl_stream_metrics_hook_request_cqpsk_reacquire() == 17);
    assert(g_cqpsk_reacquire_calls == 1);

    assert(dsd_rtl_stream_metrics_hook_cqpsk_timing_bias() == 123);
    assert(g_cqpsk_timing_bias_calls == 1);

    assert(dsd_rtl_stream_metrics_hook_snr_bias_evm() == 9.87);
    assert(g_snr_bias_calls == 1);

    assert(dsd_rtl_stream_metrics_hook_snr_c4fm_db() == 12.34);
    assert(g_snr_c4fm_calls == 1);

    assert(dsd_rtl_stream_metrics_hook_snr_c4fm_eye_db() == 56.78);
    assert(g_snr_c4fm_eye_calls == 1);

    assert(dsd_rtl_stream_metrics_hook_snr_cqpsk_db() == 23.45);
    assert(g_snr_cqpsk_calls == 1);

    assert(dsd_rtl_stream_metrics_hook_snr_gfsk_db() == 34.56);
    assert(g_snr_gfsk_calls == 1);

    assert(dsd_rtl_stream_metrics_hook_snr_gfsk_eye_db() == 43.21);
    assert(g_snr_gfsk_eye_calls == 1);

    assert(dsd_rtl_stream_metrics_hook_snr_qpsk_const_db() == 45.67);
    assert(g_snr_qpsk_const_calls == 1);

    g_p25p1_ok_delta = 0;
    g_p25p1_err_delta = 0;
    dsd_rtl_stream_metrics_hook_p25p1_ber_update(7, 9);
    assert(g_p25p1_ber_calls == 1);
    assert(g_p25p1_ok_delta == 7);
    assert(g_p25p1_err_delta == 9);

    g_p25p2_slot = 0;
    g_p25p2_facch_ok_delta = 0;
    g_p25p2_facch_err_delta = 0;
    g_p25p2_sacch_ok_delta = 0;
    g_p25p2_sacch_err_delta = 0;
    g_p25p2_voice_err_delta = 0;
    dsd_rtl_stream_metrics_hook_p25p2_err_update(1, 2, 3, 4, 5, 6);
    assert(g_p25p2_err_calls == 1);
    assert(g_p25p2_slot == 1);
    assert(g_p25p2_facch_ok_delta == 2);
    assert(g_p25p2_facch_err_delta == 3);
    assert(g_p25p2_sacch_ok_delta == 4);
    assert(g_p25p2_sacch_err_delta == 5);
    assert(g_p25p2_voice_err_delta == 6);

    return 0;
}
