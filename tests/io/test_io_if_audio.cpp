// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A receiver's IF audio input's reader (issue #947, rtl_if_audio.h) against a test double of the platform audio input
 * (rtl_if_audio_test_set_ops()), writing into a real input ring.
 *
 * Pinned: the open asks for exactly the device named at 48 kHz, 16-bit stereo, then once mono; the lanes reach the
 * converter (a tone on the right lane comes out under right and mix, not left, at its offset from the IF); a read that
 * fails closes the device and reopens it at once, then after the I/Q stream's backoff; a loss count that moves (on a
 * poll that read audio, or none) drops that read and every read still queued in the device, reopens it, and runs the
 * stream boundary before the first sample of the new device, with the converter reset; a stop is prompt in a stalled
 * read, waits for an open in progress and closes a device that opened as it landed; a full ring drops whole blocks; a
 * stream of zeros converts to zeros; a first open that fails fails the create; a backend that reports no loss count
 * cannot run the input.
 */

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/real_if_settings.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/io/iq_net.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/io/rtl_device.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/io/rtl_stream_fwd.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/console_line.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/input_ring.h>
#include <dsd-neo/runtime/log.h>
#include <memory>
#include <mutex>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "rtl_if_audio.h"
#include "rtl_stream_test_support.h"

struct rtl_device;
struct rtl_if_audio;

namespace {
/* The log, every line to stderr as it is, and the error lines kept for the cases that check them. */
std::mutex g_log_lock;
std::string g_error_log;
} // namespace

namespace {
void log_capture(dsd_neo_log_level_t level, const char* format, va_list ap) DSD_ATTR_FORMAT(printf, 2, 0);

void
log_capture(dsd_neo_log_level_t level, const char* format, va_list ap) {
    char text[1024];
    (void)DSD_VSNPRINTF(text, sizeof text, format, ap);
    DSD_FPRINTF(stderr, "%s", text);
    if (level == LOG_LEVEL_ERROR) {
        std::lock_guard<std::mutex> guard(g_log_lock);
        g_error_log += text;
    }
}
} // namespace

void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    log_capture(level, format, ap);
    va_end(ap);
}

/* The tune path's continuation (rtl_stream_tune_impl()) reaches the logger through this entry. */
void
dsd_neo_log_write_as(dsd_console_kind kind, dsd_neo_log_level_t level, const char* format, ...) {
    (void)kind;
    va_list ap;
    va_start(ap, format);
    log_capture(level, format, ap);
    va_end(ap);
}

namespace {

constexpr uint64_t kWaitMs = 5000U;
constexpr uint32_t kRate = 48000U;
constexpr double kPi = 3.14159265358979323846;

uint64_t
now_ms(void) {
    return dsd_realtime_mono_ms();
}

template <typename Pred>
bool
wait_until(Pred pred, uint64_t timeout_ms) {
    const uint64_t deadline = now_ms() + timeout_ms;
    while (now_ms() < deadline) {
        if (pred()) {
            return true;
        }
        dsd_sleep_ms(1U);
    }
    return pred();
}

/* ---- The audio input double ---- */

struct fake_stream {
    int channels = 0;
};

struct fake_audio {
    std::mutex lock;
    std::condition_variable cv;
    /* Reads queued in the open device, each interleaved at its channels; taken one per poll. */
    std::deque<std::vector<int16_t>> queued;
    /* Called with the lock held when a stereo open succeeds, to queue the new device's audio. */
    void (*on_open)(fake_audio* f) = nullptr;
    int stereo_fails = 0;      /* stereo opens to refuse (-1 for every one) */
    int mono_fails = 0;        /* mono opens to refuse (-1 for every one) */
    int open_blocks = 0;       /* opens wait for release_open */
    bool close_blocks = false; /* closes wait for release_close */
    bool release_close = false;
    bool in_close = false;
    bool release_open = false; /* the blocked open may return */
    bool release_succeeds = true;
    bool helper_cancel = false; /* a helper thread waiting for in_open gives up */
    bool in_open = false;
    int fail_next_read = 0;
    /* The open handle's loss count, which starts at loss_at_open (then 0 again) on each open, as a backend's does. */
    uint64_t losses = 0U;
    uint64_t loss_at_open = 0U;
    /* The count moves as the next queued read is taken, under the same lock as the read. */
    bool loss_with_next_dequeue = false;
    /* The process's exit is latched as the next queued read is taken: a stop that lands during that poll. */
    bool exit_with_next_dequeue = false;
    /* A device with nothing queued delivers 480 frames of silence per poll instead of nothing. */
    bool endless = false;
    bool loss_unsupported = false;
    int opens = 0;
    int open_attempts = 0;
    int closes = 0;
    int reads = 0;
    std::vector<uint64_t> open_times_ms;
    std::vector<uint64_t> read_failure_times_ms;   /* when each failed read returned */
    std::vector<uint64_t> stereo_attempt_times_ms; /* when each open attempt (stereo first) began, failed or not */
    uint64_t hold_next_read_ms = 0U;               /* the next read with audio queued returns it only after this long */
    /* The next loss count queues these reads and counts a loss once it has sampled the count it returns. */
    bool inject_loss_after_count = false;
    std::vector<std::vector<int16_t>> inject_reads;
    /* The backend start and the reader thread's audio state (rtl_if_audio_ops::init, thread_enter, thread_leave). */
    bool init_fails = false;
    bool init_exits = false; /* the process exit lands while the backend starts */
    int inits = 0;
    std::thread::id init_thread;
    int enters = 0;
    int leaves = 0;
    std::thread::id enter_thread;
    std::thread::id leave_thread;
    int open_attempts_at_enter = -1;
    int closes_at_leave = -1;
    int left_with = -2;
    dsd_audio_params last_params{};
    std::string last_device;
    std::vector<int> open_channels;
    /* Every open's device and exact flag, in order: no open may name another receiver, or allow a near match. */
    std::vector<std::string> open_devices;
    std::vector<int> open_exact;
    fake_stream stream;
};

fake_audio* g_fake = nullptr;
/* The double the test that runs made: the reader thread reaches it through g_fake, so it lives here, not on the test's
   stack. A test takes a fresh one with fresh_fake(); it is freed when the next test takes its own. */
std::unique_ptr<fake_audio> g_fake_owned;

fake_audio&
fresh_fake() {
    g_fake_owned = std::make_unique<fake_audio>();
    g_fake = g_fake_owned.get();
    return *g_fake;
}

/* Calls that reached a double with arguments the reader must never pass (counted on the reader thread). */
std::atomic<int> g_bad_calls{0};

dsd_audio_stream*
fake_open(const dsd_audio_params* params) {
    fake_audio* f = g_fake;
    std::unique_lock<std::mutex> guard(f->lock);
    f->open_attempts++;
    if (params->channels == 2) {
        f->stereo_attempt_times_ms.push_back(now_ms()); /* each reopen attempt starts with the stereo open */
    }
    f->last_params = *params;
    f->last_device = params->device ? params->device : "";
    f->open_channels.push_back(params->channels);
    f->open_devices.push_back(f->last_device);
    f->open_exact.push_back(params->exact_device);
    if (f->open_blocks > 0) {
        f->open_blocks--;
        f->in_open = true;
        f->cv.notify_all();
        f->cv.wait(guard, [f] { return f->release_open; });
        f->release_open = false;
        f->in_open = false;
        if (!f->release_succeeds) {
            return nullptr;
        }
    }
    int* fails = params->channels == 2 ? &f->stereo_fails : &f->mono_fails;
    if (*fails != 0) {
        if (*fails > 0) {
            (*fails)--;
        }
        return nullptr;
    }
    f->opens++;
    f->open_times_ms.push_back(now_ms());
    f->stream.channels = params->channels;
    f->queued.clear();
    f->losses = f->loss_at_open;
    f->loss_at_open = 0U;
    if (f->on_open) {
        f->on_open(f);
    }
    return reinterpret_cast<dsd_audio_stream*>(&f->stream);
}

int
fake_read_held(dsd_audio_stream* stream, int16_t* buffer, size_t frames, int recover) {
    fake_audio* f = g_fake;
    if (recover != 0 || stream != reinterpret_cast<dsd_audio_stream*>(&f->stream)) {
        g_bad_calls.fetch_add(1);
        return -1;
    }
    std::unique_lock<std::mutex> guard(f->lock);
    f->reads++;
    if (f->hold_next_read_ms > 0U && !f->queued.empty()) {
        /* A host that holds the read until audio comes: no empty poll in between. */
        const uint64_t hold_ms = f->hold_next_read_ms;
        f->hold_next_read_ms = 0U;
        guard.unlock();
        dsd_sleep_ms((unsigned)hold_ms);
        guard.lock();
    }
    if (f->fail_next_read > 0) {
        f->fail_next_read--;
        f->read_failure_times_ms.push_back(now_ms());
        return -1;
    }
    if (f->queued.empty()) {
        if (!f->endless) {
            return 0;
        }
        f->queued.push_back(std::vector<int16_t>((size_t)480U * (size_t)f->stream.channels, 0));
    }
    std::vector<int16_t> read = f->queued.front();
    f->queued.pop_front();
    if (f->loss_with_next_dequeue) {
        f->loss_with_next_dequeue = false;
        f->losses++;
    }
    if (f->exit_with_next_dequeue) {
        f->exit_with_next_dequeue = false;
        dsd_exitflag_store(1);
    }
    const size_t ch = (size_t)f->stream.channels;
    const size_t n = read.size() / ch < frames ? read.size() / ch : frames;
    DSD_MEMCPY(buffer, read.data(), n * ch * sizeof(int16_t));
    return (int)n;
}

int
fake_loss_count(const dsd_audio_stream* stream, uint64_t* out) {
    (void)stream;
    fake_audio* f = g_fake;
    std::lock_guard<std::mutex> guard(f->lock);
    if (f->loss_unsupported) {
        *out = 0U;
        return -1;
    }
    *out = f->losses;
    if (f->inject_loss_after_count) {
        /* Between polls, deterministically: after this poll's count is sampled, before the next read. */
        f->inject_loss_after_count = false;
        for (auto& read : f->inject_reads) {
            f->queued.push_back(std::move(read));
        }
        f->inject_reads.clear();
        f->losses++;
    }
    return 0;
}

void
fake_close(dsd_audio_stream* stream) {
    (void)stream;
    fake_audio* f = g_fake;
    std::unique_lock<std::mutex> guard(f->lock);
    if (f->close_blocks) {
        f->close_blocks = false;
        f->in_close = true;
        f->cv.notify_all();
        f->cv.wait(guard, [f] { return f->release_close; });
        f->release_close = false;
        f->in_close = false;
    }
    f->closes++;
    f->queued.clear();
}

const char*
fake_error(void) {
    return "no such device";
}

int
fake_init(void) {
    fake_audio* f = g_fake;
    std::lock_guard<std::mutex> guard(f->lock);
    f->inits++;
    f->init_thread = std::this_thread::get_id();
    if (f->init_exits) {
        dsd_exitflag_store(1);
    }
    return f->init_fails ? -1 : 0;
}

int
fake_thread_enter(void) {
    fake_audio* f = g_fake;
    std::lock_guard<std::mutex> guard(f->lock);
    f->enters++;
    f->enter_thread = std::this_thread::get_id();
    f->open_attempts_at_enter = f->open_attempts;
    return 1;
}

void
fake_thread_leave(int entered) {
    fake_audio* f = g_fake;
    std::lock_guard<std::mutex> guard(f->lock);
    f->leaves++;
    f->leave_thread = std::this_thread::get_id();
    f->closes_at_leave = f->closes;
    f->left_with = entered;
}

const rtl_if_audio_ops kFakeOps = {fake_open,  fake_read_held, fake_loss_count,   fake_close,
                                   fake_error, fake_init,      fake_thread_enter, fake_thread_leave};

/* ---- Audio ---- */

/* @p frames frames of a real tone at @p hz on the lanes @p left / @p right of a stereo read (amplitude 0.5). */
std::vector<int16_t>
tone_read(double hz, size_t frames, uint64_t* phase_frame, int left, int right) {
    std::vector<int16_t> out(frames * 2U, 0);
    for (size_t i = 0; i < frames; i++) {
        const double v = 0.5 * cos(2.0 * kPi * hz * (double)(*phase_frame + i) / (double)kRate);
        const int16_t s = (int16_t)lrint(v * 32767.0);
        out[i * 2U] = left ? s : 0;
        out[i * 2U + 1U] = right ? s : 0;
    }
    *phase_frame += frames;
    return out;
}

/* ---- The reader under test ---- */

struct boundary_log {
    std::atomic<int> count{0};
    std::atomic<uint64_t> frames_at{0};
    rtl_if_audio* a = nullptr;
};

void
on_boundary(const char* reason, void* ctx) {
    auto* b = static_cast<boundary_log*>(ctx);
    if (!reason || strcmp(reason, RTL_STREAM_GAP_REASON_NET_RECONNECT) != 0) {
        g_bad_calls.fetch_add(1);
    }
    rtl_if_audio_state st;
    rtl_if_audio_get_state(b->a, &st);
    b->frames_at.store(st.frames_read);
    b->count.fetch_add(1);
}

/* The reader's config: @p device at @p lane, every rate @p dsp_rate_hz, its boundary noted in @p log. */
rtl_if_audio_config
reader_config(const char* device, uint8_t lane, uint32_t dsp_rate_hz, boundary_log* log) {
    rtl_if_audio_config cfg;
    DSD_SNPRINTF(cfg.spec.device, sizeof cfg.spec.device, "%s", device);
    dsd_real_if_settings_default(&cfg.if_settings);
    cfg.if_settings.lane = lane;
    cfg.dsp_input_rate_hz = dsp_rate_hz;
    cfg.final_dsp_rate_hz = dsp_rate_hz;
    cfg.on_boundary = on_boundary;
    cfg.boundary_ctx = log;
    return cfg;
}

/* One at a time: the double's calls reach the rig alive now (g_fake). */
struct rig {
    fake_audio& fake;
    input_ring_state ring;
    boundary_log boundary;
    rtl_if_audio* a = nullptr;
    uint32_t if_hz = 0U; /* the IF to convert; 0 keeps reader_config()'s */

    rig() : fake(fresh_fake()) {}

    ~rig() {
        rtl_if_audio_destroy(a);
        input_ring_destroy(&ring);
        rtl_if_audio_test_set_ops(nullptr);
        g_fake = nullptr;
    }

    bool
    create(const char* device, uint8_t lane, size_t ring_floats = 1U << 16, uint32_t dsp_rate_hz = kRate) {
        if (input_ring_init(&ring, ring_floats) != 0) {
            return false;
        }
        rtl_if_audio_test_set_ops(&kFakeOps);
        rtl_if_audio_config cfg = reader_config(device, lane, dsp_rate_hz, &boundary);
        if (if_hz != 0U) {
            cfg.if_settings.if_hz = if_hz;
        }
        a = rtl_if_audio_create(&cfg, &ring);
        boundary.a = a;
        return a != nullptr;
    }

    rtl_if_audio_state
    state() const {
        rtl_if_audio_state st;
        rtl_if_audio_get_state(a, &st);
        return st;
    }

    void
    queue(std::vector<int16_t> read) {
        std::lock_guard<std::mutex> guard(fake.lock);
        fake.queued.push_back(std::move(read));
    }

    size_t
    queued() {
        std::lock_guard<std::mutex> guard(fake.lock);
        return fake.queued.size();
    }

    /* Every complex sample the ring holds now. */
    std::vector<float>
    drain() {
        std::vector<float> out;
        std::vector<float> buf(4096);
        while (input_ring_used(&ring) > 0U) {
            const int n = input_ring_read_block(&ring, buf.data(), buf.size());
            if (n <= 0) {
                break;
            }
            out.insert(out.end(), buf.begin(), buf.begin() + n);
        }
        return out;
    }
};

int g_failures = 0;

void
expect(bool ok, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

/* Every open the double saw named @p device exactly (none the default, none a near match). */
bool
every_open_names(fake_audio& fake, const char* device) {
    std::lock_guard<std::mutex> guard(fake.lock);
    if (fake.open_devices.empty() || fake.open_devices.size() != fake.open_exact.size()) {
        return false;
    }
    for (size_t i = 0; i < fake.open_devices.size(); i++) {
        if (fake.open_devices[i] != device || fake.open_exact[i] != 1) {
            return false;
        }
    }
    return true;
}

/* The mean phase step of the complex samples @p iq (from @p skip on), in Hz at kRate, and their mean power. */
void
tone_stats(const std::vector<float>& iq, size_t skip, double* out_hz, double* out_power) {
    double step = 0.0;
    double power = 0.0;
    size_t n = 0U;
    for (size_t i = skip + 1U; i < iq.size() / 2U; i++) {
        const double ar = iq[(i - 1U) * 2U];
        const double ai = iq[(i - 1U) * 2U + 1U];
        const double br = iq[i * 2U];
        const double bi = iq[i * 2U + 1U];
        step += atan2(bi * ar - br * ai, br * ar + bi * ai);
        power += br * br + bi * bi;
        n++;
    }
    *out_hz = n ? step / (double)n * (double)kRate / (2.0 * kPi) : 0.0;
    *out_power = n ? power / (double)n : 0.0;
}

/* ---- Cases ---- */

/* The open asks for the device named, whole (a ':' kept), exactly, at 48 kHz, 16-bit stereo. */
void
test_open_params(void) {
    {
        rig r;
        expect(r.create("Receiver: USB Audio CODEC", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
        expect(r.fake.last_params.sample_rate == 48000 && r.fake.last_params.channels == 2
                   && r.fake.last_params.bits_per_sample == 16 && r.fake.last_params.exact_device == 1,
               "48 kHz, 16-bit stereo, exact");
        expect(r.fake.last_device == "Receiver: USB Audio CODEC", "the device is named whole");
        expect(r.state().channels == 2 && r.state().opens == 1U, "one stereo open");
    }
    rig d;
    expect(d.create("", DSD_REAL_IF_SETTINGS_LANE_MIX), "the default device opens");
    expect(d.fake.last_device.empty() && d.fake.last_params.exact_device == 1, "the default input, exactly");
}

/* A tone on the right lane only: mix and right carry it at its offset from the 12 kHz IF, left does not. */
void
test_lanes_and_conversion(void) {
    const uint8_t lanes[] = {DSD_REAL_IF_SETTINGS_LANE_MIX, DSD_REAL_IF_SETTINGS_LANE_RIGHT,
                             DSD_REAL_IF_SETTINGS_LANE_LEFT};
    double power[3] = {0.0, 0.0, 0.0};
    for (int k = 0; k < 3; k++) {
        rig r;
        expect(r.create("Receiver", lanes[k]), "the create opens");
        uint64_t phase = 0U;
        for (int i = 0; i < 20; i++) {
            r.queue(tone_read(12000.0 + 1000.0, 960U, &phase, 0, 1));
        }
        expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
        expect(wait_until([&] { return r.state().frames_read == (uint64_t)20U * 960U; }, kWaitMs),
               "every frame is read");
        expect(wait_until([&] { return r.state().blocks_written >= 70U; }, kWaitMs), "blocks reach the ring");
        const std::vector<float> iq = r.drain();
        double hz = 0.0;
        tone_stats(iq, 1024U, &hz, &power[k]);
        if (k < 2) {
            expect(fabs(hz - 1000.0) < 20.0, "the tone comes out at +1 kHz");
        }
        expect(r.state().boundaries == 0U && r.state().losses == 0U, "no boundary on a clean read");
    }
    /* mix: the tone at half its level ((L + R) / 2); right: whole; left: nothing. */
    expect(power[1] > 0.1 && fabs(power[0] / power[1] - 0.25) < 0.02, "mix carries half the right lane");
    expect(power[2] < power[1] * 1e-6, "left carries nothing");
}

/* A read that fails closes the device and reopens it at once; when the reopen fails it retries after 200 ms, then
   400 ms; the boundary runs before the first sample of the reopened device. */
void
test_read_failure_and_backoff(void) {
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    uint64_t phase = 0U;
    r.queue(tone_read(13000.0, 960U, &phase, 1, 1));
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    int channels = 0;
    expect(wait_until(
               [&] { return rtl_stream_if_audio_state(&channels) == RTL_IF_AUDIO_STATE_RECEIVING && channels == 2; },
               kWaitMs),
           "the input reads receiving, two channels");
    expect(r.state().frames_read == 960U, "the first read is taken");
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.stereo_fails = 2;
        r.fake.mono_fails = 2;
        r.fake.on_open = [](fake_audio* f) {
            uint64_t p = 0U;
            f->queued.push_back(tone_read(13000.0, 960U, &p, 1, 1));
        };
        r.fake.fail_next_read = 1;
    }
    expect(wait_until([] { return rtl_stream_if_audio_state(nullptr) == RTL_IF_AUDIO_STATE_REOPENING; }, kWaitMs),
           "the input reads reopening while the device is down");
    expect(wait_until([&] { return r.state().opens == 2U; }, kWaitMs), "the device reopens");
    expect(wait_until([&] { return r.state().frames_read == 1920U; }, kWaitMs), "the reopened device is read");
    const rtl_if_audio_state st = r.state();
    expect(st.read_failures == 1U, "one failed read");
    expect(st.open_failures == 2U, "two reopen attempts failed");
    std::vector<uint64_t> times;
    int attempts = 0;
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        times = r.fake.open_times_ms;
        attempts = r.fake.open_attempts;
    }
    expect(attempts == 1 + 2 + 2 + 1, "stereo then mono at each failed attempt");
    expect(times.size() == 2U, "the device opened twice");
    std::vector<uint64_t> tries;
    std::vector<uint64_t> failed;
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        tries = r.fake.stereo_attempt_times_ms;
        failed = r.fake.read_failure_times_ms;
    }
    /* Each wait measured from the attempt that failed: the first reopen at once after the failed read, then 200 ms,
       then 400 ms (two equal waits, or none, fail). */
    expect(tries.size() == 4U && failed.size() == 1U,
           "the first open, and three reopen attempts after one failed read");
    if (tries.size() == 4U && failed.size() == 1U) {
        expect(tries[1] - failed[0] < 150U, "the first reopen attempt is at once");
        expect(tries[2] - tries[1] >= 190U, "the second waits 200 ms after the first failed");
        expect(tries[3] - tries[2] >= 390U, "the third waits 400 ms after the second failed");
    }
    expect(r.boundary.count.load() == 1 && r.boundary.frames_at.load() == 960U,
           "the boundary runs before the reopened device's first sample");
    expect(st.converter_resets == 1U, "the converter starts over");
    expect(every_open_names(r.fake, "Receiver"),
           "every open, the failed and mono ones too, names the receiver exactly");
}

/* A loss reported after a read (more than one read of old audio still queued in the device), and one reported on a
   poll that read nothing: each drops the read it came with and the device with what it still holds, reopens it, and
   runs the boundary before the new device's first sample. */
void
test_loss_drops_and_reopens(void) {
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    uint64_t phase = 0U;
    for (int i = 0; i < 2; i++) {
        r.queue(tone_read(13000.0, 480U, &phase, 1, 1));
    }
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([&] { return r.state().frames_read == 960U; }, kWaitMs), "the clean reads are taken");
    {
        /* Four reads queue at once; the loss is counted as the first is taken. */
        std::lock_guard<std::mutex> guard(r.fake.lock);
        for (int i = 0; i < 4; i++) {
            r.fake.queued.push_back(tone_read(13000.0, 480U, &phase, 1, 1));
        }
        r.fake.loss_with_next_dequeue = true;
        r.fake.on_open = [](fake_audio* f) {
            uint64_t p = 0U;
            f->queued.push_back(tone_read(13000.0, 480U, &p, 1, 1));
        };
    }
    expect(wait_until([&] { return r.state().opens == 2U && r.state().frames_read == 1440U; }, kWaitMs),
           "the device reopens and its new audio is read");
    rtl_if_audio_state st = r.state();
    expect(st.losses == 1U && st.reads_dropped == 1U, "the read the loss came with is dropped");
    expect(st.frames_read == 1440U, "no read of old audio still queued reaches the converter");
    expect(r.boundary.count.load() == 1 && r.boundary.frames_at.load() == 960U, "the boundary runs before it");
    expect(st.converter_resets == 1U, "the converter starts over");

    /* A poll that reads nothing still compares the count. */
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.losses++;
    }
    expect(wait_until([&] { return r.state().opens == 3U && r.state().frames_read == 1920U; }, kWaitMs),
           "a loss on an empty poll reopens too");
    st = r.state();
    expect(st.losses == 2U && st.reads_dropped == 1U, "an empty poll drops nothing");
    expect(r.boundary.count.load() == 2 && r.boundary.frames_at.load() == 1440U, "and the boundary runs again");

    /* A loss counted between polls with old audio still queued behind it (a move the backend counted before the next
       read): the read that comes with it goes, the device and what it still holds go with it, and the new handle's
       first sample follows one boundary. */
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        for (int i = 0; i < 3; i++) {
            r.fake.inject_reads.push_back(tone_read(13000.0, 480U, &phase, 1, 1));
        }
        r.fake.inject_loss_after_count = true;
    }
    expect(wait_until([&] { return r.state().opens == 4U && r.state().frames_read == 2400U; }, kWaitMs),
           "the device reopens and only its new audio is read");
    st = r.state();
    expect(st.losses == 3U && st.reads_dropped == 2U && st.frames_read == 2400U,
           "the old reads queued behind the loss never reach the converter");
    expect(r.boundary.count.load() == 3 && r.boundary.frames_at.load() == 1920U,
           "one boundary before the new handle's first sample");
    expect(every_open_names(r.fake, "Receiver"), "every reopen names the receiver exactly");
}

/* A loss already counted when the first poll of a new handle asks (a suspend just after the capture started): the
   count starts at 0 at each open, so it is a loss like any other, and what that handle read goes. */
void
test_loss_before_the_first_poll(void) {
    rig r;
    r.fake.loss_at_open = 1U;
    r.fake.on_open = [](fake_audio* f) {
        uint64_t p = 0U;
        f->queued.push_back(tone_read(13000.0, 960U, &p, 1, 1));
    };
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([&] { return r.state().opens == 2U && r.state().frames_read == 960U; }, kWaitMs),
           "the lossy handle is reopened and only the new one is read");
    const rtl_if_audio_state st = r.state();
    expect(st.losses == 1U && st.reads_dropped == 1U, "the lossy handle's read is dropped");
    expect(r.boundary.count.load() == 1 && r.boundary.frames_at.load() == 0U, "the boundary runs before the new one");
}

/* A device that opens and fails its first read each time is reopened at once only the first time; then after
   200 ms and 400 ms, as for an open that fails, until audio is accepted. */
void
test_backoff_across_opens(void) {
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.fail_next_read = 3;
        r.fake.on_open = [](fake_audio* f) {
            uint64_t p = 0U;
            f->queued.push_back(tone_read(13000.0, 960U, &p, 1, 1));
        };
    }
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([&] { return r.state().opens == 4U && r.state().frames_read == 960U; }, kWaitMs),
           "the device is read once a read succeeds");
    std::vector<uint64_t> times;
    std::vector<uint64_t> failed;
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        times = r.fake.open_times_ms;
        failed = r.fake.read_failure_times_ms;
    }
    expect(times.size() == 4U && failed.size() == 3U, "four opens, three failed reads");
    if (times.size() == 4U && failed.size() == 3U) {
        /* Each wait is measured from the failed read that set it off, not from the device's first open. */
        expect(times[1] - failed[0] < 150U, "the first reopen is at once");
        expect(times[2] - failed[1] >= 190U, "the second waits 200 ms");
        expect(times[3] - failed[2] >= 390U, "the third waits 400 ms");
    }
}

/* The reopen backoff's requested waits (rtl_if_audio_test_set_backoff()), recorded on the reader thread; each wait is
   taken as 0 ms, so a sequence that would take seconds of real waits runs at once. */
struct backoff_log {
    std::mutex lock;
    std::vector<unsigned> waits;
};

unsigned
record_backoff(unsigned requested_ms, void* ctx) {
    auto* log = static_cast<backoff_log*>(ctx);
    std::lock_guard<std::mutex> guard(log->lock);
    log->waits.push_back(requested_ms);
    return 0U;
}

std::vector<unsigned>
backoff_waits(backoff_log& log) {
    std::lock_guard<std::mutex> guard(log.lock);
    return log.waits;
}

/* Issue #1027 (test item 3): the exact waits the backoff asks for. Twelve reopens that fail after a read failed: none
   before the first, then 200 ms more per attempt up to the 2000 ms cap, which holds. Once audio is accepted the outage
   is over: the next failed read reopens at once again, and a reopen that fails then waits 200 ms. */
void
test_backoff_requested_waits(void) {
    backoff_log log;
    rtl_if_audio_test_set_backoff(record_backoff, &log);
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    rtl_if_audio_test_set_backoff(nullptr, nullptr);
    uint64_t phase = 0U;
    r.queue(tone_read(13000.0, 960U, &phase, 1, 1));
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([&] { return r.state().frames_read == 960U; }, kWaitMs), "the first read is taken");
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.stereo_fails = 12;
        r.fake.mono_fails = 12;
        r.fake.on_open = [](fake_audio* f) {
            uint64_t p = 0U;
            f->queued.push_back(tone_read(13000.0, 960U, &p, 1, 1));
        };
        r.fake.fail_next_read = 1;
    }
    expect(wait_until([&] { return r.state().frames_read == 1920U; }, kWaitMs), "the device reopens and is read");
    const std::vector<unsigned> want = {200U, 400U, 600U, 800U, 1000U, 1200U, 1400U, 1600U, 1800U, 2000U, 2000U, 2000U};
    expect(backoff_waits(log) == want, "200 ms more per failed attempt, held at 2000 ms");
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.stereo_fails = 1;
        r.fake.mono_fails = 1;
        r.fake.fail_next_read = 1;
    }
    expect(wait_until([&] { return r.state().frames_read == 2880U; }, kWaitMs), "the device reopens again");
    std::vector<unsigned> again = want;
    again.push_back(200U);
    expect(backoff_waits(log) == again, "accepted audio ends the outage: the next one starts from 200 ms");
}

/* Issue #1027 (test item 3): a device that opens and fails its first read each time keeps the outage's count across
   its opens: exactly 200 ms, then 400 ms. */
void
test_backoff_requested_across_opens(void) {
    backoff_log log;
    rtl_if_audio_test_set_backoff(record_backoff, &log);
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    rtl_if_audio_test_set_backoff(nullptr, nullptr);
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.fail_next_read = 3;
        r.fake.on_open = [](fake_audio* f) {
            uint64_t p = 0U;
            f->queued.push_back(tone_read(13000.0, 960U, &p, 1, 1));
        };
    }
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([&] { return r.state().opens == 4U && r.state().frames_read == 960U; }, kWaitMs),
           "the device is read once a read succeeds");
    const std::vector<unsigned> want = {200U, 400U};
    expect(backoff_waits(log) == want, "the count survives an open whose first read fails");
}

/* A stop that lands during the first poll of a reopened device: what that poll read goes, and no boundary runs. */
void
test_stop_during_final_poll(void) {
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.fail_next_read = 1;
        r.fake.on_open = [](fake_audio* f) {
            uint64_t p = 0U;
            f->queued.push_back(tone_read(13000.0, 960U, &p, 1, 1));
            f->exit_with_next_dequeue = true;
        };
    }
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([] { return rtl_stream_if_audio_state(nullptr) == RTL_IF_AUDIO_STATE_STOPPED; }, kWaitMs),
           "the reader ends on the stop");
    dsd_exitflag_store(0);
    expect(r.state().opens == 2U, "the device reopened");
    expect(r.state().frames_read == 0U, "the poll the stop landed in is not taken");
    expect(r.boundary.count.load() == 0, "no boundary runs after the stop");
}

/* The stream the decoder asks for (rtl_device_has_stream()): none while the device is down or reopening, nor from a
   stall, until a block of what came after reached the ring. */
/* The device tests' ring: static, as the stream's own is (rtl_sdr_fm.cpp), since the device keeps its address. One
   test at a time inits and destroys it. */
input_ring_state g_device_ring;

void
test_availability(void) {
    fake_audio& fake = fresh_fake();
    input_ring_state& ring = g_device_ring;
    expect(input_ring_init(&ring, 1U << 16) == 0, "the ring");
    rtl_if_audio_test_set_ops(&kFakeOps);
    boundary_log log;
    const rtl_if_audio_config cfg = reader_config("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX, kRate, &log);
    struct rtl_device* dev = rtl_device_create_if_audio(&cfg, &ring);
    expect(dev != nullptr, "the device opens");
    if (!dev) {
        input_ring_destroy(&ring);
        g_fake = nullptr;
        return;
    }
    rtl_if_audio* a = rtl_device_if_audio(dev);
    log.a = a;
    auto blocks = [&] {
        rtl_if_audio_state st;
        rtl_if_audio_get_state(a, &st);
        return st.blocks_written;
    };
    auto queue = [&](size_t frames) {
        std::lock_guard<std::mutex> guard(fake.lock);
        uint64_t p = 0U;
        fake.queued.push_back(tone_read(13000.0, frames, &p, 1, 1));
    };
    expect(rtl_device_has_stream(dev) == 0, "no stream before a block");
    queue(960U);
    expect(rtl_device_start_async(dev, 0U) == 0, "the device starts");
    expect(wait_until([&] { return rtl_device_has_stream(dev) == 1; }, kWaitMs), "a stream once a block is written");
    {
        std::lock_guard<std::mutex> guard(fake.lock);
        fake.stereo_fails = -1;
        fake.mono_fails = -1;
        fake.fail_next_read = 1;
    }
    expect(wait_until([] { return rtl_stream_if_audio_state(nullptr) == RTL_IF_AUDIO_STATE_REOPENING; }, kWaitMs),
           "the device is down");
    expect(rtl_device_has_stream(dev) == 0, "no stream while it reopens");
    const uint64_t before = blocks();
    {
        std::lock_guard<std::mutex> guard(fake.lock);
        fake.stereo_fails = 0;
        fake.mono_fails = 0;
        fake.on_open = [](fake_audio* f) {
            uint64_t p = 0U;
            f->queued.push_back(tone_read(13000.0, 100U, &p, 1, 1));
        };
    }
    expect(wait_until(
               [&] {
                   std::lock_guard<std::mutex> guard(fake.lock);
                   return fake.opens >= 2;
               },
               kWaitMs),
           "it reopens");
    dsd_sleep_ms(50U);
    expect(blocks() == before && rtl_device_has_stream(dev) == 0, "a part of a block is no stream yet");
    queue(960U);
    expect(wait_until([&] { return rtl_device_has_stream(dev) == 1; }, kWaitMs),
           "a stream once a new block is written");
    /* Nothing for the stall time: no stream until the next block. */
    expect(wait_until([&] { return rtl_device_has_stream(dev) == 0; }, DSD_IQ_NET_STALL_MS + kWaitMs),
           "no stream from a stall");
    queue(960U);
    expect(wait_until([&] { return rtl_device_has_stream(dev) == 1; }, kWaitMs), "a stream again after the stall");
    rtl_device_destroy(dev);
    input_ring_destroy(&ring);
    rtl_if_audio_test_set_ops(nullptr);
    g_fake = nullptr;
}

/* A soft stop through the device (rtl_device_stop_async()), as the stream's stop runs it before it frees the ring and
   the controller: the reader is stopped and joined, so nothing reaches the ring after it. */
void
test_soft_stop(void) {
    fake_audio& fake = fresh_fake();
    fake.endless = true;
    input_ring_state& ring = g_device_ring;
    expect(input_ring_init(&ring, 1U << 20) == 0, "the ring");
    rtl_if_audio_test_set_ops(&kFakeOps);
    boundary_log log;
    const rtl_if_audio_config cfg = reader_config("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX, kRate, &log);
    struct rtl_device* dev = rtl_device_create_if_audio(&cfg, &ring);
    expect(dev != nullptr, "the device opens");
    if (!dev) {
        input_ring_destroy(&ring);
        g_fake = nullptr;
        return;
    }
    rtl_if_audio* a = rtl_device_if_audio(dev);
    log.a = a;
    expect(rtl_device_start_async(dev, 0U) == 0, "the device starts");
    auto frames = [&] {
        rtl_if_audio_state st;
        rtl_if_audio_get_state(a, &st);
        return st.frames_read;
    };
    expect(wait_until([&] { return frames() > 48000U; }, kWaitMs), "the device delivers");
    expect(rtl_device_stop_async(dev) == 0, "the stop stops the reader");
    const uint64_t at_stop = frames();
    int reads_at_stop = 0;
    {
        std::lock_guard<std::mutex> guard(fake.lock);
        reads_at_stop = fake.reads;
    }
    dsd_sleep_ms(50U);
    int reads_after = 0;
    {
        std::lock_guard<std::mutex> guard(fake.lock);
        reads_after = fake.reads;
    }
    expect(frames() == at_stop && reads_after == reads_at_stop, "nothing is read after the stop");
    expect(rtl_stream_if_audio_state(nullptr) == RTL_IF_AUDIO_STATE_STOPPED, "the input reads stopped");
    /* The stream's soft stop frees the ring before it destroys the device. */
    if (reads_after == reads_at_stop) {
        input_ring_destroy(&ring);
        rtl_device_destroy(dev);
    } else {
        rtl_device_destroy(dev);
        input_ring_destroy(&ring);
    }
    rtl_if_audio_test_set_ops(nullptr);
    g_fake = nullptr;
}

/* What comes after a loss starts over: a reader that read other audio (a part of a block and the converter's history
   left), lost, and reopened on new audio at a resampled rate writes what a fresh reader writes for that audio. */
void
test_history_after_loss(void) {
    const uint32_t dsp_rate = kRate / 2U;
    std::vector<int16_t> fresh_audio;
    {
        uint64_t p = 0U;
        fresh_audio = tone_read(12000.0 + 2500.0, 2000U, &p, 1, 1);
    }
    std::vector<float> fresh;
    {
        rig f;
        f.fake.on_open = nullptr;
        expect(f.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX, 1U << 16, dsp_rate), "the fresh reader opens");
        f.queue(fresh_audio);
        expect(rtl_if_audio_start(f.a) == 0, "the fresh reader starts");
        expect(wait_until([&] { return f.state().frames_read == 2000U; }, kWaitMs), "the fresh reader reads");
        fresh = f.drain();
    }
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX, 1U << 16, dsp_rate), "the create opens");
    uint64_t phase = 0U;
    r.queue(tone_read(12000.0 - 3000.0, 1300U, &phase, 1, 1));
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([&] { return r.state().frames_read == 1300U; }, kWaitMs), "the old audio is read");
    (void)r.drain();
    static std::vector<int16_t> s_new;
    s_new = fresh_audio;
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.queued.push_back(tone_read(12000.0 - 3000.0, 480U, &phase, 1, 1));
        r.fake.loss_with_next_dequeue = true;
        r.fake.on_open = [](fake_audio* f) { f->queued.push_back(s_new); };
    }
    expect(wait_until([&] { return r.state().opens == 2U && r.state().frames_read == 3300U; }, kWaitMs),
           "the reopened device is read");
    const std::vector<float> after = r.drain();
    bool same = !fresh.empty() && after.size() == fresh.size();
    for (size_t i = 0; same && i < after.size(); i++) {
        same = fabsf(after[i] - fresh[i]) < 1e-6f;
    }
    expect(same, "after the loss it writes what a fresh reader writes");
}

/* The published state belongs to the input that published it (rtl_stream_if_audio_state_of()): asked for another input
   (a frontend's snapshot of the card a switch replaced), it is stopped, with no channels. */
void
test_state_of_its_own_input(void) {
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    uint64_t phase = 0U;
    r.queue(tone_read(13000.0, 960U, &phase, 1, 1));
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    dsd_real_if_settings settings;
    dsd_real_if_settings_default(&settings);
    settings.lane = DSD_REAL_IF_SETTINGS_LANE_MIX;
    int channels = 0;
    expect(wait_until(
               [&] {
                   return rtl_stream_if_audio_state_of("ifaudio::Receiver", &settings, &channels)
                              == RTL_IF_AUDIO_STATE_RECEIVING
                          && channels == 2;
               },
               kWaitMs),
           "its own input reads receiving, two channels");
    channels = -1;
    expect(rtl_stream_if_audio_state_of("ifaudio::Other card", &settings, &channels) == RTL_IF_AUDIO_STATE_STOPPED
               && channels == 0,
           "another input reads stopped");
    expect(rtl_stream_if_audio_state_of("ifaudio:851M:Receiver", &settings, nullptr) == RTL_IF_AUDIO_STATE_STOPPED,
           "another FREQ is another input");
    /* The same input opened with other IF settings is another open: a snapshot of this one never reads its state. */
    dsd_real_if_settings other = settings;
    other.if_hz = 11000U;
    expect(rtl_stream_if_audio_state_of("ifaudio::Receiver", &other, nullptr) == RTL_IF_AUDIO_STATE_STOPPED,
           "another IF is another open");
    other = settings;
    other.lane = DSD_REAL_IF_SETTINGS_LANE_RIGHT;
    expect(rtl_stream_if_audio_state_of("ifaudio::Receiver", &other, nullptr) == RTL_IF_AUDIO_STATE_STOPPED,
           "another lane is another open");
    other = settings;
    other.inverted = 1U;
    channels = -1;
    expect(rtl_stream_if_audio_state_of("ifaudio::Receiver", &other, &channels) == RTL_IF_AUDIO_STATE_STOPPED
               && channels == 0,
           "another orientation alone is another open");
    expect(rtl_stream_if_audio_state_of("ifaudio::Receiver", nullptr, nullptr) == RTL_IF_AUDIO_STATE_STOPPED,
           "no settings, no open");
}

/* A stop in a stalled read (the device delivers nothing) returns at once: reads never wait. */
void
test_stop_in_stalled_read(void) {
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until(
               [&] {
                   std::lock_guard<std::mutex> guard(r.fake.lock);
                   return r.fake.reads > 20;
               },
               kWaitMs),
           "the reader polls");
    const uint64_t t0 = now_ms();
    rtl_if_audio_stop(r.a);
    expect(now_ms() - t0 < 200U, "the stop is prompt");
    expect(r.fake.closes == 1, "the device is closed");
    expect(rtl_stream_if_audio_state(nullptr) == RTL_IF_AUDIO_STATE_STOPPED, "the input reads stopped");
}

/* A stop during a reopen waits for the open in progress; a device that opened as it landed is closed before the
   thread ends, and one that did not open leaves nothing to close. */
void
test_stop_in_reopen(void) {
    for (int succeeds = 0; succeeds < 2; succeeds++) {
        rig r;
        expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
        expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
        {
            std::lock_guard<std::mutex> guard(r.fake.lock);
            r.fake.open_blocks = 1;
            r.fake.release_succeeds = succeeds != 0;
            r.fake.fail_next_read = 1;
        }
        {
            std::unique_lock<std::mutex> guard(r.fake.lock);
            expect(r.fake.cv.wait_for(guard, std::chrono::milliseconds(kWaitMs), [&] { return r.fake.in_open; }),
                   "the reopen is in progress");
        }
        std::atomic<int> stopped{0};
        dsd_thread_t stopper;

        struct ctx_t {
            rtl_if_audio* a;
            std::atomic<int>* stopped;
        } ctx = {r.a, &stopped};

        const int created = dsd_thread_create(
            &stopper,
            [](void* arg) -> DSD_THREAD_RETURN_TYPE {
                auto* c = static_cast<ctx_t*>(arg);
                rtl_if_audio_stop(c->a);
                c->stopped->store(1);
                DSD_THREAD_RETURN;
            },
            &ctx);
        expect(created == 0, "the stopper starts");
        if (created == 0) {
            /* The stop has latched while the open is still held: it waits for that open. */
            expect(wait_until([&] { return r.state().stop_latched == 1; }, kWaitMs), "the stop latches");
            expect(stopped.load() == 0, "the stop waits for the open in progress");
        }
        {
            std::lock_guard<std::mutex> guard(r.fake.lock);
            r.fake.release_open = true;
            r.fake.cv.notify_all();
        }
        if (created == 0) {
            (void)dsd_thread_join(stopper);
        } else {
            rtl_if_audio_stop(r.a);
            stopped.store(1);
        }
        expect(stopped.load() == 1, "the stop returns once the open does");
        std::lock_guard<std::mutex> guard(r.fake.lock);
        expect(r.fake.closes == r.fake.opens, "every device that opened is closed");
        expect(r.fake.opens == 1 + succeeds, succeeds ? "the device that opened as the stop landed" : "no new device");
    }
}

/* A ring nobody reads fills and then drops whole blocks; what it holds stays. */
void
test_full_ring(void) {
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX, 4096U), "the create opens");
    uint64_t phase = 0U;
    for (int i = 0; i < 10; i++) {
        r.queue(tone_read(13000.0, 960U, &phase, 1, 1));
    }
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([&] { return r.state().frames_read == 9600U; }, kWaitMs), "every read is taken");
    const rtl_if_audio_state st = r.state();
    expect(st.blocks_dropped > 0U && st.blocks_written > 0U, "blocks are written, then dropped whole");
    expect(input_ring_used(&r.ring) % 512U == 0U && input_ring_used(&r.ring) > 0U, "the ring holds whole blocks");
}

/* A stream of zeros converts to zeros. */
void
test_zeros(void) {
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    for (int i = 0; i < 4; i++) {
        r.queue(std::vector<int16_t>((size_t)960U * 2U, 0));
    }
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([&] { return r.state().frames_read == 3840U; }, kWaitMs), "every read is taken");
    const std::vector<float> iq = r.drain();
    bool zero = !iq.empty();
    for (float v : iq) {
        zero = zero && std::fpclassify(v) == FP_ZERO; /* exact digital silence */
    }
    expect(zero, "zeros in, zeros out");
}

/* The stereo open fails: one mono open reads the device's one channel into both lanes, so left, right and mix all carry
   it at the same power, and every open (the stereo one, the mono one) names the receiver exactly. */
void
test_mono_fallback(void) {
    static const uint8_t k_lanes[] = {DSD_REAL_IF_SETTINGS_LANE_LEFT, DSD_REAL_IF_SETTINGS_LANE_RIGHT,
                                      DSD_REAL_IF_SETTINGS_LANE_MIX};
    double powers[3] = {0.0, 0.0, 0.0};
    for (size_t lane = 0; lane < 3U; lane++) {
        rig r;
        r.fake.stereo_fails = -1;
        expect(r.create("Receiver", k_lanes[lane]), "the create opens");
        expect(r.state().channels == 1 && r.state().mono_opens == 1U, "one channel");
        expect(r.fake.open_channels.size() == 2U && r.fake.open_channels[0] == 2 && r.fake.open_channels[1] == 1,
               "stereo, then mono");
        expect(every_open_names(r.fake, "Receiver"), "the mono fallback names the receiver exactly");
        expect(r.state().mono_notices == 1U, "the one channel is said at the start");
        uint64_t phase = 0U;
        for (int i = 0; i < 10; i++) {
            std::vector<int16_t> stereo = tone_read(13000.0, 960U, &phase, 1, 0);
            std::vector<int16_t> mono(960U);
            for (size_t k = 0; k < 960U; k++) {
                mono[k] = stereo[k * 2U];
            }
            r.queue(mono);
        }
        expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
        expect(wait_until([&] { return r.state().frames_read == 9600U; }, kWaitMs), "every frame is read");
        double hz = 0.0;
        tone_stats(r.drain(), 1024U, &hz, &powers[lane]);
        expect(fabs(hz - 1000.0) < 20.0 && powers[lane] > 0.1, "the one channel is the tone");
    }
    expect(fabs(powers[0] - powers[1]) < 0.01 * powers[0] && fabs(powers[0] - powers[2]) < 0.01 * powers[0],
           "left, right and mix read the one channel at the same power");
}

/* A one-channel device that reopens and fails its first read each time says its one channel once for the outage, not
   for each handle it tries, and once more when audio comes back. */
void
test_mono_notice_once_per_outage(void) {
    rig r;
    r.fake.stereo_fails = -1;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    expect(r.state().mono_notices == 1U, "said at the start");
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.fail_next_read = 4;
        r.fake.on_open = [](fake_audio* f) { f->queued.push_back(std::vector<int16_t>(960U, 100)); };
    }
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([&] { return r.state().opens >= 4U; }, kWaitMs), "the device reopens and fails again");
    expect(r.state().mono_notices == 1U, "not said again for each handle the outage tries");
    expect(wait_until([&] { return r.state().frames_read == 960U; }, kWaitMs), "audio comes back");
    expect(r.state().mono_notices == 2U, "said once on the recovery");
    expect(every_open_names(r.fake, "Receiver"), "every reopen names the receiver exactly");
}

/* A loss after a part-collected level window of loud audio: the first level the reopened device publishes measures
   only its own audio, as a fresh reader's first level does (no clipping carried over). */
void
test_level_after_loss(void) {
    rtl_if_audio_state fresh = {};
    size_t span = 0U;
    {
        rig f;
        expect(f.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the fresh reader opens");
        span = rtl_if_audio_block_samples(f.a);
        uint64_t p = 0U;
        f.queue(tone_read(13000.0, span, &p, 1, 1));
        expect(rtl_if_audio_start(f.a) == 0, "the fresh reader starts");
        expect(wait_until([&] { return f.state().level_publishes == 1U; }, kWaitMs), "a fresh level");
        fresh = f.state();
    }
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    r.queue(std::vector<int16_t>(span, 32767)); /* half a window at the rail, both lanes */
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([&] { return r.state().frames_read == span / 2U; }, kWaitMs), "the loud half is read");
    static size_t s_span = 0U;
    s_span = span;
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.queued.push_back(std::vector<int16_t>(span, 32767));
        r.fake.loss_with_next_dequeue = true;
        r.fake.on_open = [](fake_audio* f) {
            uint64_t p = 0U;
            f->queued.push_back(tone_read(13000.0, s_span, &p, 1, 1));
        };
    }
    /* The level is published as a read is taken, before its frames are counted: both are waited for. */
    expect(wait_until(
               [&] {
                   const rtl_if_audio_state st = r.state();
                   return st.level_publishes == 1U && st.opens == 2U && st.frames_read == span / 2U + span;
               },
               kWaitMs),
           "the reopened device is read, and a level published");
    const rtl_if_audio_state after = r.state();
    expect(fabs(after.level_clip_pct - fresh.level_clip_pct) < 1e-9
               && fabs(after.level_rms_dbfs - fresh.level_rms_dbfs) < 0.01
               && fabs(after.level_peak_dbfs - fresh.level_peak_dbfs) < 0.01,
           "the first level after the loss is a fresh reader's");
}

/* A stall after audio is one gap: the part of a block collected before it, the converter's state and the level window
   go before the first frame after it, as at a reopen, with one boundary; a device silent from its open makes none. */
void
test_stall_resume(void) {
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    /* Silent from the open for longer than the stall time: no boundary when audio starts. */
    dsd_sleep_ms(DSD_IQ_NET_STALL_MS + 300U);
    uint64_t phase = 0U;
    const size_t span = rtl_if_audio_block_samples(r.a);
    r.queue(tone_read(13000.0, span + span / 2U, &phase, 1, 1));
    expect(wait_until([&] { return r.state().frames_read == span + span / 2U; }, kWaitMs), "the first audio is read");
    expect(r.boundary.count.load() == 0 && r.state().converter_resets == 0U, "a silent start is no gap");
    const uint64_t blocks = r.state().blocks_written;
    /* Half a block waits; the device stalls past the stall time; then half a block more comes. */
    dsd_sleep_ms(DSD_IQ_NET_STALL_MS + 300U);
    expect(rtl_stream_if_audio_state(nullptr) == RTL_IF_AUDIO_STATE_NO_INPUT, "the stall reads no input");
    r.queue(tone_read(13000.0, span / 2U, &phase, 1, 1));
    expect(wait_until([&] { return r.state().frames_read == 2U * span; }, kWaitMs), "the audio after it is read");
    rtl_if_audio_state st = r.state();
    expect(r.boundary.count.load() == 1 && r.boundary.frames_at.load() == span + span / 2U,
           "one boundary before the first frame after the stall");
    expect(st.converter_resets == 1U, "the converter starts over");
    expect(st.blocks_written == blocks, "the part block before the stall is not completed by audio after it");
    /* A second poll's audio after the gap is no second boundary. */
    r.queue(tone_read(13000.0, span, &phase, 1, 1));
    expect(wait_until([&] { return r.state().frames_read == 3U * span; }, kWaitMs), "more audio is read");
    expect(r.boundary.count.load() == 1, "one boundary for one stall");
}

/* The audio backend starts on the thread that creates the reader, once, never on the reader (the session's audio
   cleanup runs on the creating thread). The reader thread enters its audio state before its first open and leaves it,
   with what it entered, after its last close, on its own thread. A backend that does not start fails the create
   before the thread starts or anything opens. */
void
test_backend_and_thread_audio_state(void) {
    {
        rig r;
        expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
        expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
        rtl_if_audio_destroy(r.a);
        r.a = nullptr;
        std::lock_guard<std::mutex> guard(r.fake.lock);
        expect(r.fake.inits == 1 && r.fake.init_thread == std::this_thread::get_id(),
               "the backend started once, on the creating thread");
        expect(r.fake.enters == 1 && r.fake.enter_thread != std::this_thread::get_id()
                   && r.fake.open_attempts_at_enter == 0,
               "the reader entered its audio state on its own thread, before the first open");
        expect(r.fake.leaves == 1 && r.fake.leave_thread == r.fake.enter_thread
                   && r.fake.closes_at_leave == r.fake.opens && r.fake.left_with == 1,
               "and left it there after the last close, with what it entered");
    }
    {
        rig r;
        r.fake.init_fails = true;
        expect(!r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "a backend that does not start fails the create");
        std::lock_guard<std::mutex> guard(r.fake.lock);
        expect(r.fake.open_attempts == 0 && r.fake.enters == 0, "no reader ran, nothing opened");
    }
}

/* A stall the reader never polled through: the host holds one read past the stall time and then returns audio. That
   audio is past a gap all the same: one boundary before it, the converter starts over, and the part block before the
   stall is not completed by it. */
void
test_stall_inside_a_read(void) {
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    uint64_t phase = 0U;
    const size_t span = rtl_if_audio_block_samples(r.a);
    r.queue(tone_read(13000.0, span + span / 2U, &phase, 1, 1));
    expect(wait_until([&] { return r.state().frames_read == span + span / 2U; }, kWaitMs), "the first audio is read");
    const uint64_t blocks = r.state().blocks_written;
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.hold_next_read_ms = DSD_IQ_NET_STALL_MS + 300U;
        uint64_t p = phase;
        r.fake.queued.push_back(tone_read(13000.0, span / 2U, &p, 1, 1));
    }
    expect(wait_until([&] { return r.state().frames_read == 2U * span; }, kWaitMs), "the held read is taken");
    const rtl_if_audio_state st = r.state();
    expect(r.boundary.count.load() == 1 && r.boundary.frames_at.load() == span + span / 2U,
           "one boundary before the audio the held read returned");
    expect(st.converter_resets == 1U, "the converter starts over");
    expect(st.blocks_written == blocks, "the part block before the stall is not completed by audio after it");
}

/* The outage is published before the device closes: while a backend's close blocks, the stream already reads as down
   and the frontends see the reopen. */
void
test_outage_before_close(void) {
    rig r;
    expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
    uint64_t phase = 0U;
    r.queue(tone_read(13000.0, (size_t)2U * rtl_if_audio_block_samples(r.a), &phase, 1, 1));
    expect(rtl_if_audio_start(r.a) == 0, "the reader starts");
    expect(wait_until([&] { return rtl_if_audio_available(r.a) == 1; }, kWaitMs), "the input is available");
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.close_blocks = true;
        r.fake.fail_next_read = 1;
    }
    {
        std::unique_lock<std::mutex> guard(r.fake.lock);
        expect(r.fake.cv.wait_for(guard, std::chrono::milliseconds(kWaitMs), [&] { return r.fake.in_close; }),
               "the close is in progress");
    }
    expect(rtl_if_audio_available(r.a) == 0, "no stream while the close blocks");
    expect(rtl_stream_if_audio_state(nullptr) == RTL_IF_AUDIO_STATE_REOPENING, "the reopen is published already");
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.release_close = true;
        r.fake.cv.notify_all();
    }
    expect(wait_until([&] { return r.state().opens == 2U; }, kWaitMs), "the device reopens");
}

/* The stop latch is asked on both sides of the first open: a create once the process is exiting opens nothing, and one
   whose open the exit lands in closes what opened and fails without a device failure. */
/* r.create() with the process exit latched by a helper thread while the first open is held (the open then succeeds or
   fails as @p open_succeeds says). The helper gives up when the create returns without reaching the open, and a helper
   that does not start fails the case before the create, so neither side waits on the other for ever. True when the
   create ran with the helper (its result checked as @p tag). */
bool
create_with_exit_during_open(rig& r, bool open_succeeds, const char* tag) {
    r.fake.open_blocks = 1;
    r.fake.release_succeeds = open_succeeds;
    r.fake.helper_cancel = false;
    dsd_thread_t exiter;
    const int created = dsd_thread_create(
        &exiter,
        [](void* arg) -> DSD_THREAD_RETURN_TYPE {
            auto* f = static_cast<fake_audio*>(arg);
            std::unique_lock<std::mutex> guard(f->lock);
            f->cv.wait(guard, [f] { return f->in_open || f->helper_cancel; });
            if (f->in_open) {
                dsd_exitflag_store(1);
                f->release_open = true;
                f->cv.notify_all();
            }
            DSD_THREAD_RETURN;
        },
        &r.fake);
    expect(created == 0, "the exiter starts");
    if (created != 0) {
        r.fake.open_blocks = 0;
        return false;
    }
    expect(!r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), tag);
    {
        std::lock_guard<std::mutex> guard(r.fake.lock);
        r.fake.helper_cancel = true; /* a create that never reached the open: the helper has nothing to wait for */
        r.fake.cv.notify_all();
    }
    (void)dsd_thread_join(exiter);
    dsd_exitflag_store(0);
    return true;
}

void
test_startup_stop(void) {
    {
        rig r;
        dsd_input_failure_clear();
        dsd_exitflag_store(1);
        expect(!r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "no create once exiting");
        dsd_exitflag_store(0);
        expect(r.fake.open_attempts == 0, "nothing is opened");
        dsd_input_failure f;
        dsd_input_failure_get(&f);
        expect(f.kind != DSD_INPUT_FAILURE_DEVICE, "no device failure is reported");
    }
    {
        rig r;
        dsd_input_failure_clear();
        if (create_with_exit_during_open(r, true, "an exit during the open fails the create")) {
            expect(r.fake.opens == 1 && r.fake.closes == 1, "what opened is closed");
            dsd_input_failure f;
            dsd_input_failure_get(&f);
            expect(f.kind != DSD_INPUT_FAILURE_DEVICE, "no device failure is reported");
            expect(rtl_stream_if_audio_state(nullptr) == RTL_IF_AUDIO_STATE_STOPPED, "the input reads stopped");
        }
    }
    {
        /* The exit lands during a stereo open that then fails: the mono open is skipped, and the stop is a
           cancellation, never a device failure. */
        rig r;
        dsd_input_failure_clear();
        if (create_with_exit_during_open(r, false, "an exit during a failing open fails the create")) {
            expect(r.fake.open_attempts == 1 && r.fake.opens == 0, "no mono open after the stop");
            dsd_input_failure f;
            dsd_input_failure_get(&f);
            expect(f.kind != DSD_INPUT_FAILURE_DEVICE, "a cancelled failing open is no device failure");
        }
    }
    dsd_input_failure_clear();
}

/* A running IF audio stream cannot be tuned (issue #947): a direct tune, plain, tagged or async, fails rather than
   defers (nothing would retry a tune the receiver alone can make), even with rigctl on; a test retune is refused; the
   tuner setters refuse; and no tune reaches the device: the centre stays the spec's FREQ. */
void
test_stream_cannot_tune(void) {
    if (dsd_if_audio_backend_refusal(dsd_audio_backend_name()) != NULL) {
        return; /* a build with no backend that can read a sound card refuses the stream at its open */
    }
    fake_audio& fake = fresh_fake();
    fake.endless = true;
    rtl_if_audio_test_set_ops(&kFakeOps);
    auto opts = std::make_unique<dsd_opts>();
    DSD_MEMSET(opts.get(), 0, sizeof(dsd_opts));
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "ifaudio:162475000:Receiver");
    opts->rtl_dsp_bw_khz = 48;
    opts->frame_dmr = 1;
    dsd_real_if_settings_default(&opts->real_if);
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    dsd_input_failure_clear();
    RtlSdrContext* ctx = nullptr;
    const bool opened = rtl_stream_create(opts.get(), &ctx) == 0 && ctx != nullptr && rtl_stream_start(ctx) == 0;
    expect(opened, "the IF audio stream opens");
    if (opened) {
        rtl_device* dev = rtl_stream_test_device();
        expect(dev != nullptr && rtl_device_if_audio(dev) != nullptr, "on the IF audio backend");
        expect(rtl_stream_tune(ctx, 851012500U) == RTL_STREAM_TUNE_FAILED, "a tune fails");
        expect(rtl_stream_tune_tagged(ctx, 851012500U, 42U) == RTL_STREAM_TUNE_FAILED, "a tagged tune fails");
        uint32_t ticket = 0U;
        expect(rtl_stream_tune_async(851012500U, 7U, &ticket) == RTL_STREAM_TUNE_FAILED && ticket == 0U,
               "an async tune fails, with no ticket");
        expect(dsd_rtl_stream_test_request_retune(851012500L, 0) == -1, "a retune is refused");
        if (dev != nullptr) {
            expect(rtl_device_set_frequency(dev, 851012500U) == DSD_ERR_NOT_SUPPORTED, "no frequency setter");
            expect(rtl_device_set_gain(dev, 200) == DSD_ERR_NOT_SUPPORTED, "no gain setter");
            expect(rtl_device_set_ppm(dev, 5) == DSD_ERR_NOT_SUPPORTED, "no PPM setter");
        }
        uint32_t centre = 0U;
        expect(rtl_stream_get_last_applied_freq(&centre) == 0 && centre == 162475000U,
               "no tune reached the device: the centre is the spec's FREQ");
    }
    if (ctx != nullptr) {
        (void)rtl_stream_stop(ctx);
        (void)rtl_stream_destroy(ctx);
    }
    rtl_if_audio_test_set_ops(nullptr);
    g_fake = nullptr;
}

/* The pipeline an IF audio stream shares with the I/Q stream names the IF audio input when it fails to start: its
   input ring, and its demod thread. */
void
test_pipeline_failures_name_the_input(void) {
    if (dsd_if_audio_backend_refusal(dsd_audio_backend_name()) != NULL) {
        return;
    }
    for (int ring = 1; ring >= 0; ring--) {
        fake_audio& fake = fresh_fake();
        fake.endless = true;
        rtl_if_audio_test_set_ops(&kFakeOps);
        auto opts = std::make_unique<dsd_opts>();
        DSD_MEMSET(opts.get(), 0, sizeof(dsd_opts));
        opts->audio_in_type = AUDIO_IN_RTL;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "ifaudio::Receiver");
        opts->rtl_dsp_bw_khz = 48;
        opts->frame_dmr = 1;
        dsd_real_if_settings_default(&opts->real_if);
        {
            std::lock_guard<std::mutex> guard(g_log_lock);
            g_error_log.clear();
        }
        if (ring) {
            rtl_stream_test_fail_input_ring_sizing(1);
        } else {
            rtl_stream_test_set_thread_create([](dsd_thread_t*, dsd_thread_fn, void*) -> int { return -1; });
        }
        RtlSdrContext* ctx = nullptr;
        const bool started = rtl_stream_create(opts.get(), &ctx) == 0 && ctx != nullptr && rtl_stream_start(ctx) == 0;
        rtl_stream_test_fail_input_ring_sizing(0);
        rtl_stream_test_set_thread_create(nullptr);
        expect(!started, "the failing start fails");
        if (ctx != nullptr) {
            (void)rtl_stream_stop(ctx);
            (void)rtl_stream_destroy(ctx);
        }
        std::string errors;
        {
            std::lock_guard<std::mutex> guard(g_log_lock);
            errors = g_error_log;
        }
        expect(errors.find(ring ? "Failed to initialize the IF audio input's input ring."
                                : "Failed to start the IF audio input demod thread.")
                   != std::string::npos,
               ring ? "the ring failure names the IF audio input" : "the demod failure names the IF audio input");
        expect(errors.find("I/Q stream") == std::string::npos, "no I/Q stream is named");
        rtl_if_audio_test_set_ops(nullptr);
        g_fake = nullptr;
    }
}

/* A first open that fails fails the create, reporting a device failure; so does a backend with no loss count. */
void
test_startup_failures(void) {
    {
        rig r;
        r.fake.stereo_fails = -1;
        r.fake.mono_fails = -1;
        dsd_input_failure_clear();
        expect(!r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "a device that does not open fails the create");
        dsd_input_failure f;
        dsd_input_failure_get(&f);
        expect(f.kind == DSD_INPUT_FAILURE_DEVICE, "a device failure is reported");
        expect(rtl_stream_if_audio_state(nullptr) == RTL_IF_AUDIO_STATE_STOPPED, "the input reads stopped");
    }
    {
        rig r;
        r.fake.loss_unsupported = true;
        expect(!r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "a backend with no loss count fails the create");
        expect(r.fake.closes == r.fake.opens, "what it opened is closed");
    }
    dsd_input_failure_clear();
}

dsd_input_failure_record
latch(void) {
    dsd_input_failure_record record{};
    dsd_input_failure_get_record(&record);
    return record;
}

/* Issue #1027: a create that opens takes back a failure an earlier open reported (the row reopening the IF input after
   a switch whose input did not open), and never one that is not an open's (a receiver that ended); a create an exit
   cancels changes neither. */
void
test_open_takes_back_an_open_failure(void) {
    {
        /* A create whose device does not open, then one whose device opens. */
        dsd_input_failure_clear();
        {
            rig r;
            r.fake.stereo_fails = -1;
            r.fake.mono_fails = -1;
            expect(!r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the first create fails");
        }
        const dsd_input_failure_record failed = latch();
        expect(failed.kind == DSD_INPUT_FAILURE_DEVICE && failed.open_failure == 1, "the failed open is an open's");
        rig r;
        expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the second create opens");
        expect(latch().kind == DSD_INPUT_FAILURE_NONE, "an open that succeeds takes the open failure back");
    }
    {
        dsd_input_failure_clear();
        dsd_input_failure_report(DSD_INPUT_FAILURE_DEVICE, -19);
        const dsd_input_failure_record held = latch();
        rig r;
        expect(r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "the create opens");
        const dsd_input_failure_record now = latch();
        expect(now.kind == DSD_INPUT_FAILURE_DEVICE && now.native_code == -19 && now.generation == held.generation,
               "a failure that is not an open's stays");
    }
    for (int non_open = 0; non_open < 2; ++non_open) {
        rig r;
        dsd_input_failure_clear();
        if (non_open != 0) {
            dsd_input_failure_report(DSD_INPUT_FAILURE_DEVICE, -19);
        } else {
            dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
        }
        const dsd_input_failure_record held = latch();
        if (create_with_exit_during_open(r, true, "a cancelled create fails")) {
            const dsd_input_failure_record now = latch();
            expect(now.kind == held.kind && now.native_code == held.native_code && now.generation == held.generation,
                   "a cancelled create reports nothing and clears nothing");
        }
    }
    /* An IF the sound card's 48 kHz cannot convert (23 kHz), with the exit pending: a cancelled create, which reports
       no configuration failure over the earlier open's. Not cancelled, the same IF is a configuration failure. */
    for (int exiting = 1; exiting >= 0; --exiting) {
        rig r;
        r.if_hz = 23000U;
        dsd_input_failure_clear();
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
        const dsd_input_failure_record held = latch();
        dsd_exitflag_store(exiting);
        expect(!r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "an IF that cannot be converted fails the create");
        dsd_exitflag_store(0);
        const dsd_input_failure_record now = latch();
        if (exiting != 0) {
            if (now.kind != held.kind || now.generation != held.generation) {
                DSD_FPRINTF(stderr,
                            "FAIL: a cancelled create of an unconvertible IF: the latch reads kind %d (want %d)\n",
                            (int)now.kind, (int)held.kind);
            }
            expect(now.kind == held.kind && now.native_code == held.native_code && now.generation == held.generation,
                   "a cancelled create of an unconvertible IF reports nothing over the earlier failure");
        } else {
            expect(now.kind == DSD_INPUT_FAILURE_CONFIGURATION && now.open_failure == 1,
                   "an unconvertible IF is an open's configuration failure");
        }
    }
    /* A backend that does not start, with the exit pending before the create or landing while the backend starts: a
       cancelled create, which reports no device failure over the earlier open's. */
    for (int exit_in_init = 0; exit_in_init < 2; ++exit_in_init) {
        rig r;
        dsd_input_failure_clear();
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_REFUSED, -111);
        const dsd_input_failure_record held = latch();
        r.fake.init_fails = true;
        r.fake.init_exits = exit_in_init != 0;
        if (exit_in_init == 0) {
            dsd_exitflag_store(1);
        }
        expect(!r.create("Receiver", DSD_REAL_IF_SETTINGS_LANE_MIX), "a cancelled create whose backend fails fails");
        dsd_exitflag_store(0);
        const dsd_input_failure_record now = latch();
        if (now.kind != held.kind || now.generation != held.generation) {
            DSD_FPRINTF(stderr, "FAIL: exit %s, backend start fails: the latch reads kind %d (want the held %d)\n",
                        exit_in_init != 0 ? "during the backend start" : "before the create", (int)now.kind,
                        (int)held.kind);
        }
        expect(now.kind == held.kind && now.native_code == held.native_code && now.generation == held.generation,
               "a cancelled create whose backend fails reports nothing over the earlier failure");
        expect(r.fake.open_attempts == 0, "nothing is opened");
    }
    dsd_input_failure_clear();
}

} // namespace

int
main(void) {
    test_open_params();
    test_lanes_and_conversion();
    test_read_failure_and_backoff();
    test_loss_drops_and_reopens();
    test_loss_before_the_first_poll();
    test_backoff_across_opens();
    test_backoff_requested_waits();
    test_backoff_requested_across_opens();
    test_stop_during_final_poll();
    test_availability();
    test_soft_stop();
    test_history_after_loss();
    test_state_of_its_own_input();
    test_stop_in_stalled_read();
    test_stop_in_reopen();
    test_full_ring();
    test_zeros();
    test_mono_fallback();
    test_mono_notice_once_per_outage();
    test_level_after_loss();
    test_stall_resume();
    test_stall_inside_a_read();
    test_backend_and_thread_audio_state();
    test_outage_before_close();
    test_startup_stop();
    test_startup_failures();
    test_open_takes_back_an_open_failure();
    test_stream_cannot_tune();
    test_pipeline_failures_name_the_input();
    expect(g_bad_calls.load() == 0, "the reader reads its own stream without recovery and marks a reconnect gap");
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("IO_IF_AUDIO: all passed\n");
    return 0;
}
