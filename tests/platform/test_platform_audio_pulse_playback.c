// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The PulseAudio backend with the real libpulse and the real pump, against a stand-in server (fake_pulse_server.h):
   an output named opens on that sink or fails (issue #1058), and a server that stops answering holds neither an open,
   a write, a drain, a close nor a listing for longer than its bound (issue #1068).

   The backend is compiled into this test with shorter bounds than it ships with (tests/CMakeLists.txt sets them), each
   far below the 30 s after which libpulse itself gives a request up, so a bound that is gone shows. One case runs per
   process, named by the argument, and each is a CTest of its own. */

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <pulse/def.h>
#include <pulse/error.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/platform/audio.h"
#include "dsd-neo/platform/file_compat.h"
#include "dsd-neo/platform/posix_compat.h"
#include "dsd-neo/platform/timing.h"
#include "fake_pulse_server.h"
#include "test_env.h"
#include "test_support.h"

#define MS        1000000ULL

/* No more than a loaded machine needs to do something that waits for nobody. */
#define PROMPT_MS 900U

static const fake_pulse_device k_speakers = {41U, "speakers"};
static const fake_pulse_device k_headset = {595U, "headset"};
static const fake_pulse_device k_sinks[] = {{41U, "speakers"}, {595U, "headset"}};
static const fake_pulse_device k_sources[] = {{50U, "microphone"}, {57U, "line-in"}};
static const int16_t k_audio[48000] = {0};

enum { CHUNK = 960 }; /* what the pump writes at once: 20 ms */

static uint64_t
ms_since(uint64_t start_ns) {
    return (dsd_time_monotonic_ns() - start_ns) / MS;
}

/* Wait for @p condition, which another thread brings about, for as long as a slow machine may take. */
#define WAIT_FOR(condition)                                                                                            \
    do {                                                                                                               \
        const uint64_t wait_start = dsd_time_monotonic_ns();                                                           \
        while (!(condition)) {                                                                                         \
            assert(ms_since(wait_start) < 20000U);                                                                     \
            dsd_sleep_ms(2);                                                                                           \
        }                                                                                                              \
    } while (0)

static dsd_audio_params
params_for(const char* device, int async_output) {
    dsd_audio_params params;
    DSD_MEMSET(&params, 0, sizeof params);
    params.sample_rate = 48000;
    params.channels = 1;
    params.bits_per_sample = 16;
    params.device = device;
    params.app_name = "dsd-neo-test";
    params.async_output = async_output;
    return params;
}

static dsd_audio_stream*
open_output(const char* device, int async_output) {
    const dsd_audio_params params = params_for(device, async_output);
    return dsd_audio_open_output(&params);
}

static dsd_audio_stream*
must_open(const char* device, int async_output) {
    dsd_audio_stream* stream = open_output(device, async_output);
    if (stream == NULL) {
        DSD_FPRINTF(stderr, "open failed: %s\n", dsd_audio_get_error());
    }
    assert(stream != NULL);
    return stream;
}

static int
is_down(dsd_audio_stream* stream) {
    dsd_audio_output_health health;
    const int rc = dsd_audio_output_health_get(stream, &health);
    assert(rc == 0);
    return health.down;
}

static uint64_t
failures(dsd_audio_stream* stream) {
    dsd_audio_output_health health;
    const int rc = dsd_audio_output_health_get(stream, &health);
    assert(rc == 0);
    return health.failures;
}

/* Feed the output until its device has failed @p count times in all (it can be up again by then: the first reopen comes
   at once). */
static void
feed_until_failed(dsd_audio_stream* stream, uint64_t count) {
    const uint64_t start = dsd_time_monotonic_ns();
    while (failures(stream) < count) {
        assert(ms_since(start) < 20000U);
        (void)dsd_audio_write(stream, k_audio, CHUNK);
        dsd_sleep_ms(5);
    }
}

/* Feed the output until it is up and takes audio. */
static void
feed_until_up(dsd_audio_stream* stream) {
    const uint64_t start = dsd_time_monotonic_ns();
    while (dsd_audio_write(stream, k_audio, CHUNK) != CHUNK || is_down(stream)) {
        assert(ms_since(start) < 20000U);
        dsd_sleep_ms(5);
    }
}

/* Play until the output is drained again: after a drain that ran out of time it is not before it has taken 2 s of
   audio. */
static void
play_until_drained(dsd_audio_stream* stream) {
    const uint64_t start = dsd_time_monotonic_ns();
    while (dsd_audio_drain(stream) != 0) {
        assert(ms_since(start) < 20000U);
        assert(dsd_audio_write(stream, k_audio, CHUNK) == CHUNK);
        dsd_sleep_ms(20);
    }
}

static void
assert_fails(const char* device, const char* why) {
    const int asked = fake_pulse_look().asked;
    assert(open_output(device, 1) == NULL);
    if (strcmp(dsd_audio_get_error(), why) != 0) {
        DSD_FPRINTF(stderr, "\"%s\": got \"%s\", expected \"%s\"\n", device, dsd_audio_get_error(), why);
        assert(!"another error");
    }
    assert(fake_pulse_look().asked == asked); /* nothing was played anywhere */
}

/* ---- Issue #1058: which sink ---- */

/* No sink named: the server's default, which the stream may be moved from, asked for as ever. */
static void
case_default_follows_the_server(void) {
    static const char* const names[] = {NULL, "", "@DEFAULT_SINK@"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        dsd_audio_stream* stream = must_open(names[i], 1);
        const fake_pulse_seen seen = fake_pulse_look();
        assert(strcmp(seen.device, i == 2U ? "@DEFAULT_SINK@" : "") == 0);
        assert(seen.dont_move == 0 && seen.adjust_latency == 1);
        assert(seen.tlength == 12000U && seen.prebuf == 5760U);
        fake_pulse_move(&k_headset);
        const uint64_t before = seen.bytes;
        assert(dsd_audio_write(stream, k_audio, CHUNK) == CHUNK);
        assert(dsd_audio_drain(stream) == 0);
        assert(fake_pulse_look().bytes >= before + CHUNK * sizeof(int16_t));
        assert(!is_down(stream));
        dsd_audio_close(stream);
    }
}

/* A sink named, by name or index, is connected to by its name and pinned, with the buffer that gives the latency an
   output that is not pinned gets: (125 ms + 2 * 20 ms) / 2 = 82.5 ms. */
static void
case_named_is_pinned(void) {
    static const char* const names[] = {"headset", "595"};
    for (int loose = 0; loose < 2; loose++) {
        fake_pulse_set_loose(loose);
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
            dsd_audio_stream* stream = must_open(names[i], 1);
            const fake_pulse_seen seen = fake_pulse_look();
            assert(strcmp(seen.device, "headset") == 0);
            assert(seen.dont_move == 1 && seen.adjust_latency == 0);
            assert(seen.tlength == 7920U && seen.prebuf == 5760U);
            assert(dsd_audio_write(stream, k_audio, CHUNK) == CHUNK);
            assert(dsd_audio_drain(stream) == 0);
            dsd_audio_close(stream);
        }
    }
}

/* Issue #1093: an output asked to start at once starts with its first 20 ms block, on the default sink and on one named,
   also when its device is reopened; any other waits for 60 ms (the two cases above). */
static void
case_start_at_once(void) {
    static const char* const names[] = {NULL, "headset"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        for (int async_output = 0; async_output < 2; async_output++) {
            dsd_audio_params params = params_for(names[i], async_output);
            params.start_at_once = 1;
            dsd_audio_stream* stream = dsd_audio_open_output(&params);
            assert(stream != NULL);
            const fake_pulse_seen first = fake_pulse_look();
            assert(first.prebuf == CHUNK * sizeof(int16_t) && first.tlength == (names[i] != NULL ? 7920U : 12000U));
            fake_pulse_kill_stream();
            feed_until_failed(stream, 1U);
            feed_until_up(stream);
            const fake_pulse_seen again = fake_pulse_look();
            assert(again.connections > first.connections);
            assert(again.prebuf == first.prebuf && again.tlength == first.tlength);
            dsd_audio_close(stream);
        }
    }
}

/* A sink nobody has fails the open, also on a server that would play the stream on its default sink. */
static void
case_missing_fails(void) {
    for (int loose = 0; loose < 2; loose++) {
        fake_pulse_set_loose(loose);
        assert_fails("nobody", "No output device is named \"nobody\"");
        assert_fails("41abc", "No output device is named \"41abc\"");
        assert_fails("0", "No output device is named \"0\"");
        assert_fails("0x29", "No output device is named \"0x29\"");
    }
}

/* A server that hangs up or refuses is told apart from one without the sink. */
static void
case_open_says_what_failed(void) {
    fake_pulse_set_fault(FAKE_PULSE_SINK_QUERY, FAKE_PULSE_REFUSE);
    assert_fails("headset", pa_strerror(PA_ERR_ACCESS));
    fake_pulse_set_fault(FAKE_PULSE_SINK_QUERY, FAKE_PULSE_HANG_UP);
    assert_fails("headset", pa_strerror(PA_ERR_CONNECTIONTERMINATED));
    fake_pulse_set_fault(FAKE_PULSE_AUTH, FAKE_PULSE_REFUSE);
    assert_fails("headset", pa_strerror(PA_ERR_ACCESS));
}

/* The server attaches the stream to another sink and reports no move. */
static void
case_attached_elsewhere_fails(void) {
    fake_pulse_set_attach("speakers");
    assert(open_output("headset", 1) == NULL);
    assert(strcmp(dsd_audio_get_error(), "The sound server plays output for \"headset\" on \"speakers\"") == 0);
    fake_pulse_set_attach("headset");
    dsd_audio_close(must_open("headset", 1));
    fake_pulse_set_attach(NULL);

    fake_pulse_set_attach(NULL);

    /* Two sinks of one name: a stream connected by the name gets the first, which is not the one with this index. */
    static const fake_pulse_device twins[] = {{41U, "speakers"}, {595U, "speakers"}};
    fake_pulse_set_sinks(twins, 2U);
    assert(open_output("595", 1) == NULL);
    assert(
        strcmp(dsd_audio_get_error(), "The sound server plays output for device 595 on another one named \"speakers\"")
        == 0);
    dsd_audio_close(must_open("41", 1));

    /* A sink whose name is longer than one can be asked for by is opened by its index. */
    static char long_name[DSD_AUDIO_DEVICE_NAME_MAX + 100];
    DSD_MEMSET(long_name, 'n', sizeof long_name - 1U);
    const fake_pulse_device longest = {41U, long_name};
    fake_pulse_set_sinks(&longest, 1U);
    dsd_audio_close(must_open("41", 1));
    assert(strcmp(fake_pulse_look().device, long_name) == 0);
}

/* A sink that goes before anything was played is noticed with no write to fail, and the output is up again once the
   sink is back, before there is audio for it. */
static void
case_unplugged_while_idle(void) {
    dsd_audio_stream* stream = must_open("headset", 1);
    fake_pulse_set_sinks(&k_speakers, 1U);
    fake_pulse_kill_stream();
    WAIT_FOR(is_down(stream));
    fake_pulse_set_sinks(k_sinks, 2U);
    WAIT_FOR(!is_down(stream));
    assert(failures(stream) == 1U && fake_pulse_look().bytes == 0U);
    assert(dsd_audio_write(stream, k_audio, CHUNK) == CHUNK);
    WAIT_FOR(fake_pulse_look().bytes >= CHUNK * sizeof(int16_t));
    dsd_audio_close(stream);
}

/* A drain that finds the device gone has it reopened, however often drains come. */
static void
case_drain_finds_it_gone(void) {
    for (int async_output = 0; async_output < 2; async_output++) {
        dsd_audio_stream* stream = must_open("headset", async_output);
        fake_pulse_kill_stream();
        const uint64_t start = dsd_time_monotonic_ns();
        while (failures(stream) == 0U) {
            assert(ms_since(start) < 20000U);
            (void)dsd_audio_drain(stream);
            dsd_sleep_ms(20);
        }
        feed_until_up(stream);
        dsd_audio_close(stream);
    }
}

/* A sink that goes takes the output down, which comes back with it and never plays on another. */
static void
case_unplugged_and_back(void) {
    fake_pulse_set_loose(1);
    dsd_audio_stream* stream = must_open("headset", 1);
    feed_until_up(stream);
    fake_pulse_set_sinks(&k_speakers, 1U);
    fake_pulse_kill_stream();
    feed_until_failed(stream, 1U);
    const int connections = fake_pulse_look().connections;
    WAIT_FOR(fake_pulse_look().connections >= connections + 2);
    assert(fake_pulse_look().asked == 1);
    dsd_audio_output_health health;
    assert(dsd_audio_output_health_get(stream, &health) == 0);
    assert(health.down == 1 && health.failures == 1U);
    assert(strcmp(health.error, "No output device is named \"headset\"") == 0);
    fake_pulse_set_sinks(k_sinks, 2U);
    feed_until_up(stream);
    assert(strcmp(fake_pulse_look().device, "headset") == 0);
    dsd_audio_close(stream);
}

/* A sink given by its index is looked for by its name from then on: the index can be another one's after a restart. */
static void
case_index_reopens_by_name(void) {
    static const fake_pulse_device renumbered[] = {{595U, "speakers"}, {41U, "headset"}};
    dsd_audio_stream* stream = must_open("595", 1);
    fake_pulse_set_sinks(renumbered, 2U);
    fake_pulse_kill_stream();
    feed_until_failed(stream, 1U);
    feed_until_up(stream);
    const fake_pulse_seen seen = fake_pulse_look();
    assert(seen.asked >= 2 && strcmp(seen.device, "headset") == 0);
    dsd_audio_close(stream);

    /* A sink whose name is such an index is that sink, found by its name; once gone, the sink with that index is not
       taken for it. */
    static const fake_pulse_device odd[] = {{595U, "speakers"}, {41U, "595"}};
    fake_pulse_set_sinks(odd, 2U);
    stream = must_open("595", 1);
    assert(strcmp(fake_pulse_look().device, "595") == 0);
    fake_pulse_set_sinks(odd, 1U);
    fake_pulse_kill_stream();
    feed_until_failed(stream, 1U);
    const int asked = fake_pulse_look().asked;
    const int connections = fake_pulse_look().connections;
    WAIT_FOR(fake_pulse_look().connections >= connections + 2);
    assert(fake_pulse_look().asked == asked && is_down(stream));
    dsd_audio_close(stream);
}

/* A pinned stream the server moves anyway fails, moved away and back too, and is opened again on its sink. */
static void
case_moved_off_reopens(void) {
    for (int back = 0; back < 2; back++) {
        dsd_audio_stream* stream = must_open("headset", 1);
        feed_until_up(stream);
        const int asked = fake_pulse_look().asked;
        fake_pulse_move(&k_speakers);
        if (back) {
            fake_pulse_move(&k_headset);
        }
        feed_until_failed(stream, 1U);
        feed_until_up(stream);
        const fake_pulse_seen seen = fake_pulse_look();
        assert(seen.asked > asked && strcmp(seen.device, "headset") == 0);
        dsd_audio_close(stream);
    }
}

/* ---- Issue #1068: a server that stops answering ---- */

static void
open_times_out(const char* device) {
    const uint64_t start = dsd_time_monotonic_ns();
    assert(open_output(device, 1) == NULL);
    const uint64_t took = ms_since(start);
    assert(took >= PULSE_PLAYBACK_OPEN_TIMEOUT_MS - 50U && took < 20000U);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_TIMEOUT)) == 0);
    WAIT_FOR(fake_pulse_look().clients == 0); /* it hung up */
}

static void
case_open_stalled_at_connect(void) {
    fake_pulse_set_fault(FAKE_PULSE_AUTH, FAKE_PULSE_STALL);
    open_times_out(NULL);
}

static void
case_open_stalled_at_client_name(void) {
    fake_pulse_set_fault(FAKE_PULSE_CLIENT_NAME, FAKE_PULSE_STALL);
    open_times_out(NULL);
}

static void
case_open_stalled_at_sink_query(void) {
    fake_pulse_set_fault(FAKE_PULSE_SINK_QUERY, FAKE_PULSE_STALL);
    open_times_out("headset");
}

static void
case_open_stalled_at_stream(void) {
    fake_pulse_set_fault(FAKE_PULSE_CREATE, FAKE_PULSE_STALL);
    open_times_out("headset");
}

/* The bound is for the whole open: connecting takes three answers (the connection, then two requests), which come
   within it, and the sink and the stream one each, which no longer do. */
static void
case_open_bound_covers_every_stage(void) {
    fake_pulse_set_delay_ms(PULSE_PLAYBACK_OPEN_TIMEOUT_MS * 2U / 9U);
    open_times_out("headset");
}

/* The pump waits in a write to a server that takes only part of it: closing ends the wait. */
static void
case_close_ends_a_write(void) {
    const uint32_t taken = 1000U;
    fake_pulse_set_appetite(taken, 0);
    dsd_audio_stream* stream = must_open("headset", 1);
    assert(dsd_audio_write(stream, k_audio, (size_t)4 * CHUNK) == 4 * CHUNK);
    WAIT_FOR(fake_pulse_look().bytes == taken);
    /* A wait of the pump has no bound: not the one of a blocking write, after which it would have reopened. */
    dsd_sleep_ms(DSD_PULSE_OUTPUT_WRITE_TIMEOUT_MS + 300U);
    assert(!is_down(stream) && failures(stream) == 0U && fake_pulse_look().connections == 1);
    const uint64_t start = dsd_time_monotonic_ns();
    dsd_audio_close(stream);
    assert(ms_since(start) < PROMPT_MS);
    WAIT_FOR(fake_pulse_look().clients == 0);
}

/* The pump waits in the server's part of a drain, then in a reopen: closing ends both. */
static void
case_close_ends_a_drain_and_a_reopen(void) {
    fake_pulse_set_fault(FAKE_PULSE_DRAIN, FAKE_PULSE_STALL);
    dsd_audio_stream* stream = must_open("headset", 1);
    assert(dsd_audio_drain(stream) == -1);
    uint64_t start = dsd_time_monotonic_ns();
    dsd_audio_close(stream);
    assert(ms_since(start) < PROMPT_MS);

    fake_pulse_set_fault(FAKE_PULSE_NOTHING, FAKE_PULSE_STALL);
    stream = must_open("headset", 1);
    feed_until_up(stream);
    const int connections = fake_pulse_look().connections;
    fake_pulse_set_fault(FAKE_PULSE_AUTH, FAKE_PULSE_STALL);
    fake_pulse_kill_stream();
    feed_until_failed(stream, 1U);
    WAIT_FOR(fake_pulse_look().connections > connections);
    start = dsd_time_monotonic_ns();
    dsd_audio_close(stream);
    assert(ms_since(start) < PROMPT_MS);
}

/* A drain the server does not answer returns within its bound and takes the device down. The output opens again, and is
   not drained again before it has played for a while: a server that opens streams and plays nothing costs one wait. */
static void
case_drain_is_bounded_once(void) {
    fake_pulse_set_fault(FAKE_PULSE_DRAIN, FAKE_PULSE_STALL);
    dsd_audio_stream* stream = must_open("headset", 1);
    assert(dsd_audio_write(stream, k_audio, CHUNK) == CHUNK);
    uint64_t start = dsd_time_monotonic_ns();
    assert(dsd_audio_drain(stream) == -1);
    const uint64_t took = ms_since(start);
    assert(took >= DSD_PULSE_OUTPUT_DRAIN_TIMEOUT_MS - 50U && took < 20000U);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_TIMEOUT)) == 0);
    assert(failures(stream) == 1U);
    feed_until_up(stream);

    start = dsd_time_monotonic_ns();
    assert(dsd_audio_drain(stream) == -1);
    assert(ms_since(start) < PROMPT_MS);
    assert(fake_pulse_look().drains == 1);

    fake_pulse_set_fault(FAKE_PULSE_NOTHING, FAKE_PULSE_STALL);
    play_until_drained(stream);
    assert(failures(stream) == 1U);

    /* A failure of another kind leaves nothing out: what is played after it is drained at once. */
    fake_pulse_kill_stream();
    feed_until_failed(stream, 2U);
    feed_until_up(stream);
    assert(dsd_audio_drain(stream) == 0);
    dsd_audio_close(stream);
}

/* The same with the pump still waiting to hand over what the drain is for: that is dropped, the part of a chunk the
   server had not taken included, not played late. */
static void
case_drain_behind_a_stuck_write(void) {
    fake_pulse_set_appetite(1000U, 0);
    dsd_audio_stream* stream = must_open("headset", 1);
    assert(dsd_audio_write(stream, k_audio, (size_t)4 * CHUNK) == 4 * CHUNK);
    assert(dsd_audio_drain(stream) == -1);
    assert(failures(stream) == 1U);
    WAIT_FOR(!is_down(stream));
    assert(fake_pulse_look().bytes == 1000U);
    fake_pulse_ask_for(1U << 20);
    dsd_sleep_ms(200);
    assert(fake_pulse_look().bytes == 1000U);
    feed_until_up(stream);
    WAIT_FOR(fake_pulse_look().bytes >= 1000U + CHUNK * sizeof(int16_t));
    dsd_audio_close(stream);
}

/* Blocking output: a write the server takes nothing of fails within its bound, and the device is reopened; a drain it
   does not answer costs its caller one wait. */
static void
case_blocking_output_is_bounded(void) {
    fake_pulse_set_appetite(1000U, 0);
    dsd_audio_stream* stream = must_open("headset", 0);
    uint64_t start = dsd_time_monotonic_ns();
    assert(dsd_audio_write(stream, k_audio, CHUNK) == -1);
    uint64_t took = ms_since(start);
    assert(took >= DSD_PULSE_OUTPUT_WRITE_TIMEOUT_MS - 50U && took < 20000U);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_TIMEOUT)) == 0);
    assert(is_down(stream) && fake_pulse_look().bytes == 1000U);

    fake_pulse_set_appetite(1U << 20, 1);
    feed_until_up(stream);
    assert(dsd_audio_drain(stream) == 0);

    fake_pulse_set_fault(FAKE_PULSE_DRAIN, FAKE_PULSE_STALL);
    start = dsd_time_monotonic_ns();
    assert(dsd_audio_drain(stream) == -1);
    took = ms_since(start);
    assert(took >= DSD_PULSE_OUTPUT_DRAIN_TIMEOUT_MS - 50U && took < 20000U);
    assert(is_down(stream));
    feed_until_up(stream);
    start = dsd_time_monotonic_ns();
    assert(dsd_audio_drain(stream) == -1);
    assert(ms_since(start) < PROMPT_MS);
    dsd_audio_close(stream);
}

static void*
trickle(void* arg) {
    (void)arg;
    for (int i = 0; i < 5; i++) {
        dsd_sleep_ms(DSD_PULSE_OUTPUT_WRITE_TIMEOUT_MS / 3U);
        fake_pulse_ask_for(400U);
    }
    return NULL;
}

/* The bound of a blocking write is on a server that takes nothing: one that takes a little at a time is waited for. */
static void
case_slow_blocking_write_goes_on(void) {
    fake_pulse_set_appetite(0U, 0);
    dsd_audio_stream* stream = must_open("headset", 0);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, trickle, NULL) == 0);
    assert(dsd_audio_write(stream, k_audio, 1000) == 1000);
    assert(pthread_join(thread, NULL) == 0);
    WAIT_FOR(fake_pulse_look().bytes == 2000U);
    dsd_audio_close(stream);
}

/* ---- Listing devices ---- */

static void
listing_times_out(dsd_audio_device* inputs, dsd_audio_device* outputs) {
    const uint64_t start = dsd_time_monotonic_ns();
    assert(dsd_audio_enumerate_devices(inputs, outputs, 4) == -1);
    const uint64_t took = ms_since(start);
    assert(took >= DSD_PULSE_ENUM_TIMEOUT_MS - 50U && took < 20000U);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_TIMEOUT)) == 0);
}

/* A listing asks for what its caller wants and no more, and a server that does not answer fails it in time. */
static void
case_listing_is_bounded(void) {
    dsd_audio_device inputs[4];
    dsd_audio_device outputs[4];
    assert(dsd_audio_enumerate_devices(inputs, outputs, 4) == 0);
    assert(strcmp(outputs[0].name, "speakers") == 0 && outputs[1].index == 595 && !outputs[2].initialized);
    assert(strcmp(inputs[0].name, "microphone") == 0 && inputs[1].index == 57 && !inputs[2].initialized);
    assert(dsd_audio_enumerate_devices(inputs, NULL, 4) == 0);
    assert(dsd_audio_enumerate_devices(NULL, outputs, 4) == 0);
    fake_pulse_seen seen = fake_pulse_look();
    assert(seen.sink_lists == 2 && seen.source_lists == 2);
    assert(strcmp(outputs[1].name, "headset") == 0 && strcmp(inputs[1].name, "line-in") == 0);

    fake_pulse_set_fault(FAKE_PULSE_SOURCE_LIST, FAKE_PULSE_STALL);
    assert(dsd_audio_enumerate_devices(NULL, outputs, 4) == 0);
    listing_times_out(inputs, outputs);
    fake_pulse_set_fault(FAKE_PULSE_SINK_LIST, FAKE_PULSE_STALL);
    listing_times_out(NULL, outputs);
    fake_pulse_set_fault(FAKE_PULSE_AUTH, FAKE_PULSE_STALL);
    listing_times_out(inputs, NULL);
}

/* A listing that failed says so: it is not an empty one. */
static void
case_listing_that_failed(void) {
    static const fake_pulse_request lists[] = {FAKE_PULSE_SINK_LIST, FAKE_PULSE_SOURCE_LIST};
    dsd_audio_device inputs[4];
    dsd_audio_device outputs[4];
    for (size_t i = 0; i < 2U; i++) {
        fake_pulse_set_fault(lists[i], FAKE_PULSE_REFUSE);
        assert(dsd_audio_enumerate_devices(inputs, outputs, 4) == -1);
        assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_ACCESS)) == 0);
        fake_pulse_set_fault(lists[i], FAKE_PULSE_HANG_UP);
        assert(dsd_audio_enumerate_devices(inputs, outputs, 4) == -1);
        assert(strcmp(dsd_audio_get_error(), "PulseAudio connection failed") == 0);
    }
    fake_pulse_set_fault(FAKE_PULSE_AUTH, FAKE_PULSE_HANG_UP);
    assert(dsd_audio_enumerate_devices(inputs, outputs, 4) == -1);
    assert(strcmp(dsd_audio_get_error(), "PulseAudio connection failed") == 0);
    assert(dsd_audio_list_devices() == -1);
}

/* ---- Input ---- */

/* An input name that only starts with digits is no index, and 0 is no name of the default, though a server may read
   them so. */
static void
case_input_name_is_no_index(void) {
    for (int loose = 0; loose < 2; loose++) {
        fake_pulse_set_loose(loose);
        static const char* const refused[] = {"57abc", "+57abc", " 57abc", "0"};
        dsd_audio_params params = params_for(NULL, 0);
        for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
            params.device = refused[i];
            assert(dsd_audio_open_input(&params) == NULL);
            assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_NOENTITY)) == 0);
        }
        params.device = "57";
        dsd_audio_stream* stream = dsd_audio_open_input(&params);
        assert(stream != NULL);
        dsd_audio_close(stream);
        params.device = "line-in";
        stream = dsd_audio_open_input(&params);
        assert(stream != NULL);
        dsd_audio_close(stream);
    }
    static const fake_pulse_device digits = {57U, "4x-line"};
    fake_pulse_set_sources(&digits, 1U);
    const dsd_audio_params params = params_for("4x-line", 0);
    dsd_audio_stream* stream = dsd_audio_open_input(&params);
    assert(stream != NULL);
    dsd_audio_close(stream);
}

/* ---- */

static const struct {
    const char* name;
    void (*run)(void);
} k_cases[] = {
    {"default_follows_the_server", case_default_follows_the_server},
    {"named_is_pinned", case_named_is_pinned},
    {"start_at_once", case_start_at_once},
    {"missing_fails", case_missing_fails},
    {"open_says_what_failed", case_open_says_what_failed},
    {"attached_elsewhere_fails", case_attached_elsewhere_fails},
    {"unplugged_while_idle", case_unplugged_while_idle},
    {"drain_finds_it_gone", case_drain_finds_it_gone},
    {"unplugged_and_back", case_unplugged_and_back},
    {"index_reopens_by_name", case_index_reopens_by_name},
    {"moved_off_reopens", case_moved_off_reopens},
    {"open_stalled_at_connect", case_open_stalled_at_connect},
    {"open_stalled_at_client_name", case_open_stalled_at_client_name},
    {"open_stalled_at_sink_query", case_open_stalled_at_sink_query},
    {"open_stalled_at_stream", case_open_stalled_at_stream},
    {"open_bound_covers_every_stage", case_open_bound_covers_every_stage},
    {"close_ends_a_write", case_close_ends_a_write},
    {"close_ends_a_drain_and_a_reopen", case_close_ends_a_drain_and_a_reopen},
    {"drain_is_bounded_once", case_drain_is_bounded_once},
    {"drain_behind_a_stuck_write", case_drain_behind_a_stuck_write},
    {"blocking_output_is_bounded", case_blocking_output_is_bounded},
    {"slow_blocking_write_goes_on", case_slow_blocking_write_goes_on},
    {"listing_is_bounded", case_listing_is_bounded},
    {"listing_that_failed", case_listing_that_failed},
    {"input_name_is_no_index", case_input_name_is_no_index},
};

static void
write_file(const char* name, const void* data, size_t n) {
    FILE* f = dsd_fopen_private(name, "wb");
    assert(f != NULL);
    assert(fwrite(data, 1, n, f) == n);
    assert(fclose(f) == 0);
}

/* Point libpulse at the stand-in and at files in the temp directory @p dir, so that it reads nothing of the user's,
   starts no server, and leaves nothing behind. */
static void
isolate_client(const char* dir) {
    static const char* const unset[] = {"PULSE_SINK", "PULSE_SOURCE", "PULSE_LATENCY_MSEC", "DISPLAY"};
    for (size_t i = 0; i < sizeof unset / sizeof unset[0]; i++) {
        assert(dsd_test_unsetenv(unset[i]) == 0);
    }
    assert(dsd_test_isolate_env(dir) == 0);
    static const char config[] = "autospawn = no\nenable-shm = no\n";
    static const uint8_t cookie[256] = {0};
    write_file("client.conf", config, sizeof config - 1U);
    write_file("cookie", cookie, sizeof cookie);
    char path[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(path, sizeof path, dir, "client.conf") == 0);
    assert(dsd_test_setenv("PULSE_CLIENTCONFIG", path, 1) == 0);
    assert(dsd_test_path_join(path, sizeof path, dir, "cookie") == 0);
    assert(dsd_test_setenv("PULSE_COOKIE", path, 1) == 0);
    assert(dsd_test_path_join(path, sizeof path, dir, "run") == 0);
    assert(dsd_mkdir(path, 0700) == 0);
    assert(dsd_test_setenv("PULSE_RUNTIME_PATH", path, 1) == 0);
    /* Relative: the temp directory's own path may not fit a socket address. */
    assert(dsd_test_setenv("PULSE_SERVER", "unix:s", 1) == 0);
}

/* Run case @p chosen in the working directory, against the stand-in. */
static int
run_case(size_t chosen) {
    char dir[DSD_TEST_PATH_MAX]; /* absolute, which the temp directory's own path need not be */
    assert(dsd_test_getcwd(dir, sizeof dir) != NULL);
    isolate_client(dir);
    if (fake_pulse_start("s") != 0) {
        DSD_FPRINTF(stderr, "the stand-in server has no socket: %s\n", strerror(errno));
        return 1;
    }
    fake_pulse_set_sinks(k_sinks, 2U);
    fake_pulse_set_sources(k_sources, 2U);
    k_cases[chosen].run();
    fake_pulse_stop();
    return 0;
}

int
main(int argc, char** argv) {
    assert(argc == 2);
    size_t chosen = 0U;
    while (chosen < sizeof k_cases / sizeof k_cases[0] && strcmp(k_cases[chosen].name, argv[1]) != 0) {
        chosen++;
    }
    if (chosen == sizeof k_cases / sizeof k_cases[0]) {
        DSD_FPRINTF(stderr, "no case is named \"%s\"\n", argv[1]);
        return 1;
    }
    /* The case runs in a process of its own, so that one an assertion aborts leaves nothing behind either. */
    dsd_test_temp_cwd cwd;
    assert(dsd_test_temp_cwd_enter(&cwd, "pulse") == 0);
    const pid_t child = fork();
    if (child == 0) {
        (void)alarm(80U); /* before CTest's own timeout, which would end this process's parent only */
        exit(run_case(chosen));
    }
    int status = 0;
    const int ran = child > 0 && waitpid(child, &status, 0) == child;
    static const char* const files[] = {"client.conf", "cookie", "s"};
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        (void)remove(files[i]);
    }
    (void)dsd_test_rmdir("run");
    if (dsd_test_temp_cwd_leave(&cwd) != 0) {
        DSD_FPRINTF(stderr, "%s: files left in %s\n", argv[1], cwd.dir);
        return 1;
    }
    if (!ran || status != 0) {
        DSD_FPRINTF(stderr, "%s: failed (wait status %d)\n", argv[1], status);
        return 1;
    }
    return 0;
}
