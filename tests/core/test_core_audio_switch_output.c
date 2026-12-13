// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #1020: choosing an output device moves the running output. dsd_audio_switch_output_device() opens both local
 * streams on the new device before it closes the old ones, so a device that does not open changes nothing, and on
 * success names the device in the options as a saved config reopens it (issue #1028). dsd_audio_reopen_output() (an
 * unmute) reopens every stream that was open, plus the ones the mode writes.
 *
 * The device layer is replaced at link time with a recording backend: each open records the device it was given and
 * returns a distinct stream, and an open the case names fails.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/sockets.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { FAKE_MAX = 8 };

static unsigned char g_streams[FAKE_MAX];
static int g_open[FAKE_MAX];
static char g_device[FAKE_MAX][DSD_AUDIO_DEVICE_NAME_MAX + 1];
static int g_device_null[FAKE_MAX];
static int g_rate[FAKE_MAX];
static int g_async[FAKE_MAX];
static int g_opens;
static int g_closes;
static int g_fail_at;   /* the open (1-based, counted since reset_backend()) that fails; 0: none */
static int g_fail_rate; /* an open at this sample rate fails (48000: the raw stream); 0: none */
/* The order of events: 'o' an open, 'c' a close. */
static char g_events[32];
static size_t g_event_count;
static int g_failures;

// GNU ld --wrap requires these exact external symbol names.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
dsd_audio_stream* __wrap_dsd_audio_open_output(const dsd_audio_params* params);
void __wrap_dsd_audio_close(dsd_audio_stream* stream);
int __wrap_dsd_audio_drain(dsd_audio_stream* stream);

/* A synchronous stream is drained before an input-policy reopen; the fakes hold nothing. */
int
__wrap_dsd_audio_drain(dsd_audio_stream* stream) {
    (void)stream;
    return 0;
}

static void
note_event(char e) {
    if (g_event_count + 1U < sizeof g_events) {
        g_events[g_event_count++] = e;
        g_events[g_event_count] = '\0';
    }
}

dsd_audio_stream*
__wrap_dsd_audio_open_output(const dsd_audio_params* params) {
    g_opens++;
    if (g_opens == g_fail_at || (g_fail_rate != 0 && params->sample_rate == g_fail_rate)) {
        return NULL;
    }
    for (int i = 0; i < FAKE_MAX; i++) {
        if (!g_open[i]) {
            g_open[i] = 1;
            g_device_null[i] = params->device == NULL;
            DSD_SNPRINTF(g_device[i], sizeof g_device[i], "%s", params->device ? params->device : "");
            g_rate[i] = params->sample_rate;
            g_async[i] = params->async_output;
            note_event('o');
            return (dsd_audio_stream*)(void*)&g_streams[i];
        }
    }
    return NULL;
}

void
__wrap_dsd_audio_close(dsd_audio_stream* stream) {
    for (int i = 0; i < FAKE_MAX; i++) {
        if ((void*)stream == (void*)&g_streams[i]) {
            g_open[i] = 0;
        }
    }
    g_closes++;
    note_event('c');
}

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)

static void
expect_int(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s: got %d want %d\n", label, got, want);
        g_failures++;
    }
}

static void
expect_str(const char* label, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: got \"%s\" want \"%s\"\n", label, got, want);
        g_failures++;
    }
}

/* The slot of a stream the backend handed out, -1 for any other. */
static int
slot_of(const dsd_audio_stream* stream) {
    for (int i = 0; i < FAKE_MAX; i++) {
        if ((const void*)stream == (const void*)&g_streams[i]) {
            return i;
        }
    }
    return -1;
}

/* What the backend recorded for @p stream; a sentinel (-1, "(none)") for a stream it did not hand out, so a check of a
   stream that never opened fails without reading outside the records. */
static int
rate_of(const dsd_audio_stream* stream) {
    const int i = slot_of(stream);
    return i < 0 ? -1 : g_rate[i];
}

static int
async_of(const dsd_audio_stream* stream) {
    const int i = slot_of(stream);
    return i < 0 ? -1 : g_async[i];
}

static int
device_null_of(const dsd_audio_stream* stream) {
    const int i = slot_of(stream);
    return i < 0 ? -1 : g_device_null[i];
}

static const char*
device_of(const dsd_audio_stream* stream) {
    const int i = slot_of(stream);
    return i < 0 ? "(none)" : g_device[i];
}

static void
reset_backend(int fail_at) {
    g_opens = 0;
    g_closes = 0;
    g_fail_at = fail_at;
    g_fail_rate = 0;
    g_event_count = 0;
    g_events[0] = '\0';
}

static int
streams_open(void) {
    int n = 0;
    for (int i = 0; i < FAKE_MAX; i++) {
        n += g_open[i];
    }
    return n;
}

/* A digital session playing to Pulse device A: its digital stream open, no raw one. */
static void
device_session(dsd_opts* opts) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    opts->audio_out = 1;
    opts->audio_out_type = 0;
    opts->pulse_raw_rate_out = 48000;
    opts->pulse_raw_out_channels = 1;
    opts->pulse_digi_rate_out = 8000;
    opts->pulse_digi_out_channels = 2;
    opts->udp_sockfd = DSD_INVALID_SOCKET;
    opts->udp_sockfdA = DSD_INVALID_SOCKET;
    DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "pulse:Speaker A");
    DSD_SNPRINTF(opts->pa_output_idx, sizeof opts->pa_output_idx, "%s", "Speaker A");
    reset_backend(0);
    expect_int("the session's output opens", openAudioOutput(opts, NULL), 0);
    expect_int("a digital session opens its digital stream", opts->audio_out_stream != NULL, 1);
    expect_int("and no raw one", opts->audio_raw_out == NULL, 1);
}

static void
test_moves_the_running_output(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    if (!opts) {
        expect_int("fixture allocated", 0, 1);
        return;
    }
    device_session(opts);
    dsd_audio_stream* const old_digital = opts->audio_out_stream;
    reset_backend(0);
    expect_int("the switch succeeds", dsd_audio_switch_output_device(opts, "Speaker B"), 0);
    expect_int("both streams open", g_opens, 2);
    expect_str("both open before the old one closes", g_events, "ooc");
    const int raw = slot_of(opts->audio_raw_out);
    const int digital = slot_of(opts->audio_out_stream);
    expect_int("a new raw stream", raw >= 0, 1);
    expect_int("a new digital stream", digital >= 0 && opts->audio_out_stream != old_digital, 1);
    if (raw >= 0 && digital >= 0) {
        expect_str("the raw stream is on the new device", g_device[raw], "Speaker B");
        expect_str("the digital stream is on the new device", g_device[digital], "Speaker B");
        expect_int("the raw stream at the raw rate", g_rate[raw], 48000);
        expect_int("the digital stream at the digital rate", g_rate[digital], 8000);
    }
    expect_int("the old stream closed", slot_of(old_digital) >= 0 && !g_open[slot_of(old_digital)], 1);
    expect_str("the device a saved config reopens", opts->audio_out_dev, "pulse:Speaker B");
    expect_str("the device the output reads", opts->pa_output_idx, "Speaker B");
    expect_int("the output is Pulse", opts->audio_out_type, 0);

    /* The device already set reopens: a stream a session policy moved comes back. */
    dsd_audio_stream* const before = opts->audio_out_stream;
    reset_backend(0);
    expect_int("the same device again", dsd_audio_switch_output_device(opts, opts->pa_output_idx), 0);
    expect_int("reopened", g_opens, 2);
    expect_int("as new streams", opts->audio_out_stream != before, 1);
    expect_str("its name, passed from the options themselves, kept", opts->pa_output_idx, "Speaker B");

    closeAudioOutput(opts);
    expect_int("every stream closed", streams_open(), 0);
    free(opts);
}

static void
test_failed_open_changes_nothing(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    if (!opts) {
        expect_int("fixture allocated", 0, 1);
        return;
    }
    device_session(opts);
    dsd_audio_stream* const playing = opts->audio_out_stream;
    for (int fail_at = 1; fail_at <= 2; fail_at++) {
        reset_backend(fail_at);
        expect_int("a device that does not open is refused", dsd_audio_switch_output_device(opts, "Speaker C"), -1);
        expect_int("the stream that plays is kept", opts->audio_out_stream == playing, 1);
        expect_int("no raw stream is installed", opts->audio_raw_out == NULL, 1);
        expect_int("a candidate that opened is closed", g_closes, fail_at - 1);
        expect_int("only the stream that plays is open", streams_open(), 1);
        expect_str("the spec is kept", opts->audio_out_dev, "pulse:Speaker A");
        expect_str("the device is kept", opts->pa_output_idx, "Speaker A");
    }

    /* From UDP output: a failed switch leaves UDP in place. */
    closeAudioOutput(opts);
    opts->audio_out_type = 8;
    DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "udp:127.0.0.1:23456");
    reset_backend(1);
    expect_int("a refused switch from UDP", dsd_audio_switch_output_device(opts, "Speaker B"), -1);
    expect_int("UDP output stays", opts->audio_out_type, 8);
    expect_str("its spec stays", opts->audio_out_dev, "udp:127.0.0.1:23456");

    /* A name longer than any output takes is refused before anything opens. */
    static char long_name[DSD_AUDIO_DEVICE_NAME_MAX + 2];
    DSD_MEMSET(long_name, 'n', DSD_AUDIO_DEVICE_NAME_MAX + 1);
    reset_backend(0);
    expect_int("a 512-byte name is refused", dsd_audio_switch_output_device(opts, long_name), -1);
    expect_int("nothing opened for it", g_opens, 0);
    free(opts);
}

static void
test_names_and_modes(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    if (!opts) {
        expect_int("fixture allocated", 0, 1);
        return;
    }
    device_session(opts);

    /* The default device: no name to the backend, `pulse` in the spec. */
    reset_backend(0);
    expect_int("the default device", dsd_audio_switch_output_device(opts, ""), 0);
    expect_int("opened by no name", device_null_of(opts->audio_out_stream), 1);
    expect_str("the default device's spec", opts->audio_out_dev, "pulse");
    expect_str("no device named", opts->pa_output_idx, "");

    /* A name is whole: a leading ':' and a 511-byte name included. */
    reset_backend(0);
    expect_int("a ':'-led name", dsd_audio_switch_output_device(opts, ":USB"), 0);
    expect_str("opened whole", device_of(opts->audio_out_stream), ":USB");
    expect_str("its spec", opts->audio_out_dev, "pulse::USB");
    static char name[DSD_AUDIO_DEVICE_NAME_MAX + 1];
    DSD_MEMSET(name, 'a', DSD_AUDIO_DEVICE_NAME_MAX);
    name[DSD_AUDIO_DEVICE_NAME_MAX] = '\0';
    reset_backend(0);
    expect_int("a 511-byte name", dsd_audio_switch_output_device(opts, name), 0);
    expect_str("opened whole", device_of(opts->audio_out_stream), name);
    expect_str("kept whole", opts->pa_output_idx, name);

    /* Muted: the streams open now, the mute flag stays. */
    opts->audio_out = 0;
    reset_backend(0);
    expect_int("a muted switch", dsd_audio_switch_output_device(opts, "Speaker B"), 0);
    expect_int("opens both", g_opens, 2);
    expect_int("still muted", opts->audio_out, 0);

    /* Analog-only (the monitor off): both streams all the same, so a device that does not open is found now. */
    opts->audio_out = 1;
    opts->analog_only = 1;
    opts->monitor_input_audio = 0;
    reset_backend(0);
    expect_int("an analog-only switch", dsd_audio_switch_output_device(opts, "Speaker A"), 0);
    expect_int("opens both", opts->audio_out_stream != NULL && opts->audio_raw_out != NULL, 1);

    /* B1: from UDP output with no local stream, the switch opens the streams and the output is Pulse. */
    closeAudioOutput(opts);
    opts->audio_out_type = 8;
    reset_backend(0);
    expect_int("a switch from UDP", dsd_audio_switch_output_device(opts, "Speaker B"), 0);
    expect_int("Pulse output", opts->audio_out_type, 0);
    expect_int("its streams open", opts->audio_out_stream != NULL && opts->audio_raw_out != NULL, 1);
    closeAudioOutput(opts);
    expect_int("every stream closed", streams_open(), 0);
    free(opts);
}

/* An unmute reopens every stream that was open, not only the current mode's: a digital stream an analog scan row
   left open is the configured mode's sink when the scan ends. */
static void
test_reopen_keeps_the_streams(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    if (!opts) {
        expect_int("fixture allocated", 0, 1);
        return;
    }
    device_session(opts);
    /* An NFM row: analog-only, the monitor writing raw, which the family switch opened. */
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    expect_int("the family switch opens the raw sink", dsd_audio_ensure_analog_output(opts), 0);
    reset_backend(0);
    expect_int("an unmute reopens", dsd_audio_reopen_output(opts, NULL), 0);
    expect_int("the digital stream comes back", opts->audio_out_stream != NULL, 1);
    expect_int("the raw stream comes back", opts->audio_raw_out != NULL, 1);
    expect_int("the old ones closed", g_closes, 2);

    /* A digital mode with nothing open: what the mode writes. */
    closeAudioOutput(opts);
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    reset_backend(0);
    expect_int("a digital reopen", dsd_audio_reopen_output(opts, NULL), 0);
    expect_int("opens the digital stream only", g_opens, 1);
    expect_int("no raw stream", opts->audio_raw_out == NULL, 1);
    closeAudioOutput(opts);
    expect_int("every stream closed", streams_open(), 0);
    free(opts);
}

/* An input-policy reopen (a file input ending on a live one, say) brings back a digital stream an analog scan row left
   open, as an unmute does, in the new policy: the configured digital mode finds it when the scan ends (B8). Kept only
   because it was open, a digital stream that does not reopen is logged and the raw stream the mode writes plays on;
   the reopen succeeds. The unmute treats it the same way. */
static void
test_policy_reopen_keeps_the_streams(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    if (!opts) {
        expect_int("fixture allocated", 0, 1);
        return;
    }
    device_session(opts); /* a live input: asynchronous streams */
    expect_int("a live input's streams are asynchronous", opts->audio_output_async_policy, 1);
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    expect_int("the family switch opens the raw sink", dsd_audio_ensure_analog_output(opts), 0);

    opts->audio_in_type = AUDIO_IN_WAV; /* a file input: synchronous streams */
    reset_backend(0);
    expect_int("the policy reopen", dsd_audio_reconfigure_output_for_input_policy(opts), 0);
    expect_int("the digital stream comes back", opts->audio_out_stream != NULL, 1);
    expect_int("the raw stream comes back", opts->audio_raw_out != NULL, 1);
    expect_int("in the new policy", opts->audio_output_async_policy, 0);
    expect_int("the digital stream opened synchronous", async_of(opts->audio_out_stream), 0);

    opts->audio_in_type = AUDIO_IN_PULSE;
    reset_backend(2); /* raw opens first, the kept digital stream fails */
    expect_int("a kept digital stream that does not reopen", dsd_audio_reconfigure_output_for_input_policy(opts), 0);
    expect_int("leaves the raw stream playing", opts->audio_raw_out != NULL, 1);
    expect_int("and no digital stream", opts->audio_out_stream == NULL, 1);

    /* The unmute: the same rule. */
    expect_int("the digital stream back", dsd_audio_ensure_digital_output(opts, NULL), 0);
    reset_backend(2);
    expect_int("an unmute whose kept digital stream fails", dsd_audio_reopen_output(opts, NULL), 0);
    expect_int("plays the raw stream", opts->audio_raw_out != NULL && opts->audio_out_stream == NULL, 1);

    /* A digital mode's own digital stream is needed: its failure fails the reopen. */
    opts->analog_only = 0;
    reset_backend(2);
    expect_int("a needed digital stream that does not reopen", dsd_audio_reopen_output(opts, NULL), -1);
    closeAudioOutput(opts);
    expect_int("every stream closed", streams_open(), 0);
    free(opts);
}

/* A config naming the device that plays opens only the streams its mode writes that are missing, beside the ones that
   play, in their policy; one that does not open fails, and the others play on. */
static void
test_open_missing_streams(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    if (!opts) {
        expect_int("fixture allocated", 0, 1);
        return;
    }
    device_session(opts);
    dsd_audio_stream* const playing = opts->audio_out_stream;
    const int playing_policy = opts->audio_output_async_policy;
    opts->monitor_input_audio = 1;
    opts->audio_in_type = AUDIO_IN_WAV; /* the input now asks for the other policy, which a reconfigure brings */
    reset_backend(0);
    expect_int("the missing raw stream opens", dsd_audio_open_missing_output(opts, NULL), 0);
    expect_int("only it", g_opens, 1);
    expect_int("nothing closes", g_closes, 0);
    expect_int("the digital stream plays on", opts->audio_out_stream == playing, 1);
    expect_int("the raw stream is there", opts->audio_raw_out != NULL, 1);
    if (opts->audio_raw_out) {
        expect_str("on the device set", device_of(opts->audio_raw_out), "Speaker A");
        expect_int("in the policy of the stream that plays", async_of(opts->audio_raw_out), playing_policy);
    }
    expect_int("whose policy stays recorded", opts->audio_output_async_policy, playing_policy);
    opts->audio_in_type = AUDIO_IN_PULSE;
    reset_backend(0);
    expect_int("nothing missing", dsd_audio_open_missing_output(opts, NULL), 0);
    expect_int("opens nothing", g_opens, 0);

    dsd_audio_close(opts->audio_raw_out);
    opts->audio_raw_out = NULL;
    reset_backend(1);
    expect_int("a missing stream that does not open", dsd_audio_open_missing_output(opts, NULL), -1);
    expect_int("leaves the digital stream playing", opts->audio_out_stream == playing, 1);

    /* Both missing (a failed reopen left none): both open before either is installed. */
    closeAudioOutput(opts);
    reset_backend(2);
    expect_int("a second missing stream that does not open", dsd_audio_open_missing_output(opts, NULL), -1);
    expect_int("installs neither", opts->audio_out_stream == NULL && opts->audio_raw_out == NULL, 1);
    expect_int("and closes the one that opened", streams_open(), 0);
    reset_backend(0);
    expect_int("both missing streams open", dsd_audio_open_missing_output(opts, NULL), 0);
    expect_int("both installed", opts->audio_out_stream != NULL && opts->audio_raw_out != NULL, 1);
    closeAudioOutput(opts);
    expect_int("every stream closed", streams_open(), 0);
    free(opts);
}

/* After a device switch a digital session holds an idle raw stream too. An unmute reopens the digital stream the mode
   writes first, then the idle raw one: one that does not reopen is logged and the digital one plays, and where only one
   stream reopens it is the digital one. */
static void
test_reopen_needs_what_the_mode_writes(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    if (!opts) {
        expect_int("fixture allocated", 0, 1);
        return;
    }
    device_session(opts);
    reset_backend(0);
    expect_int("a device switch", dsd_audio_switch_output_device(opts, "Speaker B"), 0);
    reset_backend(0);
    expect_int("an unmute", dsd_audio_reopen_output(opts, NULL), 0);
    expect_int("brings back the digital stream and the idle raw one",
               opts->audio_out_stream != NULL && opts->audio_raw_out != NULL, 1);
    expect_int("both reopened", g_opens, 2);
    reset_backend(0);
    g_fail_rate = 48000; /* the idle raw stream fails */
    expect_int("an unmute whose idle raw stream fails", dsd_audio_reopen_output(opts, NULL), 0);
    expect_int("tried both", g_opens, 2);
    expect_int("plays the digital stream", opts->audio_out_stream != NULL, 1);
    expect_int("without the raw one", opts->audio_raw_out == NULL, 1);
    reset_backend(0);
    expect_int("the raw stream back", dsd_audio_ensure_analog_output(opts), 0);
    reset_backend(2); /* only the first reopen succeeds */
    expect_int("an unmute where one stream reopens", dsd_audio_reopen_output(opts, NULL), 0);
    expect_int("reopens the digital one first", rate_of(opts->audio_out_stream), 8000);
    expect_int("and the idle raw one fails after it", opts->audio_raw_out == NULL, 1);
    closeAudioOutput(opts);
    expect_int("every stream closed", streams_open(), 0);
    free(opts);
}

/* The input-policy reopen reads no decoder state, so an open raw stream (an EDACS session's analog voice, which writes
   it without -8) is needed there: one that does not reopen fails the reopen, as it always did. */
static void
test_policy_reopen_needs_an_open_raw_stream(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    if (!opts) {
        expect_int("fixture allocated", 0, 1);
        return;
    }
    device_session(opts);
    reset_backend(0);
    expect_int("a device switch", dsd_audio_switch_output_device(opts, "Speaker B"), 0);
    opts->audio_in_type = AUDIO_IN_WAV;
    reset_backend(0);
    g_fail_rate = 48000; /* the raw stream fails, whichever opens first */
    expect_int("an open raw stream that does not reopen", dsd_audio_reconfigure_output_for_input_policy(opts), -1);
    expect_int("fails the reopen", opts->audio_raw_out == NULL && opts->audio_out_stream == NULL, 1);
    free(opts);
}

int
main(void) {
    test_moves_the_running_output();
    test_failed_open_changes_nothing();
    test_names_and_modes();
    test_reopen_keeps_the_streams();
    test_policy_reopen_keeps_the_streams();
    test_open_missing_streams();
    test_reopen_needs_what_the_mode_writes();
    test_policy_reopen_needs_an_open_raw_stream();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stdout, "CORE_AUDIO_SWITCH_OUTPUT: OK\n");
    return 0;
}
