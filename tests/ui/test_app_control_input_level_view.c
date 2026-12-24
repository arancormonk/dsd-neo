// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The input level a frontend shows (issue #936): the live reading (the terminal's rule) and the recent radio warning
 * a polling frontend holds, aged by measurement time and started over for a new run, stream or replay. */

#include <assert.h>
#include <dsd-neo/app_control/input_level_view.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { T0 = 100000 };

/* A raw stream level as the producer publishes it (unclassified), measured at @p measured_ms. */
static dsd_input_level_snapshot
raw_level(double rms, double peak, double clip, uint64_t measured_ms) {
    dsd_input_level_snapshot level;
    DSD_MEMSET(&level, 0, sizeof level);
    level.source = DSD_INPUT_LEVEL_SOURCE_RTL_CU8;
    level.rms_dbfs = rms;
    level.peak_dbfs = peak;
    level.clip_pct = clip;
    level.sample_count = 16384U;
    level.updated_ms = measured_ms;
    return level;
}

static dsd_app_input_level_identity
identity(uint64_t run, uint32_t stream) {
    dsd_app_input_level_identity id;
    DSD_MEMSET(&id, 0, sizeof id);
    id.run = run;
    id.stream_session = stream;
    id.radio = 1U;
    return id;
}

/* One poll at @p now_ms of the raw level @p raw: classified as a frontend would, then observed. */
static void
poll(dsd_app_input_level_recent* recent, const dsd_opts* opts, const dsd_app_input_level_identity* id,
     const dsd_input_level_snapshot* raw, uint64_t now_ms) {
    dsd_input_level_snapshot level;
    const dsd_app_input_level_presence presence = dsd_app_input_level_present(opts, NULL, raw, now_ms, &level);
    assert(dsd_app_input_level_recent_observe(recent, id, presence, &level) == 0);
}

static void
test_live_reading(dsd_opts* opts, dsd_state* state) {
    dsd_input_level_snapshot out;
    /* A radio input: the stream's level, classified with the user's threshold. */
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0");
    dsd_input_level_snapshot raw = raw_level(-20.0, -0.5, 0.0, T0);
    assert(dsd_app_input_level_present(opts, state, &raw, T0 + 100U, &out) == DSD_APP_INPUT_LEVEL_READING);
    assert(out.status == DSD_INPUT_LEVEL_HOT);
    raw = raw_level(-45.0, -30.0, 0.0, T0);
    assert(dsd_app_input_level_present(opts, state, &raw, T0, &out) == DSD_APP_INPUT_LEVEL_READING);
    assert(out.status == DSD_INPUT_LEVEL_LOW);
    /* input_warn_db = 0 turns LOW off. */
    opts->input_warn_db = 0.0;
    assert(dsd_app_input_level_present(opts, state, &raw, T0, &out) == DSD_APP_INPUT_LEVEL_READING);
    assert(out.status == DSD_INPUT_LEVEL_OK);
    opts->input_warn_db = -40.0;
    /* Stale (older than 2 s) or empty: "No input", with a blank reading. */
    assert(dsd_app_input_level_present(opts, state, &raw, T0 + DSD_INPUT_LEVEL_STALE_MS + 1U, &out)
           == DSD_APP_INPUT_LEVEL_NO_INPUT);
    assert(out.sample_count == 0U && out.status == DSD_INPUT_LEVEL_UNKNOWN);
    dsd_input_level_snapshot empty;
    DSD_MEMSET(&empty, 0, sizeof empty);
    assert(dsd_app_input_level_present(opts, state, &empty, T0, &out) == DSD_APP_INPUT_LEVEL_NO_INPUT);
    assert(dsd_app_input_level_from_raw(opts, &raw, T0, &out) == 1);
    assert(dsd_app_input_level_from_raw(NULL, &raw, T0, &out) == -1);

    /* MBE playback with a radio still named (issue #1093): no receiver, so no level and no "No input". */
    opts->playfiles = 1;
    assert(dsd_app_input_level_present(opts, state, &raw, T0, &out) == DSD_APP_INPUT_LEVEL_NONE);
    assert(dsd_app_input_level_from_raw(opts, &raw, T0, &out) == -1);
    opts->playfiles = 0;

    /* Another input: the decoder's last measurement, whatever the stream holds; nothing before one. */
    opts->audio_in_type = AUDIO_IN_TCP;
    assert(dsd_app_input_level_present(opts, state, &raw, T0, &out) == DSD_APP_INPUT_LEVEL_NONE);
    state->input_level = raw_level(-10.0, 0.0, 2.0, T0);
    state->input_level.source = DSD_INPUT_LEVEL_SOURCE_PCM;
    state->input_level.status = DSD_INPUT_LEVEL_CLIPPING;
    assert(dsd_app_input_level_present(opts, state, NULL, T0 + 60000U, &out) == DSD_APP_INPUT_LEVEL_READING);
    assert(out.source == DSD_INPUT_LEVEL_SOURCE_PCM && out.status == DSD_INPUT_LEVEL_CLIPPING);
    /* Nor is it a file's, though the state still holds it. */
    opts->playfiles = 1;
    assert(dsd_app_input_level_present(opts, state, NULL, T0 + 60000U, &out) == DSD_APP_INPUT_LEVEL_NONE);
    opts->playfiles = 0;
    /* The decoder's publisher stamps an audio measurement with the input it measured: shown for that input, not for
       the next one (its PCM stream generation moved) while the state still holds it. */
    opts->pcm_input_generation = 5U;
    dsd_input_level_snapshot measured = raw_level(-10.0, 0.0, 2.0, T0);
    measured.source = DSD_INPUT_LEVEL_SOURCE_PCM;
    dsd_input_level_publish(opts, state, &measured, 0U);
    assert(state->input_level.input_generation == 5U);
    assert(dsd_app_input_level_present(opts, state, NULL, T0 + 60000U, &out) == DSD_APP_INPUT_LEVEL_READING);
    opts->pcm_input_generation++;
    assert(dsd_app_input_level_present(opts, state, NULL, T0 + 60000U, &out) == DSD_APP_INPUT_LEVEL_NONE);
    opts->pcm_input_generation = 0U;
    DSD_MEMSET(&state->input_level, 0, sizeof state->input_level);
    opts->audio_in_type = AUDIO_IN_RTL;
}

static void
expect_warning(const dsd_app_input_level_recent* recent, uint64_t now_ms, dsd_input_level_status status, int current) {
    dsd_app_input_level_warning warning;
    const int got = dsd_app_input_level_recent_get(recent, now_ms, &warning);
    if (status == DSD_INPUT_LEVEL_UNKNOWN) {
        assert(got == 0);
        assert(warning.level.status == DSD_INPUT_LEVEL_UNKNOWN && warning.advice == NULL);
        return;
    }
    assert(got == 1);
    assert(warning.level.status == status);
    assert((int)warning.current == current);
}

static void
test_recent_warning(dsd_opts* opts) {
    dsd_app_input_level_recent recent;
    dsd_app_input_level_recent_reset(&recent);
    const dsd_app_input_level_identity id = identity(1U, 7U);
    dsd_input_level_snapshot raw = raw_level(-20.0, 0.0, 1.9, T0);

    /* The first poll of an identity only takes it: its reading is dropped. */
    dsd_input_level_snapshot level;
    const dsd_app_input_level_presence presence = dsd_app_input_level_present(opts, NULL, &raw, T0, &level);
    assert(dsd_app_input_level_recent_observe(&recent, &id, presence, &level) == 1);
    expect_warning(&recent, T0, DSD_INPUT_LEVEL_UNKNOWN, 0);

    /* CLIP measured at T0, read again on later polls: one measurement, aged from T0. */
    poll(&recent, opts, &id, &raw, T0);
    expect_warning(&recent, T0, DSD_INPUT_LEVEL_CLIPPING, 1);
    poll(&recent, opts, &id, &raw, T0 + 1500U);
    expect_warning(&recent, T0 + DSD_INPUT_LEVEL_STALE_MS, DSD_INPUT_LEVEL_CLIPPING, 1);
    /* Past 2 s it is only recent; at 10 s it is still held, after it gone. */
    expect_warning(&recent, T0 + DSD_INPUT_LEVEL_STALE_MS + 1U, DSD_INPUT_LEVEL_CLIPPING, 0);
    expect_warning(&recent, T0 + DSD_APP_INPUT_LEVEL_RECENT_MS, DSD_INPUT_LEVEL_CLIPPING, 0);
    expect_warning(&recent, T0 + DSD_APP_INPUT_LEVEL_RECENT_MS + 1U, DSD_INPUT_LEVEL_UNKNOWN, 0);

    /* The receiver moves to a clean channel (a retune keeps the identity): CLIP stays recent, not current. */
    dsd_input_level_snapshot ok = raw_level(-20.0, -6.0, 0.0, T0 + 3000U);
    poll(&recent, opts, &id, &ok, T0 + 3000U);
    expect_warning(&recent, T0 + 3000U, DSD_INPUT_LEVEL_CLIPPING, 0);

    /* A HOT channel after it: CLIP is the more severe and still recent; HOT takes over when CLIP expires. */
    dsd_input_level_snapshot hot = raw_level(-20.0, -0.5, 0.0, T0 + 4000U);
    poll(&recent, opts, &id, &hot, T0 + 4000U);
    expect_warning(&recent, T0 + 4000U, DSD_INPUT_LEVEL_CLIPPING, 0);
    expect_warning(&recent, T0 + DSD_APP_INPUT_LEVEL_RECENT_MS + 1U, DSD_INPUT_LEVEL_HOT, 0);
    expect_warning(&recent, T0 + 4000U + DSD_APP_INPUT_LEVEL_RECENT_MS + 1U, DSD_INPUT_LEVEL_UNKNOWN, 0);

    /* An RF LOW reading is never a warning; its advice stays the live reading's. */
    dsd_input_level_snapshot low = raw_level(-45.0, -30.0, 0.0, T0 + 30000U);
    poll(&recent, opts, &id, &low, T0 + 30000U);
    expect_warning(&recent, T0 + 30000U, DSD_INPUT_LEVEL_UNKNOWN, 0);

    /* A source that stopped renews nothing: the same block read for a minute ages out. */
    dsd_input_level_snapshot stalled = raw_level(-20.0, 0.0, 5.0, T0 + 40000U);
    for (uint64_t t = T0 + 40000U; t < T0 + 100000U; t += 250U) {
        dsd_input_level_snapshot seen;
        const dsd_app_input_level_presence p = dsd_app_input_level_present(opts, NULL, &stalled, t, &seen);
        assert(dsd_app_input_level_recent_observe(&recent, &id, p, &seen) == 0);
    }
    expect_warning(&recent, T0 + 100000U, DSD_INPUT_LEVEL_UNKNOWN, 0);

    /* The warning carries its advisory text and the advice of the input it was read on. */
    dsd_input_level_snapshot clip = raw_level(-20.0, 0.0, 1.9, T0 + 200000U);
    poll(&recent, opts, &id, &clip, T0 + 200000U);
    dsd_app_input_level_warning warning;
    assert(dsd_app_input_level_recent_get(&recent, T0 + 200000U, &warning) == 1);
    assert(strcmp(warning.advice, "lower RF gain or add filtering/attenuation") == 0);
    assert(strcmp(warning.advisory, "RF Level CLIP 1.9%: lower RF gain or add filtering/attenuation") == 0);
    assert(warning.expires_ms == T0 + 200000U + DSD_APP_INPUT_LEVEL_RECENT_MS);

    /* A new run or a new stream (which a switch to a replay opens) starts over, and drops that poll's reading. */
    const dsd_app_input_level_identity changes[] = {identity(2U, 7U), identity(2U, 8U), identity(2U, 9U)};
    for (size_t i = 0U; i < sizeof changes / sizeof changes[0]; i++) {
        dsd_input_level_snapshot next = raw_level(-20.0, 0.0, 3.0, T0 + 201000U + (uint64_t)i);
        dsd_input_level_snapshot seen;
        const dsd_app_input_level_presence p =
            dsd_app_input_level_present(opts, NULL, &next, T0 + 201000U + (uint64_t)i, &seen);
        assert(dsd_app_input_level_recent_observe(&recent, &changes[i], p, &seen) == 1);
        expect_warning(&recent, T0 + 201000U + (uint64_t)i, DSD_INPUT_LEVEL_UNKNOWN, 0);
    }
    /* A level the replay reader measured names the recording, whatever the options say. */
    dsd_input_level_snapshot recorded = raw_level(-20.0, 0.0, 3.0, T0 + 202000U);
    recorded.replay = 1U;
    poll(&recent, opts, &changes[2], &recorded, T0 + 202000U);
    assert(dsd_app_input_level_recent_get(&recent, T0 + 202000U, &warning) == 1);
    assert(warning.replay == 1U);
    assert(strcmp(warning.advice, "recorded too strong; use less gain next time") == 0);
    /* A live receiver's level under options that still say replay (a snapshot lagging a switch) names the gain. */
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:capture.iq.json");
    dsd_input_level_snapshot live = raw_level(-20.0, 0.0, 4.0, T0 + 203000U);
    poll(&recent, opts, &changes[2], &live, T0 + 203000U);
    assert(dsd_app_input_level_recent_get(&recent, T0 + 203000U, &warning) == 1);
    assert(warning.replay == 0U);
    assert(strcmp(warning.advice, "lower RF gain or add filtering/attenuation") == 0);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0");

    /* Two blocks a bursty sender delivered within one millisecond are two measurements; one block read again is one. */
    dsd_input_level_snapshot first = raw_level(-20.0, -6.0, 0.0, T0 + 250000U);
    dsd_input_level_snapshot second = raw_level(-20.0, 0.0, 3.0, T0 + 250000U);
    poll(&recent, opts, &changes[2], &first, T0 + 250000U);
    /* The observer keeps classified readings, as a frontend hands them over. */
    dsd_input_level_classify(&first, opts->input_warn_db);
    dsd_input_level_classify(&second, opts->input_warn_db);
    assert(dsd_app_input_level_recent_is_new(&recent, &first) == 0);
    assert(dsd_app_input_level_recent_is_new(&recent, &second) == 1);
    poll(&recent, opts, &changes[2], &second, T0 + 250000U);
    expect_warning(&recent, T0 + 250000U, DSD_INPUT_LEVEL_CLIPPING, 1);
    assert(dsd_app_input_level_recent_is_new(&recent, &second) == 0);

    /* The same block classified against another threshold is not a new measurement. */
    dsd_input_level_snapshot reclassified = second;
    reclassified.status = DSD_INPUT_LEVEL_HOT;
    assert(dsd_app_input_level_recent_is_new(&recent, &reclassified) == 0);

    /* An audio input's reading is observed but never held as a warning. */
    dsd_app_input_level_recent audio;
    dsd_app_input_level_recent_reset(&audio);
    dsd_app_input_level_identity audio_id = identity(3U, 0U);
    audio_id.radio = 0U;
    dsd_input_level_snapshot pcm = raw_level(-10.0, 0.0, 2.0, T0 + 260000U);
    pcm.source = DSD_INPUT_LEVEL_SOURCE_PCM;
    pcm.status = DSD_INPUT_LEVEL_CLIPPING;
    assert(dsd_app_input_level_recent_observe(&audio, &audio_id, DSD_APP_INPUT_LEVEL_READING, &pcm) == 1);
    assert(dsd_app_input_level_recent_observe(&audio, &audio_id, DSD_APP_INPUT_LEVEL_READING, &pcm) == 0);
    expect_warning(&audio, T0 + 260000U, DSD_INPUT_LEVEL_UNKNOWN, 0);

    /* A measurement stamped after the reader's clock read is fresh, not ancient. */
    dsd_input_level_snapshot ahead = raw_level(-20.0, -0.5, 0.0, T0 + 300500U);
    poll(&recent, opts, &changes[2], &ahead, T0 + 300000U);
    expect_warning(&recent, T0 + 300000U, DSD_INPUT_LEVEL_HOT, 1);

    assert(dsd_app_input_level_recent_observe(NULL, &id, DSD_APP_INPUT_LEVEL_NONE, NULL) == -1);
    assert(dsd_app_input_level_recent_get(NULL, T0, &warning) == -1);
    dsd_input_level_classify(&low, opts->input_warn_db);
    dsd_input_level_classify(&hot, opts->input_warn_db);
    assert(dsd_app_input_level_radio_warns(NULL) == 0);
    assert(dsd_app_input_level_radio_warns(&low) == 0);
    assert(dsd_app_input_level_radio_warns(&hot) == 1);
}

/* Issue #963: a HOT or CLIP reading the digital AGC set is shown as measured but is no warning: it is not held, so it
   neither raises nor renews one. Without the digital AGC (a fixed gain, or the tuner's automatic gain alone) the
   readings warn as before. */
static void
test_recent_warning_follows_digital_agc(dsd_opts* opts) {
    dsd_app_input_level_recent recent;
    dsd_app_input_level_recent_reset(&recent);
    const dsd_app_input_level_identity id = identity(4U, 11U);
    dsd_input_level_snapshot first = raw_level(-11.7, -0.5, 0.0, T0);
    dsd_input_level_snapshot level;
    dsd_app_input_level_presence presence = dsd_app_input_level_present(opts, NULL, &first, T0, &level);
    assert(dsd_app_input_level_recent_observe(&recent, &id, presence, &level) == 1);

    /* The digital AGC: neither HOT nor CLIP is held, though both read as measured. */
    dsd_input_level_snapshot hot = raw_level(-11.7, -0.5, 0.0, T0 + 100U);
    hot.digital_agc = 1U;
    presence = dsd_app_input_level_present(opts, NULL, &hot, T0 + 100U, &level);
    assert(presence == DSD_APP_INPUT_LEVEL_READING && level.status == DSD_INPUT_LEVEL_HOT);
    assert(level.digital_agc == 1U);
    assert(dsd_app_input_level_radio_warns(&level) == 0);
    poll(&recent, opts, &id, &hot, T0 + 100U);
    dsd_input_level_snapshot clip = raw_level(-11.7, 0.0, 0.3, T0 + 200U);
    clip.digital_agc = 1U;
    poll(&recent, opts, &id, &clip, T0 + 200U);
    expect_warning(&recent, T0 + 200U, DSD_INPUT_LEVEL_UNKNOWN, 0);

    /* The same numbers in the same millisecond with the other flag are another measurement: a HOT measured without the
       digital AGC just after one with it is held. */
    dsd_input_level_snapshot agc_hot = raw_level(-11.7, -0.5, 0.0, T0 + 20000U);
    agc_hot.digital_agc = 1U;
    dsd_input_level_snapshot fixed_hot = agc_hot;
    fixed_hot.digital_agc = 0U;
    poll(&recent, opts, &id, &agc_hot, T0 + 20000U);
    dsd_input_level_classify(&agc_hot, opts->input_warn_db);
    dsd_input_level_classify(&fixed_hot, opts->input_warn_db);
    assert(dsd_app_input_level_recent_is_new(&recent, &agc_hot) == 0);
    assert(dsd_app_input_level_recent_is_new(&recent, &fixed_hot) == 1);
    poll(&recent, opts, &id, &fixed_hot, T0 + 20000U);
    expect_warning(&recent, T0 + 20000U, DSD_INPUT_LEVEL_HOT, 1);
    dsd_app_input_level_warning warning;
    assert(dsd_app_input_level_recent_get(&recent, T0 + 20000U, &warning) == 1);
    assert(strcmp(warning.advice, "lower RF gain or add filtering/attenuation") == 0);
    clip.digital_agc = 0U;
    clip.updated_ms = T0 + 20100U;
    poll(&recent, opts, &id, &clip, T0 + 20100U);
    expect_warning(&recent, T0 + 20100U, DSD_INPUT_LEVEL_CLIPPING, 1);

    /* The digital AGC comes on: its HOT and CLIP readings renew nothing, and the warnings age out on time. */
    for (uint64_t t = T0 + 20250U; t <= T0 + 20100U + DSD_APP_INPUT_LEVEL_RECENT_MS + 1000U; t += 250U) {
        dsd_input_level_snapshot under_agc =
            ((t / 250U) % 2U) ? raw_level(-11.7, -0.5, 0.0, t) : raw_level(-11.7, 0.0, 0.3, t);
        under_agc.digital_agc = 1U;
        poll(&recent, opts, &id, &under_agc, t);
    }
    expect_warning(&recent, T0 + 20100U + DSD_APP_INPUT_LEVEL_RECENT_MS, DSD_INPUT_LEVEL_CLIPPING, 0);
    expect_warning(&recent, T0 + 20100U + DSD_APP_INPUT_LEVEL_RECENT_MS + 1U, DSD_INPUT_LEVEL_UNKNOWN, 0);
}

int
main(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->input_warn_db = -40.0;
    test_live_reading(opts, state);
    test_recent_warning(opts);
    test_recent_warning_follows_digital_agc(opts);
    free(state);
    free(opts);
    return 0;
}
