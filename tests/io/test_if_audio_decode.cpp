// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The receiver IF audio input end to end (issue #947): dsd-neo's own start (options, bootstrap, the engine run) with
 * `-i ifaudio`, over a test double of the platform audio input that plays receiver IF recordings at real time
 * (rtl_if_audio_test_set_ops()). The arguments are dsd-neo's; the build names the two 48 kHz one-channel IF WAVs
 * (DSD_NEO_TEST_IF_AUDIO_FIRST_WAV, DSD_NEO_TEST_IF_AUDIO_NEXT_WAV, made by tests/io/iq_wav_fixture_tool.c).
 *
 * The double plays the first recording to DSD_IF_AUDIO_TEST_CUT_PERMILLE of its length, mid-call, then reports a loss
 * (dsd_audio_input_loss_count() moves) and holds what is left. The reader reopens the device; the new device delivers
 * 200 ms of silence (the boundary purges the first block or two after the gap with what came before it), nothing until 1.5 s after the open, then the second recording, then silence until the run is stopped. The calls the
 * decoder ends are watched at each state publish (a telemetry hook, on the decoder thread).
 *
 * Checked here: the first recording's call ended before any sample of the second was delivered, within the hold, so at
 * the stream boundary the loss raised, not when the next recording's audio arrived; the decoder took exactly one stream
 * gap; the device was opened twice. The call's own fields and the frames the decoder validated are checked on the
 * output by the test's script (iq_decode_check.cmake).
 */

#include <atomic>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/telemetry.h>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include "rtl_if_audio.h"
#include "test_env.h"

namespace {

constexpr uint64_t kRate = 48000U;
constexpr uint64_t kHoldNs = 1500000000ULL;
constexpr uint64_t kTailNs = 1500000000ULL;

std::vector<int16_t>
read_wav_mono(const char* path) {
    std::vector<int16_t> out;
    FILE* f = path ? dsd_fopen_existing_regular_file(path, "rb") : nullptr;
    if (!f) {
        return out;
    }
    std::vector<unsigned char> bytes;
    unsigned char buf[65536];
    for (;;) {
        const size_t n = fread(buf, 1, sizeof buf, f);
        bytes.insert(bytes.end(), buf, buf + n);
        if (n < sizeof buf) {
            break; /* the end of the file, or an error: either way nothing more is read */
        }
    }
    fclose(f);
    /* RIFF, then chunks: take "data" as 16-bit mono (what the fixture tool writes for these). */
    size_t pos = 12U;
    while (pos + 8U <= bytes.size()) {
        const uint32_t size = (uint32_t)bytes[pos + 4] | ((uint32_t)bytes[pos + 5] << 8)
                              | ((uint32_t)bytes[pos + 6] << 16) | ((uint32_t)bytes[pos + 7] << 24);
        if (memcmp(&bytes[pos], "data", 4) == 0 && pos + 8U + size <= bytes.size()) {
            /* Little-endian samples, whatever the host's order. */
            out.resize(size / 2U);
            for (size_t i = 0U; i < out.size(); i++) {
                const unsigned char* b = &bytes[pos + 8U + i * 2U];
                out[i] = (int16_t)(uint16_t)((unsigned)b[0] | ((unsigned)b[1] << 8));
            }
            return out;
        }
        pos += 8U + size + (size & 1U);
    }
    return out;
}

/* The double: one device at a time, read at real time. */
struct player {
    std::mutex lock;
    std::vector<int16_t> first;
    std::vector<int16_t> next;
    size_t cut = 0U;
    int opens = 0;
    uint64_t losses = 0U;
    uint64_t open_ns = 0U;       /* the device in use opened then */
    uint64_t delivered = 0U;     /* frames this device delivered */
    uint64_t next_first_ns = 0U; /* when the second recording's first sample was delivered (0: not yet) */
    uint64_t next_done_ns = 0U;  /* when its last sample was */
    int fake_stream = 0;
};

player g_player;

std::atomic<uint64_t> g_loss_ns{0U}; /* when the first device reported its loss (0: not yet) */
std::atomic<uint64_t> g_first_call_end_ns{0U};
std::atomic<int> g_first_call_active_at_loss{0}; /* the call that ended was the one active as the loss came */
std::atomic<int> g_first_call_end_reason{-1};
std::atomic<uint64_t> g_first_call_tg{0U};
std::atomic<uint64_t> g_first_call_src{0U};

dsd_audio_stream*
play_open(const dsd_audio_params* params) {
    std::lock_guard<std::mutex> guard(g_player.lock);
    if (params->channels != 2 || params->sample_rate != (int)kRate || !params->exact_device) {
        return nullptr;
    }
    g_player.opens++;
    g_player.open_ns = dsd_realtime_mono_ns();
    g_player.delivered = 0U;
    return reinterpret_cast<dsd_audio_stream*>(&g_player.fake_stream);
}

/* Frames of @p src from @p at, as stereo, into @p buffer. */
size_t
play_copy(const std::vector<int16_t>& src, uint64_t at, size_t frames, int16_t* buffer) {
    size_t n = 0U;
    for (; n < frames && at + n < src.size(); n++) {
        buffer[n * 2U] = src[at + n];
        buffer[n * 2U + 1U] = src[at + n];
    }
    return n;
}

/* The first device: the first recording to the cut, then a loss and nothing. */
int
play_first(int16_t* buffer, size_t frames, uint64_t due) {
    if (g_player.delivered >= g_player.cut) {
        if (g_player.losses == 0U) {
            g_player.losses = 1U;
            g_loss_ns.store(dsd_realtime_mono_ns());
        }
        return 0;
    }
    const uint64_t want = (due < g_player.cut ? due : g_player.cut) - g_player.delivered;
    const size_t n = play_copy(g_player.first, g_player.delivered, want < frames ? (size_t)want : frames, buffer);
    g_player.delivered += n;
    return (int)n;
}

/* The device the reader reopened: 200 ms of silence, the hold, the second recording, then silence until stopped. */
int
play_next(int16_t* buffer, size_t frames, uint64_t due, uint64_t now_ns) {
    const uint64_t silence = kRate / 5U;
    if (g_player.delivered < silence) {
        const uint64_t want = silence - g_player.delivered;
        const size_t n = want < frames ? (size_t)want : frames;
        DSD_MEMSET(buffer, 0, n * 2U * sizeof(int16_t));
        g_player.delivered += n;
        return (int)n;
    }
    if (now_ns - g_player.open_ns < kHoldNs) {
        return 0;
    }
    const uint64_t hold_frames = kHoldNs * kRate / 1000000000ULL;
    const uint64_t at = g_player.delivered - silence;
    const uint64_t played_due = due > hold_frames + silence ? due - hold_frames - silence : 0U;
    if (at < g_player.next.size()) {
        const uint64_t want = played_due > at ? played_due - at : 0U;
        const size_t n = play_copy(g_player.next, at, want < frames ? (size_t)want : frames, buffer);
        if (n > 0U && g_player.next_first_ns == 0U) {
            g_player.next_first_ns = now_ns;
        }
        g_player.delivered += n;
        if (at + n >= g_player.next.size()) {
            g_player.next_done_ns = now_ns;
        }
        return (int)n;
    }
    if (now_ns - g_player.next_done_ns > kTailNs) {
        dsd_exitflag_store(1);
    }
    const uint64_t want = due > g_player.delivered + hold_frames ? due - g_player.delivered - hold_frames : 0U;
    const size_t n = want < frames ? (size_t)want : frames;
    DSD_MEMSET(buffer, 0, n * 2U * sizeof(int16_t));
    g_player.delivered += n;
    return (int)n;
}

int
play_read_held(dsd_audio_stream* stream, int16_t* buffer, size_t frames, int recover) {
    (void)stream;
    (void)recover;
    std::lock_guard<std::mutex> guard(g_player.lock);
    const uint64_t now_ns = dsd_realtime_mono_ns();
    const uint64_t due = (now_ns - g_player.open_ns) * kRate / 1000000000ULL;
    return g_player.opens == 1 ? play_first(buffer, frames, due) : play_next(buffer, frames, due, now_ns);
}

int
play_loss_count(const dsd_audio_stream* stream, uint64_t* out) {
    (void)stream;
    std::lock_guard<std::mutex> guard(g_player.lock);
    *out = g_player.opens == 1 ? g_player.losses : 0U;
    return 0;
}

void
play_close(dsd_audio_stream* stream) {
    (void)stream;
}

const char*
play_error(void) {
    return "";
}

const rtl_if_audio_ops kPlayerOps = {play_open,  play_read_held, play_loss_count, play_close,
                                     play_error, nullptr,        nullptr,         nullptr};

uint64_t g_gap_seq_at_start = 0U;

/* The epoch of the call each slot had active at the last publish (0: none), on the decoder thread. */
uint64_t g_active_epoch[2] = {0U, 0U};
uint64_t g_active_tg[2] = {0U, 0U};
uint64_t g_active_src[2] = {0U, 0U};
/* The epoch each slot had active at the last publish before the loss was reported (0: none). */
uint64_t g_epoch_at_loss[2] = {0U, 0U};

/* Each state publish (on the decoder thread; the frame sync publishes every 50 ms while samples flow, so within the
   silence the reopened device delivers first): the first call seen active and then ended, or replaced, is noted, with
   the time it was first seen gone and whether it was the call active as the loss came. */
void
on_publish(const dsd_state* state) {
    const int loss_seen = g_loss_ns.load() != 0U;
    for (uint8_t slot = 0U; slot < 2U; slot++) {
        dsd_call_snapshot call;
        const int have = state ? dsd_call_state_get(state, slot, &call) : 0;
        const int active = have > 0 && call.phase == DSD_CALL_PHASE_ACTIVE && call.ota_target_id != 0U;
        const uint64_t epoch = active ? call.epoch : 0U;
        if (g_active_epoch[slot] != 0U && epoch != g_active_epoch[slot] && g_first_call_end_ns.load() == 0U) {
            g_first_call_tg.store(g_active_tg[slot]);
            g_first_call_src.store(g_active_src[slot]);
            const int ended_here = have > 0 && call.phase == DSD_CALL_PHASE_ENDED && call.epoch == g_active_epoch[slot];
            g_first_call_end_reason.store(ended_here ? (int)call.end_reason : -1);
            g_first_call_active_at_loss.store(loss_seen && g_active_epoch[slot] == g_epoch_at_loss[slot] ? 1 : 0);
            g_first_call_end_ns.store(dsd_realtime_mono_ns());
        }
        if (!loss_seen) {
            g_epoch_at_loss[slot] = epoch;
        }
        g_active_epoch[slot] = epoch;
        g_active_tg[slot] = active ? call.ota_target_id : 0U;
        g_active_src[slot] = active ? call.ota_source_id : 0U;
    }
}

int
on_start(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)context;
    g_gap_seq_at_start = state->rtl_stream_gap_seq;
    const dsd_telemetry_hooks hooks = {on_publish, NULL, NULL};
    dsd_telemetry_hooks_set(hooks);
    return 0;
}

} // namespace

int
main(int argc, char** argv) {
    g_player.first = read_wav_mono(DSD_NEO_TEST_IF_AUDIO_FIRST_WAV);
    g_player.next = read_wav_mono(DSD_NEO_TEST_IF_AUDIO_NEXT_WAV);
    const char* cut_text = getenv("DSD_IF_AUDIO_TEST_CUT_PERMILLE");
    char* cut_end = nullptr;
    const long permille = cut_text ? strtol(cut_text, &cut_end, 10) : 600L;
    if (cut_text && (cut_end == cut_text || *cut_end != '\0')) {
        DSD_FPRINTF(stderr, "IF_AUDIO_TEST: DSD_IF_AUDIO_TEST_CUT_PERMILLE is no number\n");
        return 2;
    }
    if (g_player.first.empty() || g_player.next.empty() || permille <= 0 || permille >= 1000) {
        DSD_FPRINTF(stderr,
                    "IF_AUDIO_TEST: the IF WAVs %s and %s (48 kHz, one channel) did not read, or "
                    "DSD_IF_AUDIO_TEST_CUT_PERMILLE is not 1..999\n",
                    DSD_NEO_TEST_IF_AUDIO_FIRST_WAV, DSD_NEO_TEST_IF_AUDIO_NEXT_WAV);
        return 2;
    }
    g_player.cut = g_player.first.size() * (size_t)permille / 1000U;
    rtl_if_audio_test_set_ops(&kPlayerOps);
    /* The caller's config stays out (--no-config does nothing): the start would load it, and the exit autosave write
       this run's settings over it. */
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");

    dsd_opts* opts = static_cast<dsd_opts*>(calloc(1, sizeof(dsd_opts)));
    dsd_state* state = static_cast<dsd_state*>(calloc(1, sizeof(dsd_state)));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    int exit_rc = 1;
    int rc = 1;
    if (!state->init_failed
        && dsd_runtime_bootstrap(argc, argv, opts, state, NULL, &exit_rc) == DSD_BOOTSTRAP_CONTINUE) {
        const dsd_engine_lifecycle_hooks hooks = {on_start, NULL, NULL};
        rc = dsd_engine_run_with_lifecycle(opts, state, &hooks);
    } else {
        rc = exit_rc;
        dsd_engine_release_outputs(opts, state);
    }
    const uint64_t gaps = state->rtl_stream_gap_seq - g_gap_seq_at_start;
    freeState(state);
    freeOpts(opts);
    free(opts);
    free(state);

    int failures = 0;
    const uint64_t end_ns = g_first_call_end_ns.load();
    const uint64_t next_ns = g_player.next_first_ns;
    if (g_player.opens != 2) {
        DSD_FPRINTF(stderr, "IF_AUDIO_TEST FAIL: the device opened %d times, want 2 (the start and the reopen)\n",
                    g_player.opens);
        failures++;
    }
    const uint64_t loss_ns = g_loss_ns.load();
    if (end_ns == 0U || next_ns == 0U || loss_ns == 0U || end_ns < loss_ns || end_ns >= next_ns
        || !g_first_call_active_at_loss.load()) {
        DSD_FPRINTF(
            stderr,
            "IF_AUDIO_TEST FAIL: the first recording's call ended at %llu ns (%s), the loss came at %llu ns, the next "
            "recording began at %llu ns: the call active at the loss did not end at it\n",
            (unsigned long long)end_ns,
            g_first_call_active_at_loss.load() ? "the call active at the loss" : "another call",
            (unsigned long long)loss_ns, (unsigned long long)next_ns);
        failures++;
    }
    if (gaps != 1U) {
        DSD_FPRINTF(stderr, "IF_AUDIO_TEST FAIL: the decoder took %llu stream gaps, want 1\n",
                    (unsigned long long)gaps);
        failures++;
    }
    printf("IF_AUDIO_TEST: call TGT=%llu SRC=%llu ended (reason %d) %.3f s before the next recording; %llu gap(s)\n",
           (unsigned long long)g_first_call_tg.load(), (unsigned long long)g_first_call_src.load(),
           g_first_call_end_reason.load(), end_ns && next_ns > end_ns ? (double)(next_ns - end_ns) / 1e9 : 0.0,
           (unsigned long long)gaps);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "IF_AUDIO_TEST FAIL: the run returned %d\n", rc);
        failures++;
    }
    return failures == 0 ? 0 : 1;
}
