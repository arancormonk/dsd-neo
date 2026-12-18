// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * A SoapySDR receiver that stops delivering, or a reader that ends by itself, ends the session and is reported once.
 * The device's own reader runs against a stand-in driver (the stream seam): its setup, its locked read loop and its
 * read-result handling. Reads that keep timing out or overflowing, or one read that hangs, are silence: once it
 * reaches the limit (5000 ms; here 300 ms where a case must trip and 2000 ms where it must not, sampled every 20 ms)
 * the session ends for its receiver (-ETIMEDOUT), through the unplug-owner grace, inside which samples that resume
 * keep it running and a stop keeps it silent. A control transaction holding the driver lock is not silence, and one
 * waiting for it goes before the reader's next read. A setup or buffer failure is reported at once as a device
 * failure that is not the receiver's ending; an exception or a fatal result from a read ends the session for its
 * receiver; either wakes the demod waiting on the input ring. A stop, during setup, during the grace or while
 * streaming, is silent, and a monitor that cannot start fails the start.
 *
 * The retune mute swallows every stale sample a HackRF can still hand over after a retune, at 10 and at 2 MS/s: its
 * in-flight transfers and its driver's whole queue at the depth dsd-neo sets, and lets the new frequency's samples
 * through.
 */

#include <assert.h>
#include <atomic>
#include <dsd-neo/io/iq_capture.h>
#include <dsd-neo/io/iq_replay.h>
#include <dsd-neo/io/iq_types.h>
#include <dsd-neo/io/rtl_device.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/input_ring.h>
#include <errno.h>
#include <memory>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"
#include "rtl_stream_test_support.h"
#include "test_support.h"

struct rtl_device;

// LLVM 22+ misclassifies these runtime test oracles as compile-time assertions.
// NOLINTBEGIN(cert-dcl03-c,misc-static-assert)

namespace {

/* As test_io_usb_progress_monitor.cpp: a case that must trip runs under kLimitMs, one that must not under
 * kSteadyLimitMs, far beyond any time a loaded runner keeps a thread off the CPU; an event that must outlast the
 * steady limit takes kOutlastMs. */
constexpr uint32_t kLimitMs = 300U;
constexpr uint32_t kSteadyLimitMs = 2000U;
constexpr uint32_t kOutlastMs = kSteadyLimitMs + 500U;
constexpr uint32_t kPeriodMs = 20U;
constexpr uint32_t kBufLen = 16384U;

/* What the stand-in driver's reads return. */
enum read_mode : int {
    READ_SAMPLES = 0, /* 256 samples every 5 ms */
    READ_TIMEOUT,     /* a timeout after 10 ms */
    READ_OVERFLOW,    /* an overflow after 5 ms */
    READ_FAIL,        /* a fatal stream error at once */
    READ_THROW,       /* an exception at once */
    READ_HANG,        /* one read that blocks until released (5 s at most), then a timeout */
    READ_EMPTY,       /* no samples after 2 ms */
};

struct fake_soapy {
    std::atomic<int> setup_result{0};
    std::atomic<uint32_t> setup_hold_ms{0U};
    std::atomic<size_t> mtu{256U};
    std::atomic<int> setup_calls{0};
    std::atomic<int> setup_entered{0};
    std::atomic<int> mode{READ_SAMPLES};
    std::atomic<int> reads{0};
    std::atomic<int> sample_reads{0};
    std::atomic<int> hung{0};
    std::atomic<int> release{0};
    /* READ_SAMPLES: the read after this many sample reads overflows once (0: never). */
    std::atomic<int> overflow_after{0};
    /* While set, reads that begin with a control waiting for this device's driver lock count in reads_past_control. */
    std::atomic<rtl_device*> watched{nullptr};
    std::atomic<int> reads_past_control{0};
};

fake_soapy g_fake;

/* Poll @p done every millisecond until it holds or @p timeout_ms of real time passed: whether it held. The deadline is
 * on the clock, not a count of sleeps, which a loaded runner stretches. */
template <typename Done>
bool
wait_for(Done done, uint64_t timeout_ms) {
    const uint64_t deadline_ms = dsd_realtime_mono_ms() + timeout_ms;
    for (;;) {
        if (done()) {
            return true;
        }
        if (dsd_realtime_mono_ms() >= deadline_ms) {
            return false;
        }
        dsd_sleep_ms(1U);
    }
}

int
fake_setup(void* ctx, size_t* mtu_elems) {
    auto* fake = static_cast<fake_soapy*>(ctx);
    fake->setup_calls.fetch_add(1, std::memory_order_acq_rel);
    fake->setup_entered.store(1, std::memory_order_release);
    const uint32_t hold_ms = fake->setup_hold_ms.load(std::memory_order_acquire);
    if (hold_ms > 0U) {
        dsd_sleep_ms(hold_ms);
    }
    *mtu_elems = fake->mtu.load(std::memory_order_acquire);
    return fake->setup_result.load(std::memory_order_acquire);
}

int
fake_read(void* ctx, void* buff, size_t elems, long timeout_us) {
    auto* fake = static_cast<fake_soapy*>(ctx);
    (void)buff;
    (void)timeout_us;
    fake->reads.fetch_add(1, std::memory_order_acq_rel);
    const rtl_device* watched = fake->watched.load(std::memory_order_acquire);
    if (watched != nullptr && rtl_device_test_soapy_controls_waiting(watched) > 0) {
        fake->reads_past_control.fetch_add(1, std::memory_order_acq_rel);
    }
    switch (fake->mode.load(std::memory_order_acquire)) {
        case READ_TIMEOUT: dsd_sleep_ms(10U); return RTL_DEVICE_TEST_SOAPY_TIMEOUT;
        case READ_OVERFLOW: dsd_sleep_ms(5U); return RTL_DEVICE_TEST_SOAPY_OVERFLOW;
        case READ_FAIL: return RTL_DEVICE_TEST_SOAPY_STREAM_ERROR;
        case READ_THROW: return RTL_DEVICE_TEST_SOAPY_THROW;
        case READ_HANG:
            fake->hung.store(1, std::memory_order_release);
            (void)wait_for([fake] { return fake->release.load(std::memory_order_acquire) != 0; }, 5000U);
            fake->hung.store(0, std::memory_order_release);
            fake->mode.store(READ_TIMEOUT, std::memory_order_release);
            return RTL_DEVICE_TEST_SOAPY_TIMEOUT;
        case READ_EMPTY: dsd_sleep_ms(2U); return 0;
        case READ_SAMPLES:
        default:
            if (fake->overflow_after.load(std::memory_order_acquire) > 0
                && fake->sample_reads.load(std::memory_order_acquire)
                       == fake->overflow_after.load(std::memory_order_acquire)) {
                fake->overflow_after.store(0, std::memory_order_release);
                return RTL_DEVICE_TEST_SOAPY_OVERFLOW;
            }
            dsd_sleep_ms(5U);
            fake->sample_reads.fetch_add(1, std::memory_order_acq_rel);
            return (int)(elems < 256U ? elems : 256U);
    }
}

rtl_device_test_soapy_driver g_driver = {fake_setup, fake_read, &g_fake, 1, 0.0};

void
reset_fake(int mode) {
    g_fake.setup_result.store(0);
    g_fake.setup_hold_ms.store(0U);
    g_fake.mtu.store(256U);
    g_fake.setup_calls.store(0);
    g_fake.setup_entered.store(0);
    g_fake.mode.store(mode);
    g_fake.reads.store(0);
    g_fake.sample_reads.store(0);
    g_fake.hung.store(0);
    g_fake.release.store(0);
    g_fake.overflow_after.store(0);
    g_fake.watched.store(nullptr);
    g_fake.reads_past_control.store(0);
}

void
reset_session(void) {
    dsd_input_failure_clear();
    dsd_exitflag_store(0);
}

rtl_device*
make_device(input_ring_state* ring) {
    rtl_device* dev = rtl_device_test_soapy_device(ring, &g_driver);
    assert(dev);
    return dev;
}

rtl_device*
start_device(input_ring_state* ring) {
    rtl_device* dev = make_device(ring);
    const int started = rtl_device_start_async(dev, kBufLen);
    assert(started == 0);
    return dev;
}

/* The session's own stop, then the device's end: the monitor and the reader are joined, the stream closed. */
void
end_device(rtl_device* dev) {
    (void)rtl_device_stop_async(dev);
    rtl_device_test_soapy_state state{};
    rtl_device_test_soapy_state_get(dev, &state);
    assert(state.monitor_started == 0);
    assert(state.stream_open == 0);
    rtl_device_test_soapy_device_free(dev);
}

rtl_device_test_soapy_state
device_state(rtl_device* dev) {
    rtl_device_test_soapy_state state{};
    rtl_device_test_soapy_state_get(dev, &state);
    return state;
}

void
wait_reader_exited(rtl_device* dev) {
    assert(wait_for([dev] { return device_state(dev).reader_exited != 0; }, 3000U));
}

/* Wait until the stand-in driver returned samples @p reads times since its reset. */
void
wait_sample_reads(int reads) {
    assert(wait_for([reads] { return g_fake.sample_reads.load() >= reads; }, 3000U));
}

/* Poll until the receiver's ending is committed: the time it was seen, or 0 when @p timeout_ms passed first. */
uint64_t
wait_receiver_ended(uint64_t timeout_ms) {
    const uint64_t deadline_ms = dsd_realtime_mono_ms() + timeout_ms;
    while (dsd_realtime_mono_ms() < deadline_ms) {
        if (dsd_input_failure_receiver_ended()) {
            return dsd_realtime_mono_ms();
        }
        dsd_sleep_ms(2U);
    }
    return 0U;
}

/* Poll until the failure latch moved past @p generation: the time it was seen, or 0 after @p timeout_ms. */
uint64_t
wait_reported(unsigned int generation, uint64_t timeout_ms) {
    const uint64_t deadline_ms = dsd_realtime_mono_ms() + timeout_ms;
    while (dsd_realtime_mono_ms() < deadline_ms) {
        if (dsd_input_failure_generation() != generation) {
            return dsd_realtime_mono_ms();
        }
        dsd_sleep_ms(2U);
    }
    return 0U;
}

/* The session was reported once as a device failure with @p native_code, the exit flag raised, and the receiver's
 * ending committed as @p receiver_ended says. */
void
expect_reported_once(unsigned int generation, int native_code, int receiver_ended) {
    assert(dsd_input_failure_generation() == generation + 1U);
    dsd_input_failure failure{};
    dsd_input_failure_get(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_DEVICE);
    assert(failure.native_code == native_code);
    assert(dsd_exitflag_load() == 1);
    assert(dsd_input_failure_receiver_ended() == receiver_ended);
}

/* Nothing reported since @p generation and nothing ended the session. */
void
expect_running(unsigned int generation) {
    assert(dsd_input_failure_generation() == generation);
    assert(dsd_exitflag_load() == 0);
    assert(dsd_input_failure_receiver_ended() == 0);
}

/* Wait until the verdict after @p in_grace began waiting out the unplug-owner grace, however late its thread runs. */
void
wait_verdict_in_grace(unsigned int in_grace) {
    (void)wait_for([in_grace] { return rtl_device_test_verdicts_in_grace() != in_grace; }, 5000U);
    assert(rtl_device_test_verdicts_in_grace() == in_grace + 1U);
}

/* A demod waiting on the input ring's ready condition for samples, until a broadcast finds the exit flag set (5 s at
 * most). */
struct ring_waiter {
    input_ring_state* ring = nullptr;
    std::atomic<int> waiting{0};
    std::atomic<int> woken{0};
    dsd_thread_t thread{};
};

DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
wait_for_ring_wake(void* arg) {
    auto* waiter = static_cast<ring_waiter*>(arg);
    dsd_mutex_lock(&waiter->ring->ready_m);
    waiter->waiting.store(1, std::memory_order_release);
    for (;;) {
        const int rc = dsd_cond_timedwait(&waiter->ring->ready, &waiter->ring->ready_m, 5000U);
        if (rc != 0) {
            break;
        }
        if (dsd_exitflag_load() != 0) {
            waiter->woken.store(1, std::memory_order_release);
            break;
        }
    }
    dsd_mutex_unlock(&waiter->ring->ready_m);
    DSD_THREAD_RETURN;
}

void
start_waiter(ring_waiter* waiter, input_ring_state* ring) {
    waiter->ring = ring;
    const int created = dsd_thread_create(&waiter->thread, wait_for_ring_wake, waiter);
    assert(created == 0);
    assert(wait_for([waiter] { return waiter->waiting.load(std::memory_order_acquire) != 0; }, 3000U));
    /* The waiter holds the lock until its wait releases it. */
    dsd_mutex_lock(&ring->ready_m);
    dsd_mutex_unlock(&ring->ready_m);
}

void
expect_waiter_woken(ring_waiter* waiter) {
    dsd_thread_join(waiter->thread);
    assert(waiter->woken.load(std::memory_order_acquire) == 1);
}

/* A silence verdict of reads that keep returning @p mode: reported once with -ETIMEDOUT and the receiver's ending,
 * from the limit on, waking the demod; the reader then leaves by itself. */
void
expect_silence_ends_session(input_ring_state* ring, int mode) {
    rtl_device_test_set_progress_limit_ms(kLimitMs);
    reset_session();
    reset_fake(READ_SAMPLES);
    const unsigned int generation = dsd_input_failure_generation();
    ring_waiter waiter;
    start_waiter(&waiter, ring);
    rtl_device* dev = start_device(ring);
    wait_sample_reads(5);
    g_fake.mode.store(mode);
    const uint64_t silent_ms = dsd_realtime_mono_ms();
    const uint64_t ended_ms = wait_receiver_ended(3000U);
    assert(ended_ms != 0U);
    assert(ended_ms - silent_ms >= kLimitMs - kPeriodMs);
    assert(ended_ms - silent_ms < 1500U);
    expect_reported_once(generation, -ETIMEDOUT, 1);
    expect_waiter_woken(&waiter);
    wait_reader_exited(dev);
    dsd_sleep_ms(100U);
    expect_reported_once(generation, -ETIMEDOUT, 1);
    end_device(dev);
    expect_reported_once(generation, -ETIMEDOUT, 1);
}

void
timeouts_past_limit_end_session(input_ring_state* ring) {
    expect_silence_ends_session(ring, READ_TIMEOUT);
}

void
overflows_past_limit_end_session(input_ring_state* ring) {
    expect_silence_ends_session(ring, READ_OVERFLOW);
}

/* The verdict waits out the unplug-owner grace on the monitor while the reader keeps reading: samples that resume
 * inside it cancel the verdict, and the session runs on. */
void
resumed_samples_during_grace_cancel(input_ring_state* ring) {
    rtl_device_test_set_progress_limit_ms(kLimitMs);
    rtl_device_set_unplug_owner_grace_ms(1000U);
    reset_session();
    reset_fake(READ_TIMEOUT);
    const unsigned int generation = dsd_input_failure_generation();
    const unsigned int in_grace = rtl_device_test_verdicts_in_grace();
    rtl_device* dev = start_device(ring);
    wait_verdict_in_grace(in_grace);
    g_fake.mode.store(READ_SAMPLES);
    const int before = g_fake.sample_reads.load();
    dsd_sleep_ms(1500U);
    assert(g_fake.sample_reads.load() > before);
    expect_running(generation);
    end_device(dev);
    expect_running(generation);
    rtl_device_set_unplug_owner_grace_ms(0U);
}

/* A control transaction holding the driver lock for longer than the limit keeps the reader from reading: that time is
 * the control's, not silence. */
void
long_control_hold_does_not_accrue(input_ring_state* ring) {
    rtl_device_test_set_progress_limit_ms(kSteadyLimitMs);
    reset_session();
    reset_fake(READ_SAMPLES);
    const unsigned int generation = dsd_input_failure_generation();
    rtl_device* dev = start_device(ring);
    wait_sample_reads(5);
    const int held = rtl_device_test_soapy_control_hold(dev, kOutlastMs);
    assert(held == 0);
    const int after_hold = g_fake.sample_reads.load();
    dsd_sleep_ms(300U);
    assert(g_fake.sample_reads.load() > after_hold);
    expect_running(generation);
    end_device(dev);
    expect_running(generation);
}

/* A control waiting for the driver lock takes it before the reader's next read. The reader takes the lock again the
 * moment a read returns, here with no work in between (empty reads), and a mutex goes to whichever thread runs first:
 * a control woken by the unlock would lose it to read after read, the more so on a busy CPU. Each control here starts
 * while a read holds the lock, and a read may begin just as a control starts waiting, once per control; any more read
 * ahead of a waiting control. */
void
controls_go_before_next_read(input_ring_state* ring) {
    constexpr int kControls = 20;
    rtl_device_test_set_progress_limit_ms(kSteadyLimitMs);
    reset_session();
    reset_fake(READ_EMPTY);
    rtl_device* dev = start_device(ring);
    assert(wait_for([] { return g_fake.reads.load() >= 5; }, 3000U));
    g_fake.watched.store(dev);
    for (int i = 0; i < kControls; ++i) {
        const int held = rtl_device_test_soapy_control_hold(dev, 1U);
        assert(held == 0);
    }
    g_fake.watched.store(nullptr);
    const int past = g_fake.reads_past_control.load();
    if (past > kControls) {
        DSD_FPRINTF(stderr, "%d reads began while a control waited, over %d controls\n", past, kControls);
    }
    assert(past <= kControls);
    end_device(dev);
}

/* A control waiting for the driver lock behind a hung read. */
struct control_waiter {
    rtl_device* dev = nullptr;
    std::atomic<int> done{0};
    dsd_thread_t thread{};
};

DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
run_control(void* arg) {
    auto* control = static_cast<control_waiter*>(arg);
    (void)rtl_device_test_soapy_control_hold(control->dev, 10U);
    control->done.store(1, std::memory_order_release);
    DSD_THREAD_RETURN;
}

/* A read that hangs holds the driver lock as a control does, and still accrues silence, however long a control waits
 * behind it: the session ends while the read is still hung. Released, the read returns and the reader leaves. */
void
timeouts_do_not_pause_accrual(input_ring_state* ring) {
    rtl_device_test_set_progress_limit_ms(kLimitMs);
    reset_session();
    reset_fake(READ_HANG);
    const unsigned int generation = dsd_input_failure_generation();
    const uint64_t started_ms = dsd_realtime_mono_ms();
    rtl_device* dev = start_device(ring);
    assert(wait_for([] { return g_fake.hung.load() != 0; }, 3000U));
    control_waiter control;
    control.dev = dev;
    const int created = dsd_thread_create(&control.thread, run_control, &control);
    assert(created == 0);
    const uint64_t ended_ms = wait_receiver_ended(3000U);
    assert(ended_ms != 0U);
    assert(ended_ms - started_ms >= kLimitMs - kPeriodMs);
    assert(g_fake.hung.load() == 1);
    assert(control.done.load() == 0);
    expect_reported_once(generation, -ETIMEDOUT, 1);
    g_fake.release.store(1);
    dsd_thread_join(control.thread);
    wait_reader_exited(dev);
    end_device(dev);
    expect_reported_once(generation, -ETIMEDOUT, 1);
}

/* A start that fails in the reader, with @p setup_result from the setup (and @p mtu elements per read): reported at
 * once as a device failure with @p native_code, even under an unplug-owner grace, without the receiver's ending, and
 * the demod waiting on the input ring woken. Nothing is read. "At once" is well inside half the grace, so a report
 * that waited out the grace fails, and a loaded runner that is slow to start the reader does not. */
void
expect_setup_failure(input_ring_state* ring, int setup_result, size_t mtu, int native_code) {
    constexpr uint32_t kSetupGraceMs = 10000U;
    rtl_device_set_unplug_owner_grace_ms(kSetupGraceMs);
    rtl_device_test_set_progress_limit_ms(kLimitMs);
    reset_session();
    reset_fake(READ_SAMPLES);
    g_fake.setup_result.store(setup_result);
    g_fake.mtu.store(mtu);
    const unsigned int generation = dsd_input_failure_generation();
    ring_waiter waiter;
    start_waiter(&waiter, ring);
    const uint64_t started_ms = dsd_realtime_mono_ms();
    rtl_device* dev = start_device(ring);
    const uint64_t reported_ms = wait_reported(generation, kSetupGraceMs / 2U);
    assert(reported_ms != 0U);
    assert(reported_ms - started_ms < kSetupGraceMs / 2U);
    expect_reported_once(generation, native_code, 0);
    expect_waiter_woken(&waiter);
    wait_reader_exited(dev);
    dsd_sleep_ms(2U * kLimitMs);
    expect_reported_once(generation, native_code, 0);
    assert(g_fake.reads.load() == 0);
    end_device(dev);
    expect_reported_once(generation, native_code, 0);
    rtl_device_set_unplug_owner_grace_ms(0U);
}

void
setup_failure_reports_once_and_wakes_decoder(input_ring_state* ring) {
    expect_setup_failure(ring, RTL_DEVICE_TEST_SOAPY_STREAM_ERROR, 256U, RTL_DEVICE_TEST_SOAPY_STREAM_ERROR);
    expect_setup_failure(ring, RTL_DEVICE_TEST_SOAPY_THROW, 256U, -EIO);
    /* A buffer no allocator can give: the reader's own allocation fails. */
    expect_setup_failure(ring, 0, SIZE_MAX, -ENOMEM);
}

/* A reader that leaves its loop with the session running: reported once, for its receiver, with @p native_code, and
 * the demod waiting on the input ring woken. */
void
expect_read_failure(input_ring_state* ring, int mode, int native_code) {
    rtl_device_test_set_progress_limit_ms(kSteadyLimitMs);
    reset_session();
    reset_fake(READ_SAMPLES);
    const unsigned int generation = dsd_input_failure_generation();
    ring_waiter waiter;
    start_waiter(&waiter, ring);
    rtl_device* dev = start_device(ring);
    wait_sample_reads(5);
    g_fake.mode.store(mode);
    const uint64_t ended = wait_receiver_ended(3000U);
    assert(ended != 0U);
    expect_reported_once(generation, native_code, 1);
    expect_waiter_woken(&waiter);
    wait_reader_exited(dev);
    dsd_sleep_ms(2U * kLimitMs);
    expect_reported_once(generation, native_code, 1);
    end_device(dev);
    expect_reported_once(generation, native_code, 1);
}

void
exception_reports_once(input_ring_state* ring) {
    expect_read_failure(ring, READ_THROW, -EIO);
}

void
fatal_read_reports_once(input_ring_state* ring) {
    expect_read_failure(ring, READ_FAIL, RTL_DEVICE_TEST_SOAPY_STREAM_ERROR);
}

/* Without its monitor a receiver that stops would go unnoticed: the start fails, and nothing is set up or reported. */
void
monitor_create_failure_fails_start(input_ring_state* ring) {
    rtl_device_test_set_progress_limit_ms(kLimitMs);
    reset_session();
    reset_fake(READ_SAMPLES);
    const unsigned int generation = dsd_input_failure_generation();
    rtl_device* dev = make_device(ring);
    rtl_device_test_refuse_progress_monitor(1);
    const int started = rtl_device_start_async(dev, kBufLen);
    assert(started != 0);
    rtl_device_test_refuse_progress_monitor(0);
    dsd_sleep_ms(100U);
    assert(g_fake.setup_calls.load() == 0);
    assert(device_state(dev).monitor_started == 0);
    expect_running(generation);
    rtl_device_test_soapy_device_free(dev);
    expect_running(generation);
}

/* A stop while the reader sets the stream up waits for the setup, and the reader never reads: whether the setup then
 * succeeds or fails, nothing is reported, and the stream it opened is closed. */
void
expect_stop_during_setup(input_ring_state* ring, int setup_result) {
    rtl_device_test_set_progress_limit_ms(kLimitMs);
    reset_session();
    reset_fake(READ_SAMPLES);
    g_fake.setup_hold_ms.store(kLimitMs);
    g_fake.setup_result.store(setup_result);
    const unsigned int generation = dsd_input_failure_generation();
    rtl_device* dev = start_device(ring);
    assert(wait_for([] { return g_fake.setup_entered.load() != 0; }, 3000U));
    const int stopped = rtl_device_stop_async(dev);
    assert(stopped == 0);
    const rtl_device_test_soapy_state state = device_state(dev);
    assert(state.reader_exited == 1);
    assert(state.monitor_started == 0);
    assert(state.stream_open == 0);
    assert(state.stream_closes == (setup_result == 0 ? 1U : 0U));
    assert(g_fake.reads.load() == 0);
    dsd_sleep_ms(2U * kLimitMs);
    expect_running(generation);
    rtl_device_test_soapy_device_free(dev);
    expect_running(generation);
}

void
stop_during_setup(input_ring_state* ring) {
    expect_stop_during_setup(ring, 0);
    expect_stop_during_setup(ring, RTL_DEVICE_TEST_SOAPY_STREAM_ERROR);
}

/* Issue #1023: the start's set-up result, waited for on the starting thread (rtl_device_wait_started()). The reader
 * sets the stream up after the start returned; a set-up held for kSetupHoldMs that then fails (@p setup_result, with
 * @p mtu elements per read) is a failed start, reported once by the reader with @p native_code. The reader raises the
 * exit flag after reporting it, so the wait returns only once the set-up ended, as a stop (a raised exit flag), with
 * the failure published. */
constexpr uint32_t kSetupHoldMs = 200U;

void
expect_delayed_setup_failure(input_ring_state* ring, int setup_result, size_t mtu, int native_code) {
    rtl_device_test_set_progress_limit_ms(kSteadyLimitMs);
    reset_session();
    reset_fake(READ_SAMPLES);
    g_fake.setup_hold_ms.store(kSetupHoldMs);
    g_fake.setup_result.store(setup_result);
    g_fake.mtu.store(mtu);
    const unsigned int generation = dsd_input_failure_generation();
    const uint64_t started_ms = dsd_realtime_mono_ms();
    rtl_device* dev = start_device(ring);
    const int waited = rtl_device_wait_started(dev);
    assert(waited == 1);
    assert(dsd_realtime_mono_ms() - started_ms >= kSetupHoldMs - kPeriodMs);
    assert(g_fake.setup_calls.load() == 1);
    expect_reported_once(generation, native_code, 0);
    assert(g_fake.reads.load() == 0);
    end_device(dev);
    expect_reported_once(generation, native_code, 0);
}

void
start_wait_reports_delayed_setup_failure(input_ring_state* ring) {
    expect_delayed_setup_failure(ring, RTL_DEVICE_TEST_SOAPY_STREAM_ERROR, 256U, RTL_DEVICE_TEST_SOAPY_STREAM_ERROR);
    expect_delayed_setup_failure(ring, RTL_DEVICE_TEST_SOAPY_THROW, 256U, -EIO);
    /* The reader's own read buffers cannot be allocated. */
    expect_delayed_setup_failure(ring, 0, SIZE_MAX, -ENOMEM);
}

/* A set-up that succeeds after kSetupHoldMs is ready then, though the receiver sends nothing (every read times out, or
 * returns no samples): ready means set up, not that samples arrived. */
void
start_wait_ready_after_delayed_setup(input_ring_state* ring) {
    const int silent_modes[] = {READ_TIMEOUT, READ_EMPTY};
    for (const int mode : silent_modes) {
        rtl_device_test_set_progress_limit_ms(kSteadyLimitMs);
        reset_session();
        reset_fake(mode);
        g_fake.setup_hold_ms.store(kSetupHoldMs);
        const unsigned int generation = dsd_input_failure_generation();
        const uint64_t started_ms = dsd_realtime_mono_ms();
        rtl_device* dev = start_device(ring);
        const int waited = rtl_device_wait_started(dev);
        assert(waited == 0);
        assert(dsd_realtime_mono_ms() - started_ms >= kSetupHoldMs - kPeriodMs);
        assert(device_state(dev).reader_entered == 1);
        assert(g_fake.sample_reads.load() == 0);
        expect_running(generation);
        end_device(dev);
        expect_running(generation);
    }
}

/* Raises the exit flag once the stand-in driver's set-up began, as a Ctrl-C or a frontend's Stop does. */
DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
raise_exit_during_setup(void* arg) {
    (void)arg;
    (void)wait_for([] { return g_fake.setup_entered.load() != 0; }, 3000U);
    dsd_sleep_ms(20U);
    dsd_exitflag_store(1);
    DSD_THREAD_RETURN;
}

/* A stop while the set-up is pending ends the wait as a stop (1), before the set-up finished, with nothing reported;
 * whether the set-up then succeeds or fails, the stop afterwards is silent and closes what it opened. */
void
expect_exit_during_pending_setup(input_ring_state* ring, int setup_result) {
    rtl_device_test_set_progress_limit_ms(kSteadyLimitMs);
    reset_session();
    reset_fake(READ_SAMPLES);
    g_fake.setup_hold_ms.store(kOutlastMs);
    g_fake.setup_result.store(setup_result);
    const unsigned int generation = dsd_input_failure_generation();
    rtl_device* dev = start_device(ring);
    dsd_thread_t raiser{};
    const int created = dsd_thread_create(&raiser, raise_exit_during_setup, nullptr);
    assert(created == 0);
    const uint64_t started_ms = dsd_realtime_mono_ms();
    const int waited = rtl_device_wait_started(dev);
    const uint64_t waited_ms = dsd_realtime_mono_ms() - started_ms;
    dsd_thread_join(raiser);
    assert(waited == 1);
    assert(waited_ms < kOutlastMs / 2U);
    assert(g_fake.reads.load() == 0);
    end_device(dev);
    assert(dsd_input_failure_generation() == generation);
    assert(dsd_input_failure_receiver_ended() == 0);
    reset_session();
}

void
start_wait_ends_on_stop_during_setup(input_ring_state* ring) {
    expect_exit_during_pending_setup(ring, 0);
    expect_exit_during_pending_setup(ring, RTL_DEVICE_TEST_SOAPY_STREAM_ERROR);
}

/* A stop while the silence verdict waits out the unplug-owner grace keeps the session silent and joins the monitor at
 * once. */
void
stop_during_grace(input_ring_state* ring) {
    rtl_device_test_set_progress_limit_ms(kLimitMs);
    rtl_device_set_unplug_owner_grace_ms(kSteadyLimitMs);
    reset_session();
    reset_fake(READ_TIMEOUT);
    const unsigned int generation = dsd_input_failure_generation();
    const unsigned int in_grace = rtl_device_test_verdicts_in_grace();
    rtl_device* dev = start_device(ring);
    wait_verdict_in_grace(in_grace);
    expect_running(generation);
    const uint64_t stop_ms = dsd_realtime_mono_ms();
    end_device(dev);
    assert(dsd_realtime_mono_ms() - stop_ms < 500U);
    dsd_sleep_ms(100U);
    expect_running(generation);
    rtl_device_set_unplug_owner_grace_ms(0U);
}

/* The session's own stop, or a destroy with no stop first, ends a streaming or timing-out reader silently. */
void
intentional_stop_silent(input_ring_state* ring) {
    rtl_device_test_set_progress_limit_ms(kSteadyLimitMs);
    reset_session();
    reset_fake(READ_SAMPLES);
    const unsigned int generation = dsd_input_failure_generation();
    rtl_device* dev = start_device(ring);
    wait_sample_reads(5);
    assert(device_state(dev).reader_entered == 1);
    const int stopped = rtl_device_stop_async(dev);
    assert(stopped == 0);
    rtl_device_test_soapy_state state = device_state(dev);
    assert(state.reader_exited == 1);
    assert(state.monitor_started == 0);
    assert(state.stream_open == 0);
    assert(state.stream_closes == 1U);
    rtl_device_test_soapy_device_free(dev);
    expect_running(generation);

    reset_fake(READ_TIMEOUT);
    dev = start_device(ring);
    assert(wait_for([] { return g_fake.reads.load() >= 5; }, 3000U));
    rtl_device_test_soapy_device_free(dev);
    dsd_sleep_ms(100U);
    expect_running(generation);
}

void
internal_read_failure_is_not_receiver_loss(input_ring_state* ring) {
    rtl_device_test_set_progress_limit_ms(kSteadyLimitMs);
    rtl_device_set_unplug_owner_grace_ms(kSteadyLimitMs);
    reset_session();
    reset_fake(READ_SAMPLES);
    const unsigned int generation = dsd_input_failure_generation();
    rtl_device_test_soapy_internal_read_failure(1);
    const uint64_t start = dsd_realtime_mono_ms();
    rtl_device* dev = start_device(ring);
    const uint64_t reported = wait_reported(generation, 3000U);
    assert(reported > 0U && reported - start < 1000U);
    expect_reported_once(generation, -EIO, 0);
    end_device(dev);
    rtl_device_test_soapy_internal_read_failure(0);
    rtl_device_set_unplug_owner_grace_ms(0U);
}

void
restart_clears_stream_counters(input_ring_state* ring) {
    rtl_device_test_set_progress_limit_ms(kSteadyLimitMs);
    reset_session();
    reset_fake(READ_TIMEOUT);
    rtl_device* dev = start_device(ring);
    (void)wait_for([] { return g_fake.reads.load() >= 6; }, 1000U);
    const int timeout_reads = g_fake.reads.load();
    g_fake.mode.store(READ_OVERFLOW);
    (void)wait_for([timeout_reads] { return g_fake.reads.load() >= timeout_reads + 7; }, 1000U);
    const int stopped = rtl_device_stop_async(dev);
    assert(stopped == 0);
    const auto before = device_state(dev);
    assert(before.timeouts >= 5U && before.overflows >= 5U);
    reset_fake(READ_SAMPLES);
    const int started = rtl_device_start_async(dev, kBufLen);
    assert(started == 0);
    wait_sample_reads(5);
    const int stopped_again = rtl_device_stop_async(dev);
    assert(stopped_again == 0);
    const auto after = device_state(dev);
    assert(after.timeouts == 0U && after.overflows == 0U);
    end_device(dev);
}

void
reader_create_failure_joins_monitor(input_ring_state* ring) {
    reset_session();
    reset_fake(READ_SAMPLES);
    const unsigned int generation = dsd_input_failure_generation();
    rtl_device* dev = make_device(ring);
    rtl_device_test_soapy_refuse_reader(1);
    const int started = rtl_device_start_async(dev, kBufLen);
    rtl_device_test_soapy_refuse_reader(0);
    assert(started != 0);
    const auto state = device_state(dev);
    assert(state.monitor_started == 0 && state.reader_entered == 0 && state.stream_open == 0);
    assert(g_fake.setup_calls.load() == 0);
    expect_running(generation);
    end_device(dev);
}

void
exception_during_monitor_grace_reports_once(input_ring_state* ring) {
    rtl_device_test_set_progress_limit_ms(kLimitMs);
    rtl_device_set_unplug_owner_grace_ms(kLimitMs);
    reset_session();
    reset_fake(READ_TIMEOUT);
    const unsigned int generation = dsd_input_failure_generation();
    const unsigned int in_grace = rtl_device_test_verdicts_in_grace();
    rtl_device* dev = start_device(ring);
    wait_verdict_in_grace(in_grace);
    g_fake.mode.store(READ_THROW);
    const uint64_t ended = wait_receiver_ended(3000U);
    assert(ended != 0U);
    end_device(dev);
    dsd_input_failure failure{};
    dsd_input_failure_get(&failure);
    assert(failure.native_code == -ETIMEDOUT || failure.native_code == -EIO);
    expect_reported_once(generation, failure.native_code, 1);
    rtl_device_set_unplug_owner_grace_ms(0U);
}

struct test_case {
    const char* name;
    void (*run)(input_ring_state* ring);
};

/* Issue #806 X12: a driver overflow loses samples the driver does not count. The ring takes a gap mark right after
 * the reads before it, so the demod starts over at the first sample after it, and the capture records a
 * driver_overflow MUTE there (one sample standing for the loss), so a replay resets at the same sample. */
void
overflow_marks_gap_and_capture(input_ring_state* shared) {
    (void)shared;
    constexpr int kBefore = 4;
    constexpr uint32_t kElems = 256U;
    auto ring = std::make_unique<input_ring_state>();
    const int initialized = input_ring_init(ring.get(), 1U << 20);
    assert(initialized == 0);
    char dir[DSD_TEST_PATH_MAX];
    char data_path[DSD_TEST_PATH_MAX];
    char meta_path[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_soapy_overflow") != nullptr);
    assert(dsd_test_path_join(data_path, sizeof data_path, dir, "ovf.iq") == 0);
    assert(dsd_test_path_join(meta_path, sizeof meta_path, dir, "ovf.iq.json") == 0);
    dsd_iq_capture_config cfg{};
    DSD_SNPRINTF(cfg.data_path, sizeof cfg.data_path, "%s", data_path);
    DSD_SNPRINTF(cfg.metadata_path, sizeof cfg.metadata_path, "%s", meta_path);
    cfg.format = DSD_IQ_FORMAT_CS16;
    DSD_SNPRINTF(cfg.capture_stage, sizeof cfg.capture_stage, "%s", "post_mute_pre_widen");
    cfg.sample_rate_hz = 1536000U;
    cfg.center_frequency_hz = 851375000ULL;
    cfg.capture_center_frequency_hz = 851375000ULL;
    cfg.rtl_dsp_bw_khz = 48;
    cfg.base_decimation = 32U;
    cfg.post_downsample = 1U;
    cfg.demod_rate_hz = 48000U;
    cfg.muted_bytes_excluded = 1;
    DSD_SNPRINTF(cfg.source_backend, sizeof cfg.source_backend, "%s", "soapy");
    dsd_iq_capture_writer* writer = nullptr;
    char err[256] = {0};
    assert(dsd_iq_capture_open(&cfg, &writer, err, sizeof err) == DSD_IQ_OK && writer);

    rtl_device_test_set_progress_limit_ms(kSteadyLimitMs);
    reset_session();
    reset_fake(READ_SAMPLES);
    g_fake.overflow_after.store(kBefore);
    rtl_device* dev = make_device(ring.get());
    rtl_device_set_iq_capture_writer(dev, writer);
    const int started = rtl_device_start_async(dev, kBufLen);
    assert(started == 0);
    for (int i = 0; i < 2000 && g_fake.sample_reads.load() < kBefore + 3; i++) {
        dsd_sleep_ms(1);
    }
    assert(g_fake.sample_reads.load() >= kBefore + 3);
    const int stopped = rtl_device_stop_async(dev);
    assert(stopped == 0);
    assert(device_state(dev).overflows == 1U);
    rtl_device_set_iq_capture_writer(dev, nullptr);
    const dsd_iq_capture_final_stats stats{};
    dsd_iq_capture_close(writer, &stats);

    /* The gap sits after the kBefore reads' samples, and nothing but it is marked. */
    assert(ring->gap_write.load() - ring->gap_read.load() == 1U);
    assert(ring->gap_at[ring->gap_read.load() % INPUT_RING_GAP_SLOTS].load() == (uint64_t)kBefore * kElems * 2U);
    dsd_iq_replay_config meta{};
    assert(dsd_iq_replay_read_metadata(meta_path, &meta, err, sizeof err) == DSD_IQ_OK);
    assert(meta.event_count == 1U && meta.events[0].kind == DSD_IQ_EVENT_MUTE);
    assert(strcmp(meta.events[0].reason, RTL_CAPTURE_MUTE_REASON_DRIVER_OVERFLOW) == 0);
    assert(meta.events[0].byte_offset == (uint64_t)kBefore * kElems * 4U);
    assert(meta.events[0].duration_bytes == 4U);
    dsd_iq_replay_config_clear(&meta);

    rtl_device_test_soapy_device_free(dev);
    input_ring_destroy(ring.get());
    static const char* const kFiles[] = {"ovf.iq", "ovf.iq.json", nullptr};
    assert(dsd_test_remove_temp_dir(dir, kFiles) == 0);
}

/* What a HackRF can still hand over after a retune, by its sources: libhackrf keeps four transfers of 131,072 samples
 * in flight, and SoapyHackRF queues up to the "buffers" stream argument of them (15 when none is given), dropping the
 * oldest when the reader falls behind. A reader descheduled across a hop meets all of it, after the block it may hold
 * from a read made before the mute was armed. */
constexpr size_t kHackrfBufferSamples = 131072U;
constexpr size_t kHackrfTransfersInFlight = 4U;
constexpr size_t kSoapyHackrfDefaultBuffers = 15U;
constexpr size_t kReaderBlocks = 1U;
constexpr float kStaleMarker = 0.75f;

/* A CF32 driver that delivers nothing until armed, then @p stale backlog samples (kStaleMarker on I) and @p clean
 * samples (zero) after them, an MTU at a time. */
struct retune_backlog {
    std::atomic<int> armed{0};
    std::atomic<size_t> delivered{0U};
    size_t stale = 0U;
    size_t clean = 0U;
};

retune_backlog g_backlog;

int
backlog_setup(void* ctx, size_t* mtu_elems) {
    (void)ctx;
    *mtu_elems = 16384U;
    return 0;
}

int
backlog_read(void* ctx, void* buff, size_t elems, long timeout_us) {
    (void)timeout_us;
    auto* backlog = static_cast<retune_backlog*>(ctx);
    const size_t total = backlog->stale + backlog->clean;
    const size_t done = backlog->delivered.load(std::memory_order_acquire);
    if (backlog->armed.load(std::memory_order_acquire) == 0 || done >= total) {
        dsd_sleep_ms(1U);
        return 0;
    }
    const size_t n = elems < total - done ? elems : total - done;
    auto* iq = static_cast<float*>(buff);
    for (size_t i = 0; i < n; i++) {
        iq[2U * i] = done + i < backlog->stale ? kStaleMarker : 0.0f;
        iq[2U * i + 1U] = 0.0f;
    }
    backlog->delivered.store(done + n, std::memory_order_release);
    return (int)n;
}

/* The "buffers" stream argument @p dev gives SoapyHackRF, or the driver's default when it gives none. */
size_t
hackrf_queue_buffers(const rtl_device* dev) {
    char args[256];
    assert(rtl_device_test_soapy_stream_args(dev, args, sizeof args) == 0);
    const char* at = strstr(args, "buffers=");
    if (at == nullptr) {
        return kSoapyHackrfDefaultBuffers;
    }
    const char* digits = at + strlen("buffers=");
    char* end = nullptr;
    const long buffers = strtol(digits, &end, 10);
    assert(end != digits && (*end == '\0' || *end == ','));
    assert(buffers > 0);
    return (size_t)buffers;
}

/* A retune on a HackRF at @p rate_hz whose reader fell behind: the driver hands over the whole backlog it can hold (its
 * queue at the depth dsd-neo set it to, and the transfers in flight), then the new frequency's samples. The mute the
 * stream arms swallows all of the backlog, and the samples after it reach the input ring. */
void
expect_retune_mute_covers_hackrf_queue(uint32_t rate_hz) {
    reset_session();
    auto own_ring = std::make_unique<input_ring_state>();
    assert(input_ring_init(own_ring.get(), 1U << 23) == 0);
    g_backlog.armed.store(0);
    g_backlog.delivered.store(0U);
    rtl_device_test_soapy_driver driver = {backlog_setup, backlog_read, &g_backlog, 0, 0.0};
    rtl_device* dev = rtl_device_test_soapy_device(own_ring.get(), &driver);
    assert(dev);
    rtl_device_test_soapy_device_set_driver_key(dev, "HackRF");
    /* The driver's queue and USB transfers, and the block a reader paused between its read and the mute holds (the
       driver's MTU is one buffer): each comes out of the mute once the retune armed it. */
    g_backlog.stale = (hackrf_queue_buffers(dev) + kHackrfTransfersInFlight + kReaderBlocks) * kHackrfBufferSamples;
    const int mute_bytes = rtl_stream_test_retune_mute_bytes_for_device(dev, rate_hz, 0, 1);
    const size_t mute_samples = (size_t)mute_bytes / 2U;
    /* Enough new samples to come out past the mute either way. */
    g_backlog.clean = (mute_samples > g_backlog.stale ? mute_samples - g_backlog.stale : 0U) + kHackrfBufferSamples;
    assert(rtl_device_start_async(dev, kBufLen) == 0);
    rtl_device_mute(dev, mute_bytes);
    g_backlog.armed.store(1, std::memory_order_release);

    const size_t total = g_backlog.stale + g_backlog.clean;
    const size_t expected_floats = 2U * (total > mute_samples ? total - mute_samples : 0U);
    const bool arrived = wait_for(
        [&] {
            return g_backlog.delivered.load(std::memory_order_acquire) >= total
                   && input_ring_used(own_ring.get()) >= expected_floats;
        },
        10000U);
    (void)rtl_device_stop_async(dev);
    rtl_device_test_soapy_device_free(dev);
    assert(arrived);

    const size_t used = input_ring_used(own_ring.get());
    std::unique_ptr<float[]> got(new float[used > 0U ? used : 1U]);
    size_t read = 0U;
    while (read < used) {
        const int n = input_ring_read_block(own_ring.get(), got.get() + read, used - read);
        assert(n > 0);
        read += (size_t)n;
    }
    size_t stale = 0U;
    for (size_t i = 0; i < used; i++) {
        stale += (got[i] > 0.5f || got[i] < -0.5f) ? 1U : 0U;
    }
    if (stale != 0U || used != expected_floats) {
        DSD_FPRINTF(stderr,
                    "retune mute at %u Hz: %zu stale floats reached the ring (%zu floats, %zu expected; backlog %zu, "
                    "mute %zu samples)\n",
                    rate_hz, stale, used, expected_floats, g_backlog.stale, mute_samples);
    }
    assert(stale == 0U);
    assert(used == expected_floats);
    input_ring_destroy(own_ring.get());
    reset_session();
}

/* At 10 MS/s, where a HackRF runs, and at 2 MS/s, where soapy_profile = "generic" runs it. */
void
retune_mute_covers_hackrf_backlog(input_ring_state* ring) {
    (void)ring;
    expect_retune_mute_covers_hackrf_queue(10000000U);
    expect_retune_mute_covers_hackrf_queue(2000000U);
}

const test_case kCases[] = {
    {"overflow_marks_gap_and_capture", overflow_marks_gap_and_capture},
    {"internal_read_failure_is_not_receiver_loss", internal_read_failure_is_not_receiver_loss},
    {"restart_clears_stream_counters", restart_clears_stream_counters},
    {"reader_create_failure_joins_monitor", reader_create_failure_joins_monitor},
    {"exception_during_monitor_grace_reports_once", exception_during_monitor_grace_reports_once},
    {"timeouts_past_limit_end_session", timeouts_past_limit_end_session},
    {"overflows_past_limit_end_session", overflows_past_limit_end_session},
    {"resumed_samples_during_grace_cancel", resumed_samples_during_grace_cancel},
    {"long_control_hold_does_not_accrue", long_control_hold_does_not_accrue},
    {"controls_go_before_next_read", controls_go_before_next_read},
    {"timeouts_do_not_pause_accrual", timeouts_do_not_pause_accrual},
    {"setup_failure_reports_once_and_wakes_decoder", setup_failure_reports_once_and_wakes_decoder},
    {"exception_reports_once", exception_reports_once},
    {"fatal_read_reports_once", fatal_read_reports_once},
    {"monitor_create_failure_fails_start", monitor_create_failure_fails_start},
    {"stop_during_setup", stop_during_setup},
    {"start_wait_reports_delayed_setup_failure", start_wait_reports_delayed_setup_failure},
    {"start_wait_ready_after_delayed_setup", start_wait_ready_after_delayed_setup},
    {"start_wait_ends_on_stop_during_setup", start_wait_ends_on_stop_during_setup},
    {"stop_during_grace", stop_during_grace},
    {"intentional_stop_silent", intentional_stop_silent},
    {"retune_mute_covers_hackrf_backlog", retune_mute_covers_hackrf_backlog},
};

} // namespace

/* With no argument every case runs; with one, only the case of that name. */
int
main(int argc, char** argv) {
    auto ring = std::make_unique<input_ring_state>();
    const int initialized = input_ring_init(ring.get(), 1U << 16);
    assert(initialized == 0);
    rtl_device* probe = rtl_device_test_soapy_device(ring.get(), &g_driver);
    if (!probe) {
        DSD_FPRINTF(stderr, "SKIP: SoapySDR stream loss: no SoapySDR in this build\n");
        input_ring_destroy(ring.get());
        return 0;
    }
    rtl_device_test_soapy_device_free(probe);
    rtl_device_test_set_progress_period_ms(kPeriodMs);

    int ran = 0;
    for (const test_case& c : kCases) {
        if (argc > 1 && strcmp(argv[1], c.name) != 0) {
            continue;
        }
        DSD_FPRINTF(stderr, "case %s\n", c.name);
        c.run(ring.get());
        ran++;
    }
    assert(ran > 0);

    rtl_device_test_set_progress_limit_ms(0U);
    rtl_device_test_set_progress_period_ms(0U);
    reset_session();
    input_ring_destroy(ring.get());
    return 0;
}

// NOLINTEND(cert-dcl03-c,misc-static-assert)
