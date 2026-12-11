// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* A level measured just now (a live publish of it is fresh: dsd_input_level_is_stale()), and the decode time these
   cases publish it at. */
typedef struct {
    dsd_input_level_snapshot level;
    time_t decode_s;
} timed_level;

static timed_level
snapshot_for(dsd_input_level_source source, double rms_dbfs, double peak_dbfs, double clip_pct, time_t decode_s) {
    timed_level snapshot = {
        .level =
            {
                .status = DSD_INPUT_LEVEL_UNKNOWN,
                .source = source,
                .rms_dbfs = rms_dbfs,
                .peak_dbfs = peak_dbfs,
                .clip_pct = clip_pct,
                .sample_count = 1000U,
                .updated_ms = dsd_realtime_mono_ms(),
            },
        .decode_s = decode_s,
    };
    return snapshot;
}

/* Publish @p snapshot at decode time `snapshot->decode_s`. The warning cooldown runs on decode time, and these cases
   step it with their snapshots, as a live run, whose decode time is the system's, would measure and publish them. */
static void
publish(dsd_opts* opts, dsd_state* state, const timed_level* snapshot, unsigned int notify_mask) {
    dsd_decode_clock_use_test((uint64_t)snapshot->decode_s * 1000000000ULL);
    dsd_input_level_publish(opts, state, &snapshot->level, notify_mask);
    dsd_decode_clock_use_system();
}

static void
test_classifier_thresholds(void) {
    assert(strcmp(dsd_input_level_status_label(DSD_INPUT_LEVEL_OK), "OK") == 0);

    timed_level low = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -50.0, -20.0, 0.0, 1);
    dsd_input_level_classify(&low.level, -40.0);
    assert(low.level.status == DSD_INPUT_LEVEL_LOW);

    timed_level hot = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -20.0, -0.5, 0.0, 1);
    dsd_input_level_classify(&hot.level, -40.0);
    assert(hot.level.status == DSD_INPUT_LEVEL_HOT);

    timed_level clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -20.0, -0.5, 0.1, 1);
    dsd_input_level_classify(&clip.level, -40.0);
    assert(clip.level.status == DSD_INPUT_LEVEL_CLIPPING);

    timed_level ok = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -25.0, -3.0, 0.0, 1);
    dsd_input_level_classify(&ok.level, -40.0);
    assert(ok.level.status == DSD_INPUT_LEVEL_OK);

    dsd_input_level_classify(NULL, -40.0);

    timed_level empty = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -20.0, -3.0, 0.0, 1);
    empty.level.status = DSD_INPUT_LEVEL_HOT;
    empty.level.sample_count = 0U;
    dsd_input_level_classify(&empty.level, -40.0);
    assert(empty.level.status == DSD_INPUT_LEVEL_UNKNOWN);

    timed_level unknown_source = snapshot_for(DSD_INPUT_LEVEL_SOURCE_UNKNOWN, -20.0, -3.0, 0.0, 1);
    unknown_source.level.status = DSD_INPUT_LEVEL_HOT;
    dsd_input_level_classify(&unknown_source.level, -40.0);
    assert(unknown_source.level.status == DSD_INPUT_LEVEL_UNKNOWN);
}

static void
test_pcm_publish_backfills_rtl_power_but_rf_publish_does_not(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;
    opts->rtl_pwr = 0.125;

    timed_level rf_clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -6.0, -0.1, 0.2, 50);
    publish(opts, state, &rf_clip, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(opts->rtl_pwr == 0.125);
    assert(state->input_level.source == DSD_INPUT_LEVEL_SOURCE_RTL_CU8);
    assert(state->input_level.status == DSD_INPUT_LEVEL_CLIPPING);

    timed_level pcm_ok = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -20.0, -3.0, 0.0, 60);
    publish(opts, state, &pcm_ok, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(fabs(opts->rtl_pwr - 0.01) < 0.000001);

    free(state);
    free(opts);
}

static void
test_toast_throttle_and_transition(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;

    timed_level low = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -50.0, -20.0, 0.0, 100);
    publish(opts, state, &low, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_LOW);
    assert(strstr(state->ui_msg, "Input Level LOW") != NULL);
    assert(strstr(state->ui_msg, "raise source/input volume") != NULL);
    assert(state->input_level_last_toast_time == 100);

    DSD_SNPRINTF(state->ui_msg, sizeof(state->ui_msg), "%s", "sentinel");
    low.decode_s = 105;
    publish(opts, state, &low, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(strcmp(state->ui_msg, "sentinel") == 0);

    low.decode_s = 111;
    publish(opts, state, &low, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(strstr(state->ui_msg, "Input Level LOW") != NULL);
    assert(state->input_level_last_toast_time == 111);

    timed_level clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -20.0, -0.2, 0.2, 112);
    publish(opts, state, &clip, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(strstr(state->ui_msg, "Input Level CLIP") != NULL);
    assert(state->input_level_last_toast_time == 112);

    free(state);
    free(opts);
}

static void
test_toast_cooldown_survives_ok_sample(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;

    timed_level low = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -50.0, -20.0, 0.0, 100);
    publish(opts, state, &low, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(strstr(state->ui_msg, "Input Level LOW") != NULL);
    assert(state->input_level_last_toast_time == 100);

    timed_level ok = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -30.0, -3.0, 0.0, 105);
    publish(opts, state, &ok, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_OK);

    DSD_SNPRINTF(state->ui_msg, sizeof(state->ui_msg), "%s", "sentinel");
    low.decode_s = 106;
    publish(opts, state, &low, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(strcmp(state->ui_msg, "sentinel") == 0);
    assert(state->input_level_last_toast_time == 100);

    low.decode_s = 111;
    publish(opts, state, &low, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(strstr(state->ui_msg, "Input Level LOW") != NULL);
    assert(state->input_level_last_toast_time == 111);

    free(state);
    free(opts);
}

static void
test_toast_escalation_survives_ok_sample(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;

    timed_level low = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -50.0, -20.0, 0.0, 100);
    publish(opts, state, &low, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(strstr(state->ui_msg, "Input Level LOW") != NULL);
    assert(state->input_level_last_toast_time == 100);

    timed_level ok = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -30.0, -3.0, 0.0, 105);
    publish(opts, state, &ok, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_OK);

    timed_level clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -20.0, -0.2, 0.2, 106);
    publish(opts, state, &clip, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(strstr(state->ui_msg, "Input Level CLIP") != NULL);
    assert(state->input_level_last_toast_time == 106);
    assert(state->input_level_last_toast_status == DSD_INPUT_LEVEL_CLIPPING);

    free(state);
    free(opts);
}

static void
test_toast_cooldown_suppresses_hot_clip_oscillation(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;

    timed_level hot = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -15.0, -0.5, 0.0, 200);
    publish(opts, state, &hot, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strstr(state->ui_msg, "RF Level HOT") != NULL);
    assert(state->input_level_last_toast_time == 200);
    assert(state->input_level_last_toast_status == DSD_INPUT_LEVEL_HOT);

    timed_level clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -15.0, -0.1, 0.2, 201);
    publish(opts, state, &clip, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strstr(state->ui_msg, "RF Level CLIP") != NULL);
    assert(state->input_level_last_toast_time == 201);
    assert(state->input_level_last_toast_status == DSD_INPUT_LEVEL_CLIPPING);

    DSD_SNPRINTF(state->ui_msg, sizeof(state->ui_msg), "%s", "sentinel");
    hot.decode_s = 202;
    publish(opts, state, &hot, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(state->input_level.status == DSD_INPUT_LEVEL_HOT);
    assert(strcmp(state->ui_msg, "sentinel") == 0);
    assert(state->input_level_last_toast_time == 201);

    clip.decode_s = 203;
    publish(opts, state, &clip, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(state->input_level.status == DSD_INPUT_LEVEL_CLIPPING);
    assert(strcmp(state->ui_msg, "sentinel") == 0);
    assert(state->input_level_last_toast_time == 201);

    free(state);
    free(opts);
}

static void
test_rf_low_suppressed_but_clip_notifies(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;

    timed_level low = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -80.0, -20.0, 0.0, 200);
    publish(opts, state, &low, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(state->input_level.status == DSD_INPUT_LEVEL_LOW);
    assert(state->ui_msg[0] == '\0');

    timed_level clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -15.0, -0.1, 0.2, 201);
    publish(opts, state, &clip, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strstr(state->ui_msg, "RF Level CLIP") != NULL);
    assert(strstr(state->ui_msg, "lower RF gain or add filtering/attenuation") != NULL);

    free(state);
    free(opts);
}

static void
test_tcp_pcm_idle_levels_update_state_without_toast(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->audio_in_type = AUDIO_IN_TCP;
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;
    state->carrier = 0;

    DSD_SNPRINTF(state->ui_msg, sizeof(state->ui_msg), "%s", "sentinel");
    timed_level silent = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -120.0, -120.0, 0.0, 300);
    publish(opts, state, &silent, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_LOW);
    assert(state->input_level.source == DSD_INPUT_LEVEL_SOURCE_PCM);
    assert(strcmp(state->ui_msg, "sentinel") == 0);
    assert(state->input_level_last_toast_time == 0);

    timed_level hot = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -10.0, -0.5, 0.0, 310);
    publish(opts, state, &hot, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_HOT);
    assert(state->input_level.source == DSD_INPUT_LEVEL_SOURCE_PCM);
    assert(strcmp(state->ui_msg, "sentinel") == 0);
    assert(state->input_level_last_toast_time == 0);

    timed_level clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -120.0, -120.0, 0.2, 320);
    publish(opts, state, &clip, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_CLIPPING);
    assert(state->input_level.source == DSD_INPUT_LEVEL_SOURCE_PCM);
    assert(strcmp(state->ui_msg, "sentinel") == 0);
    assert(state->input_level_last_toast_time == 0);

    free(state);
    free(opts);
}

static void
test_tcp_pcm_active_decoder_levels_still_notify(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->audio_in_type = AUDIO_IN_TCP;
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;
    state->carrier = 1;

    timed_level quiet = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -55.0, -30.0, 0.0, 325);
    publish(opts, state, &quiet, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_LOW);
    assert(strstr(state->ui_msg, "Input Level LOW") != NULL);
    assert(strstr(state->ui_msg, "if signal is present") != NULL);
    assert(state->input_level_last_toast_time == 325);

    timed_level hot = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -10.0, -0.5, 0.0, 330);
    publish(opts, state, &hot, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_HOT);
    assert(strstr(state->ui_msg, "Input Level HOT") != NULL);
    assert(state->input_level_last_toast_time == 330);

    free(state);
    free(opts);
}

static void
test_tcp_pcm_silence_suppressed_before_carrier_reset(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->audio_in_type = AUDIO_IN_TCP;
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;
    state->carrier = 1;

    DSD_SNPRINTF(state->ui_msg, sizeof(state->ui_msg), "%s", "sentinel");
    timed_level silent = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -120.0, -120.0, 0.0, 335);
    publish(opts, state, &silent, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_LOW);
    assert(state->input_level.source == DSD_INPUT_LEVEL_SOURCE_PCM);
    assert(strcmp(state->ui_msg, "sentinel") == 0);
    assert(state->input_level_last_toast_time == 0);

    free(state);
    free(opts);
}

static void
test_tcp_pcm_m17_encoder_levels_still_notify(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->audio_in_type = AUDIO_IN_TCP;
    opts->m17encoder = 1;
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;
    state->carrier = 0;

    timed_level clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -10.0, -0.1, 0.2, 340);
    publish(opts, state, &clip, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_CLIPPING);
    assert(strstr(state->ui_msg, "Input Level CLIP") != NULL);
    assert(state->input_level_last_toast_time == 340);

    free(state);
    free(opts);
}

static void
test_non_tcp_silence_low_still_notifies(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;

    timed_level silent = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -120.0, -120.0, 0.0, 330);
    publish(opts, state, &silent, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_LOW);
    assert(strstr(state->ui_msg, "Input Level LOW") != NULL);
    assert(state->input_level_last_toast_time == 330);

    free(state);
    free(opts);
}

static void
test_advisory_text_selection(void) {
    char msg[128];
    assert(dsd_input_level_format_advisory(NULL, msg, sizeof(msg)) == -1);
    assert(dsd_input_level_format_advisory(&(dsd_input_level_snapshot){0}, NULL, sizeof(msg)) == -1);
    assert(dsd_input_level_format_advisory(&(dsd_input_level_snapshot){0}, msg, 0U) == -1);

    timed_level pcm_low = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -55.0, -30.0, 0.0, 1);
    dsd_input_level_classify(&pcm_low.level, -40.0);
    assert(dsd_input_level_format_advisory(&pcm_low.level, msg, sizeof(msg)) == 0);
    assert(strstr(msg, "raise source/input volume") != NULL);

    timed_level rf_clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_SOAPY_CF32, -5.0, -0.1, 0.2, 1);
    dsd_input_level_classify(&rf_clip.level, -40.0);
    assert(dsd_input_level_format_advisory(&rf_clip.level, msg, sizeof(msg)) == 0);
    assert(strstr(msg, "lower RF gain or add filtering/attenuation") != NULL);

    /* A PCM peak of 32766/32768 is -0.0005 dBFS: it reads "peak 0.0 dBFS", never "-0.0" (issue #669). */
    timed_level pcm_hot = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -3.0, -0.0005, 0.0, 1);
    pcm_hot.level.status = DSD_INPUT_LEVEL_HOT;
    assert(dsd_input_level_format_advisory(&pcm_hot.level, msg, sizeof(msg)) == 0);
    assert(strstr(msg, "peak 0.0 dBFS") != NULL);
    assert(strstr(msg, "-0.0") == NULL);
    timed_level pcm_quiet = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -0.04, -0.01, 0.0, 1);
    pcm_quiet.level.status = DSD_INPUT_LEVEL_LOW;
    assert(dsd_input_level_format_advisory(&pcm_quiet.level, msg, sizeof(msg)) == 0);
    assert(strstr(msg, " 0.0 dBFS") != NULL && strstr(msg, "-0.0") == NULL);
    /* Control: the clip percentage is never negative, so it keeps printf's text. */
    timed_level pcm_clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -3.0, 0.0, 0.04, 1);
    pcm_clip.level.status = DSD_INPUT_LEVEL_CLIPPING;
    assert(dsd_input_level_format_advisory(&pcm_clip.level, msg, sizeof(msg)) == 0);
    assert(strstr(msg, " 0.0%") != NULL);
}

static void
test_publish_without_state_and_default_cooldown_paths(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);

    opts->rtl_pwr = 0.25;
    dsd_input_level_publish(opts, NULL, NULL, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(opts->rtl_pwr == 0.25);

    timed_level saturated = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, 0.0, -3.0, 0.0, 350);
    publish(opts, NULL, &saturated, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(opts->rtl_pwr == 1.0);

    timed_level clipped = snapshot_for(DSD_INPUT_LEVEL_SOURCE_PCM, -10.0, -0.1, 0.2, 360);
    opts->input_warn_cooldown_sec = 0;
    state->input_level_last_toast_time = 355;
    state->input_level_last_toast_status = DSD_INPUT_LEVEL_UNKNOWN;
    state->input_level_last_toast_source = DSD_INPUT_LEVEL_SOURCE_UNKNOWN;
    publish(opts, state, &clipped, DSD_INPUT_LEVEL_NOTIFY_ALL);
    assert(strstr(state->ui_msg, "Input Level CLIP") != NULL);
    assert(state->input_level_last_toast_time == 360);
    assert(opts->last_input_warn_time == 360);

    free(state);
    free(opts);
}

/* Issue #572: the decoder prints the warning among its own lines, so whether a repeat prints is decided on decode time,
   which a replay takes from the capture: every replay prints it at the same capture time, however fast it runs. The
   level's measurement stamp (updated_ms) and the toast's display lifetime (ui_msg_expire) stay on real time. */
static void
test_warning_cooldown_runs_on_the_decode_clock(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:capture.iq.json");
    const time_t capture_s = 1262304000; /* 2010-01-01Z: a replay's decode time */
    dsd_decode_clock_use_test((uint64_t)capture_s * 1000000000ULL);

    /* Measured 20 s of real time before the next one. */
    const uint64_t measured_ms = dsd_realtime_mono_ms();
    timed_level hot = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -15.0, -0.5, 0.0, capture_s);
    hot.level.updated_ms = measured_ms > 20000U ? measured_ms - 20000U : 0U;
    const time_t real_before = dsd_realtime_time();
    dsd_input_level_publish(opts, state, &hot.level, DSD_INPUT_LEVEL_NOTIFY_RF);
    const time_t real_after = dsd_realtime_time();
    assert(strstr(state->ui_msg, "RF Level HOT") != NULL);
    assert(state->input_level_last_toast_time == capture_s);
    assert(opts->last_input_warn_time == capture_s);
    assert(state->ui_msg_expire >= real_before + 4 && state->ui_msg_expire <= real_after + 4);

    /* A slow replay: 20 s of real time, no decode time. The repeat waits. */
    DSD_SNPRINTF(state->ui_msg, sizeof(state->ui_msg), "%s", "sentinel");
    hot.level.updated_ms = measured_ms;
    dsd_input_level_publish(opts, state, &hot.level, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strcmp(state->ui_msg, "sentinel") == 0);
    assert(state->input_level_last_toast_time == capture_s);

    /* A fast replay: 10 s of decode time, no real time. The repeat prints. */
    dsd_decode_clock_test_set_ns((uint64_t)(capture_s + 10) * 1000000000ULL);
    dsd_input_level_publish(opts, state, &hot.level, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strstr(state->ui_msg, "RF Level HOT") != NULL);
    assert(state->input_level_last_toast_time == capture_s + 10);

    dsd_decode_clock_use_system();
    free(state);
    free(opts);
}

static dsd_input_level_snapshot g_producer_level;

static int
producer_level(dsd_input_level_snapshot* out) {
    *out = g_producer_level;
    return 0;
}

/* A backlog describes old samples; a live advisory must describe the receiver's current input. Replay stays tied
   to the recorded sample even when a live producer hook happens to be installed. */
static void
test_lagging_decoder_uses_fresh_receiver_level(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->input_warn_db = -40.0;
    const dsd_rtl_stream_metrics_hooks hooks = {.input_level = producer_level};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    const timed_level healthy = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -25.0, -3.0, 0.0, 100);
    const timed_level clipped = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -6.0, -0.1, 1.0, 101);
    timed_level old = healthy;
    old.level.updated_ms = 0U;
    g_producer_level = clipped.level;
    publish(opts, state, &old, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strstr(state->ui_msg, "RF Level CLIP") != NULL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_CLIPPING);
    DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg, "%s", "sentinel");
    old = clipped;
    old.level.updated_ms = 0U;
    g_producer_level = healthy.level;
    publish(opts, state, &old, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(state->input_level.status == DSD_INPUT_LEVEL_OK);
    assert(strcmp(state->ui_msg, "sentinel") == 0);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:capture.iq.json");
    old.decode_s += 100;
    publish(opts, state, &old, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strstr(state->ui_msg, "RF Level CLIP") != NULL);
    assert(state->input_level.status == DSD_INPUT_LEVEL_CLIPPING);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    free(state);
    free(opts);
}

/* Issue #743 (B14): a session started as an I/Q replay keeps its replay flags after a config apply moves it onto a live
   rtl_tcp radio. The input in force decides, so that radio's levels are live ones: a stale one gives way to the
   receiver's current level, and without a current one it is the last level of a receiver that stopped, which warns
   about nothing. */
static void
test_live_radio_after_a_replay_reads_live_levels(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtltcp:127.0.0.1:1234");
    opts->iq_replay_requested = 1;
    opts->iq_replay_active = 1;
    opts->input_warn_db = -40.0;
    const dsd_rtl_stream_metrics_hooks hooks = {.input_level = producer_level};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    const timed_level healthy = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -25.0, -3.0, 0.0, 100);
    const timed_level clipped = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -6.0, -0.1, 1.0, 101);
    timed_level old = clipped;
    old.level.updated_ms = 0U;
    g_producer_level = healthy.level;
    DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg, "%s", "sentinel");
    publish(opts, state, &old, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(state->input_level.status == DSD_INPUT_LEVEL_OK);
    assert(strcmp(state->ui_msg, "sentinel") == 0);

    dsd_rtl_stream_metrics_hooks_set(NULL);
    old.decode_s += 100;
    publish(opts, state, &old, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strcmp(state->ui_msg, "sentinel") == 0);
    free(state);
    free(opts);
}

/* B8: a replay's warning says its level was set when the capture was recorded, where nothing can change it, never
   to move a tuner gain the replay does not have; a raw I/Q stream's names the program that sends it. Both warn as
   their RF sources do. */
static void
test_replay_and_stream_advice(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:/tmp/capture.iq.json");

    timed_level clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -15.0, -0.1, 0.2, 300);
    publish(opts, state, &clip, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strstr(state->ui_msg, "RF Level CLIP") != NULL);
    assert(strstr(state->ui_msg, "RF gain") == NULL);
    assert(strstr(state->ui_msg, "recorded too strong; use less gain next time") != NULL);

    char msg[128];
    timed_level low = snapshot_for(DSD_INPUT_LEVEL_SOURCE_SOAPY_CF32, -80.0, -40.0, 0.0, 1);
    dsd_input_level_classify(&low.level, -40.0);
    assert(dsd_input_level_format_advisory_for(&low.level, 1, msg, sizeof msg) == 0);
    assert(strstr(msg, "recorded too quietly; use more gain next time") != NULL);
    assert(strcmp(dsd_input_level_advice(&low.level, 0), "raise RF gain if signal is present") == 0);

    /* A stream counts as live RF (staleness, label, notify mask) and names its sender. */
    assert(dsd_input_level_source_is_rf(DSD_INPUT_LEVEL_SOURCE_NET_IQ) == 1);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqtcp:127.0.0.1:1234:48k:cs16");
    DSD_MEMSET(state, 0, sizeof(*state));
    timed_level hot = snapshot_for(DSD_INPUT_LEVEL_SOURCE_NET_IQ, -15.0, -0.1, 0.2, 400);
    publish(opts, state, &hot, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strstr(state->ui_msg, "RF Level CLIP") != NULL);
    assert(strstr(state->ui_msg, "lower the gain in the sending program") != NULL);
    timed_level quiet = snapshot_for(DSD_INPUT_LEVEL_SOURCE_NET_IQ, -80.0, -40.0, 0.0, 1);
    dsd_input_level_classify(&quiet.level, -40.0);
    assert(strcmp(dsd_input_level_advice(&quiet.level, 0), "raise the gain in the sending program") == 0);
    quiet.level.status = DSD_INPUT_LEVEL_OK;
    assert(dsd_input_level_advice(&quiet.level, 0) == NULL);

    /* Issue #947: a receiver's IF output is set on the receiver, so its advice names the IF output level, not a gain:
       live, and for a recording (the level fixed when it was made). */
    assert(dsd_input_level_source_is_rf(DSD_INPUT_LEVEL_SOURCE_RECEIVER_IF) == 1);
    timed_level if_clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RECEIVER_IF, -15.0, -0.1, 0.2, 1);
    dsd_input_level_classify(&if_clip.level, -40.0);
    assert(strcmp(dsd_input_level_advice(&if_clip.level, 0), "lower the receiver's IF output level") == 0);
    assert(strcmp(dsd_input_level_advice(&if_clip.level, 1), "recorded too strong; lower IF level next time") == 0);
    timed_level if_low = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RECEIVER_IF, -80.0, -40.0, 0.0, 1);
    dsd_input_level_classify(&if_low.level, -40.0);
    assert(strcmp(dsd_input_level_advice(&if_low.level, 0), "raise the receiver's IF output level") == 0);
    assert(strcmp(dsd_input_level_advice(&if_low.level, 1), "recorded too quietly; raise IF level next time") == 0);

    free(state);
    free(opts);
}

/* Issue #963: a HOT or CLIP reading keeps its status whether or not the RTL2832U digital AGC set it; it warns only when
   the AGC did not (digital_agc 0), and no other status is a warning here (LOW keeps its own rules). */
static timed_level
classified_rf(double rms_dbfs, double peak_dbfs, double clip_pct, uint8_t digital_agc) {
    timed_level level = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, rms_dbfs, peak_dbfs, clip_pct, 1);
    level.level.digital_agc = digital_agc;
    dsd_input_level_classify(&level.level, -40.0);
    return level;
}

static void
test_warning_follows_digital_agc(void) {
    assert(dsd_input_level_warns(NULL) == 0);
    for (uint8_t agc = 0U; agc <= 1U; agc++) {
        const timed_level hot = classified_rf(-11.7, -0.5, 0.0, agc);
        const timed_level clip = classified_rf(-11.7, 0.0, 0.2, agc);
        const timed_level low = classified_rf(-60.0, -30.0, 0.0, agc);
        const timed_level ok = classified_rf(-25.0, -3.0, 0.0, agc);
        timed_level unknown = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -11.7, 0.0, 0.3, 1);
        unknown.level.digital_agc = agc;
        unknown.level.status = DSD_INPUT_LEVEL_UNKNOWN;
        /* The reading is not reclassified. */
        assert(hot.level.status == DSD_INPUT_LEVEL_HOT);
        assert(clip.level.status == DSD_INPUT_LEVEL_CLIPPING);
        assert(low.level.status == DSD_INPUT_LEVEL_LOW);
        assert(ok.level.status == DSD_INPUT_LEVEL_OK);
        assert(dsd_input_level_warns(&hot.level) == (agc == 0U));
        assert(dsd_input_level_warns(&clip.level) == (agc == 0U));
        assert(dsd_input_level_warns(&low.level) == 0);
        assert(dsd_input_level_warns(&ok.level) == 0);
        assert(dsd_input_level_warns(&unknown.level) == 0);
    }
}

/* The advice is the warning's: none for a HOT or CLIP reading the digital AGC set, the usual one otherwise, and LOW's
   either way. Both formatters still give a defined line with no advice: the label, the status and the reading. */
static void
test_advice_and_advisory_follow_the_warning(void) {
    char msg[160];
    for (uint8_t agc = 0U; agc <= 1U; agc++) {
        const timed_level hot = classified_rf(-11.7, -0.5, 0.0, agc);
        const timed_level clip = classified_rf(-11.7, 0.0, 0.3, agc);
        const timed_level low = classified_rf(-60.0, -30.0, 0.0, agc);
        const char* hot_advice = dsd_input_level_advice(&hot.level, 0);
        const char* clip_advice = dsd_input_level_advice(&clip.level, 0);
        if (agc == 0U) {
            assert(hot_advice && strcmp(hot_advice, "lower RF gain or add filtering/attenuation") == 0);
            assert(clip_advice && strcmp(clip_advice, "lower RF gain or add filtering/attenuation") == 0);
        } else {
            assert(hot_advice == NULL);
            assert(clip_advice == NULL);
        }
        assert(strcmp(dsd_input_level_advice(&low.level, 0), "raise RF gain if signal is present") == 0);

        DSD_MEMSET(msg, 'x', sizeof msg);
        assert(dsd_input_level_format_advisory(&hot.level, msg, sizeof msg) == 0);
        assert(strcmp(msg, agc == 0U ? "RF Level HOT peak -0.5 dBFS: lower RF gain or add filtering/attenuation"
                                     : "RF Level HOT peak -0.5 dBFS")
               == 0);
        DSD_MEMSET(msg, 'x', sizeof msg);
        assert(dsd_input_level_format_advisory_for(&clip.level, 0, msg, sizeof msg) == 0);
        assert(strcmp(msg, agc == 0U ? "RF Level CLIP 0.3%: lower RF gain or add filtering/attenuation"
                                     : "RF Level CLIP 0.3%")
               == 0);
        /* A replay's own advice follows the same rule. */
        DSD_MEMSET(msg, 'x', sizeof msg);
        assert(dsd_input_level_format_advisory_for(&hot.level, 1, msg, sizeof msg) == 0);
        assert(strcmp(msg, agc == 0U ? "RF Level HOT peak -0.5 dBFS: recorded too strong; use less gain next time"
                                     : "RF Level HOT peak -0.5 dBFS")
               == 0);
        DSD_MEMSET(msg, 'x', sizeof msg);
        assert(dsd_input_level_format_advisory(&low.level, msg, sizeof msg) == 0);
        assert(strcmp(msg, "RF Level LOW -60.0 dBFS: raise RF gain if signal is present") == 0);
    }
}

/* The console's RF level warnings, as the runtime log tap sees them: how many, and the last. */
static int g_rf_warn_lines;
static char g_rf_warn_line[256];

static void
rf_warn_log_tap(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (level == LOG_LEVEL_WARN && text != NULL && strstr(text, "RF Level") != NULL) {
        g_rf_warn_lines++;
        DSD_SNPRINTF(g_rf_warn_line, sizeof g_rf_warn_line, "%s", text);
    }
}

/* The toast and the console warning are the warning's: a HOT or CLIP reading the digital AGC set raises neither, though
   the decoder still records the reading as measured; one that warns raises both, as before. */
static void
test_notification_follows_the_warning(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL);
    assert(state != NULL);
    opts->input_warn_db = -40.0;
    opts->input_warn_cooldown_sec = 10;
    dsd_neo_log_set_tap(rf_warn_log_tap, NULL);
    g_rf_warn_lines = 0;

    timed_level hot = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -11.7, -0.5, 0.0, 500);
    timed_level clip = snapshot_for(DSD_INPUT_LEVEL_SOURCE_RTL_CU8, -11.7, 0.0, 0.3, 501);
    hot.level.digital_agc = 1U;
    clip.level.digital_agc = 1U;
    DSD_SNPRINTF(state->ui_msg, sizeof(state->ui_msg), "%s", "sentinel");
    publish(opts, state, &hot, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(state->input_level.status == DSD_INPUT_LEVEL_HOT);
    assert(state->input_level.digital_agc == 1U);
    publish(opts, state, &clip, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(state->input_level.status == DSD_INPUT_LEVEL_CLIPPING);
    assert(strcmp(state->ui_msg, "sentinel") == 0);
    assert(state->input_level_last_toast_time == 0);
    assert(opts->last_input_warn_time == 0);
    assert(g_rf_warn_lines == 0);

    /* Without the digital AGC, CLIP warns on the console and as a toast. */
    clip.level.digital_agc = 0U;
    clip.decode_s = 503;
    publish(opts, state, &clip, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strcmp(state->ui_msg, "RF Level CLIP 0.3%: lower RF gain or add filtering/attenuation") == 0);
    assert(state->input_level_last_toast_time == 503);
    assert(state->input_level_last_toast_status == DSD_INPUT_LEVEL_CLIPPING);
    assert(g_rf_warn_lines == 1);
    assert(strstr(g_rf_warn_line, "WARNING: RF Level CLIP 0.3%: lower RF gain or add filtering/attenuation") != NULL);

    /* HOT under the digital AGC stays quiet after it, and HOT without it warns once the cooldown ran out. */
    hot.decode_s = 514;
    publish(opts, state, &hot, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(g_rf_warn_lines == 1);
    assert(state->input_level_last_toast_time == 503);
    hot.level.digital_agc = 0U;
    hot.decode_s = 515;
    publish(opts, state, &hot, DSD_INPUT_LEVEL_NOTIFY_RF);
    assert(strstr(state->ui_msg, "RF Level HOT peak -0.5 dBFS: lower RF gain") == state->ui_msg);
    assert(state->input_level_last_toast_time == 515);
    assert(g_rf_warn_lines == 2);
    assert(strstr(g_rf_warn_line, "WARNING: RF Level HOT peak -0.5 dBFS: lower RF gain") != NULL);

    free(state);
    free(opts);
}

/* Moments taken one sample at a time give the level the block measurement gives for the same samples: RMS, peak and
   clipping, both rails counted, a DC offset left out of the RMS. With no sample there is no level. */
static void
test_pcm16_moments_match_the_block_measurement(void) {
    static int16_t samples[4801];
    for (size_t i = 0U; i < sizeof samples / sizeof samples[0]; i++) {
        const double v = 1200.0 + 20000.0 * sin(2.0 * 3.14159265358979323846 * 700.0 * (double)i / 24000.0);
        samples[i] = (int16_t)lround(v);
    }
    samples[100] = INT16_MAX;
    samples[2000] = INT16_MIN;
    samples[2001] = INT16_MIN;
    dsd_input_level_pcm16_moments moments;
    dsd_input_level_pcm16_moments_reset(&moments);
    dsd_input_level_snapshot none;
    assert(dsd_input_level_metrics_from_pcm16_moments(&moments, DSD_INPUT_LEVEL_SOURCE_PCM, &none) == -1);
    for (size_t i = 0U; i < sizeof samples / sizeof samples[0]; i++) {
        dsd_input_level_pcm16_moments_add(&moments, samples[i]);
    }
    dsd_input_level_snapshot from_moments;
    dsd_input_level_snapshot from_block;
    assert(dsd_input_level_metrics_from_pcm16_moments(&moments, DSD_INPUT_LEVEL_SOURCE_PCM, &from_moments) == 0);
    assert(dsd_input_level_metrics_from_pcm_i16(samples, sizeof samples / sizeof samples[0], 1U,
                                                DSD_INPUT_LEVEL_SOURCE_PCM, &from_block)
           == 0);
    assert(from_moments.sample_count == from_block.sample_count && from_moments.sample_count == 4801U);
    assert(fabs(from_moments.rms_dbfs - from_block.rms_dbfs) < 1e-9);
    assert(fabs(from_moments.peak_dbfs - from_block.peak_dbfs) < 1e-12 && fabs(from_moments.peak_dbfs) < 1e-12);
    assert(fabs(from_moments.clip_pct - from_block.clip_pct) < 1e-12
           && fabs(from_moments.clip_pct - 300.0 / 4801.0) < 1e-12);
    assert(from_moments.source == DSD_INPUT_LEVEL_SOURCE_PCM);
    dsd_input_level_pcm16_moments_reset(&moments);
    assert(moments.count == 0U && moments.sum == 0 && moments.sum_sq == 0U && moments.peak_abs == 0U);
}

int
main(void) {
    test_lagging_decoder_uses_fresh_receiver_level();
    test_live_radio_after_a_replay_reads_live_levels();
    test_warning_cooldown_runs_on_the_decode_clock();
    test_classifier_thresholds();
    test_pcm_publish_backfills_rtl_power_but_rf_publish_does_not();
    test_toast_throttle_and_transition();
    test_toast_cooldown_survives_ok_sample();
    test_toast_escalation_survives_ok_sample();
    test_toast_cooldown_suppresses_hot_clip_oscillation();
    test_rf_low_suppressed_but_clip_notifies();
    test_tcp_pcm_idle_levels_update_state_without_toast();
    test_tcp_pcm_active_decoder_levels_still_notify();
    test_tcp_pcm_silence_suppressed_before_carrier_reset();
    test_tcp_pcm_m17_encoder_levels_still_notify();
    test_non_tcp_silence_low_still_notifies();
    test_advisory_text_selection();
    test_publish_without_state_and_default_cooldown_paths();
    test_replay_and_stream_advice();
    test_pcm16_moments_match_the_block_measurement();
    test_warning_follows_digital_agc();
    test_advice_and_advisory_follow_the_warning();
    test_notification_follows_the_warning();
    return 0;
}
