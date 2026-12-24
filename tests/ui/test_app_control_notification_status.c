// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Publisher for the Android notification's scanner readout.
 */

#include <assert.h>
#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/app_control/notification_status.h>
#include <dsd-neo/core/audio_activity.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/audio/audio_activity_internal.h"

/* The record's shape, spelled out rather than left as a bare total: DecoderStatus.kt
   mirrors it as HEADER_FIELDS/SLOT_FIELDS, and a field added on one side without the
   other makes parse() return null for every record -- at which point the notification
   silently stops updating, with nothing logged on either side of JNI. Split the same way
   the Kotlin constants are so the two read as the same statement. */
enum {
    /** version, protocol, 3 flags, 3 frequencies, lead slot, audible stamp, audible age. */
    NOTIFICATION_HEADER_FIELDS = 11,
    /** state, name, tg, src, tg_id, enc, algid, kid, elapsed, emergency, priority, kind, tg_label, protocol_label. */
    NOTIFICATION_SLOT_FIELDS = 14,
    NOTIFICATION_TOTAL_FIELDS = NOTIFICATION_HEADER_FIELDS + NOTIFICATION_SLOT_FIELDS * DSD_CALL_STATE_SLOT_COUNT,
};

/* Header fields read by index: the record grew at the end of its header, so a walk that counts up to "the last header
   field" would land somewhere else after the next change. */
enum {
    NOTIFICATION_FIELD_LEAD_SLOT = 8,
    NOTIFICATION_FIELD_AUDIBLE_STAMP = 9,
    NOTIFICATION_FIELD_AUDIBLE_AGE = 10,
};

/* The record test_encode_matches_expected_record_field_order() publishes, as the encoder must write it.
   tests/android/DecoderStatusTest.kt parses the same literal as its golden v4 record. The two must stay byte-identical,
   so the C encoder and the Kotlin reader pin one format between them: tests/android/run_jvm_tests.py's decoder_status
   suite reads both and fails when they differ, so keep this a #define of adjacent plain string literals. */
#define NOTIFICATION_GOLDEN_V4_RECORD                                                                                  \
    "v4\tP25p2\t1\t0\t1\t851006250\t851012500\t851500000\t0\t5000000000\t250"                                          \
    "\t2\tRiverside Fire\t51023\t7654321\t51023\t1\t170\t4660\t1500\t1\t3\t2\tRiverside Fire\tP25p2"                   \
    "\t0\t\t\t\t0\t0\t0\t0\t0\t0\t0\t0\t\t"

/* The audible-audio stamp's clock while a test holds it (dsd_audio_activity_set_clock_for_test()). */
static uint64_t g_audio_now_ms = 0U;

static uint64_t
audio_test_clock(void) {
    return g_audio_now_ms;
}

/* Copies field @p index (0-based) of the tab-separated @p record into @p out. Returns 1 when the record has that field
   and it fits, else 0. */
static int
record_field(const char* record, int index, char* out, size_t out_size) {
    const char* start = record;
    for (int field = 0; field < index; field++) {
        start = strchr(start, '\t');
        if (start == NULL) {
            return 0;
        }
        start++;
    }
    const char* end = strchr(start, '\t');
    const size_t len = (end != NULL) ? (size_t)(end - start) : strlen(start);
    if (len + 1U > out_size) {
        return 0;
    }
    DSD_MEMCPY(out, start, len);
    out[len] = '\0';
    return 1;
}

/* Whether field @p index of @p record reads exactly @p want. */
static int
record_field_is(const char* record, int index, const char* want) {
    char field[DSD_APP_NOTIFICATION_RECORD_SIZE];
    return record_field(record, index, field, sizeof(field)) && strcmp(field, want) == 0;
}

static dsd_state*
make_state(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    assert(state != NULL);
    assert(dsd_call_state_ensure(state) > 0);
    state->synctype = DSD_SYNC_NONE;
    return state;
}

/* Counterpart to make_state(): dsd_call_state_ensure() hangs a ~17 KB call-state
   block off the extension table, so freeing the dsd_state alone leaks it. */
static void
destroy_state(dsd_state* state) {
    if (!state) {
        return;
    }
    dsd_state_ext_free_all(state);
    free(state->event_history_s);
    free(state);
}

/* MUST run first in main(): it is the only point at which nothing has been published
   into this process yet. Moving it later makes it assert the opposite of its name. */
static void
test_get_before_any_publish_reports_nothing(void) {
    dsd_app_notification_status status;
    /* Poisoned first, so "zeroed" is a claim about the callee rather than about calloc. */
    DSD_MEMSET(&status, 0xAB, sizeof(status));

    assert(dsd_app_notification_get(&status) == 0);
    /* Zeroed even when there is nothing to report, so a caller can render from it
       without checking the return value first. */
    assert(status.revision == 0U);
    assert(status.protocol[0] == '\0');
    assert(status.radio_input == 0U);
    assert(status.center_freq_hz == 0);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_NONE);
    assert(status.slots[1].state == DSD_APP_CALL_LINE_NONE);
    /* The one field that is not simply zeroed: 0 is a real slot index, so a caller
       rendering straight from the struct would headline slot 0 on a process that has
       published nothing at all. */
    assert(status.lead_slot == -1);
    /* No audible audio yet: no stamp, and the age's "none" sentinel rather than an age of 0. */
    assert(status.audible_stamp == 0U);
    assert(status.audible_age_ms == -1);
}

/* Only the Android poll reads the record through the encoder, and only it turns the audible-audio stamp on: the API
   feed and the desktop frontends read through get(), and a session none of them watches must keep doing no stamp work
   per audio block. Arming is for the life of the process, so this runs before anything here encodes, and before
   anything publishes. */
static void
test_only_encode_arms_the_audible_stamp(void) {
    dsd_app_notification_status status;
    (void)dsd_app_notification_get(&status);
    (void)dsd_app_notification_get(&status);
    assert(dsd_audio_activity_armed() == 0);
    dsd_audio_activity_note();
    (void)dsd_app_notification_get(&status);
    assert(status.audible_stamp == 0U);
    assert(status.audible_age_ms == -1);

    /* The service starts polling before the engine publishes anything, so its first poll arms the stamp even though it
       has no record to hand back yet. */
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) == 0);
    assert(dsd_audio_activity_armed() == 1);
}

static void
test_publish_state_carries_protocol_and_call(void) {
    dsd_state* state = make_state();
    state->synctype = DSD_SYNC_P25P2_POS;

    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 0U, 1234567U, 51023U);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.frequency_hz = 851012500;
    observation.has_service_metadata = 1;
    observation.emergency = 1;
    observation.priority = 3;
    observation.observed_m = dsd_decode_now_mono_s();
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);

    dsd_app_notification_publish_state(state);

    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(strcmp(status.protocol, "P25p2") == 0);
    assert(status.vc_freq_hz == 851012500);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_ACTIVE);
    assert(strcmp(status.slots[0].tg_text, "51023") == 0);
    destroy_state(state);
}

static void
test_unsynced_publishes_empty_protocol(void) {
    dsd_state* state = make_state();
    state->synctype = DSD_SYNC_NONE;
    /* The label is held for a few seconds after the last frame that carried one, so a
       session that has never synced has to start from a cleared hold rather than from
       whatever the test above left behind -- which, in a suite that runs in
       microseconds, is still inside the window. */
    dsd_app_notification_reset();
    dsd_app_notification_publish_state(state);

    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    /* NONE and UNKNOWN are not labels worth showing; an empty string is what tells an
       unsynced session from a locked one. */
    assert(status.protocol[0] == '\0');
    destroy_state(state);
}

/* The hold itself: a frame that finds no sync must not blank a label the frame before it
   published. getFrameSync() answers NONE on most iterations of a hunt, so publishing the
   instantaneous value made the label blink -- and, because the record changed each time,
   made the Android service re-post its notification once a second on a silent channel. */
static void
test_sync_label_is_held_across_a_frame_with_no_sync(void) {
    dsd_state* state = make_state();
    dsd_app_notification_reset();

    state->synctype = DSD_SYNC_P25P2_POS;
    dsd_app_notification_publish_state(state);

    state->synctype = DSD_SYNC_NONE;
    dsd_app_notification_publish_state(state);

    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(strcmp(status.protocol, "P25p2") == 0);
    destroy_state(state);
}

/* The hold is display smoothing, so it runs on real time like the Qt panel's: a decode clock that
   moves on (a fast replay) must not expire it while no real time has passed. The call views beside
   it still age on the decode clock. */
static void
test_sync_label_hold_runs_on_real_time(void) {
    dsd_state* state = make_state();
    dsd_app_notification_reset();
    const uint64_t t0_ns = 1000000000000000000ULL; // 1e9 s: far from any platform clock reading.
    dsd_decode_clock_use_test(t0_ns);

    state->synctype = DSD_SYNC_P25P2_POS;
    dsd_app_notification_publish_state(state);

    dsd_decode_clock_test_set_ns(t0_ns + 100000000000ULL); // 100 s of decode time, no real time.
    state->synctype = DSD_SYNC_NONE;
    dsd_app_notification_publish_state(state);

    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(strcmp(status.protocol, "P25p2") == 0);
    dsd_decode_clock_use_system();
    destroy_state(state);
}

static void
test_publish_opts_carries_radio_and_trunking(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    opts->rtlsdr_center_freq = 851012500U;

    dsd_app_notification_publish_opts(opts);

    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.radio_input == 1U);
    assert(status.trunking == 1U);
    assert(status.trunk_tuned == 1U);
    assert(status.center_freq_hz == 851012500);
    free(opts);
}

static void
test_non_radio_input_reports_no_centre(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->rtlsdr_center_freq = 851012500U;

    dsd_app_notification_publish_opts(opts);

    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    /* A WAV session has no tuner; publishing the centre would put a plausible reading
       on screen for a run that never had one. */
    assert(status.radio_input == 0U);
    assert(status.center_freq_hz == 0);
    free(opts);
}

/* Issue #575: during an I/Q replay the centre is the one the samples being decoded were captured on, which a recorded
   RETUNE moves while rtlsdr_center_freq keeps the capture's opening centre (dsd_opts_tuned_freq_hz()). */
static void
test_replay_reports_the_capture_centre(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", "iqreplay:capture.iq.json");
    opts->rtlsdr_center_freq = 851012500U;
    opts->iq_replay_center_freq = 851500000U;

    dsd_app_notification_publish_opts(opts);

    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.radio_input == 1U);
    assert(status.center_freq_hz == 851500000);

    /* Without a replay centre the tuned one reads again. */
    opts->iq_replay_center_freq = 0U;
    dsd_app_notification_publish_opts(opts);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.center_freq_hz == 851012500);
    free(opts);
}

/* Issue #743: tunable says whether DSD-neo can tune the radio feeding it, by the predicate every tuner refusal reads
   (dsd_opts_radio_can_tune()): a live RTL-SDR or rtl_tcp radio can; an I/Q replay or I/Q stream, a radio input with
   fixed tuning, cannot; nor can audio input. The v4 record is unchanged by it: the same input with tunable on and off
   encodes the same header. */
static void
test_publish_opts_carries_tunable(void) {
    static const struct {
        const char* dev;
        int type;
        uint8_t radio;
        uint8_t tunable;
    } rows[] = {
        {"rtl:0:851.0125M", AUDIO_IN_RTL, 1U, 1U},
        {"rtltcp:127.0.0.1:1234", AUDIO_IN_RTL, 1U, 1U},
        {"iqreplay:capture.iq.json", AUDIO_IN_RTL, 1U, 0U},
        {"iqtcp:127.0.0.1:5000:240000:cs16", AUDIO_IN_RTL, 1U, 0U},
        {"iqudp:0.0.0.0:5000:48000:cu8:426700000", AUDIO_IN_RTL, 1U, 0U},
        {"ifaudio:851012500:Receiver", AUDIO_IN_RTL, 1U, 0U}, /* issue #947: a receiver's IF audio, fixed too */
        {"ifaudio", AUDIO_IN_PULSE, 0U, 0U},
        {"capture.wav", AUDIO_IN_WAV, 0U, 0U},
    };

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    char first[DSD_APP_NOTIFICATION_RECORD_SIZE] = "";
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        opts->audio_in_type = rows[i].type;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", rows[i].dev);
        opts->rtlsdr_center_freq = 851012500U;
        dsd_app_notification_publish_opts(opts);

        dsd_app_notification_status status;
        assert(dsd_app_notification_get(&status) == 1);
        assert(status.radio_input == rows[i].radio);
        assert(status.tunable == rows[i].tunable);
        assert(status.tunable == (dsd_opts_radio_can_tune(opts) ? 1U : 0U));

        /* The two radio rows that differ only in tunable encode the same v4 header, version to lead slot. */
        char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
        assert(dsd_app_notification_encode(record, sizeof record) > 0);
        assert(strncmp(record, "v4\t", 3) == 0);
        char* field = record;
        for (int tab = 0; tab < 9 && field; tab++) {
            field = strchr(field + 1, '\t');
        }
        assert(field != NULL);
        *field = '\0';
        if (i == 1U) {
            DSD_SNPRINTF(first, sizeof first, "%s", record);
        } else if (i == 3U) {
            assert(strcmp(record, first) == 0);
        }
    }
    free(opts);
}

/* Issue #1093: MBE playback reads no receiver, yet a radio the command line or the config names stays in the options.
   The record reports no radio, nothing to tune and no centre while the files play, for every radio input, and the
   options keep what a save writes back. The same options without playback report the radio again. */
static void
test_playback_reports_no_radio(void) {
    static const char* const devs[] = {
        "rtl:0:851.0125M", "rtltcp:127.0.0.1:1234", "iqreplay:capture.iq.json", "iqtcp:127.0.0.1:5000:240000:cs16",
        "airspy",
    };
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 851012500U;
    for (size_t i = 0; i < sizeof devs / sizeof devs[0]; i++) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", devs[i]);
        opts->iq_replay_center_freq = dsd_opts_input_is_iq_replay(opts) ? 851500000U : 0U;
        opts->playfiles = 1;
        dsd_app_notification_publish_opts(opts);

        dsd_app_notification_status status;
        assert(dsd_app_notification_get(&status) == 1);
        assert(status.radio_input == 0U);
        assert(status.tunable == 0U);
        assert(status.center_freq_hz == 0);
        assert(opts->audio_in_type == AUDIO_IN_RTL && opts->rtlsdr_center_freq == 851012500U);

        opts->playfiles = 0;
        dsd_app_notification_publish_opts(opts);
        assert(dsd_app_notification_get(&status) == 1);
        assert(status.radio_input == 1U);
        assert(status.center_freq_hz == (int64_t)dsd_opts_tuned_freq_hz(opts) && status.center_freq_hz != 0);
    }
    free(opts);
}

/* Issue #1093: MBE playback trunks nothing and follows no voice channel, on audio input too, whatever the options
   configure or an earlier follow left. */
static void
test_playback_reports_no_trunking(void) {
    static const int types[] = {AUDIO_IN_PULSE, AUDIO_IN_RTL};
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) {
        opts->audio_in_type = types[i];
        for (int plays = 1; plays >= 0; plays--) {
            opts->playfiles = plays;
            dsd_app_notification_publish_opts(opts);
            dsd_app_notification_status status;
            assert(dsd_app_notification_get(&status) == 1);
            assert(status.trunking == (plays ? 0U : 1U) && status.trunk_tuned == (plays ? 0U : 1U));
        }
    }
    free(opts);
}

/* Issue #1093: a raw file after an SDRTrunk recording names no protocol, and the recording's is not held over it: no
   carrier faded. Live, the same gap keeps the label, and so does the first session after a playback. */
static void
test_playback_protocol_follows_the_reader(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = make_state();
    assert(opts != NULL);
    state->p25_cc_freq = 851012500;
    state->p25_vc_freq[0] = 852012500;
    for (int plays = 1; plays >= 0; plays--) {
        dsd_app_notification_reset();
        opts->playfiles = plays;
        dsd_app_notification_status status;
        static const int syncs[] = {DSD_SYNC_P25P2_POS, DSD_SYNC_NONE, DSD_SYNC_DMR_BS_VOICE_POS};
        const char* want[] = {"P25p2", plays ? "" : "P25p2", "DMR"};
        for (size_t i = 0; i < sizeof syncs / sizeof syncs[0]; i++) {
            state->synctype = syncs[i];
            dsd_app_notification_publish_opts(opts);
            dsd_app_notification_publish_state(state);
            assert(dsd_app_notification_get(&status) == 1);
            assert(strcmp(status.protocol, want[i]) == 0);
            /* Nor is a file heard on the frequencies an earlier session left in the state. */
            assert(status.vc_freq_hz == (plays ? 0 : 852012500) && status.cc_freq_hz == (plays ? 0 : 851012500));
        }
    }
    /* The reset forgets the playback before the next session's options are published. */
    opts->playfiles = 1;
    dsd_app_notification_publish_opts(opts);
    dsd_app_notification_reset();
    state->synctype = DSD_SYNC_P25P2_POS;
    dsd_app_notification_publish_state(state);
    state->synctype = DSD_SYNC_NONE;
    dsd_app_notification_publish_state(state);
    dsd_app_notification_status held;
    assert(dsd_app_notification_get(&held) == 1 && strcmp(held.protocol, "P25p2") == 0);
    dsd_app_notification_reset();
    destroy_state(state);
    free(opts);
}

/* Issue #1093: a file's call offers no Hold, Skip or Lock out, whose commands are refused while files play; the same call
   live offers all three. */
static void
test_playback_call_offers_no_action(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = make_state();
    assert(opts != NULL);
    const dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                       .slot = 0U,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = 4321U,
                                       .policy_target_id = 4321U,
                                       .ota_source_id = 99U};
    assert(dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN) == 1);
    for (int plays = 1; plays >= 0; plays--) {
        opts->playfiles = plays;
        dsd_app_notification_publish_opts(opts);
        dsd_app_notification_publish_state(state);
        dsd_app_notification_status status;
        assert(dsd_app_notification_get(&status) == 1);
        const dsd_app_slot_call* line = &status.slots[0];
        const uint32_t want = plays ? 0U : 4321U;
        assert(line->state == DSD_APP_CALL_LINE_ACTIVE && line->tg_id == 4321U);
        assert(line->hold_id == want && line->skip_target == want && line->lockout_target == want);
        assert((line->skip_refusal == DSD_APP_CALL_ACTION_FILE) == plays);
        assert((line->lockout_refusal == DSD_APP_CALL_ACTION_FILE) == plays);
    }
    dsd_app_notification_reset();
    destroy_state(state);
    free(opts);
}

/* A call the receive policy withholds names nobody in the record and leads nothing, while it is checked and once an
   edited filter rejects it; admitted in between, it shows. */
static void
test_withheld_call_names_no_target(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = make_state();
    assert(opts != NULL);
    dsd_receive_filter* dcc = &opts->receive.filters[DSD_RECEIVE_DCC];
    dcc->enabled = 1;
    dcc->allow.bits[0] = UINT64_C(1) << 7;
    state->dmr_color_code = 16; /* none verified yet */
    const dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                       .slot = 0U,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = 4321U,
                                       .policy_target_id = 4321U,
                                       .ota_source_id = 99U};
    assert(dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN) == 1);

    dsd_app_notification_status status;
    for (int step = 0; step < 3; step++) {
        const int admitted = step == 1;
        if (step > 0) {
            state->dmr_color_code = 7;
        }
        if (step == 2) {
            dcc->allow.bits[0] = 0U;
            dcc->block.bits[0] = UINT64_C(1) << 7;
        }
        dsd_call_state_refresh_receive(opts, state, 0U);
        dsd_app_notification_publish_state(state);
        assert(dsd_app_notification_get(&status) == 1);
        assert(status.slots[0].state == (admitted ? DSD_APP_CALL_LINE_ACTIVE : DSD_APP_CALL_LINE_IDLE));
        assert(status.slots[0].tg_id == (admitted ? 4321U : 0U));
        assert((status.slots[0].name[0] != '\0') == admitted && (status.slots[0].src_text[0] != '\0') == admitted);
        assert(status.lead_slot == (admitted ? 0 : -1));
    }
    destroy_state(state);
    free(opts);
}

/* The record's two halves are published by separate calls, and the opts half is the one
   that runs first -- dsd_telemetry_publish_both_and_redraw() publishes opts, then the whole
   snapshot body, then state. So there is a window at the start of every session in which
   g_have is already set while no slot has been written, and the sentinel has to survive it:
   a reader following the header's "or -1 for none" and indexing slots[lead_slot] would
   otherwise headline slot 0 on a session with nothing on the air. */
static void
test_opts_only_publish_keeps_the_no_slot_sentinel(void) {
    dsd_app_notification_reset();

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 851012500U;
    dsd_app_notification_publish_opts(opts);
    free(opts);

    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_NONE);
    assert(status.slots[1].state == DSD_APP_CALL_LINE_NONE);
    assert(status.lead_slot == -1);

    /* And through the encoder, which passes lead_slot out verbatim. By index: the audible age beside it also reads -1
       with no audio, so a search for the text would pass on the wrong field. */
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_FIELD_LEAD_SLOT, "-1"));
}

static void
test_revision_advances_on_each_publish(void) {
    dsd_state* state = make_state();
    dsd_app_notification_publish_state(state);

    dsd_app_notification_status first;
    assert(dsd_app_notification_get(&first) == 1);

    dsd_app_notification_publish_state(state);
    dsd_app_notification_status second;
    assert(dsd_app_notification_get(&second) == 1);
    assert(second.revision > first.revision);
    destroy_state(state);
}

/* The headline choice rides the wire rather than being remade by the reader. DecoderStatus.kt
   used to pick for itself and picked differently from the Qt hero panel, so the shade and
   the app named different units at the same instant on a two-slot system. */
static void
test_lead_slot_is_published_and_survives_encoding(void) {
    dsd_state* state = make_state();
    dsd_app_notification_reset();

    dsd_app_notification_status status;
    dsd_app_notification_publish_state(state);
    assert(dsd_app_notification_get(&status) == 1);
    /* -1, not 0: 0 is a real slot index, and a reader rendering straight from the struct
       would headline slot 0 on a session with nothing on the air. */
    assert(status.lead_slot == -1);

    /* Slot 1 alone: the lead is the slot with the call, not simply the lowest one. */
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 1U, 1234567U, 51023U);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.observed_m = dsd_decode_now_mono_s() - 1.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_notification_publish_state(state);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.lead_slot == 1);

    /* Both up: the earlier call keeps the headline, matching MonitorScreen.qml's hero. */
    dsd_call_observation other = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 0U, 7654321U, 51024U);
    other.kind = DSD_CALL_KIND_GROUP_VOICE;
    other.observed_m = dsd_decode_now_mono_s();
    assert(dsd_call_state_observe(state, &other, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_notification_publish_state(state);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.lead_slot == 1);

    /* And it reaches the reader: the field sits after the three frequencies, ahead of the
       audible-audio pair. */
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_FIELD_LEAD_SLOT, "1"));

    assert(dsd_call_state_end(state, 1U, dsd_decode_now_mono_s()) == 1);
    dsd_app_notification_publish_state(state);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[1].state == DSD_APP_CALL_LINE_ENDED);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_ACTIVE);
    assert(status.lead_slot == 0);
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_FIELD_LEAD_SLOT, "0"));

    destroy_state(state);
}

static void
test_null_arguments_are_safe(void) {
    dsd_app_notification_publish_state(NULL);
    dsd_app_notification_publish_opts(NULL);
    assert(dsd_app_notification_get(NULL) == 0);
}

/* Byte-exact rather than strchr(): strchr() takes an int and converts it to char, so a
   high byte written as a literal reads differently depending on whether char is signed. */
static int
record_has_byte(const char* record, unsigned char byte) {
    for (const char* p = record; *p != '\0'; p++) {
        if ((unsigned char)*p == byte) {
            return 1;
        }
    }
    return 0;
}

static size_t
count_fields(const char* record) {
    size_t fields = 1;
    for (const char* p = record; *p != '\0'; p++) {
        if (*p == '\t') {
            fields++;
        }
    }
    return fields;
}

static void
test_encode_has_version_and_field_count(void) {
    dsd_state* state = make_state();
    state->synctype = DSD_SYNC_P25P2_POS;
    dsd_app_notification_publish_state(state);

    char record[1024];
    const size_t written = dsd_app_notification_encode(record, sizeof(record));
    assert(written > 0);
    assert(strncmp(record, "v4\t", 3) == 0);
    assert(count_fields(record) == (size_t)NOTIFICATION_TOTAL_FIELDS);
    /* One line: a newline would break the reader's single-record assumption. */
    assert(strchr(record, '\n') == NULL);
    destroy_state(state);
}

/* Publishes an opts half, which is all get() needs to report a record. */
static void
publish_any_opts(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    dsd_app_notification_publish_opts(opts);
    free(opts);
}

/* A record with no audible audio behind it: no stamp, and the age's "none" sentinel, on the struct and on the wire. */
static void
test_audible_pair_reads_none_before_any_audio(void) {
    dsd_app_notification_reset();
    publish_any_opts();

    dsd_app_notification_status status;
    DSD_MEMSET(&status, 0xAB, sizeof(status));
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.audible_stamp == 0U);
    assert(status.audible_age_ms == -1);

    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_FIELD_AUDIBLE_STAMP, "0"));
    assert(record_field_is(record, NOTIFICATION_FIELD_AUDIBLE_AGE, "-1"));
}

/* Audible audio noted while armed: the record carries the stamp it stored and that stamp's age. */
static void
test_audible_pair_follows_a_note(void) {
    publish_any_opts();
    assert(dsd_audio_activity_armed() == 1);
    dsd_audio_activity_note();
    uint64_t noted = 0U;
    dsd_audio_activity_read(&noted, NULL);
    assert(noted > 0U);

    dsd_app_notification_status status;
    DSD_MEMSET(&status, 0xAB, sizeof(status));
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.audible_stamp == noted);
    assert(status.audible_age_ms >= 0 && status.audible_age_ms <= DSD_AUDIO_ACTIVITY_MAX_AGE_MS);

    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    char want[32];
    DSD_SNPRINTF(want, sizeof(want), "%llu", (unsigned long long)noted);
    assert(record_field_is(record, NOTIFICATION_FIELD_AUDIBLE_STAMP, want));
    char age_text[32];
    assert(record_field(record, NOTIFICATION_FIELD_AUDIBLE_AGE, age_text, sizeof(age_text)));
    long age = -1;
    assert(dsd_parse_long_strict(age_text, 10, 0L, (long)DSD_AUDIO_ACTIVITY_MAX_AGE_MS, &age) == 0);
    assert(count_fields(record) == (size_t)NOTIFICATION_TOTAL_FIELDS);
}

static void
test_encode_sanitises_control_characters(void) {
    dsd_state* state = make_state();
    state->synctype = DSD_SYNC_P25P2_POS;

    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 0U, 1234567U, 51023U);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.observed_m = dsd_decode_now_mono_s();
    DSD_SNPRINTF(observation.target_text, sizeof(observation.target_text), "Metro\tFire\nDispatch");
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_notification_publish_state(state);

    char record[1024];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    /* Text arrives from CSV imports and off the air; an embedded tab would invent a
       field and desynchronise every field after it. */
    assert(count_fields(record) == (size_t)NOTIFICATION_TOTAL_FIELDS);
    assert(strstr(record, "Metro Fire Dispatch") != NULL);
    destroy_state(state);
}

/* Publishes one call whose target text is @p target verbatim, then encodes it into
   @p record. Callsigns arrive off the air as raw decoded octets and CSV names arrive
   unvalidated, so this is the shape every charset case below takes. */
static void
encode_with_target_text(const char* target, char* record, size_t record_size) {
    dsd_state* state = make_state();
    state->synctype = DSD_SYNC_P25P2_POS;

    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 0U, 1234567U, 51023U);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.observed_m = dsd_decode_now_mono_s();
    DSD_SNPRINTF(observation.target_text, sizeof(observation.target_text), "%s", target);
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_notification_publish_state(state);

    assert(dsd_app_notification_encode(record, record_size) > 0);
    destroy_state(state);
}

/* The record is handed straight to JNI's NewStringUTF(), which requires modified UTF-8
   and aborts the process under CheckJNI when it does not get it. Nothing upstream
   filters for charset: D-STAR and YSF callsigns are raw decoded octets off the air, so
   any byte value at all can reach here. */
static void
test_encode_replaces_a_lone_continuation_byte(void) {
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    /* 0x9F with no lead byte in front of it: not part of any sequence. */
    encode_with_target_text("KD\x9F"
                            "ABC",
                            record, sizeof(record));
    assert(strstr(record, "KD?ABC") != NULL);
    assert(!record_has_byte(record, 0x9FU));
}

static void
test_encode_drops_a_truncated_trailing_sequence(void) {
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    /* U+20AC is E2 82 AC; the field ends one byte short of it. Emitting the stump would
       hand NewStringUTF() a lead byte with a missing continuation -- the exact shape
       CheckJNI aborts on -- and a '?' per byte would invent characters the sender never
       sent. */
    encode_with_target_text("NET\xE2\x82", record, sizeof(record));
    assert(strstr(record, "\tNET\t") != NULL);
    assert(!record_has_byte(record, 0xE2U));
    assert(!record_has_byte(record, 0x82U));
}

static void
test_encode_replaces_an_overlong_encoding(void) {
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    /* C0 AF is a non-minimal encoding of '/'. Decoders that accept it are how a filter
       that only looks at single bytes gets walked past, so both bytes are rejected. */
    encode_with_target_text("A\xC0\xAF"
                            "B",
                            record, sizeof(record));
    assert(strstr(record, "A??B") != NULL);
    assert(!record_has_byte(record, 0xC0U));
    assert(!record_has_byte(record, 0xAFU));
}

static void
test_encode_keeps_valid_multibyte_text(void) {
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    /* Two-byte (U+00C7), three-byte (U+20AC) and four-byte (U+1F525) sequences, all
       well-formed: the filter must pass them through byte for byte. A charset check
       that rejected everything above 0x7F would be just as wrong as no check at all. */
    encode_with_target_text("A\xC3\x87 \xE2\x82\xAC \xF0\x9F\x94\xA5", record, sizeof(record));
    assert(strstr(record, "A\xC3\x87 \xE2\x82\xAC \xF0\x9F\x94\xA5") != NULL);
    assert(strchr(record, '?') == NULL);
}

/* Event_History::t_name is a char[200] and dsd_app_slot_call::name must match it: it is
   the Qt monitor's heroName, which returned the alias unbounded before it moved behind
   app-control. Sizing it like tg_text/src_text (char[64], and correctly so, since those
   come from the canonical call state) cut every CSV alias at 63 characters. */
static void
test_encode_round_trips_a_long_group_name(void) {
    dsd_state* state = make_state();
    Event_History_I* history = (Event_History_I*)calloc(DSD_CALL_STATE_SLOT_COUNT, sizeof(Event_History_I));
    assert(history != NULL);
    state->event_history_s = history;
    state->synctype = DSD_SYNC_P25P2_POS;

    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 0U, 1234567U, 51023U);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.observed_m = dsd_decode_now_mono_s();
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);

    /* 199 characters, with a distinct tail so a truncation cannot pass on a prefix
       match, and comfortably past the 63 the old sizing allowed. */
    char alias[200];
    DSD_MEMSET(alias, 'A', sizeof(alias) - 1U);
    alias[sizeof(alias) - 1U] = '\0';
    DSD_MEMCPY(alias + 190, "TAILEND", 7U);
    history[0].Event_History_Items[0].target_id = 51023U;
    DSD_SNPRINTF(history[0].Event_History_Items[0].t_name, sizeof(history[0].Event_History_Items[0].t_name), "%s",
                 alias);

    dsd_app_notification_publish_state(state);

    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(strcmp(status.slots[0].name, alias) == 0);

    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    /* Tab-delimited on both sides: a truncated alias would still match a bare strstr
       of its prefix. */
    char expected[sizeof(alias) + 2U];
    DSD_SNPRINTF(expected, sizeof(expected), "\t%s\t", alias);
    assert(strstr(record, expected) != NULL);
    /* The record must still fit, which is the other half of the fix. */
    assert(count_fields(record) == (size_t)NOTIFICATION_TOTAL_FIELDS);

    destroy_state(state);
}

static void
test_encode_rejects_a_short_buffer(void) {
    dsd_state* state = make_state();
    dsd_app_notification_publish_state(state);

    char tiny[8];
    /* Truncation would hand the reader a record it could parse as a shorter one. */
    assert(dsd_app_notification_encode(tiny, sizeof(tiny)) == 0);
    assert(dsd_app_notification_encode(NULL, 0) == 0);
    destroy_state(state);
}

/* A field-count check cannot catch two same-typed fields swapped (say, algid and kid,
   or cc_freq_hz and vc_freq_hz) -- only a comparison against an independently built
   expected record can, and only if the two fields actually hold different values.
   Every *adjacent* same-typed pair below is deliberately given different values, so a
   transposition of neighboring encoder arguments -- the shape a copy/paste or
   reordering slip actually takes -- changes the string:
    - radio_input=1, trunking=0, trunk_tuned=1: neighbors differ (1,0) and (0,1).
      radio_input and trunk_tuned do land on the same value, but they are not
      neighbors -- trunking sits between them -- and with only two possible values for
      three boolean flags, some pair has to repeat.
    - name and tg_text differ because a CSV-imported group name is staged on the slot's
      history row below; without one, dsd_app_slot_call_view() (call_view.c) makes name
      fall back to tg_text verbatim, which would make that swap invisible.
    - lead_slot=0, audible_stamp=5000000000, audible_age_ms=250 and slot 0's state=2:
      the header's last three numbers and the first slot field all differ. The stamp
      sits past 2^32, so a 32-bit conversion anywhere would show too.
   Both clocks the record reads are held for the test -- the decode clock that ages the
   call (elapsed_ms) and the audible-audio stamp's -- so every field is a fixed function
   of the inputs set here, and the whole record is a literal,
   NOTIFICATION_GOLDEN_V4_RECORD, that the Kotlin reader's test parses as well. */
static void
test_encode_matches_expected_record_field_order(void) {
    /* 1000 s, then 1.5 s later: both exact in a double, so elapsed_ms is exactly 1500. */
    const uint64_t t0_ns = 1000000000000ULL;
    dsd_decode_clock_use_test(t0_ns);
    dsd_audio_activity_set_clock_for_test(audio_test_clock);
    g_audio_now_ms = 5000000000ULL;
    dsd_audio_activity_note();

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 0;
    opts->trunk_is_tuned = 1;
    opts->rtlsdr_center_freq = 851500000U;
    dsd_app_notification_publish_opts(opts);
    free(opts);

    dsd_state* state = make_state();
    /* Attaches a staged history row purely so the CSV-group-name lookup below has
       something to read; see dsd_app_slot_call_view()'s staged_group_name(). */
    Event_History_I* history = (Event_History_I*)calloc(DSD_CALL_STATE_SLOT_COUNT, sizeof(Event_History_I));
    assert(history != NULL);
    state->event_history_s = history;
    state->synctype = DSD_SYNC_P25P2_POS;
    state->trunk_cc_freq = 851006250L;

    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 0U, 7654321U, 51023U);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.frequency_hz = 851012500;
    observation.has_service_metadata = 1;
    observation.emergency = 1;
    observation.priority = 3;
    observation.observed_m = dsd_decode_now_mono_s();
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);

    /* Staged on the same talkgroup id the observation above carries, so
       staged_group_name() actually uses it for slot 0's name instead of falling back
       to tg_text. */
    history[0].Event_History_Items[0].target_id = 51023U;
    DSD_SNPRINTF(history[0].Event_History_Items[0].t_name, sizeof(history[0].Event_History_Items[0].t_name), "%s",
                 "Riverside Fire");

    dsd_call_crypto_update crypto;
    DSD_MEMSET(&crypto, 0, sizeof(crypto));
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
    crypto.algid = 0xAAU;
    crypto.kid = 0x1234U;
    /* Received over the air: the call names its algorithm and key ID, which the record then carries for display. */
    crypto.received = DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID;
    crypto.observed_m = dsd_decode_now_mono_s();
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P2_POS, &crypto) > 0);

    dsd_decode_clock_test_set_ns(t0_ns + 1500000000ULL);
    dsd_app_notification_publish_state(state);
    g_audio_now_ms = 5000000250ULL;

    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].enc == 1U);
    assert(status.slots[0].algid == 0xAAU);
    assert(status.slots[0].kid == 0x1234U);
    assert(strcmp(status.slots[0].name, "Riverside Fire") == 0);
    assert(strcmp(status.slots[0].tg_text, "51023") == 0);
    assert(status.slots[0].elapsed_ms == 1500U);
    assert(status.audible_stamp == 5000000000ULL);
    assert(status.audible_age_ms == 250);

    char expected[DSD_APP_NOTIFICATION_RECORD_SIZE];
    const int n = DSD_SNPRINTF(expected, sizeof(expected),
                               "v4\t%s\t%u\t%u\t%u\t%lld\t%lld\t%lld\t%d\t%llu\t%ld"
                               "\t%d\t%s\t%s\t%s\t%llu\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%s\t%s"
                               "\t%d\t%s\t%s\t%s\t%llu\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%s\t%s",
                               "P25p2", 1U, 0U, 1U, 851006250LL, 851012500LL, 851500000LL, 0, 5000000000ULL, 250L,
                               DSD_APP_CALL_LINE_ACTIVE, "Riverside Fire", "51023", "7654321", 51023ULL, 1U, 0xAAU,
                               0x1234U, 1500U, 1U, 3U, (unsigned)DSD_CALL_KIND_GROUP_VOICE, "Riverside Fire", "P25p2",
                               DSD_APP_CALL_LINE_NONE, "", "", "", 0ULL, 0U, 0U, 0U, 0U, 0U, 0U, 0U, "", "");
    assert(n > 0 && (size_t)n < sizeof(expected));

    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(strcmp(record, expected) == 0);
    /* The same record, pinned as the literal the Kotlin side reads. */
    assert(strcmp(record, NOTIFICATION_GOLDEN_V4_RECORD) == 0);

    dsd_audio_activity_set_clock_for_test(NULL);
    dsd_audio_activity_reset();
    dsd_decode_clock_use_system();
    destroy_state(state);
}

/* Issue #773 (B17): the record carries what the notification needs to word a private call apart from a talkgroup --
   the call kind and the target's own label -- and a call no party named apart from nothing at all: the protocol's
   name, with neither party's text ("0" would read as a unit numbered zero). */
static void
test_encode_carries_private_and_unidentified_calls(void) {
    publish_any_opts();

    enum { SLOT0 = NOTIFICATION_HEADER_FIELDS };

    /* A private call heard source-first: the kind says so, the target is still unknown. */
    dsd_state* state = make_state();
    state->event_history_s = (Event_History_I*)calloc(DSD_CALL_STATE_SLOT_COUNT, sizeof(Event_History_I));
    assert(state->event_history_s != NULL);
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_NXDN_POS, 0U, 4242U, 0U);
    observation.kind = DSD_CALL_KIND_PRIVATE_VOICE;
    observation.observed_m = dsd_decode_now_mono_s();
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_notification_publish_state(state);
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(count_fields(record) == (size_t)NOTIFICATION_TOTAL_FIELDS);
    assert(record_field_is(record, SLOT0 + 2, ""));
    assert(record_field_is(record, SLOT0 + 3, "4242"));
    assert(record_field_is(record, SLOT0 + 11, "3")); /* DSD_CALL_KIND_PRIVATE_VOICE */
    assert(record_field_is(record, SLOT0 + 12, ""));
    assert(record_field_is(record, SLOT0 + 13, "NXDN"));
    destroy_state(state);

    /* The same call once its target is known and labelled: the target radio's label, independent of the headline. */
    state = make_state();
    state->event_history_s = (Event_History_I*)calloc(DSD_CALL_STATE_SLOT_COUNT, sizeof(Event_History_I));
    assert(state->event_history_s != NULL);
    observation = dsd_call_observation_data(DSD_SYNC_NXDN_POS, 0U, 4242U, 2001U);
    observation.kind = DSD_CALL_KIND_PRIVATE_VOICE;
    observation.observed_m = dsd_decode_now_mono_s();
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    state->event_history_s[0].Event_History_Items[0].target_id = 2001U;
    DSD_SNPRINTF(state->event_history_s[0].Event_History_Items[0].t_name,
                 sizeof(state->event_history_s[0].Event_History_Items[0].t_name), "%s", "Dispatcher 7");
    dsd_app_notification_publish_state(state);
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, SLOT0 + 2, "2001"));
    assert(record_field_is(record, SLOT0 + 12, "Dispatcher 7"));
    destroy_state(state);

    /* Speech no D-SETUP named: no party's text at all, and the protocol to headline it with. */
    state = make_state();
    observation = dsd_call_observation_data(DSD_SYNC_TETRA_NDB_POS, 0U, 0U, 0U);
    observation.kind = DSD_CALL_KIND_VOICE;
    observation.observed_m = dsd_decode_now_mono_s();
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_notification_publish_state(state);
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, SLOT0, "2"));
    assert(record_field_is(record, SLOT0 + 1, ""));
    assert(record_field_is(record, SLOT0 + 2, ""));
    assert(record_field_is(record, SLOT0 + 3, ""));
    assert(record_field_is(record, SLOT0 + 11, "1")); /* DSD_CALL_KIND_VOICE */
    assert(record_field_is(record, SLOT0 + 13, "TETRA"));
    destroy_state(state);
}

/* The record's algorithm and key ID are what a display may show (issue #995): a call whose messages named no key ID
   (a DMR privacy LC with zero IDs keyed by a forced algorithm: its working key id is a placeholder) encodes kid -1, and
   one naming no algorithm algid 0, while a key ID the call did name is encoded even when it is 0. The struct keeps the
   raw working values for the API. */
static void
test_encode_carries_only_the_call_named_key_id(void) {
    publish_any_opts();

    enum { SLOT0 = NOTIFICATION_HEADER_FIELDS };

    static const struct {
        uint8_t received;
        uint16_t kid;
        const char* alg_field;
        const char* kid_field;
    } cases[] = {
        {0U, 0x00FFU, "36", "-1"},                                        /* placeholder: not named */
        {0U, 0U, "36", "-1"},                                             /* nothing signalled: no "KID 0000" */
        {DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID, 0U, "36", "0"}, /* a named zero */
        {DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID, 0x0102U, "36", "258"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state* state = make_state();
        dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_DMR_BS_VOICE_POS, 0U, 7001U, 4101U);
        observation.kind = DSD_CALL_KIND_GROUP_VOICE;
        observation.observed_m = dsd_decode_now_mono_s();
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
        dsd_call_crypto_update crypto;
        DSD_MEMSET(&crypto, 0, sizeof(crypto));
        crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
        crypto.algid = 0x24U;
        crypto.kid = cases[i].kid;
        crypto.received = cases[i].received;
        crypto.observed_m = dsd_decode_now_mono_s();
        assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_DMR_BS_VOICE_POS, &crypto) > 0);
        dsd_app_notification_publish_state(state);
        dsd_app_notification_status status;
        assert(dsd_app_notification_get(&status) == 1);
        assert(status.slots[0].enc == 1U && status.slots[0].kid == cases[i].kid && status.slots[0].algid == 0x24U);
        char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
        assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
        assert(record_field_is(record, SLOT0 + 5, "1"));
        assert(record_field_is(record, SLOT0 + 6, cases[i].alg_field));
        assert(record_field_is(record, SLOT0 + 7, cases[i].kid_field));
        destroy_state(state);
    }
}

/* The evidenced key ID, not the working one, beside the algorithm the message naming it named (issue #1063): a
   late-entry identifier names ALG 0x24 / key 0x0301 while the decoder's working pair is still another (a placeholder
   0x00FF, a forced 0x21, P25's clear 0x80 on a call classed encrypted); the struct keeps the working values for the API,
   the wire carries the named pair. Evidence naming no algorithm (a Hytera checksum PI with ALG 0, a recording's key ID
   with none) shows the algorithm in use beside it, and none where nothing is in use. */
static void
test_encode_carries_the_evidenced_key_id(void) {
    publish_any_opts();

    enum { SLOT0 = NOTIFICATION_HEADER_FIELDS };

    static const struct {
        int protocol;
        uint8_t algid;   /* the working ALG ID */
        uint8_t kind;    /* dsd_call_kid_evidence */
        uint8_t ev_alg;  /* the ALG ID the evidence named */
        uint16_t ev_kid; /* the key ID it named */
        const char* alg_field;
        const char* kid_field;
    } cases[] = {
        {DSD_SYNC_DMR_BS_VOICE_POS, 0x24U, DSD_CALL_KID_EVIDENCE_UNCHECKED, 0x24U, 0x0301U, "36", "769"},
        {DSD_SYNC_DMR_BS_VOICE_POS, 0x21U, DSD_CALL_KID_EVIDENCE_UNCHECKED, 0x25U, 0x0044U, "37", "68"},
        {DSD_SYNC_DMR_BS_VOICE_POS, 0x00U, DSD_CALL_KID_EVIDENCE_UNCHECKED, 0x02U, 0x0034U, "2", "52"},
        {DSD_SYNC_P25P1_POS, 0x80U, DSD_CALL_KID_EVIDENCE_UNCHECKED, 0x24U, 0x0301U, "36", "769"},
        {DSD_SYNC_DMR_BS_VOICE_POS, 0x21U, DSD_CALL_KID_EVIDENCE_UNCHECKED, 0x00U, 0x0034U, "33", "52"},
        {DSD_SYNC_DMR_BS_VOICE_POS, 0x00U, DSD_CALL_KID_EVIDENCE_METADATA, 0x00U, 0x0007U, "0", "7"},
        {DSD_SYNC_P25P1_POS, 0x80U, DSD_CALL_KID_EVIDENCE_METADATA, 0x00U, 0x0007U, "0", "7"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state* state = make_state();
        dsd_call_observation observation = dsd_call_observation_data(cases[i].protocol, 0U, 7001U, 4101U);
        observation.kind = DSD_CALL_KIND_GROUP_VOICE;
        observation.observed_m = dsd_decode_now_mono_s();
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
        dsd_call_crypto_update crypto;
        DSD_MEMSET(&crypto, 0, sizeof(crypto));
        crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
        crypto.algid = cases[i].algid;
        crypto.kid = 0x00FFU;
        crypto.observed_m = dsd_decode_now_mono_s();
        assert(dsd_call_state_update_crypto(state, 0U, cases[i].protocol, &crypto) > 0);
        dsd_call_snapshot call;
        assert(dsd_call_state_get(state, 0U, &call) == 1);
        assert(dsd_call_state_note_kid_evidence(state, 0U, cases[i].protocol, call.epoch,
                                                (dsd_call_kid_evidence)cases[i].kind, cases[i].ev_alg, cases[i].ev_kid)
               == 1);
        dsd_app_notification_publish_state(state);
        dsd_app_notification_status status;
        assert(dsd_app_notification_get(&status) == 1);
        assert(status.slots[0].enc == 1U && status.slots[0].kid == 0x00FFU && status.slots[0].algid == cases[i].algid);
        char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
        assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
        assert(record_field_is(record, SLOT0 + 6, cases[i].alg_field));
        assert(record_field_is(record, SLOT0 + 7, cases[i].kid_field));
        destroy_state(state);
    }
}

/* The stamp is unsigned on the wire: the largest one must print as itself, not as the -1 a signed conversion makes of
   it. DecoderStatusTest.kt reads the same value back as ULong.MAX_VALUE. */
static void
test_encode_writes_the_audible_stamp_unsigned(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    dsd_app_notification_publish_opts(opts);
    free(opts);

    dsd_audio_activity_set_clock_for_test(audio_test_clock);
    g_audio_now_ms = UINT64_MAX;
    dsd_audio_activity_note();

    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_FIELD_AUDIBLE_STAMP, "18446744073709551615"));
    assert(record_field_is(record, NOTIFICATION_FIELD_AUDIBLE_AGE, "0"));
    assert(count_fields(record) == (size_t)NOTIFICATION_TOTAL_FIELDS);

    dsd_audio_activity_set_clock_for_test(NULL);
    dsd_audio_activity_reset();
}

/* Below: the multi-consumer property itself. Every test above drives publish and get
   from a single thread, which can never race itself. The publisher's entire reason to
   exist is that dsd_app_notification_get() is safe to call from any thread, and from
   several at once, concurrently with the decode thread publishing. This is the test
   that gives the TSan run something to say no to. */

#define NOTIFICATION_RACE_WRITER_ITERATIONS 4000
#define NOTIFICATION_RACE_T0_NS             UINT64_C(2000000000000)
#define NOTIFICATION_RACE_READER_ITERATIONS 8000
#define NOTIFICATION_RACE_FREQ_P25P2        851000000L
#define NOTIFICATION_RACE_FREQ_DMR          852000000L

typedef struct {
    dsd_state* state;
} notification_race_writer_ctx;

typedef struct {
    int mismatches; /* Any observed (protocol, freq) pair outside the two published ones. */
    int bad_lines;  /* A lead naming no shown line, or a slot line that is no line any publish or expiry wrote. */
    int matches;    /* How many gets actually landed on one of the two profiles below. */
} notification_race_reader_ctx;

static DSD_THREAD_RETURN_TYPE
notification_race_writer(void* arg) {
    notification_race_writer_ctx* ctx = (notification_race_writer_ctx*)arg;
    for (int i = 0; i < NOTIFICATION_RACE_WRITER_ITERATIONS; i++) {
        /* Two distinct, fully-formed profiles. protocol and vc_freq_hz are written
           together under dsd_app_notification_publish_state()'s single critical
           section, so any observer must see one whole profile or the other -- never a
           protocol string from one paired with a frequency from the other. */
        if ((i & 1) == 0) {
            ctx->state->synctype = DSD_SYNC_P25P2_POS;
            ctx->state->trunk_vc_freq[0] = NOTIFICATION_RACE_FREQ_P25P2;
        } else {
            ctx->state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
            ctx->state->trunk_vc_freq[0] = NOTIFICATION_RACE_FREQ_DMR;
        }
        /* An advancing decode clock: the anonymous call on slot 0 gets a voice frame every fourth step (a quarter
           second each), so the readers' get() expires it in between, beside the publishes. */
        dsd_decode_clock_test_set_ns(NOTIFICATION_RACE_T0_NS + (uint64_t)i * UINT64_C(250000000));
        if ((i % 4) == 0) {
            (void)dsd_call_state_update_media(ctx->state, 0U, 1, 0.0);
        }
        dsd_app_notification_publish_state(ctx->state);
    }
    DSD_THREAD_RETURN;
}

static DSD_THREAD_RETURN_TYPE
notification_race_reader(void* arg) {
    notification_race_reader_ctx* ctx = (notification_race_reader_ctx*)arg;
    for (int i = 0; i < NOTIFICATION_RACE_READER_ITERATIONS; i++) {
        dsd_app_notification_status status;
        /* Poisoned so a get() that forgot to fill a field would show up as garbage
           rather than as a zero that might accidentally match nothing and pass anyway. */
        DSD_MEMSET(&status, 0x7E, sizeof(status));
        if (dsd_app_notification_get(&status) == 0) {
            continue; /* Should not happen once the writer has seeded, but stay safe. */
        }
        const int is_p25 = strcmp(status.protocol, "P25p2") == 0;
        const int is_dmr = strcmp(status.protocol, "DMR") == 0;
        /* test_concurrent_publish_and_get_never_tears() seeds g_status with the P25p2
           profile synchronously before any thread is created, and dsd_thread_create()'s
           happens-before guarantee means no reader here can observe anything older than
           that seed. From then on the writer only ever publishes the P25p2 or DMR
           profile, so every get() from here to the end of the race must land on one of
           the two -- an empty string, a third protocol, or a truncated/corrupted one can
           only mean bytes from two different publishes were observed in one record. */
        /* The lead names a shown line or none, and slot 0 is the anonymous DMR line whole or the idle line whole. */
        if (status.lead_slot != -1
            && (status.lead_slot < 0 || status.lead_slot >= DSD_CALL_STATE_SLOT_COUNT
                || (status.slots[status.lead_slot].state != DSD_APP_CALL_LINE_ACTIVE
                    && status.slots[status.lead_slot].state != DSD_APP_CALL_LINE_ENDED))) {
            ctx->bad_lines++;
        }
        const dsd_app_slot_call* line = &status.slots[0];
        if (line->state == DSD_APP_CALL_LINE_ACTIVE) {
            if (strcmp(line->protocol_label, "DMR") != 0 || line->identityless != 1U || status.lead_slot != 0) {
                ctx->bad_lines++;
            }
        } else if (line->state == DSD_APP_CALL_LINE_IDLE) {
            if (line->protocol_label[0] != '\0' || line->identityless != 0U || line->started_m > 1e-9
                || line->started_m < -1e-9 || status.lead_slot != -1) {
                ctx->bad_lines++;
            }
        } else {
            ctx->bad_lines++;
        }
        if (!is_p25 && !is_dmr) {
            ctx->mismatches++;
            continue;
        }
        ctx->matches++;
        if (is_p25 && status.vc_freq_hz != NOTIFICATION_RACE_FREQ_P25P2) {
            ctx->mismatches++;
        }
        if (is_dmr && status.vc_freq_hz != NOTIFICATION_RACE_FREQ_DMR) {
            ctx->mismatches++;
        }
    }
    DSD_THREAD_RETURN;
}

/* One get() from a reader thread, kept for the expiry phase below. */
typedef struct {
    dsd_app_notification_status status;
    int have;
} notification_expiry_reader_ctx;

static DSD_THREAD_RETURN_TYPE
notification_expiry_reader(void* arg) {
    notification_expiry_reader_ctx* ctx = (notification_expiry_reader_ctx*)arg;
    ctx->have = dsd_app_notification_get(&ctx->status);
    DSD_THREAD_RETURN;
}

/* Expiry under concurrent readers, synchronized: one fresh publication, then the clock past the anonymous line's
   deadline with no publication after it. Every reader, whichever runs first, sees the line expired and the lead gone,
   and the revision advanced exactly once however many readers applied the deadline. */
static void
expire_under_concurrent_readers(dsd_state* state) {
    enum { READERS = 4 };

    dsd_decode_clock_test_set_ns(NOTIFICATION_RACE_T0_NS);
    assert(dsd_call_state_update_media(state, 0U, 1, 0.0) == 1);
    dsd_app_notification_publish_state(state);
    dsd_app_notification_status fresh;
    assert(dsd_app_notification_get(&fresh) == 1);
    assert(fresh.slots[0].state == DSD_APP_CALL_LINE_ACTIVE && fresh.lead_slot == 0);
    dsd_decode_clock_test_set_ns(NOTIFICATION_RACE_T0_NS + (uint64_t)(DSD_CALL_ANONYMOUS_VOICE_FRESH_S * 1e9)
                                 + UINT64_C(1953125));
    notification_expiry_reader_ctx readers[READERS];
    dsd_thread_t threads[READERS];
    for (int i = 0; i < READERS; i++) {
        DSD_MEMSET(&readers[i], 0, sizeof(readers[i]));
        assert(dsd_thread_create(&threads[i], notification_expiry_reader, &readers[i]) == 0);
    }
    for (int i = 0; i < READERS; i++) {
        assert(dsd_thread_join(threads[i]) == 0);
        assert(readers[i].have == 1);
        assert(readers[i].status.slots[0].state == DSD_APP_CALL_LINE_IDLE && readers[i].status.lead_slot == -1);
        assert(readers[i].status.revision == fresh.revision + 1U);
    }
}

static void
test_concurrent_publish_and_get_never_tears(void) {
    dsd_state* state = make_state();
    /* Seed with one of the two profiles before spawning anything: otherwise the very
       first gets could legitimately observe whatever an earlier test in this process
       last published (some other protocol label entirely) and this test would have no
       way to tell that apart from a real torn read. */
    state->synctype = DSD_SYNC_P25P2_POS;
    state->trunk_vc_freq[0] = NOTIFICATION_RACE_FREQ_P25P2;
    /* The anonymous DMR call the writer keeps fresh and lets go stale (issue #1036), on the TEST decode clock. */
    dsd_decode_clock_use_test(NOTIFICATION_RACE_T0_NS);
    dsd_call_observation voice = dsd_call_observation_data(DSD_SYNC_DMR_BS_VOICE_POS, 0U, 0U, 0U);
    voice.kind = DSD_CALL_KIND_VOICE;
    assert(dsd_call_state_observe(state, &voice, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(dsd_call_state_update_media(state, 0U, 1, 0.0) == 1);
    dsd_app_notification_publish_state(state);
    expire_under_concurrent_readers(state);

    /* Then the stress: publishes and reader-side expiry interleaved however the scheduler runs them. */
    dsd_decode_clock_test_set_ns(NOTIFICATION_RACE_T0_NS);
    dsd_app_notification_publish_state(state);

    notification_race_writer_ctx writer_ctx;
    writer_ctx.state = state;
    notification_race_reader_ctx reader_ctx_a;
    reader_ctx_a.mismatches = 0;
    reader_ctx_a.matches = 0;
    reader_ctx_a.bad_lines = 0;
    notification_race_reader_ctx reader_ctx_b;
    reader_ctx_b.mismatches = 0;
    reader_ctx_b.matches = 0;
    reader_ctx_b.bad_lines = 0;

    dsd_thread_t writer;
    dsd_thread_t reader_a;
    dsd_thread_t reader_b;
    /* One writer, matching the documented contract (the decode thread is the only
       publisher); two readers, to exercise "any number of them concurrently" rather
       than just a single second thread. */
    assert(dsd_thread_create(&writer, notification_race_writer, &writer_ctx) == 0);
    assert(dsd_thread_create(&reader_a, notification_race_reader, &reader_ctx_a) == 0);
    assert(dsd_thread_create(&reader_b, notification_race_reader, &reader_ctx_b) == 0);

    assert(dsd_thread_join(writer) == 0);
    assert(dsd_thread_join(reader_a) == 0);
    assert(dsd_thread_join(reader_b) == 0);

    dsd_decode_clock_use_system();
    assert(reader_ctx_a.mismatches == 0);
    assert(reader_ctx_b.mismatches == 0);
    assert(reader_ctx_a.bad_lines == 0);
    assert(reader_ctx_b.bad_lines == 0);
    /* Not vacuous: both readers must have actually landed inside the race window, not
       only ever seen the pre-seeded value before the writer got scheduled. */
    assert(reader_ctx_a.matches > 0);
    assert(reader_ctx_b.matches > 0);
    destroy_state(state);
}

/* MUST run last in main(): it puts the module back to its never-published state, which
   is the one condition every other test here needs not to be in. */
static void
test_reset_forgets_the_published_status(void) {
    dsd_state* state = make_state();
    state->synctype = DSD_SYNC_P25P2_POS;
    state->trunk_vc_freq[0] = 851012500L;
    dsd_app_notification_publish_state(state);
    dsd_audio_activity_note();

    dsd_app_notification_status before;
    assert(dsd_app_notification_get(&before) == 1);
    assert(before.protocol[0] != '\0');
    assert(before.audible_stamp != 0U);

    dsd_app_notification_reset();

    dsd_app_notification_status after;
    /* Poisoned, so "zeroed" is a claim about the callee. */
    DSD_MEMSET(&after, 0xAB, sizeof(after));
    /* Back to reporting nothing, not merely to a stale record with a fresh revision:
       the record is a module static that outlives its session, and the Android service
       polls it before the next session has published anything. */
    assert(dsd_app_notification_get(&after) == 0);
    assert(after.revision == 0U);
    assert(after.protocol[0] == '\0');
    assert(after.vc_freq_hz == 0);
    assert(after.slots[0].state == DSD_APP_CALL_LINE_NONE);
    /* The audible-audio stamp goes with the session too, or the next session's first record would report the previous
       one's last audio as recent. It stays armed: the reader that armed it is still polling. */
    assert(after.audible_stamp == 0U);
    assert(after.audible_age_ms == -1);
    uint64_t stamp = 1U;
    dsd_audio_activity_read(&stamp, NULL);
    assert(stamp == 0U);
    assert(dsd_audio_activity_armed() == 1);

    /* And the encoder, the only thing the service actually reads, has nothing to give. */
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) == 0);
    destroy_state(state);
}

/* Expiry of the cached record (issue #1036 B3): a stalled input publishes nothing, so the record's lines must go when
   the view would let them go, applied when the record is read. Every time below is an exact binary fraction of a second
   on the TEST decode clock (2^-9 s = 1,953,125 ns), so each boundary is tested exactly. */
#define EXPIRY_T0_S   1000.0
#define EXPIRY_TICK_S (1.0 / 512.0)
#define EXPIRY_VC_HZ  851012500L
#define EXPIRY_CC_HZ  851006250L

static void
expiry_clock_at(double seconds) {
    dsd_decode_clock_test_set_ns((uint64_t)(seconds * 1e9));
}

static void
expiry_begin(void) {
    dsd_app_notification_reset();
    dsd_decode_clock_use_test((uint64_t)(EXPIRY_T0_S * 1e9));
}

static void
expiry_end(dsd_state* state, dsd_opts* opts) {
    dsd_decode_clock_use_system();
    dsd_app_notification_reset();
    destroy_state(state);
    free(opts);
}

static dsd_opts*
expiry_opts(int trunking, int tuned) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    opts->trunk_enable = trunking;
    opts->trunk_is_tuned = tuned;
    return opts;
}

/* A named DMR group call on @p slot from @p start_s, ended on its terminator at @p end_s (0: left active). */
static void
expiry_named_call(dsd_state* state, uint8_t slot, uint64_t target, double start_s, double end_s) {
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_DMR_BS_VOICE_POS, slot, 7001U, target);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.observed_m = start_s;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    if (end_s > 0.0) {
        assert(dsd_call_state_end_ex(state, slot, end_s, DSD_CALL_END_TERMINATOR) > 0);
    }
}

/* The record's slot state and lead as the encoder writes them. */
static void
expect_encoded(int slot, const char* state, const char* lead) {
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_FIELD_LEAD_SLOT, lead));
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + slot * NOTIFICATION_SLOT_FIELDS, state));
}

/* A sole ended call is shown up to the end of its hold and gone at it, read with no publish in between, by get() and by
   the encoder alike. */
static void
test_ended_line_expires_without_a_publish(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_named_call(state, 0U, 4101U, EXPIRY_T0_S, EXPIRY_T0_S + 0.5);
    expiry_clock_at(EXPIRY_T0_S + 1.0);
    dsd_app_notification_publish_state(state);

    const double deadline = EXPIRY_T0_S + 0.5 + DSD_APP_CALL_LINE_ENDED_HOLD_S;
    dsd_app_notification_status status;
    expiry_clock_at(deadline - EXPIRY_TICK_S);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_ENDED && status.lead_slot == 0);
    expect_encoded(0, "3", "0");

    expiry_clock_at(deadline);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE && status.lead_slot == -1);
    assert(status.slots[0].tg_text[0] == '\0' && status.slots[0].tg_id == 0U);
    expect_encoded(0, "1", "-1");
    expiry_end(state, NULL);
}

/* Two ended calls: the lowest leads, then the other once the first goes, its duration still frozen at its end, then
   neither. */
static void
test_staggered_ended_lines_expire_in_turn(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_named_call(state, 0U, 4101U, EXPIRY_T0_S, EXPIRY_T0_S + 0.5);
    expiry_named_call(state, 1U, 4102U, EXPIRY_T0_S + 0.25, EXPIRY_T0_S + 1.0);
    expiry_clock_at(EXPIRY_T0_S + 1.0);
    dsd_app_notification_publish_state(state);

    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.lead_slot == 0);
    expiry_clock_at(EXPIRY_T0_S + 0.5 + DSD_APP_CALL_LINE_ENDED_HOLD_S);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE);
    assert(status.slots[1].state == DSD_APP_CALL_LINE_ENDED && status.lead_slot == 1);
    assert(status.slots[1].elapsed_ms == 750U);
    expiry_clock_at(EXPIRY_T0_S + 1.0 + DSD_APP_CALL_LINE_ENDED_HOLD_S);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[1].state == DSD_APP_CALL_LINE_IDLE && status.lead_slot == -1);
    expiry_end(state, NULL);
}

/* A followed voice channel holds no expired line: during a stall, a trunked and tuned receiver's ended lead goes at
   the end of its hold like any other (the decided limit: Android then reads the control channel though the receiver
   is still on the voice channel), with no publish and whatever the options say. */
static void
test_followed_channel_holds_no_expired_lead(void) {
    expiry_begin();
    dsd_state* state = make_state();
    dsd_opts* opts = expiry_opts(1, 1);
    state->trunk_vc_freq[0] = EXPIRY_VC_HZ;
    state->trunk_cc_freq = EXPIRY_CC_HZ;
    dsd_app_notification_publish_opts(opts);
    expiry_named_call(state, 0U, 4101U, EXPIRY_T0_S, EXPIRY_T0_S + 0.5);
    dsd_app_notification_publish_state(state);
    dsd_app_notification_status status;
    expiry_clock_at(EXPIRY_T0_S + 0.5 + DSD_APP_CALL_LINE_ENDED_HOLD_S);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE && status.lead_slot == -1);
    assert(status.trunking == 1U && status.trunk_tuned == 1U && status.vc_freq_hz == EXPIRY_VC_HZ);
    expiry_end(state, opts);
}

/* get_at() as the first reader, at a time past a pending deadline: it applies the deadline at the time it is given (the
   clock itself still before it), the revision advances once, and a read at an earlier time restores nothing. */
static void
test_get_at_applies_its_own_time(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_named_call(state, 0U, 4101U, EXPIRY_T0_S, EXPIRY_T0_S + 0.5);
    dsd_app_notification_publish_state(state);
    const double deadline = EXPIRY_T0_S + 0.5 + DSD_APP_CALL_LINE_ENDED_HOLD_S;
    dsd_app_notification_status status;
    assert(dsd_app_notification_get_at(&status, deadline - EXPIRY_TICK_S) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_ENDED);
    const uint64_t before = status.revision;
    assert(dsd_app_notification_get_at(&status, deadline) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE && status.lead_slot == -1);
    assert(status.revision == before + 1U);
    assert(dsd_app_notification_get(&status) == 1); /* the clock is still at the publish */
    assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE && status.revision == before + 1U);
    expiry_end(state, NULL);
}

/* The encoder, the one reader Android polls, applies an ended line's deadline itself as the first read past it, and
   later reads keep the expired record. */
static void
test_encode_first_past_an_ended_deadline(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_named_call(state, 0U, 4101U, EXPIRY_T0_S, EXPIRY_T0_S + 0.5);
    dsd_app_notification_publish_state(state);
    expiry_clock_at(EXPIRY_T0_S + 0.5 + DSD_APP_CALL_LINE_ENDED_HOLD_S);
    expect_encoded(0, "1", "-1");
    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE && status.lead_slot == -1);
    expiry_end(state, NULL);
}

/* A reset forgets a pending deadline: after it, an options-only publish reads as before, and nothing expires when the
   old deadline passes (no slot line, no revision step). */
static void
test_reset_drops_a_pending_deadline(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_named_call(state, 0U, 4101U, EXPIRY_T0_S, EXPIRY_T0_S + 0.5);
    dsd_app_notification_publish_state(state);
    dsd_app_notification_reset();
    dsd_opts* opts = expiry_opts(0, 0);
    dsd_app_notification_publish_opts(opts);
    dsd_app_notification_status before;
    assert(dsd_app_notification_get(&before) == 1);
    expiry_clock_at(EXPIRY_T0_S + 0.5 + DSD_APP_CALL_LINE_ENDED_HOLD_S + 1.0);
    dsd_app_notification_status after;
    assert(dsd_app_notification_get(&after) == 1);
    assert(after.revision == before.revision && after.lead_slot == -1);
    assert(after.slots[0].state == DSD_APP_CALL_LINE_NONE && after.slots[1].state == DSD_APP_CALL_LINE_NONE);
    expiry_end(state, opts);
}

/* A publish replaces the deadlines with its own: an ended slot that a new call took over expires no more. A reset
   forgets them, an options-only publish then reads as before, and an expiry is applied once: later reads see the same
   record, and a read at an earlier time restores nothing. A named call republished after its hold reads as on main. */
static void
test_expiry_lifecycle(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_named_call(state, 0U, 4101U, EXPIRY_T0_S, EXPIRY_T0_S + 0.5);
    dsd_app_notification_publish_state(state);
    expiry_named_call(state, 0U, 4102U, EXPIRY_T0_S + 1.0, 0.0);
    expiry_clock_at(EXPIRY_T0_S + 1.0);
    dsd_app_notification_publish_state(state);
    dsd_app_notification_status status;
    expiry_clock_at(EXPIRY_T0_S + 10.0);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_ACTIVE && status.slots[0].tg_id == 4102U);

    /* Reset, then options alone: readable, nothing to expire. */
    dsd_app_notification_reset();
    dsd_opts* opts = expiry_opts(0, 0);
    dsd_app_notification_publish_opts(opts);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.lead_slot == -1 && status.slots[0].state == DSD_APP_CALL_LINE_NONE);

    /* One expiry, applied once. */
    assert(dsd_call_state_end_ex(state, 0U, EXPIRY_T0_S + 10.0, DSD_CALL_END_TERMINATOR) > 0);
    dsd_app_notification_publish_state(state);
    assert(dsd_app_notification_get(&status) == 1);
    const uint64_t before = status.revision;
    expiry_clock_at(EXPIRY_T0_S + 10.0 + DSD_APP_CALL_LINE_ENDED_HOLD_S);
    dsd_app_notification_status first;
    dsd_app_notification_status again;
    assert(dsd_app_notification_get(&first) == 1);
    assert(dsd_app_notification_get(&again) == 1);
    assert(first.revision == before + 1U);
    assert(again.revision == first.revision);
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        assert(again.slots[slot].state == first.slots[slot].state
               && again.slots[slot].tg_id == first.slots[slot].tg_id);
        assert(again.slots[slot].elapsed_ms == first.slots[slot].elapsed_ms);
        assert(strcmp(again.slots[slot].name, first.slots[slot].name) == 0);
    }
    assert(first.lead_slot == -1 && again.lead_slot == -1);
    assert(dsd_app_notification_get_at(&again, EXPIRY_T0_S + 10.0) == 1);
    assert(again.slots[0].state == DSD_APP_CALL_LINE_IDLE && again.lead_slot == -1 && again.revision == first.revision);

    /* Republished after its hold, the ended call reads idle (the view's rule, as on main). */
    expiry_clock_at(EXPIRY_T0_S + 20.0);
    dsd_app_notification_publish_state(state);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE && status.lead_slot == -1);
    expiry_end(state, opts);
}

/* A DMR call whose IDs could not be read (issue #1036): the vocoder's identity-less DMR epoch on @p slot from @p start_s,
   its last voice frame at @p media_s. */
static void
expiry_anonymous_call(dsd_state* state, uint8_t slot, double start_s, double media_s) {
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_DMR_BS_VOICE_POS, slot, 0U, 0U);
    observation.kind = DSD_CALL_KIND_VOICE;
    observation.observed_m = start_s;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(dsd_call_state_update_media(state, slot, 1, media_s) == 1);
}

/* Such a call reaches the notification as a DMR call no party named, leads only when no named call is on (D2), and
   goes strictly after its fresh window with no publish in between, by get() and the encoder alike. */
static void
test_anonymous_dmr_call_reaches_the_record(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_anonymous_call(state, 0U, EXPIRY_T0_S, EXPIRY_T0_S + 0.25);
    expiry_named_call(state, 1U, 4102U, EXPIRY_T0_S + 0.125, 0.0);
    expiry_clock_at(EXPIRY_T0_S + 0.25);
    dsd_app_notification_publish_state(state);
    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_ACTIVE && status.lead_slot == 1);
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS, "2"));
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + 2, ""));
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + 3, ""));
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + 13, "DMR"));
    assert(record_field_is(record, NOTIFICATION_FIELD_LEAD_SLOT, "1"));
    destroy_state(state);

    expiry_begin();
    state = make_state();
    expiry_anonymous_call(state, 0U, EXPIRY_T0_S, EXPIRY_T0_S + 0.25);
    expiry_clock_at(EXPIRY_T0_S + 0.25);
    dsd_app_notification_publish_state(state);
    const double deadline = EXPIRY_T0_S + 0.25 + DSD_CALL_ANONYMOUS_VOICE_FRESH_S;
    expiry_clock_at(deadline);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_ACTIVE && status.lead_slot == 0);
    expect_encoded(0, "2", "0");
    expiry_clock_at(deadline + EXPIRY_TICK_S);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE && status.lead_slot == -1);
    expect_encoded(0, "1", "-1");
    expiry_end(state, NULL);
}

/* A fresh encrypted DMR call no identity names (TG 0, source 0, voice heard; an over-the-air encrypted call keyed by
   a forced algorithm) reaches the record encrypted, with the algorithm in use and no key ID (-1): its working key id
   is a placeholder no message named (issue #995). The struct keeps the raw working key id for the API. */
static void
test_encrypted_anonymous_call_shows_its_algorithm_only(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_anonymous_call(state, 0U, EXPIRY_T0_S, EXPIRY_T0_S + 0.25);
    dsd_call_crypto_update crypto;
    DSD_MEMSET(&crypto, 0, sizeof(crypto));
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
    crypto.algid = 0x24U;
    crypto.kid = 0x00FFU;
    crypto.observed_m = EXPIRY_T0_S + 0.25;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_DMR_BS_VOICE_POS, &crypto) > 0);
    expiry_clock_at(EXPIRY_T0_S + 0.25);
    dsd_app_notification_publish_state(state);
    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_ACTIVE && status.slots[0].identityless == 1U);
    assert(status.slots[0].tg_id == 0U && status.slots[0].src_text[0] == '\0');
    assert(status.slots[0].enc == 1U && status.slots[0].algid == 0x24U && status.slots[0].kid == 0x00FFU);
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS, "2"));
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + 5, "1"));
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + 6, "36"));
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + 7, "-1"));
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + 13, "DMR"));
    expiry_end(state, NULL);
}

/* The encoder as the first read past an anonymous line's deadline applies it, and later reads keep it. */
static void
test_encode_first_past_an_anonymous_deadline(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_anonymous_call(state, 0U, EXPIRY_T0_S, EXPIRY_T0_S);
    expiry_clock_at(EXPIRY_T0_S);
    dsd_app_notification_publish_state(state);
    expiry_clock_at(EXPIRY_T0_S + DSD_CALL_ANONYMOUS_VOICE_FRESH_S + EXPIRY_TICK_S);
    expect_encoded(0, "1", "-1");
    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE && status.lead_slot == -1);
    expiry_end(state, NULL);
}

/* The earlier of two anonymous calls leads until its voice goes stale; then the other leads, its elapsed time brought
   up to the read. */
static void
test_expiry_promotes_the_remaining_call(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_anonymous_call(state, 0U, EXPIRY_T0_S, EXPIRY_T0_S + 1.0);
    expiry_anonymous_call(state, 1U, EXPIRY_T0_S + 0.5, EXPIRY_T0_S + 1.375);
    expiry_clock_at(EXPIRY_T0_S + 1.375);
    dsd_app_notification_publish_state(state);
    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.lead_slot == 0 && status.slots[1].elapsed_ms == 875U);
    expiry_clock_at(EXPIRY_T0_S + 1.625);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE);
    assert(status.lead_slot == 1 && status.slots[1].elapsed_ms == 1125U);
    /* The promotion's elapsed time is the record's, not only this copy's: a read at an earlier time keeps it and
       changes nothing. */
    const uint64_t promoted = status.revision;
    assert(dsd_app_notification_get_at(&status, EXPIRY_T0_S + 1.375) == 1);
    assert(status.lead_slot == 1 && status.slots[1].elapsed_ms == 1125U && status.revision == promoted);
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_FIELD_LEAD_SLOT, "1"));
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + NOTIFICATION_SLOT_FIELDS + 8, "1125"));
    expiry_end(state, NULL);
}

/* A followed voice channel holds no stale anonymous lead either: it goes strictly after its fresh window, with no
   publish. */
static void
test_followed_channel_holds_no_stale_anonymous_lead(void) {
    expiry_begin();
    dsd_state* state = make_state();
    dsd_opts* opts = expiry_opts(1, 1);
    state->trunk_vc_freq[0] = EXPIRY_VC_HZ;
    state->trunk_cc_freq = EXPIRY_CC_HZ;
    dsd_app_notification_publish_opts(opts);
    expiry_anonymous_call(state, 0U, EXPIRY_T0_S, EXPIRY_T0_S);
    dsd_app_notification_publish_state(state);
    dsd_app_notification_status status;
    expiry_clock_at(EXPIRY_T0_S + DSD_CALL_ANONYMOUS_VOICE_FRESH_S + EXPIRY_TICK_S);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE && status.lead_slot == -1);
    expiry_end(state, opts);
}

/* An active lead's elapsed time in a copy runs to that copy's read, not to an earlier reader's: a named lead from
   43 s, an anonymous companion whose voice stops at 47 s; a poll at 47.375 s, another reader at 47.625 s that applies
   the companion's deadline, then a poll at 48.375 s, which must give 5375 ms (the Android chronometer's base). */
static void
test_lead_elapsed_runs_to_each_read(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_named_call(state, 0U, 4101U, 43.0, 0.0);
    expiry_anonymous_call(state, 1U, 46.0, 47.0);
    expiry_clock_at(47.0);
    dsd_app_notification_publish_state(state);
    expiry_clock_at(47.375);
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + 8, "4375"));
    dsd_app_notification_status status;
    expiry_clock_at(47.625);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[1].state == DSD_APP_CALL_LINE_IDLE && status.lead_slot == 0);
    expiry_clock_at(48.375);
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + 8, "5375"));
    assert(record_field_is(record, NOTIFICATION_FIELD_LEAD_SLOT, "0"));
    expiry_end(state, NULL);
}

/* On a followed voice channel a stale companion goes while a live lead stays: a named call leads on slot 0 and an
   anonymous companion on slot 1 goes stale; with no publish, the companion goes from the cached and the encoded record
   while the lead, which waits on no deadline, stays. */
static void
test_followed_channel_keeps_only_its_lead(void) {
    expiry_begin();
    dsd_state* state = make_state();
    dsd_opts* opts = expiry_opts(1, 1);
    state->trunk_vc_freq[0] = EXPIRY_VC_HZ;
    state->trunk_cc_freq = EXPIRY_CC_HZ;
    dsd_app_notification_publish_opts(opts);
    expiry_named_call(state, 0U, 4101U, EXPIRY_T0_S, 0.0);
    expiry_anonymous_call(state, 1U, EXPIRY_T0_S + 0.125, EXPIRY_T0_S + 0.25);
    expiry_clock_at(EXPIRY_T0_S + 0.25);
    dsd_app_notification_publish_state(state);
    dsd_app_notification_status status;
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.lead_slot == 0 && status.slots[1].state == DSD_APP_CALL_LINE_ACTIVE);
    expiry_clock_at(EXPIRY_T0_S + 0.25 + DSD_CALL_ANONYMOUS_VOICE_FRESH_S + EXPIRY_TICK_S);
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    assert(dsd_app_notification_encode(record, sizeof(record)) > 0);
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS, "2"));
    assert(record_field_is(record, NOTIFICATION_HEADER_FIELDS + NOTIFICATION_SLOT_FIELDS, "1"));
    assert(record_field_is(record, NOTIFICATION_FIELD_LEAD_SLOT, "0"));
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.lead_slot == 0 && status.slots[0].state == DSD_APP_CALL_LINE_ACTIVE);
    assert(status.slots[1].state == DSD_APP_CALL_LINE_IDLE);
    expiry_end(state, opts);
}

/* During a followed call's hangtime the receiver stays on the voice channel. Republished while the anonymous call is
   fresh, it leads (Android reads the voice frequency); republished once stale, the view's rule applies and the lead
   goes though the receiver is still tuned (the decided limit; the cached record's expiry does the same,
   test_followed_channel_holds_no_expired_lead()). A named call's ended line republished past its hold does the
   same. */
static void
test_hangtime_publication_applies_the_view(void) {
    for (int named = 0; named <= 1; named++) {
        expiry_begin();
        dsd_state* state = make_state();
        dsd_opts* opts = expiry_opts(1, 1);
        state->trunk_vc_freq[0] = EXPIRY_VC_HZ;
        state->trunk_cc_freq = EXPIRY_CC_HZ;
        dsd_app_notification_publish_opts(opts);
        if (named) {
            expiry_named_call(state, 0U, 4101U, EXPIRY_T0_S, EXPIRY_T0_S + 0.25);
        } else {
            expiry_anonymous_call(state, 0U, EXPIRY_T0_S, EXPIRY_T0_S + 0.25);
        }
        expiry_clock_at(EXPIRY_T0_S + 0.25);
        dsd_app_notification_publish_state(state);
        dsd_app_notification_status status;
        assert(dsd_app_notification_get(&status) == 1);
        assert(status.lead_slot == 0 && status.vc_freq_hz == EXPIRY_VC_HZ && status.cc_freq_hz == EXPIRY_CC_HZ);
        expiry_clock_at(EXPIRY_T0_S + 0.25 + (named ? DSD_APP_CALL_LINE_ENDED_HOLD_S : 1.0));
        dsd_app_notification_publish_state(state);
        /* Read first at a time before the cached line's deadline, where no reader-side expiry applies: the lead went
           with the publication. */
        assert(dsd_app_notification_get_at(&status, EXPIRY_T0_S + 0.25) == 1);
        assert(status.lead_slot == -1 && status.slots[0].state == DSD_APP_CALL_LINE_IDLE);
        assert(dsd_app_notification_get(&status) == 1);
        assert(status.trunk_tuned == 1U && status.lead_slot == -1);
        assert(status.slots[0].state == DSD_APP_CALL_LINE_IDLE);
        expiry_end(state, opts);
    }
}

/* An anonymous line a publish names before its deadline waits on nothing after: the named call stays. */
static void
test_named_republish_clears_the_anonymous_deadline(void) {
    expiry_begin();
    dsd_state* state = make_state();
    expiry_anonymous_call(state, 0U, EXPIRY_T0_S, EXPIRY_T0_S);
    dsd_app_notification_publish_state(state);
    expiry_clock_at(EXPIRY_T0_S + 0.25);
    dsd_call_observation late = dsd_call_observation_data(DSD_SYNC_DMR_BS_VOICE_POS, 0U, 7001U, 4101U);
    late.kind = DSD_CALL_KIND_GROUP_VOICE;
    late.observed_m = EXPIRY_T0_S + 0.25;
    assert(dsd_call_state_observe(state, &late, DSD_CALL_BOUNDARY_CONTINUE) >= 0);
    dsd_app_notification_publish_state(state);
    dsd_app_notification_status status;
    expiry_clock_at(EXPIRY_T0_S + 10.0);
    assert(dsd_app_notification_get(&status) == 1);
    assert(status.slots[0].state == DSD_APP_CALL_LINE_ACTIVE && status.slots[0].tg_id == 4101U);
    assert(status.slots[0].identityless == 0U && status.lead_slot == 0);
    assert(status.slots[0].started_m > EXPIRY_T0_S - 1e-9 && status.slots[0].started_m < EXPIRY_T0_S + 1e-9);
    expiry_end(state, NULL);
}

/* Both publishers early-return until a reader has asked once (g_wanted, notification_status.c).
   Every publish below therefore depends on a get() having happened first -- which today is
   incidental, because test_get_before_any_publish_reports_nothing() happens to run first.
   Stated here instead so the dependency does not ride on call order: reordering main() would
   otherwise turn the new first test's publish into a silent no-op and surface as an assertion
   about the getter, pointing nowhere near the cause. */
static void
arm_publishers(void) {
    dsd_app_notification_status probe;
    /* Deliberately before test_get_before_any_publish_reports_nothing(): arming is all this
       does, and get() reports nothing until something is actually published. */
    (void)dsd_app_notification_get(&probe);
}

int
main(void) {
    arm_publishers();
    test_get_before_any_publish_reports_nothing();
    test_only_encode_arms_the_audible_stamp();
    test_publish_state_carries_protocol_and_call();
    test_unsynced_publishes_empty_protocol();
    test_sync_label_is_held_across_a_frame_with_no_sync();
    test_sync_label_hold_runs_on_real_time();
    test_publish_opts_carries_radio_and_trunking();
    test_non_radio_input_reports_no_centre();
    test_publish_opts_carries_tunable();
    test_replay_reports_the_capture_centre();
    test_playback_reports_no_radio();
    test_playback_reports_no_trunking();
    test_playback_protocol_follows_the_reader();
    test_playback_call_offers_no_action();
    test_withheld_call_names_no_target();
    test_opts_only_publish_keeps_the_no_slot_sentinel();
    test_revision_advances_on_each_publish();
    test_null_arguments_are_safe();
    test_lead_slot_is_published_and_survives_encoding();
    test_encode_has_version_and_field_count();
    test_audible_pair_reads_none_before_any_audio();
    test_audible_pair_follows_a_note();
    test_encode_sanitises_control_characters();
    test_encode_replaces_a_lone_continuation_byte();
    test_encode_drops_a_truncated_trailing_sequence();
    test_encode_replaces_an_overlong_encoding();
    test_encode_keeps_valid_multibyte_text();
    test_encode_round_trips_a_long_group_name();
    test_encode_rejects_a_short_buffer();
    test_encode_matches_expected_record_field_order();
    test_encode_carries_private_and_unidentified_calls();
    test_encode_writes_the_audible_stamp_unsigned();
    test_encode_carries_only_the_call_named_key_id();
    test_encode_carries_the_evidenced_key_id();
    test_concurrent_publish_and_get_never_tears();
    test_ended_line_expires_without_a_publish();
    test_staggered_ended_lines_expire_in_turn();
    test_followed_channel_holds_no_expired_lead();
    test_expiry_lifecycle();
    test_encode_first_past_an_ended_deadline();
    test_get_at_applies_its_own_time();
    test_reset_drops_a_pending_deadline();
    test_anonymous_dmr_call_reaches_the_record();
    test_expiry_promotes_the_remaining_call();
    test_followed_channel_holds_no_stale_anonymous_lead();
    test_lead_elapsed_runs_to_each_read();
    test_hangtime_publication_applies_the_view();
    test_named_republish_clears_the_anonymous_deadline();
    test_encode_first_past_an_anonymous_deadline();
    test_followed_channel_keeps_only_its_lead();
    test_encrypted_anonymous_call_shows_its_algorithm_only();
    test_reset_forgets_the_published_status();
    printf("APP_CONTROL_NOTIFICATION_STATUS ok\n");
    return 0;
}
