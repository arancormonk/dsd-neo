// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * #782: a stalled RTL-SDR opened from an Android descriptor, recovered in place and owing a reset before its next open,
 * over a fake dongle and the descriptor seams (the open, USBDEVFS_RESET and the identity read never reach a real
 * descriptor). The silence limit is 300 ms here, sampled every 20 ms; the test stands in for the stream's controller.
 *
 * - The obligation is bound to the descriptor the host published it with: a replacement publish clears or re-binds it,
 *   and the open that takes that descriptor resets it first and consumes it, or keeps it when the reset is refused.
 * - The swap closes the old handle, resets through the descriptor, opens the same descriptor again and replays the
 *   settings, in that order; a refused reset reopens without one, and a descriptor the reset left unusable, or one that
 *   no longer opens, fails the recovery and ends the session for the receiver.
 * - Before the recovery, the unplug-owner grace: samples inside it drop the recovery, a stop or a detach ends it, and the
 *   obligation is set at the verdict, before it, so a Stop inside it keeps the obligation for the next open.
 * - A stop that lands just before the reset cancels the recovery silently, with the obligation kept.
 */

#include <assert.h>
#include <atomic>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/io/rtl_device.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/input_ring.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <memory>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include "../test_support/rtl_stop_steps.h"
#include "rtl_stream_test_support.h"
#include "rtl_usb_identity.h"

struct rtl_device;

extern "C" void rtl_device_test_set_open_fd_failure_hook(int (*hook)(int));

// LLVM 22+ misclassifies these runtime test oracles as compile-time assertions.
// NOLINTBEGIN(cert-dcl03-c,misc-static-assert)

namespace {

constexpr uint32_t kLimitMs = 300U;
constexpr uint32_t kPeriodMs = 20U;
constexpr uint32_t kGraceMs = 400U;
constexpr uint64_t kWaitMs = 5000U;
constexpr int kFd = 31;

/* ---- What reached the dongle and the descriptor, in order ---- */

enum : int {
    EV_RESET = -1,   /* USBDEVFS_RESET on the descriptor */
    EV_OPEN_FD = -2, /* rtlsdr_open_fd() on the descriptor */
    /* #963: a stop's step lines, from the log tap while steps is set */
    EV_STOPPING = -3, /* "RTL-SDR: stopping the stream" */
    EV_STOPPED = -4,  /* "RTL-SDR: stream stopped in N ms" */
    EV_CLOSING = -5,  /* "RTL-SDR: closing the receiver" */
    EV_CLOSED = -6,   /* "RTL-SDR: receiver closed in N ms" or "kept after" */
    EV_IDENTITY = -7, /* the descriptor's identity read, which reads the opened handle's strings too */
};

struct events {
    std::mutex lock;
    std::vector<int> seen;
    std::vector<int> reset_fds;
    std::atomic<int> recording{0};
    std::atomic<int> steps{0};
};

events g_events;

void
note_event(int ev) {
    if (g_events.recording.load() == 0) {
        return;
    }
    const std::lock_guard<std::mutex> guard(g_events.lock);
    g_events.seen.push_back(ev);
}

std::vector<int>
events_take(void) {
    const std::lock_guard<std::mutex> guard(g_events.lock);
    std::vector<int> out;
    out.swap(g_events.seen);
    return out;
}

/* Where @p ev first appears in @p seen, or -1. */
int
first_at(const std::vector<int>& seen, int ev) {
    for (size_t i = 0; i < seen.size(); ++i) {
        if (seen[i] == ev) {
            return (int)i;
        }
    }
    return -1;
}

/* ---- The descriptor seams ---- */

std::atomic<int> g_reset_answer{0};
std::atomic<int> g_resets{0};
std::atomic<int> g_open_answer{1};
std::atomic<int> g_opens{0};
std::atomic<int> g_identity_calls{0};
/* From this identity read on, the descriptor leads to a dongle with another serial (0: never). */
std::atomic<int> g_identity_other_from{0};
/* Called by the reset seam before it answers, on the thread resetting. */
void (*g_on_reset)(void) = nullptr;

int
fake_fd_reset(int fd) {
    note_event(EV_RESET);
    {
        const std::lock_guard<std::mutex> guard(g_events.lock);
        g_events.reset_fds.push_back(fd);
    }
    if (g_on_reset != nullptr) {
        g_on_reset();
    }
    g_resets.fetch_add(1);
    return g_reset_answer.load();
}

/* A positive answer opens the fake dongle as the device behind the descriptor. */
int
fake_open_fd(int fd) {
    (void)fd;
    note_event(EV_OPEN_FD);
    g_opens.fetch_add(1);
    return g_open_answer.load();
}

int
fake_fd_identity(int fd, rtl_usb_identity* out) {
    (void)fd;
    note_event(EV_IDENTITY);
    const int call = g_identity_calls.fetch_add(1) + 1;
    out->vid = 0x0bda;
    out->pid = 0x2838;
    DSD_SNPRINTF(out->manufacturer, sizeof out->manufacturer, "%s", "Nooelec");
    DSD_SNPRINTF(out->product, sizeof out->product, "%s", "NESDR SMArt v5");
    const int other = g_identity_other_from.load();
    DSD_SNPRINTF(out->serial, sizeof out->serial, "%s", (other != 0 && call >= other) ? "00000002" : "00000001");
    return 0;
}

std::vector<int>
reset_fds_take(void) {
    const std::lock_guard<std::mutex> guard(g_events.lock);
    std::vector<int> out;
    out.swap(g_events.reset_fds);
    return out;
}

void
seams_reset(void) {
    g_reset_answer.store(0);
    g_resets.store(0);
    g_open_answer.store(1);
    g_opens.store(0);
    g_identity_calls.store(0);
    g_identity_other_from.store(0);
    g_on_reset = nullptr;
    g_events.recording.store(0);
    g_events.steps.store(0);
    (void)events_take();
    (void)reset_fds_take();
    rtl_device_test_hold_recovery_grace(0);
}

/* ---- Log tap ---- */

struct log_capture {
    std::mutex lock;
    std::string text;
};

log_capture g_log;

/* #963: a stop's step line in @p text, as its event, while a test asks for them among the dongle's ops. */
void
note_step_line(const char* text) {
    if (g_events.steps.load() == 0 || text == nullptr) {
        return;
    }
    const std::vector<std::string>& starts = rtl_stop_steps::starts();
    const int evs[] = {EV_STOPPING, EV_STOPPED, EV_CLOSING, EV_CLOSED, EV_CLOSED};
    for (size_t i = 0; i < starts.size(); ++i) {
        if (strncmp(text, starts[i].c_str(), starts[i].size()) == 0) {
            note_event(evs[i]);
            return;
        }
    }
}

void note_bracket_line(const char* text);

void
capture_log(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    note_step_line(text);
    note_bracket_line(text);
    auto* log = static_cast<log_capture*>(ctx);
    const std::lock_guard<std::mutex> guard(log->lock);
    log->text += (text != nullptr) ? text : "";
}

std::string
log_take(void) {
    const std::lock_guard<std::mutex> guard(g_log.lock);
    std::string out;
    out.swap(g_log.text);
    return out;
}

bool
log_has(const std::string& log, const char* needle) {
    if (log.find(needle) != std::string::npos) {
        return true;
    }
    DSD_FPRINTF(stderr, "missing \"%s\" in log:\n%s\n", needle, log.c_str());
    return false;
}

/* The logs print a native errno value, which differs between C libraries (ENOTSUP is 95 on glibc, 45 on macOS, 129
 * in the MSVC UCRT), so the expected text is built from the constant. */
std::string
with_errno(const char* head, int err, const char* tail) {
    return std::string(head) + "(errno " + std::to_string(err) + ")" + tail;
}

/* ---- Session ---- */

void
reset_session(void) {
    dsd_input_failure_clear();
    dsd_exitflag_store(0);
}

void
expect_running(void) {
    assert(dsd_exitflag_load() == 0);
    assert(dsd_input_failure_receiver_ended() == 0);
}

uint64_t
wait_receiver_ended(uint64_t timeout_ms) {
    const uint64_t deadline_ms = dsd_realtime_mono_ms() + timeout_ms;
    while (dsd_realtime_mono_ms() < deadline_ms) {
        if (dsd_input_failure_receiver_ended() != 0) {
            return dsd_realtime_mono_ms();
        }
        dsd_sleep_ms(2);
    }
    return 0U;
}

void
expect_receiver_ending(int native_code) {
    dsd_input_failure failure{};
    dsd_input_failure_get(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_DEVICE);
    assert(failure.native_code == native_code);
    assert(dsd_input_failure_receiver_ended() == 1);
}

/* ---- A device opened from the descriptor, its controller played by the test ---- */

unsigned char g_buffer[16384];
const int k_gains[] = {-10, 15, 40, 65, 90, 115, 140, 165, 190, 215, 240, 290, 340, 420};

void
dongle_on_op(void* ctx, int op) {
    (void)ctx;
    note_event(op);
}

void
dongle_init(rtl_device_test_usb_dongle* dongle) {
    DSD_MEMSET(dongle, 0, sizeof *dongle);
    dongle->tuner.tuner_type = 1; /* E4000 */
    dongle->gain.gain_count = (int)(sizeof k_gains / sizeof k_gains[0]);
    DSD_MEMCPY(dongle->gain.gains, k_gains, sizeof k_gains);
    dongle->on_op = dongle_on_op;
}

struct posts {
    std::atomic<int> count{0};
    std::atomic<uint64_t> last_ms{0U};
    std::atomic<int> owed_at_post{-2};
};

void
note_post(void* ctx) {
    auto* p = static_cast<posts*>(ctx);
    p->owed_at_post.store(rtl_device_preopened_fd_reset_owed());
    p->last_ms.store(dsd_realtime_mono_ms());
    p->count.fetch_add(1);
}

struct rig {
    std::unique_ptr<input_ring_state> ring;
    std::unique_ptr<rtl_device_test_usb_dongle> dongle = std::make_unique<rtl_device_test_usb_dongle>();
    rtl_device* dev = nullptr;
    posts posted;
};

/* @p reset_first: the host publishes the descriptor owing a reset. */
void
rig_open(rig& r, int reset_first = 0) {
    r.ring = std::make_unique<input_ring_state>();
    assert(input_ring_init(r.ring.get(), 1U << 18) == 0);
    dongle_init(r.dongle.get());
    rtl_device_test_usb_dongle_install(r.dongle.get());
    rtl_device_publish_preopened_fd(kFd, reset_first);
    r.dev = rtl_device_create(0, r.ring.get());
    assert(r.dev != nullptr);
    assert(rtl_device_usb_recovery_eligible(r.dev) == 1);
    assert(rtl_device_set_frequency(r.dev, 851012500U) == 0);
    assert(rtl_device_set_sample_rate(r.dev, 1536000U) == 0);
    assert(rtl_device_set_gain(r.dev, 240) == 0);
    rtl_device_set_recovery_callback(r.dev, note_post, &r.posted);
    rtl_device_test_usb_stream_attach();
    reset_session();
    assert(rtl_device_start_async(r.dev, 16U * 32U * 512U) == 0);
}

void
rig_close(rig& r) {
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    rtl_device_test_usb_stream_detach();
    rtl_device_test_usb_dongle_install(nullptr);
    assert(r.dongle->open_handles == 0);
    assert(r.dongle->stale_handle_calls == 0);
    assert(rtl_device_preopened_fd_held() == -1);
    input_ring_destroy(r.ring.get());
    rtl_device_set_preopened_fd(-1);
    reset_session();
}

void
deliver(const rig& r, int callbacks, unsigned int period_ms) {
    for (int i = 0; i < callbacks; ++i) {
        if (i > 0) {
            dsd_sleep_ms(period_ms);
        }
        rtl_device_test_usb_stream_deliver(r.dev, g_buffer, 512U);
    }
}

uint64_t
wait_posted(const rig& r, int n) {
    for (uint64_t waited = 0; waited < kWaitMs && r.posted.count.load() < n; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(r.posted.count.load() >= n);
    return r.posted.last_ms.load();
}

/* Wait until a stall recovery began its grace (the @p n-th ever). A test that acts inside the grace holds it open
 * first (rtl_device_test_hold_recovery_grace()), so its action lands there however late this thread runs. */
void
wait_in_grace(unsigned int n) {
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_recoveries_in_grace() < n; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_test_recoveries_in_grace() >= n);
}

/* Wait until the @p n-th pre-recovery grace ever has ended; how it ended. */
int
wait_grace_ended(unsigned int n) {
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_recovery_graces_ended() < n; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_test_recovery_graces_ended() >= n);
    return rtl_device_test_recovery_grace_result();
}

/* The pre-recovery grace's ends, as rtl_device_test_recovery_grace_result() reports them. */
constexpr int kGraceResumed = 1;
constexpr int kGraceLeft = 2;
constexpr int kGraceMoved = 3;

/* The stream's controller: take the request, reset and reopen, restart the reader, report. */
int
play_controller(const rig& r, char* why, size_t why_size) {
    assert(rtl_device_usb_recovery_take(r.dev) == 1);
    int rc = rtl_device_usb_recover_handle(r.dev, why, why_size);
    if (rc == 0) {
        rc = rtl_device_usb_resume_reader(r.dev);
    }
    rtl_device_usb_recovery_finish(r.dev, rc, why);
    return rc;
}

rtl_device_test_usb_swap_state
swap_state(const rig& r) {
    rtl_device_test_usb_swap_state st{};
    rtl_device_test_usb_swap_state_get(r.dev, &st);
    return st;
}

/* ---- The obligation and the open ---- */

/* Task 5 review: the reset request is bound to the descriptor it was published with. A replacement publish clears or
 * re-binds it, so it can never reach another descriptor's open. */
void
test_obligation_bound_to_its_descriptor(void) {
    seams_reset();
    rtl_device_publish_preopened_fd(45, 1);
    assert(rtl_device_preopened_fd_reset_owed() == 45);
    rtl_device_publish_preopened_fd(46, 0);
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    rtl_device_publish_preopened_fd(45, 1);
    rtl_device_set_preopened_fd(45);
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    rtl_device_publish_preopened_fd(45, 1);
    rtl_device_set_preopened_fd(-1);
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    rtl_device_publish_preopened_fd(-1, 1);
    assert(rtl_device_preopened_fd_reset_owed() == -1);

    /* A then B: B's open, the one that takes the slot, resets nothing. */
    auto ring = std::make_unique<input_ring_state>();
    auto dongle = std::make_unique<rtl_device_test_usb_dongle>();
    dongle_init(dongle.get());
    rtl_device_test_usb_dongle_install(dongle.get());
    rtl_device_publish_preopened_fd(45, 1);
    rtl_device_publish_preopened_fd(47, 0);
    rtl_device* dev = rtl_device_create(0, ring.get());
    assert(dev != nullptr && rtl_device_preopened_fd_held() == 47);
    assert(g_resets.load() == 0);
    rtl_device_destroy(dev);

    /* The descriptor that owes it is reset, once, before the open that takes it, and the obligation is consumed. */
    rtl_device_publish_preopened_fd(47, 1);
    g_events.recording.store(1);
    dev = rtl_device_create(0, ring.get());
    g_events.recording.store(0);
    assert(dev != nullptr);
    assert(reset_fds_take() == std::vector<int>{47});
    const std::vector<int> seen = events_take();
    assert(first_at(seen, EV_RESET) == 0 && first_at(seen, EV_OPEN_FD) == 1);
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    assert(log_has(log_take(), "RTL-SDR: reset the USB device through descriptor 47 before opening it"));
    rtl_device_destroy(dev);
    rtl_device_test_usb_dongle_install(nullptr);
    rtl_device_set_preopened_fd(-1);
}

/* The open's reset outcomes: refused, it opens without one and the obligation stays; a descriptor the reset left
 * unusable fails the open, which reports the session's device failure as any failed open does. */
void
test_open_reset_outcomes(void) {
    seams_reset();
    auto ring = std::make_unique<input_ring_state>();
    auto dongle = std::make_unique<rtl_device_test_usb_dongle>();
    dongle_init(dongle.get());
    rtl_device_test_usb_dongle_install(dongle.get());

    g_reset_answer.store(-EACCES);
    rtl_device_publish_preopened_fd(kFd, 1);
    rtl_device* dev = rtl_device_create(0, ring.get());
    assert(dev != nullptr && g_resets.load() == 1 && g_opens.load() == 1);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    assert(log_has(log_take(), with_errno("RTL-SDR: the USB reset through descriptor 31 before opening it was refused ",
                                          EACCES, "; opening it without one")
                                   .c_str()));
    rtl_device_destroy(dev);

    g_reset_answer.store(-ENODEV);
    g_open_answer.store(-4);
    dsd_input_failure_clear();
    rtl_device_publish_preopened_fd(kFd, 1);
    dev = rtl_device_create(0, ring.get());
    assert(dev == nullptr && g_resets.load() == 2);
    assert(log_has(
        log_take(),
        with_errno("RTL-SDR: the USB reset through descriptor 31 before opening it left it unusable ", ENODEV, "")
            .c_str()));
    dsd_input_failure failure{};
    dsd_input_failure_get(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_DEVICE && failure.native_code == -4);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    assert(rtl_device_preopened_fd_held() == -1);
    rtl_device_test_usb_dongle_install(nullptr);
    rtl_device_set_preopened_fd(-1);
    dsd_input_failure_clear();
}

/* A descriptor whose identity cannot be read opens, but is never reset in place: its open says why, once. */
void
test_unidentified_descriptor_not_recovered(void) {
    seams_reset();
    rtl_device_test_set_fd_identity_hook(nullptr);
    auto ring = std::make_unique<input_ring_state>();
    auto dongle = std::make_unique<rtl_device_test_usb_dongle>();
    dongle_init(dongle.get());
    rtl_device_test_usb_dongle_install(dongle.get());
    rtl_device_set_preopened_fd(kFd);
    (void)log_take();
    rtl_device* dev = rtl_device_create(0, ring.get());
    assert(dev != nullptr);
    assert(rtl_device_usb_recovery_eligible(dev) == 0);
    assert(log_has(log_take(), with_errno("RTL-SDR: stall recovery is off for this receiver: its descriptor's USB "
                                          "identity could not be read ",
                                          ENOTSUP, "")
                                   .c_str()));
    rtl_device_destroy(dev);
    rtl_device_test_usb_dongle_install(nullptr);
    rtl_device_set_preopened_fd(-1);
    rtl_device_test_set_fd_identity_hook(fake_fd_identity);
}

/* ---- The swap ---- */

/* Reset and reopened: the old handle is closed, then the descriptor is reset, then opened again, then the settings are
 * replayed; the stream resumes, the obligation the verdict set is consumed, and the device still holds its
 * descriptor. */
void
test_swap_order(void) {
    seams_reset();
    (void)log_take();
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    assert(r.posted.owed_at_post.load() == kFd);
    g_events.recording.store(1);
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == 0);
    g_events.recording.store(0);
    expect_running();
    const std::vector<int> seen = events_take();
    const int close_at = first_at(seen, RTL_TEST_DONGLE_CLOSE);
    const int reset_at = first_at(seen, EV_RESET);
    const int open_fd_at = first_at(seen, EV_OPEN_FD);
    const int open_at = first_at(seen, RTL_TEST_DONGLE_OPEN);
    const int freq_at = first_at(seen, RTL_TEST_DONGLE_FREQ);
    const int gain_at = first_at(seen, RTL_TEST_DONGLE_GAIN);
    assert(close_at >= 0 && close_at < reset_at && reset_at < open_fd_at && open_fd_at < open_at);
    assert(open_at < freq_at && freq_at < gain_at);
    assert(seen.back() == RTL_TEST_DONGLE_RESET_BUFFER);
    assert(reset_fds_take() == std::vector<int>{kFd});
    assert(r.dongle->tuner.freq != 0U && r.dongle->gain.gain == 240);
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    assert(rtl_device_preopened_fd_held() == kFd);
    const rtl_device_test_usb_swap_state st = swap_state(r);
    assert(st.has_handle && st.thread_started && st.recovery_on && !st.recovering);
    const std::string log = log_take();
    assert(log_has(log, "RTL-SDR: reset the USB device through descriptor 31 to recover it"));
    assert(log_has(log, "RTL-SDR: the USB device was reset and reopened; the stream resumes"));
    rig_close(r);
}

/* Refused: reopened without a reset, the obligation kept; samples after it show the dongle streams, which clears it. */
void
test_swap_reset_refused(void) {
    seams_reset();
    g_reset_answer.store(-EBUSY);
    (void)log_take();
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == 0);
    expect_running();
    assert(g_resets.load() == 1 && g_opens.load() == 2);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    assert(log_has(log_take(), with_errno("RTL-SDR: the USB reset through descriptor 31 to recover it was refused ",
                                          EBUSY, "; opening it without one")
                                   .c_str()));
    deliver(r, 3, 10U);
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_preopened_fd_reset_owed() != -1; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    rig_close(r);
}

/* Refused, and the stall persists: the reopened reader sends nothing, so the session ends, and the ending says the
 * dongle was reopened without its reset, not that it was reset. */
void
test_swap_reset_refused_stall_persists(void) {
    seams_reset();
    g_reset_answer.store(-EBUSY);
    (void)log_take();
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == 0);
    assert(wait_receiver_ended(kWaitMs) != 0U);
    expect_receiver_ending(-ETIMEDOUT);
    const std::string log = log_take();
    assert(log_has(log, " ms, none since it was reopened (its USB reset was refused); the stream stops"));
    assert(log.find("none since it was reset and reopened") == std::string::npos);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    rig_close(r);
}

/* Important 1 of the #782 review: a descriptor published owing a reset whose reset at open was refused keeps the
 * obligation only until the session's first samples, which show it streams without one. */
void
test_published_obligation_cleared_by_samples(void) {
    seams_reset();
    g_reset_answer.store(-EACCES);
    rig r;
    rig_open(r, 1);
    assert(g_resets.load() == 1);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_preopened_fd_reset_owed() != -1; waited += 10U) {
        deliver(r, 1, 0U);
        dsd_sleep_ms(10U);
    }
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    expect_running();
    rig_close(r);
}

/* A reader that returns by itself (transfer errors, not a stop) ends the session as #774's "failed", whose notice says
 * Reconnect resets the RTL-SDR: the descriptor owes that reset. */
void
test_reader_return_owes_reset(void) {
    seams_reset();
    rig r;
    rig_open(r);
    deliver(r, 3, 10U);
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    rtl_device_test_usb_stream_return(-1);
    assert(wait_receiver_ended(kWaitMs) != 0U);
    expect_receiver_ending(-1);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    assert(r.posted.count.load() == 0 && g_resets.load() == 0);
    rig_close(r);
}

/* Dead: the reset left the descriptor unusable. Nothing is opened from it again, the recovery fails and the session
 * ends for the receiver, with the obligation kept (the host's detach drops it); the device hands its descriptor back
 * on close though it holds no handle. */
void
test_swap_descriptor_dead(void) {
    for (const int dead : {-ENODEV, -EBADF}) {
        seams_reset();
        g_reset_answer.store(dead);
        (void)log_take();
        rig r;
        rig_open(r);
        deliver(r, 5, 10U);
        (void)wait_posted(r, 1);
        char why[256] = {};
        assert(play_controller(r, why, sizeof why) == -ENODEV);
        assert(g_opens.load() == 1);
        assert(wait_receiver_ended(kWaitMs) != 0U);
        expect_receiver_ending(-ENODEV);
        const std::string log = log_take();
        assert(log_has(log, "left it unusable"));
        assert(log_has(log, "resetting it failed: the USB reset left the receiver's descriptor unusable"));
        assert(rtl_device_preopened_fd_reset_owed() == kFd);
        assert(!swap_state(r).has_handle && rtl_device_preopened_fd_held() == kFd);
        rig_close(r);
    }
}

/* Reset, but the descriptor no longer opens (the device re-enumerated after all): the recovery fails. */
void
test_swap_reopen_fails(void) {
    seams_reset();
    (void)log_take();
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    g_open_answer.store(-4);
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == -4);
    assert(wait_receiver_ended(kWaitMs) != 0U);
    expect_receiver_ending(-4);
    assert(log_has(log_take(), "could not reopen the receiver's descriptor after the USB reset (rc=-4)"));
    /* The reset went through, but the session ends as a failed recovery: Reconnect must reset the dongle again. */
    assert(g_resets.load() == 1);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    rig_close(r);
}

/* Reset and reopened, but the controller could not restart the stream after it (the reader's thread, or the stream
 * boundary around the swap): the session ends as a failed recovery, and the dongle owes its reset again. */
void
test_restart_after_reset_fails(void) {
    seams_reset();
    (void)log_take();
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    assert(rtl_device_usb_recovery_take(r.dev) == 1);
    char why[256] = {};
    assert(rtl_device_usb_recover_handle(r.dev, why, sizeof why) == 0);
    assert(g_resets.load() == 1 && rtl_device_preopened_fd_reset_owed() == -1);
    rtl_device_usb_recovery_finish(r.dev, -EAGAIN, "could not restart the USB reader (rc=-11)");
    assert(wait_receiver_ended(kWaitMs) != 0U);
    expect_receiver_ending(-EAGAIN);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    rig_close(r);
}

/* The reopened descriptor leads to another dongle: nothing is replayed onto it, and recovery stays off. */
void
test_swap_identity_mismatch(void) {
    seams_reset();
    g_identity_other_from.store(2);
    (void)log_take();
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == -EIO);
    assert(std::string(why) == "the reopened descriptor leads to another receiver");
    assert(rtl_device_usb_recovery_eligible(r.dev) == 0);
    assert(r.dongle->open_handles == 0);
    assert(wait_receiver_ended(kWaitMs) != 0U);
    assert(g_resets.load() == 1);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    rig_close(r);
}

/* Gate r1 G3: the host replaces the connection while the swap resets the old descriptor (Android detached it, and
 * published the next one, owing its own reset), and the reset then fails as dead. The failed recovery re-arms the old
 * descriptor's obligation only while that descriptor is still the published one: the replacement's stays bound to it,
 * so the host never reads it as cleared and its open still resets the dongle. */
void
publish_replacement_owing_reset(void) {
    rtl_device_publish_preopened_fd(47, 1);
}

void
test_dead_reset_after_replacement_keeps_its_obligation(void) {
    seams_reset();
    g_reset_answer.store(-ENODEV);
    (void)log_take();
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    g_on_reset = publish_replacement_owing_reset;
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == -ENODEV);
    assert(wait_receiver_ended(kWaitMs) != 0U);
    expect_receiver_ending(-ENODEV);
    assert(rtl_device_preopened_fd_reset_owed() == 47);
    rig_close(r);
}

/* G3, the other re-arms: after the host replaced the connection, the old device's stall verdict, its failed recovery
 * and its reader's own return never bind an obligation to the old descriptor in place of the replacement's. */
void
test_old_descriptor_never_rearms_after_replacement(void) {
    seams_reset();
    (void)log_take();
    rig r;
    rig_open(r);
    deliver(r, 2, 10U);
    rtl_device_publish_preopened_fd(47, 0);
    deliver(r, 3, 10U);
    (void)wait_posted(r, 1);
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == -ENODEV);
    assert(std::string(why) == "the app released the receiver's USB connection");
    assert(wait_receiver_ended(kWaitMs) != 0U);
    assert(g_resets.load() == 0 && rtl_device_preopened_fd_reset_owed() == -1);
    rig_close(r);

    seams_reset();
    rig returned;
    rig_open(returned);
    deliver(returned, 3, 10U);
    rtl_device_publish_preopened_fd(47, 1);
    rtl_device_test_usb_stream_return(-1);
    assert(wait_receiver_ended(kWaitMs) != 0U);
    assert(rtl_device_preopened_fd_reset_owed() == 47);
    rig_close(returned);
}

/* A stop that lands just before the reset (here, while the old handle closes) cancels the recovery silently: nothing is
 * reset or opened, and the dongle still owes its reset. */
std::atomic<rtl_device*> g_stop_target{nullptr};
std::atomic<int> g_stop_on_close{0};
dsd_thread_t g_stopper{};

DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
stop_device(void* arg) {
    (void)rtl_device_stop_async(static_cast<rtl_device*>(arg));
    DSD_THREAD_RETURN;
}

void
stop_on_close(void* ctx, int op) {
    (void)ctx;
    if (op != RTL_TEST_DONGLE_CLOSE || g_stop_on_close.exchange(0) == 0) {
        return;
    }
    rtl_device* dev = g_stop_target.load();
    const int created = dsd_thread_create(&g_stopper, stop_device, dev);
    assert(created == 0);
    /* The stop latches first, then waits for the swap's lock. */
    rtl_device_test_usb_swap_state st{};
    for (uint64_t waited = 0; waited < kWaitMs; ++waited) {
        rtl_device_test_usb_swap_state_get(dev, &st);
        if (st.stop_requested) {
            break;
        }
        dsd_sleep_ms(1);
    }
    assert(st.stop_requested);
}

void
test_stop_just_before_reset(void) {
    seams_reset();
    (void)log_take();
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    g_stop_target.store(r.dev);
    r.dongle->on_op = stop_on_close;
    g_stop_on_close.store(1);
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == -ECANCELED);
    dsd_thread_join(g_stopper);
    r.dongle->on_op = dongle_on_op;
    assert(g_resets.load() == 0 && g_opens.load() == 1);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    assert(dsd_input_failure_receiver_ended() == 0);
    rig_close(r);
}

/* A reader that gives up after a stop latched, but before the stop holds the lifecycle lock and clears run (a recovery
 * the stop cancels can still hold it), belongs to the stop: nothing is reported and the receiver's ending is not
 * committed. The progress monitor's verdicts take the same check. The silence limit is lifted for the case, so a slow
 * stopping thread cannot let the monitor post a stall recovery, whose request would drop the verdict on its own. */
void
reader_returns_inside_stop(struct rtl_device* dev, void* ctx) {
    (void)dev;
    (void)ctx;
    const unsigned int before = rtl_device_test_usb_reader_returns();
    rtl_device_test_usb_stream_return(-1);
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_usb_reader_returns() == before; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_test_usb_reader_returns() != before);
}

void
test_reader_return_after_stop_latch_is_silent(void) {
    seams_reset();
    (void)log_take();
    rtl_device_test_set_progress_limit_ms(600000U);
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    rtl_device_test_set_stop_latched_hook(reader_returns_inside_stop, nullptr);
    (void)rtl_device_stop_async(r.dev);
    rtl_device_test_set_stop_latched_hook(nullptr, nullptr);
    assert(dsd_input_failure_receiver_ended() == 0);
    dsd_input_failure failure{};
    dsd_input_failure_get(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_NONE);
    assert(log_take().find("the stream stops") == std::string::npos);
    rig_close(r);
    rtl_device_test_set_progress_limit_ms(kLimitMs);
}

/* Re-review N4: the reader delivers its last block and returns by itself after the monitor read it as streaming, before
 * the monitor clears the obligation the descriptor came with. The return's ending set the obligation for itself, so the
 * clear must not take it: Reconnect still resets the dongle. The hook makes the return land in that window. */
struct owed_clear_race {
    std::atomic<int> armed{0};
    std::atomic<int> returned{0};
    std::atomic<int> done{0};
};

owed_clear_race g_owed_race;

void
reader_returns_before_clear(const rtl_device* dev, void* ctx) {
    (void)dev;
    auto* race = static_cast<owed_clear_race*>(ctx);
    if (race->armed.exchange(0) == 0) {
        return;
    }
    const unsigned int returns = rtl_device_test_usb_reader_returns();
    rtl_device_test_usb_stream_return(-1);
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_usb_reader_returns() == returns; ++waited) {
        dsd_sleep_ms(1);
    }
    race->returned.store(rtl_device_test_usb_reader_returns() != returns ? 1 : 0);
    race->done.store(1);
}

void
test_reader_return_inside_the_clear_keeps_obligation(void) {
    seams_reset();
    g_reset_answer.store(-EACCES);
    rig r;
    rig_open(r, 1);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    g_owed_race.returned.store(0);
    g_owed_race.done.store(0);
    g_owed_race.armed.store(1);
    rtl_device_test_set_owed_clear_hook(reader_returns_before_clear, &g_owed_race);
    /* Until the monitor, watching, sees samples. */
    for (uint64_t waited = 0; waited < kWaitMs && g_owed_race.armed.load() == 1; waited += 10U) {
        deliver(r, 1, 0U);
        dsd_sleep_ms(10U);
    }
    for (uint64_t waited = 0; waited < kWaitMs && g_owed_race.done.load() == 0; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(g_owed_race.done.load() == 1 && g_owed_race.returned.load() == 1);
    expect_receiver_ending(-1);
    /* The monitor is joined: its clear, right after the hook, has run. */
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    rtl_device_test_set_owed_clear_hook(nullptr, nullptr);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    assert(r.posted.count.load() == 0);
    rig_close(r);
}

/* ---- The pre-recovery grace ---- */

/* The verdict sets the obligation, then the recovery waits out the grace before it is posted. Held open, nothing is
 * posted inside it; released, the post comes no sooner than the whole grace after it began. Both readings are the
 * monitor's (the grace's start, and note_post() on its thread), so a late test thread cannot shorten the measure
 * (#782 gate r2 H5). */
void
test_grace_then_recovery(void) {
    seams_reset();
    rig r;
    rig_open(r);
    const unsigned int graces = rtl_device_test_recoveries_in_grace();
    rtl_device_test_hold_recovery_grace(1);
    deliver(r, 5, 10U);
    wait_in_grace(graces + 1U);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    assert(r.posted.count.load() == 0);
    rtl_device_test_hold_recovery_grace(0);
    const uint64_t posted_ms = wait_posted(r, 1);
    assert(posted_ms - rtl_device_test_recovery_grace_started_ms() >= kGraceMs);
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == 0);
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    rig_close(r);
}

/* Samples inside the grace: no stall after all. Nothing is reset, the obligation is cleared, the session goes on, and a
 * later stall is a new one. */
void
test_grace_samples_resume(void) {
    seams_reset();
    rig r;
    rig_open(r);
    const unsigned int graces = rtl_device_test_recoveries_in_grace();
    const unsigned int ended = rtl_device_test_recovery_graces_ended();
    rtl_device_test_hold_recovery_grace(1);
    deliver(r, 5, 10U);
    wait_in_grace(graces + 1U);
    deliver(r, 1, 0U);
    assert(wait_grace_ended(ended + 1U) == kGraceResumed);
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_preopened_fd_reset_owed() != -1; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    assert(r.posted.count.load() == 0 && g_resets.load() == 0);
    expect_running();
    /* The next silence is a new stall: a new verdict and grace, nothing posted before its grace ran. */
    wait_in_grace(graces + 2U);
    assert(r.posted.count.load() == 0);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    rtl_device_test_hold_recovery_grace(0);
    (void)wait_posted(r, 1);
    rig_close(r);
}

/* A Stop inside the grace ends the session as the user's: nothing is posted or reset, and the dongle still owes its
 * reset, so the next open resets it first. */
void
test_grace_stop_keeps_obligation(void) {
    seams_reset();
    rig r;
    rig_open(r);
    const unsigned int graces = rtl_device_test_recoveries_in_grace();
    const unsigned int ended = rtl_device_test_recovery_graces_ended();
    rtl_device_test_hold_recovery_grace(1);
    deliver(r, 5, 10U);
    wait_in_grace(graces + 1U);
    assert(rtl_device_stop_async(r.dev) == 0);
    assert(wait_grace_ended(ended + 1U) == kGraceLeft);
    assert(r.posted.count.load() == 0 && g_resets.load() == 0);
    assert(dsd_input_failure_receiver_ended() == 0);
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    assert(rtl_device_preopened_fd_held() == -1);
    rtl_device_test_usb_stream_detach();

    /* The host reads it, and hands the next connection's descriptor with the reset; its open resets that one first. */
    rtl_device_publish_preopened_fd(46, 1);
    g_events.recording.store(1);
    r.dev = rtl_device_create(0, r.ring.get());
    g_events.recording.store(0);
    assert(r.dev != nullptr);
    assert(reset_fds_take() == std::vector<int>{46});
    const std::vector<int> seen = events_take();
    assert(first_at(seen, EV_RESET) == 0 && first_at(seen, EV_OPEN_FD) == 1);
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    rtl_device_test_usb_dongle_install(nullptr);
    input_ring_destroy(r.ring.get());
    rtl_device_set_preopened_fd(-1);
    reset_session();
}

/* A detach inside the grace: the host stops the session and releases the connection. Nothing is reset, the session is
 * the stop's, and the released connection's obligation goes with it. */
void
test_grace_detach(void) {
    seams_reset();
    rig r;
    rig_open(r);
    const unsigned int graces = rtl_device_test_recoveries_in_grace();
    const unsigned int ended = rtl_device_test_recovery_graces_ended();
    rtl_device_test_hold_recovery_grace(1);
    deliver(r, 5, 10U);
    wait_in_grace(graces + 1U);
    dsd_exitflag_store(1);
    rtl_device_set_preopened_fd(-1);
    /* The exit request comes first, so the grace ends as the stop's, and the monitor posts and resets nothing after. */
    assert(wait_grace_ended(ended + 1U) == kGraceLeft);
    assert(r.posted.count.load() == 0 && g_resets.load() == 0);
    assert(dsd_input_failure_receiver_ended() == 0);
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    rig_close(r);
}

/* The connection released inside the grace without a stop (its detach broadcast not acted on yet): nothing is reset
 * through it, and the stall ends the session for the receiver, after its own grace, as #774 does. */
void
test_grace_connection_released(void) {
    seams_reset();
    (void)log_take();
    rig r;
    rig_open(r);
    const unsigned int graces = rtl_device_test_recoveries_in_grace();
    const unsigned int ended = rtl_device_test_recovery_graces_ended();
    rtl_device_test_hold_recovery_grace(1);
    deliver(r, 5, 10U);
    wait_in_grace(graces + 1U);
    rtl_device_set_preopened_fd(-1);
    assert(wait_grace_ended(ended + 1U) == kGraceMoved);
    assert(wait_receiver_ended(kWaitMs) != 0U);
    expect_receiver_ending(-ETIMEDOUT);
    assert(r.posted.count.load() == 0 && g_resets.load() == 0);
    assert(log_has(log_take(), " ms and its USB connection was released, so it was not reset; the stream stops"));
    rig_close(r);
}

/* Task 6 rereview: the old reader delivers a block after the recovery was posted, before the swap cancels it, and the
 * recovery then fails. The finish sets the obligation, and the session's ending waits out the unplug-owner grace while
 * the monitor still runs: that block is no proof the dongle streams, so the obligation stays. */
void
test_block_after_post_keeps_failed_recovery_obligation(void) {
    seams_reset();
    (void)log_take();
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    deliver(r, 1, 0U);
    g_open_answer.store(-4);
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == -4);
    assert(wait_receiver_ended(kWaitMs) != 0U);
    expect_receiver_ending(-4);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    rig_close(r);
}

/* After a recovery that reset the dongle, the restarted reader delivers a block and returns by itself: its ending owes
 * the reset, and the block it delivered first does not clear that while the ending waits out the grace. */
void
test_restarted_reader_return_keeps_obligation(void) {
    seams_reset();
    (void)log_take();
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == 0);
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    deliver(r, 1, 0U);
    rtl_device_test_usb_stream_return(-1);
    assert(wait_receiver_ended(kWaitMs) != 0U);
    expect_receiver_ending(-1);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    rig_close(r);
}

/* A recovery that reopened without its reset (refused) keeps the obligation into the restarted reader, which the grace
 * does not change: its samples clear it, as after test_swap_reset_refused without a grace. */
void
test_refused_reset_cleared_by_restarted_samples_in_grace(void) {
    seams_reset();
    g_reset_answer.store(-EBUSY);
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    char why[256] = {};
    assert(play_controller(r, why, sizeof why) == 0);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_preopened_fd_reset_owed() != -1; waited += 10U) {
        deliver(r, 1, 0U);
        dsd_sleep_ms(10U);
    }
    assert(rtl_device_preopened_fd_reset_owed() == -1);
    expect_running();
    rig_close(r);
}

/* ---- #963: a stop's steps, logged for a receiver opened from the descriptor ---- */

/* The step lines of @p log are a whole stop's, each once and in order (rtl_stop_steps::whole_stop()). */
void
expect_whole_stop(const std::string& log, const char* what) {
    const std::vector<std::string> seen = rtl_stop_steps::shapes(log);
    if (seen != rtl_stop_steps::whole_stop()) {
        DSD_FPRINTF(stderr, "%s: expected a whole stop's steps, got %zu:\n", what, seen.size());
        for (const std::string& line : seen) {
            DSD_FPRINTF(stderr, "  %s\n", line.c_str());
        }
        assert(false);
    }
}

/* No dongle op in @p seen between positions @p from and @p to (exclusive): the close's first line comes before its
 * first USB operation. */
bool
no_op_between(const std::vector<int>& seen, int from, int to) {
    for (int i = from + 1; i < to; ++i) {
        if (seen[(size_t)i] >= 0) {
            return false;
        }
    }
    return true;
}

/* The close's two lines, in @p seen, around the close's USB operations: nothing reaches the dongle between the stream's
 * last line and the close's first, and the close's last comes after the handle's close. */
void
expect_close_steps_around_the_close(const std::vector<int>& seen) {
    const int stopped_at = first_at(seen, EV_STOPPED);
    const int closing_at = first_at(seen, EV_CLOSING);
    const int close_at = first_at(seen, RTL_TEST_DONGLE_CLOSE);
    const int closed_at = first_at(seen, EV_CLOSED);
    assert(first_at(seen, EV_STOPPING) >= 0 && first_at(seen, EV_STOPPING) < stopped_at);
    assert(stopped_at < closing_at && no_op_between(seen, stopped_at, closing_at));
    assert(first_at(seen, RTL_TEST_DONGLE_RESET_BUFFER) > closing_at);
    assert(closing_at < close_at && close_at < closed_at);
}

/* On a normal destroy the FIFO reset is the operation immediately before the handle's close, on the dongle or on its
 * descriptor (issue #979): a librtlsdr without the power-down patch relies on that write to wake the chip before the
 * close's first demodulator write, and anything put between the two is one more operation the tuner's power-down
 * would depend on. Only the step lines' own markers are passed over. */
void
expect_fifo_reset_immediately_before_the_close(const std::vector<int>& seen) {
    int at = first_at(seen, RTL_TEST_DONGLE_CLOSE) - 1;
    while (at >= 0 && seen[(size_t)at] <= EV_STOPPING && seen[(size_t)at] >= EV_CLOSED) {
        --at;
    }
    assert(at >= 0 && seen[(size_t)at] == RTL_TEST_DONGLE_RESET_BUFFER);
}

/* A stop, then a destroy: the stop logs the stream's two steps, the destroy the close's two, and each appears once. */
void
test_stop_then_destroy_logs_each_step_once(void) {
    seams_reset();
    rig r;
    rig_open(r);
    (void)log_take();
    g_events.steps.store(1);
    g_events.recording.store(1);
    assert(rtl_device_stop_async(r.dev) == 0);
    const std::string stopped = log_take();
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    g_events.recording.store(0);
    const std::string destroyed = log_take();
    assert(rtl_stop_steps::shapes(stopped).size() == 2U);
    expect_whole_stop(stopped + destroyed, "stop then destroy");
    const std::vector<int> seen = events_take();
    expect_close_steps_around_the_close(seen);
    expect_fifo_reset_immediately_before_the_close(seen);
    rig_close(r);
}

/* The log tap's view of a stream's stop, each -1 until its line is logged: whether a cancel had reached the streaming
 * reader when "stopping the stream" was logged, and whether the reader of g_bracket_dev had returned when "stream
 * stopped" was. */
std::atomic<rtl_device*> g_bracket_dev{nullptr};
std::atomic<int> g_stopping_after_cancel{-1};
std::atomic<int> g_stopped_after_exit{-1};

void
note_bracket_line(const char* text) {
    rtl_device* dev = g_bracket_dev.load();
    if (dev == nullptr || text == nullptr) {
        return;
    }
    static const char kStopping[] = "RTL-SDR: stopping the stream";
    static const char kStopped[] = "RTL-SDR: stream stopped in ";
    if (strncmp(text, kStopping, sizeof kStopping - 1U) == 0) {
        g_stopping_after_cancel.store(rtl_device_test_usb_stream_cancelled());
    } else if (strncmp(text, kStopped, sizeof kStopped - 1U) == 0) {
        g_stopped_after_exit.store(rtl_device_test_usb_stream_reader_exited(dev));
    }
}

/* The stream's two lines bracket the stop's cancel and the reader's exit: "stopping the stream" is logged before any
 * cancel reaches the reader; with the reader held after the cancel reached it, "stopping the stream" is there and
 * "stream stopped" is not; once the reader returns, "stream stopped" comes, logged after the reader's exit. */
void
test_stream_steps_bracket_the_cancel_and_the_exit(void) {
    seams_reset();
    rig r;
    rig_open(r);
    (void)log_take();
    g_stopping_after_cancel.store(-1);
    g_stopped_after_exit.store(-1);
    g_bracket_dev.store(r.dev);
    rtl_device_test_usb_stream_hold_exit(1);
    /* The reader thread runs once rig_open() returns, but streams only once it reaches its read: a stop before that
     * clears run first, the reader skips the read, and no cancel ever reaches it. */
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_usb_stream_streaming() == 0; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_test_usb_stream_streaming() == 1);
    const int created = dsd_thread_create(&g_stopper, stop_device, r.dev);
    assert(created == 0);
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_usb_stream_cancelled() == 0; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_test_usb_stream_cancelled() == 1);
    assert(rtl_device_test_usb_stream_reader_exited(r.dev) == 0);
    assert(g_stopping_after_cancel.load() == 0);
    const std::vector<std::string> held = rtl_stop_steps::shapes(log_take());
    if (held != std::vector<std::string>{"RTL-SDR: stopping the stream"}) {
        DSD_FPRINTF(stderr, "held after the cancel: expected only the stream's first step, got %zu:\n", held.size());
        for (const std::string& line : held) {
            DSD_FPRINTF(stderr, "  %s\n", line.c_str());
        }
        assert(false);
    }
    rtl_device_test_usb_stream_hold_exit(0);
    dsd_thread_join(g_stopper);
    g_bracket_dev.store(nullptr);
    const std::vector<std::string> released = rtl_stop_steps::shapes(log_take());
    assert(released == std::vector<std::string>{"RTL-SDR: stream stopped in N ms"});
    assert(g_stopped_after_exit.load() == 1);
    rig_close(r);
}

/* How long the stop the "stream stopped" line of @p log reports took, in ms; the line must be there once. */
unsigned long long
stream_stopped_ms(const std::string& log) {
    static const char kStopped[] = "RTL-SDR: stream stopped in ";
    const size_t prefix = sizeof kStopped - 1U;
    int found = 0;
    unsigned long long ms = 0U;
    for (const std::string& line : rtl_stop_steps::lines(log)) {
        if (line.compare(0, prefix, kStopped) != 0) {
            continue;
        }
        char* end = nullptr;
        errno = 0;
        ms = strtoull(line.c_str() + prefix, &end, 10);
        assert(errno == 0 && end != line.c_str() + prefix && strcmp(end, " ms") == 0);
        ++found;
    }
    assert(found == 1);
    return ms;
}

/* A stop that the progress monitor's cancel came before times the stream's stop from that cancel. The monitor ends a
 * stalled session whose connection was released and cancels the reader, which returns; a stop kStopLateMs after that
 * cancel reports at least that long. Timed from its own call, as before, it would report the stop's own few ms. */
void
test_stream_stop_timed_from_the_monitors_cancel(void) {
    constexpr unsigned int kStopLateMs = 300U;
    seams_reset();
    (void)log_take();
    const unsigned int graces = rtl_device_test_recoveries_in_grace();
    const unsigned int ended = rtl_device_test_recovery_graces_ended();
    rtl_device_test_hold_recovery_grace(1);
    rig r;
    const uint64_t opened_ms = dsd_realtime_mono_ms();
    rig_open(r);
    wait_in_grace(graces + 1U);
    /* The monitor cancels once: only a streaming reader takes it. */
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_usb_stream_streaming() == 0; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_test_usb_stream_streaming() == 1);
    rtl_device_set_preopened_fd(-1);
    assert(wait_grace_ended(ended + 1U) == kGraceMoved);
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_usb_reader_cancel_ms(r.dev) == 0U; ++waited) {
        dsd_sleep_ms(1);
    }
    const uint64_t cancelled_ms = rtl_device_test_usb_reader_cancel_ms(r.dev);
    const uint64_t seen_ms = dsd_realtime_mono_ms();
    /* On the same clock as this thread's reads, between the start and its observation. */
    assert(cancelled_ms >= opened_ms && cancelled_ms <= seen_ms);
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_usb_stream_reader_exited(r.dev) == 0; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_test_usb_stream_reader_exited(r.dev) == 1);
    while (dsd_realtime_mono_ms() - cancelled_ms < kStopLateMs) {
        dsd_sleep_ms(5);
    }
    (void)log_take();
    const uint64_t stop_begun_ms = dsd_realtime_mono_ms();
    assert(rtl_device_stop_async(r.dev) == 0);
    const uint64_t stop_ended_ms = dsd_realtime_mono_ms();
    const unsigned long long stopped_ms = stream_stopped_ms(log_take());
    /* From the monitor's cancel: at least the time from that cancel to the stop, at most to the stop's return. */
    if (stopped_ms < stop_begun_ms - cancelled_ms || stopped_ms > stop_ended_ms - cancelled_ms) {
        DSD_FPRINTF(stderr, "stream stopped in %llu ms, expected %llu to %llu from the monitor's cancel\n", stopped_ms,
                    (unsigned long long)(stop_begun_ms - cancelled_ms),
                    (unsigned long long)(stop_ended_ms - cancelled_ms));
        assert(false);
    }
    rig_close(r);
}

/* Each reader's first accepted cancel is its own: a stop records one, and the next start's reader begins with none, so
 * its stop is not timed from the previous reader's cancel. */
void
test_restarted_reader_starts_without_a_cancel(void) {
    seams_reset();
    rig r;
    rig_open(r);
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_usb_stream_streaming() == 0; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_test_usb_stream_streaming() == 1);
    assert(rtl_device_test_usb_reader_cancel_ms(r.dev) == 0U);
    assert(rtl_device_stop_async(r.dev) == 0);
    assert(rtl_device_test_usb_reader_cancel_ms(r.dev) != 0U);
    rtl_device_test_usb_stream_attach();
    assert(rtl_device_start_async(r.dev, 16U * 32U * 512U) == 0);
    assert(rtl_device_test_usb_reader_cancel_ms(r.dev) == 0U);
    /* A reader that returned by itself (a lost device) refuses every cancel of the stop that follows: none is recorded. */
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_usb_stream_streaming() == 0; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_test_usb_stream_streaming() == 1);
    rtl_device_test_usb_stream_return(-1);
    for (uint64_t waited = 0; waited < kWaitMs && rtl_device_test_usb_stream_reader_exited(r.dev) == 0; ++waited) {
        dsd_sleep_ms(1);
    }
    assert(rtl_device_test_usb_stream_reader_exited(r.dev) == 1);
    (void)rtl_device_stop_async(r.dev);
    assert(rtl_device_test_usb_reader_cancel_ms(r.dev) == 0U);
    rig_close(r);
}

/* A destroy with no stop before it logs the whole stop once. */
void
test_destroy_logs_each_step_once(void) {
    seams_reset();
    rig r;
    rig_open(r);
    (void)log_take();
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    expect_whole_stop(log_take(), "destroy");
    rig_close(r);
}

/* A stall recovery stops its reader and closes the old handle: the whole stop's lines, once, with the close's first
 * line before the old handle's FIFO reset. The restarted reader and the new handle log theirs at the destroy. */
void
test_recovery_logs_the_old_handles_steps(void) {
    seams_reset();
    rig r;
    rig_open(r);
    deliver(r, 5, 10U);
    (void)wait_posted(r, 1);
    (void)log_take();
    g_events.steps.store(1);
    g_events.recording.store(1);
    char why[256] = {};
    assert(rtl_device_usb_recovery_take(r.dev) == 1);
    assert(rtl_device_usb_recover_handle(r.dev, why, sizeof why) == 0);
    assert(rtl_device_usb_resume_reader(r.dev) == 0);
    /* The recovery cancelled the old reader; the reader it restarted has had no cancel of its own. Checked while the
     * recovery is still taken, before its finish lets the monitor watch (and perhaps cancel) the new reader. */
    assert(rtl_device_test_usb_reader_cancel_ms(r.dev) == 0U);
    rtl_device_usb_recovery_finish(r.dev, 0, why);
    g_events.recording.store(0);
    expect_whole_stop(log_take(), "recovery");
    const std::vector<int> seen = events_take();
    expect_close_steps_around_the_close(seen);
    assert(first_at(seen, EV_CLOSED) < first_at(seen, EV_RESET));
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    expect_whole_stop(log_take(), "destroy after the recovery");
    rig_close(r);
}

} // namespace

int
main(void) {
    dsd_neo_log_set_tap(capture_log, &g_log);
    for (size_t i = 0; i < sizeof g_buffer; ++i) {
        g_buffer[i] = (unsigned char)(127U + (i & 1U));
    }
    rtl_device_test_set_progress_limit_ms(kLimitMs);
    rtl_device_test_set_progress_period_ms(kPeriodMs);
    rtl_device_test_set_open_fd_failure_hook(fake_open_fd);
    rtl_device_test_set_fd_reset_hook(fake_fd_reset);
    rtl_device_test_set_fd_identity_hook(fake_fd_identity);

    test_obligation_bound_to_its_descriptor();
    test_open_reset_outcomes();
    test_unidentified_descriptor_not_recovered();
    test_swap_order();
    test_swap_reset_refused();
    test_swap_reset_refused_stall_persists();
    test_published_obligation_cleared_by_samples();
    test_reader_return_owes_reset();
    test_reader_return_inside_the_clear_keeps_obligation();
    test_swap_descriptor_dead();
    test_swap_reopen_fails();
    test_swap_identity_mismatch();
    test_restart_after_reset_fails();
    test_stop_just_before_reset();
    test_reader_return_after_stop_latch_is_silent();
    test_dead_reset_after_replacement_keeps_its_obligation();
    test_old_descriptor_never_rearms_after_replacement();
    test_stop_then_destroy_logs_each_step_once();
    test_stream_steps_bracket_the_cancel_and_the_exit();
    test_restarted_reader_starts_without_a_cancel();
    test_destroy_logs_each_step_once();
    test_recovery_logs_the_old_handles_steps();

    rtl_device_set_unplug_owner_grace_ms(kGraceMs);
    test_grace_then_recovery();
    test_grace_samples_resume();
    test_grace_stop_keeps_obligation();
    test_block_after_post_keeps_failed_recovery_obligation();
    test_restarted_reader_return_keeps_obligation();
    test_refused_reset_cleared_by_restarted_samples_in_grace();
    test_grace_detach();
    test_grace_connection_released();
    test_stream_stop_timed_from_the_monitors_cancel();
    rtl_device_set_unplug_owner_grace_ms(0U);

    rtl_device_test_set_fd_identity_hook(nullptr);
    rtl_device_test_set_fd_reset_hook(nullptr);
    rtl_device_test_set_open_fd_failure_hook(nullptr);
    rtl_device_test_set_progress_limit_ms(0U);
    rtl_device_test_set_progress_period_ms(0U);
    dsd_neo_log_set_tap(nullptr, nullptr);
    DSD_FPRINTF(stderr, "IO_RTL_USB_FD_RECOVERY: OK\n");
    return 0;
}

// NOLINTEND(cert-dcl03-c,misc-static-assert)
