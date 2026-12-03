// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * #963: an RTL-SDR whose USB transfers stop completing, over the fake dongle, its USB reader seam and the Android
 * descriptor seams (nothing reaches a real descriptor). The fake dongle's wedge stands for librtlsdr's: every op after
 * it is refused and rtlsdr_is_wedged() reports it; the reader seam returns -ETIMEDOUT as rtlsdr_read_async() does for
 * transfers that never came back.
 *
 * - D3: no USB control is admitted from a stop's latch until a start begins another session (the controller runs on
 *   until its join), a control already admitted stops retrying at the latch, and the latch is the session's: after
 *   stop and start, a reader that gives up ends the session as the receiver's, not as a user Stop.
 * - D5: a wedge is recorded once, with one error line, wherever it is seen first (the reader's return, a control, the
 *   open's serial check, the close, the stall recovery), against the connection the device took: that connection is
 *   retired (never opened again; a fresh one with the same descriptor number is) and its dongle owes a USB reset. The
 *   session ends as the receiver's unless the user's Stop came first, and no recovery resets and reopens in place.
 * - D7: the reader thread applies DONGLE, then the USB role's own settings, before it reads, every time it starts.
 */

#include <assert.h>
#include <atomic>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/io/rtl_device.h>
#include <dsd-neo/io/rtl_device_select.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/input_ring.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <memory>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <thread>
#include <vector>
#include "../test_support/rtl_stop_steps.h"
#include "rtl_select_driver.h"
#include "rtl_stream_test_support.h"
#include "rtl_usb_identity.h"
#include "test_env.h"

struct rtl_device;

extern "C" void rtl_device_test_set_open_fd_failure_hook(int (*hook)(int));
extern "C" void rtl_device_test_set_fd_serial_descriptor_hook(int (*hook)(int, unsigned char*, int));

// LLVM 22+ misclassifies these runtime test oracles as compile-time assertions.
// NOLINTBEGIN(cert-dcl03-c,misc-static-assert)

namespace {

/* No silence verdict unless a test asks for one (the stall recovery's); the monitor samples every 20 ms. */
constexpr uint32_t kQuietLimitMs = 60000U;
constexpr uint32_t kStallLimitMs = 300U;
constexpr uint32_t kPeriodMs = 20U;
constexpr uint64_t kWaitMs = 5000U;
constexpr int kFd = 41;
constexpr const char* kWedgeLine = "stopped completing USB transfers";

/* ---- Descriptor seams ---- */

std::atomic<int> g_resets{0};
std::atomic<int> g_opens{0};
/* What a reset through the descriptor answers: 0 done, or the kernel's refusal (the obligation then stays). */
std::atomic<int> g_reset_rc{0};

int
fake_fd_reset(int fd) {
    (void)fd;
    g_resets.fetch_add(1);
    return g_reset_rc.load();
}

/* A positive answer opens the fake dongle as the device behind the descriptor. */
/* What the next descriptor open returns: 1 opens the fake dongle, -ETIMEDOUT is librtlsdr keeping a device a control
 * wedged while it opened (RTLSDR_OPEN_REPORTS_WEDGE). */
std::atomic<int> g_open_fd_rc{1};

int
fake_open_fd(int fd) {
    (void)fd;
    g_opens.fetch_add(1);
    return g_open_fd_rc.load();
}

/* Set: the next identity read through the descriptor (the recovery's, on its reopened handle) wedges the dongle and
 * fails, as a string read that missed its deadline. */
std::atomic<int> g_identity_wedges{0};

int
fake_fd_identity(int fd, rtl_usb_identity* out) {
    (void)fd;
    if (g_identity_wedges.exchange(0) != 0) {
        rtl_device_test_usb_dongle_wedge(1);
        return -EIO;
    }
    out->vid = 0x0bda;
    out->pid = 0x2838;
    DSD_SNPRINTF(out->manufacturer, sizeof out->manufacturer, "%s", "Realtek");
    DSD_SNPRINTF(out->product, sizeof out->product, "%s", "RTL2838UHIDIR");
    DSD_SNPRINTF(out->serial, sizeof out->serial, "%s", "00000001");
    return 0;
}

/* The serial "00000001" as GET_DESCRIPTOR returns it through the descriptor. */
int
fake_serial_descriptor(int fd, unsigned char* buf, int size) {
    (void)fd;
    const char* serial = "00000001";
    const int n = 2 + 2 * (int)strlen(serial);
    assert(size >= n);
    buf[0] = (unsigned char)n;
    buf[1] = 0x03;
    for (int i = 0; serial[i] != '\0'; ++i) {
        buf[2 + 2 * i] = (unsigned char)serial[i];
        buf[3 + 2 * i] = 0;
    }
    return n;
}

/* The opened handle's strings: reading them wedges the dongle, as a control that missed its deadline does. */
int
wedging_usb_strings(rtlsdr_dev_t* dev, char* manufacturer, char* product, char* serial) {
    (void)dev;
    (void)manufacturer;
    (void)product;
    (void)serial;
    rtl_device_test_usb_dongle_wedge(1);
    return -1;
}

const rtl_select_driver_ops k_wedging_ops = {nullptr, nullptr, wedging_usb_strings};

/* One dongle listed with serial "00000001" whose opened handle reports "00000002": the dongles changed between the
 * lookup and the open. */
int
one_device_count(uint32_t* count) {
    *count = 1U;
    return 0;
}

int
listed_usb_strings(uint32_t index, char* manufacturer, char* product, char* serial) {
    (void)index;
    DSD_SNPRINTF(manufacturer, RTL_DEVICE_STRING_SIZE, "%s", "Realtek");
    DSD_SNPRINTF(product, RTL_DEVICE_STRING_SIZE, "%s", "RTL2838UHIDIR");
    DSD_SNPRINTF(serial, RTL_DEVICE_STRING_SIZE, "%s", "00000001");
    return 0;
}

int
other_handle_strings(rtlsdr_dev_t* dev, char* manufacturer, char* product, char* serial) {
    (void)dev;
    DSD_SNPRINTF(manufacturer, RTL_DEVICE_STRING_SIZE, "%s", "Realtek");
    DSD_SNPRINTF(product, RTL_DEVICE_STRING_SIZE, "%s", "RTL2838UHIDIR");
    DSD_SNPRINTF(serial, RTL_DEVICE_STRING_SIZE, "%s", "00000002");
    return 0;
}

const rtl_select_driver_ops k_changed_serial_ops = {one_device_count, listed_usb_strings, other_handle_strings};

int
unreadable_handle_strings(rtlsdr_dev_t* dev, char* manufacturer, char* product, char* serial) {
    (void)dev;
    (void)manufacturer;
    (void)product;
    (void)serial;
    return -1;
}

const rtl_select_driver_ops k_unreadable_serial_ops = {one_device_count, listed_usb_strings, unreadable_handle_strings};

/* ---- Log tap: the error lines, apart, and the info lines (#963: a stop's steps) ---- */

struct log_capture {
    std::mutex lock;
    std::vector<std::string> errors;
    std::string infos;
};

log_capture g_log;

void
capture_log(dsd_neo_log_level_t level, const char* text, void* ctx) {
    auto* log = static_cast<log_capture*>(ctx);
    const std::lock_guard<std::mutex> guard(log->lock);
    if (level == LOG_LEVEL_INFO) {
        log->infos += (text != nullptr) ? text : "";
    } else if (level == LOG_LEVEL_ERROR) {
        log->errors.emplace_back(text != nullptr ? text : "");
    }
}

std::string
infos_take(void) {
    const std::lock_guard<std::mutex> guard(g_log.lock);
    std::string out;
    out.swap(g_log.infos);
    return out;
}

/* #963: the close of a handle librtlsdr kept logs that it was kept, with the close's code, and never that it closed. */
void
expect_kept_close(const std::string& infos) {
    const std::vector<std::string> steps = rtl_stop_steps::lines(infos);
    const std::string code = "(close rc=" + std::to_string(-ETIMEDOUT) + ")";
    const bool kept = steps.size() == 2U && steps[0] == "RTL-SDR: closing the receiver"
                      && rtl_stop_steps::shape(steps[1]) == "RTL-SDR: receiver kept after N ms (close rc=-N)"
                      && steps[1].size() > code.size()
                      && steps[1].compare(steps[1].size() - code.size(), code.size(), code) == 0;
    if (!kept) {
        DSD_FPRINTF(stderr, "expected the close to log the handle kept %s, got %zu:\n", code.c_str(), steps.size());
        for (const std::string& line : steps) {
            DSD_FPRINTF(stderr, "  %s\n", line.c_str());
        }
        assert(false);
    }
}

std::vector<std::string>
errors_take(void) {
    const std::lock_guard<std::mutex> guard(g_log.lock);
    std::vector<std::string> out;
    out.swap(g_log.errors);
    return out;
}

/* Exactly one error line, the wedge's, naming @p when. */
void
expect_one_wedge_line(const char* when) {
    const std::vector<std::string> errors = errors_take();
    if (errors.size() != 1U || errors[0].find(kWedgeLine) == std::string::npos
        || errors[0].find(when) == std::string::npos) {
        DSD_FPRINTF(stderr, "expected one wedge line (%s), got %zu:\n", when, errors.size());
        for (const std::string& e : errors) {
            DSD_FPRINTF(stderr, "  %s", e.c_str());
        }
        assert(false);
    }
}

/* ---- Session ---- */

void
reset_session(void) {
    dsd_input_failure_clear();
    dsd_exitflag_store(0);
}

int
wait_receiver_ended(void) {
    for (uint64_t waited = 0; waited < kWaitMs; ++waited) {
        if (dsd_input_failure_receiver_ended() != 0) {
            return 1;
        }
        dsd_sleep_ms(1);
    }
    return 0;
}

void
expect_receiver_ending(int native_code) {
    assert(wait_receiver_ended() == 1);
    dsd_input_failure failure{};
    dsd_input_failure_get(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_DEVICE);
    assert(failure.native_code == native_code);
}

template <typename Done>
void
wait_until(Done done) {
    for (uint64_t waited = 0; waited < kWaitMs && !done(); ++waited) {
        dsd_sleep_ms(1);
    }
    assert(done());
}

/* ---- A device opened from the descriptor, its controller played by the test ---- */

unsigned char g_buffer[16384];
const int k_gains[] = {-10, 15, 40, 65, 90, 115, 140, 165, 190, 215, 240, 290, 340, 420};

void
dongle_init(rtl_device_test_usb_dongle* dongle) {
    DSD_MEMSET(dongle, 0, sizeof *dongle);
    dongle->tuner.tuner_type = 1; /* E4000 */
    dongle->gain.gain_count = (int)(sizeof k_gains / sizeof k_gains[0]);
    DSD_MEMCPY(dongle->gain.gains, k_gains, sizeof k_gains);
}

struct posts {
    std::atomic<int> count{0};
};

void
note_post(void* ctx) {
    static_cast<posts*>(ctx)->count.fetch_add(1);
}

struct rig {
    std::unique_ptr<input_ring_state> ring;
    std::unique_ptr<rtl_device_test_usb_dongle> dongle = std::make_unique<rtl_device_test_usb_dongle>();
    rtl_device* dev = nullptr;
    posts posted;
};

/* Open the device from the published descriptor and configure it; started too unless @p start is 0. The descriptor is
 * published owing a reset when @p reset_first is set. */
void
rig_open(rig& r, int start = 1, int reset_first = 0) {
    r.ring = std::make_unique<input_ring_state>();
    assert(input_ring_init(r.ring.get(), 1U << 18) == 0);
    dongle_init(r.dongle.get());
    rtl_device_test_usb_dongle_install(r.dongle.get());
    rtl_device_publish_preopened_fd(kFd, reset_first);
    r.dev = rtl_device_create(0, r.ring.get());
    assert(r.dev != nullptr);
    assert(rtl_device_preopened_fd_held() == kFd);
    assert(rtl_device_set_frequency(r.dev, 851012500U) == 0);
    assert(rtl_device_set_sample_rate(r.dev, 1536000U) == 0);
    rtl_device_set_recovery_callback(r.dev, note_post, &r.posted);
    rtl_device_test_usb_stream_attach();
    reset_session();
    (void)errors_take();
    (void)infos_take();
    if (start) {
        assert(rtl_device_start_async(r.dev, 16U * 32U * 512U) == 0);
    }
}

void
rig_close(rig& r) {
    if (r.dev != nullptr) {
        rtl_device_destroy(r.dev);
        r.dev = nullptr;
    }
    rtl_device_test_usb_stream_detach();
    rtl_device_test_usb_dongle_install(nullptr);
    assert(r.dongle->open_handles == 0);
    assert(r.dongle->stale_handle_calls == 0);
    assert(rtl_device_preopened_fd_held() == -1);
    input_ring_destroy(r.ring.get());
    rtl_device_set_preopened_fd(-1);
    reset_session();
    (void)errors_take();
    (void)infos_take();
}

rtl_device_test_usb_swap_state
swap_state(const rig& r) {
    rtl_device_test_usb_swap_state st{};
    rtl_device_test_usb_swap_state_get(r.dev, &st);
    return st;
}

/* The connection the device took is retired and its dongle owes a reset; the engine refuses to open it again. */
void
expect_connection_retired(void) {
    assert(rtl_device_preopened_fd_retired() == kFd);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    auto ring = std::make_unique<input_ring_state>();
    assert(input_ring_init(ring.get(), 1U << 16) == 0);
    const int opens = g_opens.load();
    dsd_input_failure_clear();
    assert(rtl_device_create(0, ring.get()) == nullptr);
    assert(g_opens.load() == opens && rtl_device_preopened_fd_held() == -1);
    dsd_input_failure failure{};
    dsd_input_failure_get(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_DEVICE && failure.native_code == -ETIMEDOUT);
    const std::vector<std::string> errors = errors_take();
    assert(errors.size() == 1U && errors[0].find("is not opened again") != std::string::npos);
    input_ring_destroy(ring.get());
}

/* ---- D7 ---- */

struct roles {
    std::mutex lock;
    std::vector<std::string> seen;
    std::vector<std::thread::id> threads;
};

void
note_role(const char* role, void* ctx) {
    auto* r = static_cast<roles*>(ctx);
    const std::lock_guard<std::mutex> guard(r->lock);
    r->seen.emplace_back(role);
    r->threads.push_back(std::this_thread::get_id());
}

/* B7: the reader thread takes DONGLE, then the USB role's own settings, before it reads; a reader restarted on a new
 * device does again (the role is no longer applied once per process, on whichever thread ran the first callback). */
void
test_reader_applies_the_usb_role(void) {
    const auto seen = std::make_unique<roles>();
    rtl_device_test_set_reader_role_hook(note_role, seen.get());
    for (int round = 0; round < 2; ++round) {
        rig r;
        rig_open(r);
        wait_until([&] {
            const std::lock_guard<std::mutex> guard(seen->lock);
            return seen->seen.size() >= 2U * (size_t)(round + 1);
        });
        rig_close(r);
    }
    rtl_device_test_set_reader_role_hook(nullptr, nullptr);
    const std::lock_guard<std::mutex> guard(seen->lock);
    assert(seen->seen.size() == 4U);
    for (size_t i = 0; i < 4U; i += 2U) {
        assert(seen->seen[i] == "DONGLE" && seen->seen[i + 1U] == "USB");
        assert(seen->threads[i] == seen->threads[i + 1U] && seen->threads[i] != std::this_thread::get_id());
    }
}

/* ---- D3 ---- */

std::atomic<int> g_stop_latched{0};

void
note_stop_latched(rtl_device* dev, void* ctx) {
    (void)dev;
    (void)ctx;
    g_stop_latched.store(1);
}

/* D3, r3 #10: a controller paused between two setters of one retune, a stop latching meanwhile: the second setter is
 * refused untouched, and so is every setter until the controller's join (the stop has returned by then). A start
 * begins another session, whose controls are admitted again. */
void
test_stop_latch_closes_controls(void) {
    rig r;
    rig_open(r);
    assert(rtl_device_set_frequency(r.dev, 852000000U) == 0);
    g_stop_latched.store(0);
    rtl_device_test_set_stop_latched_hook(note_stop_latched, nullptr);
    std::thread stopper([&] { assert(rtl_device_stop_async(r.dev) == 0); });
    wait_until([] { return g_stop_latched.load() != 0; });
    const int rate_calls = r.dongle->calls[RTL_TEST_DONGLE_RATE];
    assert(rtl_device_set_sample_rate(r.dev, 2048000U) == -ECANCELED);
    stopper.join();
    rtl_device_test_set_stop_latched_hook(nullptr, nullptr);
    assert(rtl_device_set_frequency(r.dev, 853000000U) == -ECANCELED);
    assert(rtl_device_set_gain(r.dev, 240) == -ECANCELED);
    assert(r.dongle->calls[RTL_TEST_DONGLE_RATE] == rate_calls);
    assert(dsd_input_failure_receiver_ended() == 0 && errors_take().empty());
    /* Another session. */
    rtl_device_test_usb_stream_attach();
    assert(rtl_device_start_async(r.dev, 16U * 32U * 512U) == 0);
    assert(rtl_device_set_frequency(r.dev, 853000000U) == 0);
    rig_close(r);
}

/* A Stop that latched and waits for the lifecycle lock while a start holds it: the start is the Stop's session, so it
 * leaves the latch set, and no control is admitted from the latch until the Stop completes. A start after the Stop
 * completed begins another session, whose controls are admitted. */
struct start_inside_the_stop {
    rtl_device* dev = nullptr;
    std::atomic<int> armed{0};
    int start_rc = -1;
    int control_rc = 0;
};

void
start_while_the_stop_waits(rtl_device* dev, void* ctx) {
    auto* t = static_cast<start_inside_the_stop*>(ctx);
    if (t->armed.exchange(0) == 0) {
        return;
    }
    (void)dev;
    rtl_device_test_usb_stream_attach();
    t->start_rc = rtl_device_start_async(t->dev, 16U * 32U * 512U);
    t->control_rc = rtl_device_set_frequency(t->dev, 853000000U);
}

void
test_start_inside_a_stop_keeps_its_latch(void) {
    rig r;
    rig_open(r);
    assert(rtl_device_stop_async(r.dev) == 0);
    const auto t = std::make_unique<start_inside_the_stop>();
    t->dev = r.dev;
    t->armed.store(1);
    rtl_device_test_set_stop_latched_hook(start_while_the_stop_waits, t.get());
    const int freq_calls = r.dongle->calls[RTL_TEST_DONGLE_FREQ];
    (void)rtl_device_stop_async(r.dev);
    rtl_device_test_set_stop_latched_hook(nullptr, nullptr);
    assert(t->start_rc == 0);
    assert(t->control_rc == -ECANCELED && r.dongle->calls[RTL_TEST_DONGLE_FREQ] == freq_calls);
    assert(swap_state(r).stop_requested == 1 && swap_state(r).reader_running == 0);
    assert(dsd_input_failure_receiver_ended() == 0 && errors_take().empty());
    /* Another session, after the Stop completed. */
    rtl_device_test_usb_stream_attach();
    assert(rtl_device_start_async(r.dev, 16U * 32U * 512U) == 0);
    assert(swap_state(r).stop_requested == 0);
    assert(rtl_device_set_frequency(r.dev, 853000000U) == 0);
    rig_close(r);
}

/* A Stop that lands inside a start's clear of the previous stop's latch, between its read and its clear: the start
 * must not overwrite it. The clear fails, the start runs as the Stop's session, the Stop then stops its reader, and no
 * control is admitted from the Stop's latch on, during the Stop and after it, until another start. */
struct stop_inside_the_clear {
    rtl_device* dev = nullptr;
    std::atomic<int> armed{0};
    std::atomic<int> latched{0};
    std::thread stopper;
};

void
note_clear_stop_latched(rtl_device* dev, void* ctx) {
    (void)dev;
    static_cast<stop_inside_the_clear*>(ctx)->latched.store(1);
}

void
stop_between_check_and_clear(rtl_device* dev, void* ctx) {
    (void)dev;
    auto* t = static_cast<stop_inside_the_clear*>(ctx);
    if (t->armed.exchange(0) == 0) {
        return;
    }
    t->stopper = std::thread([t] { (void)rtl_device_stop_async(t->dev); });
    wait_until([t] { return t->latched.load() != 0; });
}

void
test_stop_inside_a_starts_clear_keeps_its_latch(void) {
    rig r;
    rig_open(r);
    assert(rtl_device_stop_async(r.dev) == 0);
    const auto t = std::make_unique<stop_inside_the_clear>();
    t->dev = r.dev;
    t->armed.store(1);
    rtl_device_test_set_stop_latched_hook(note_clear_stop_latched, t.get());
    rtl_device_test_set_start_clear_hook(stop_between_check_and_clear, t.get());
    const int freq_calls = r.dongle->calls[RTL_TEST_DONGLE_FREQ];
    rtl_device_test_usb_stream_attach();
    assert(rtl_device_start_async(r.dev, 16U * 32U * 512U) == 0);
    rtl_device_test_set_start_clear_hook(nullptr, nullptr);
    assert(t->latched.load() == 1);
    /* During the Stop (it may still wait for the start's lock, or be stopping the reader) and after it. */
    assert(rtl_device_set_frequency(r.dev, 853000000U) == -ECANCELED);
    t->stopper.join();
    rtl_device_test_set_stop_latched_hook(nullptr, nullptr);
    assert(rtl_device_set_frequency(r.dev, 853000000U) == -ECANCELED);
    assert(r.dongle->calls[RTL_TEST_DONGLE_FREQ] == freq_calls);
    assert(swap_state(r).stop_requested == 1 && swap_state(r).reader_running == 0);
    assert(dsd_input_failure_receiver_ended() == 0 && errors_take().empty());
    rtl_device_test_usb_stream_attach();
    assert(rtl_device_start_async(r.dev, 16U * 32U * 512U) == 0);
    assert(rtl_device_set_frequency(r.dev, 853000000U) == 0);
    rig_close(r);
}

struct latch_in_op {
    rtl_device* dev = nullptr;
    std::atomic<int> latched{0};
    std::thread stopper;
};

void
note_latched(rtl_device* dev, void* ctx) {
    (void)dev;
    static_cast<latch_in_op*>(ctx)->latched.store(1);
}

/* The first frequency write, while the control holds the USB lock, has a stop latch from another thread before it is
 * refused: as a stop landing between two attempts of the retune's retry loop. */
void
latch_on_first_frequency(void* ctx, int op) {
    auto* l = static_cast<latch_in_op*>(ctx);
    if (op != RTL_TEST_DONGLE_FREQ || l->stopper.joinable()) {
        return;
    }
    l->stopper = std::thread([l] { (void)rtl_device_stop_async(l->dev); });
    wait_until([l] { return l->latched.load() != 0; });
}

/* D3: an admitted control's retry loop gives up at the latch, after the attempt in progress: one write, not the
 * policy's ten, and no warning, retry log or recovery request. The same refusal without a stop retries. */
void
test_retry_loop_stops_at_the_latch(void) {
    rig r;
    rig_open(r);
    r.dongle->faults[RTL_TEST_DONGLE_FREQ].fail_from_call = 1;
    const int before = r.dongle->calls[RTL_TEST_DONGLE_FREQ];
    assert(rtl_device_set_frequency(r.dev, 852000000U) != 0);
    const int unstopped = r.dongle->calls[RTL_TEST_DONGLE_FREQ] - before;
    assert(unstopped > 1);

    const auto l = std::make_unique<latch_in_op>();
    l->dev = r.dev;
    rtl_device_test_set_stop_latched_hook(note_latched, l.get());
    r.dongle->on_op = latch_on_first_frequency;
    r.dongle->on_op_ctx = l.get();
    const int from = r.dongle->calls[RTL_TEST_DONGLE_FREQ];
    assert(rtl_device_set_frequency(r.dev, 853000000U) == -ECANCELED);
    assert(r.dongle->calls[RTL_TEST_DONGLE_FREQ] - from == 1);
    l->stopper.join();
    r.dongle->on_op = nullptr;
    r.dongle->on_op_ctx = nullptr;
    rtl_device_test_set_stop_latched_hook(nullptr, nullptr);
    assert(r.posted.count.load() == 0 && errors_take().empty());
    rig_close(r);
}

/* Issue #963: a control that a stop's latch ends before it reaches register 0x19 wrote nothing there, so the digital
 * AGC flag stays as the last write left it, on a handle that is still valid. Automatic gain with the digital AGC sets
 * it; another automatic request has the stop latch inside its tuner-mode write, and its register step never runs; a
 * test-mode setter after it is refused before any write. */
const int kAutoGain = -100; /* RTL_AUTO_GAIN */

/* The runtime config's digital AGC under automatic gain set to @p on for one test, whatever the caller exported, and
 * the caller's DSD_NEO_RTL_AGC put back (and the config read again) when it ends. */
struct scoped_digital_agc {
    dsd_env_value saved{"DSD_NEO_RTL_AGC"};

    explicit scoped_digital_agc(int on) {
        assert(dsd_test_setenv("DSD_NEO_RTL_AGC", on ? "1" : "0", 1) == 0);
        dsd_neo_config_init();
    }

    ~scoped_digital_agc() {
        if (saved.c_str() != nullptr) {
            (void)dsd_test_setenv("DSD_NEO_RTL_AGC", saved.c_str(), 1);
        } else {
            (void)dsd_test_unsetenv("DSD_NEO_RTL_AGC");
        }
        dsd_neo_config_init();
    }

    scoped_digital_agc(const scoped_digital_agc&) = delete;
    scoped_digital_agc& operator=(const scoped_digital_agc&) = delete;
};

void
latch_on_first_gain_mode(void* ctx, int op) {
    auto* l = static_cast<latch_in_op*>(ctx);
    if (op != RTL_TEST_DONGLE_GAIN_MODE || l->stopper.joinable()) {
        return;
    }
    l->stopper = std::thread([l] { (void)rtl_device_stop_async(l->dev); });
    wait_until([l] { return l->latched.load() != 0; });
}

void
test_latch_before_the_register_write_keeps_the_agc_flag(void) {
    const scoped_digital_agc agc(1);
    rig r;
    rig_open(r);
    assert(rtl_device_set_gain(r.dev, kAutoGain) == 0);
    assert(r.dongle->gain.reg19 == 0x25);
    assert(rtl_device_test_level_digital_agc(r.dev) == 1);
    const int writes = r.dongle->gain.reg19_calls;
    /* The hooks' state outlives every call that reaches it: on the heap, and unhooked before it is freed. */
    const auto l = std::make_unique<latch_in_op>();
    l->dev = r.dev;
    rtl_device_test_set_stop_latched_hook(note_latched, l.get());
    r.dongle->on_op = latch_on_first_gain_mode;
    r.dongle->on_op_ctx = l.get();
    assert(rtl_device_set_gain(r.dev, kAutoGain) == -ECANCELED);
    l->stopper.join();
    r.dongle->on_op = nullptr;
    r.dongle->on_op_ctx = nullptr;
    rtl_device_test_set_stop_latched_hook(nullptr, nullptr);
    assert(r.dongle->gain.reg19_calls == writes && r.dongle->gain.reg19 == 0x25);
    assert(rtl_device_test_level_digital_agc(r.dev) == 1);
    /* A test-mode setter under the stop's latch is refused at admission: no write, the flag as it was. */
    assert(rtl_device_set_testmode(r.dev, 1) == -ECANCELED);
    assert(r.dongle->gain.reg19_calls == writes && r.dongle->gain.reg19 == 0x25);
    assert(rtl_device_test_level_digital_agc(r.dev) == 1);
    assert(r.posted.count.load() == 0 && errors_take().empty());
    rig_close(r);
}

/* The stop latches during the last of the policy's ten gain attempts, which fails: the change is cancelled, not a
 * failure to roll back from. No rollback writes after the latch, the gain reads as unknown, and nothing is logged. */
struct latch_on_last_gain {
    latch_in_op latch;
    int gain_ops = 0;
    int last = 0;
};

void
latch_on_last_gain_write(void* ctx, int op) {
    auto* l = static_cast<latch_on_last_gain*>(ctx);
    if (op != RTL_TEST_DONGLE_GAIN || ++l->gain_ops != l->last || l->latch.stopper.joinable()) {
        return;
    }
    latch_in_op* latch = &l->latch;
    latch->stopper = std::thread([latch] { (void)rtl_device_stop_async(latch->dev); });
    wait_until([latch] { return latch->latched.load() != 0; });
}

void
test_latch_in_the_last_gain_attempt_rolls_nothing_back(void) {
    rig r;
    rig_open(r);
    assert(rtl_device_set_gain(r.dev, 240) == 0);
    assert(rtl_device_test_usb_gain_unknown(r.dev) == 0);
    r.dongle->gain.gain_fault.fail_from_call = 1;
    const auto l = std::make_unique<latch_on_last_gain>();
    l->latch.dev = r.dev;
    l->last = 10;
    rtl_device_test_set_stop_latched_hook(note_latched, &l->latch);
    r.dongle->on_op = latch_on_last_gain_write;
    r.dongle->on_op_ctx = l.get();
    assert(rtl_device_set_gain(r.dev, 290) == -ECANCELED);
    l->latch.stopper.join();
    r.dongle->on_op = nullptr;
    r.dongle->on_op_ctx = nullptr;
    rtl_device_test_set_stop_latched_hook(nullptr, nullptr);
    assert(l->gain_ops == l->last);
    assert(rtl_device_test_usb_gain_unknown(r.dev) == 1);
    assert(r.posted.count.load() == 0 && errors_take().empty());
    rig_close(r);
}

/* A Stop latched from another thread inside the first @p op the dongle sees from now on (before it is counted), as a
 * user Stop lands while a compound write runs; the gain fake's counters are taken at the latch. */
struct latch_in_step {
    latch_in_op latch;
    rtl_device_test_usb_dongle* dongle = nullptr;
    int op = 0;
    int mode_calls = -1;
    int gain_calls = -1;
    int reg19_calls = -1;
};

void
latch_on_step(void* ctx, int op) {
    auto* l = static_cast<latch_in_step*>(ctx);
    if (op != l->op || l->latch.stopper.joinable()) {
        return;
    }
    l->mode_calls = l->dongle->gain.mode_calls;
    l->gain_calls = l->dongle->gain.gain_calls;
    l->reg19_calls = l->dongle->gain.reg19_calls;
    latch_in_op* latch = &l->latch;
    latch->stopper = std::thread([latch] { (void)rtl_device_stop_async(latch->dev); });
    wait_until([latch] { return latch->latched.load() != 0; });
}

/* Latch a Stop inside the first @p op from now on. @p l is on the heap: the hooks keep it until
 * disarm_latch_in_step(). */
void
arm_latch_in_step(rig& r, latch_in_step* l, int op) {
    l->latch.dev = r.dev;
    l->dongle = r.dongle.get();
    l->op = op;
    rtl_device_test_set_stop_latched_hook(note_latched, &l->latch);
    r.dongle->on_op = latch_on_step;
    r.dongle->on_op_ctx = l;
}

void
disarm_latch_in_step(rig& r, latch_in_step* l) {
    if (l->latch.stopper.joinable()) {
        l->latch.stopper.join();
    }
    r.dongle->on_op = nullptr;
    r.dongle->on_op_ctx = nullptr;
    rtl_device_test_set_stop_latched_hook(nullptr, nullptr);
}

/* A manual gain change is register 0x19, then the tuner's gain mode, then its gain: a Stop that latches during the
 * register write lets neither of the other two start. The change is cancelled, the gain reads as unknown, and
 * nothing is logged. */
void
test_latch_inside_the_gain_change_stops_its_steps(void) {
    rig r;
    rig_open(r);
    assert(rtl_device_set_gain(r.dev, 240) == 0);
    const auto l = std::make_unique<latch_in_step>();
    arm_latch_in_step(r, l.get(), RTL_TEST_DONGLE_REG19);
    assert(rtl_device_set_gain(r.dev, 290) == -ECANCELED);
    disarm_latch_in_step(r, l.get());
    assert(l->reg19_calls >= 0);
    assert(r.dongle->gain.reg19_calls == l->reg19_calls + 1);
    assert(r.dongle->gain.mode_calls == l->mode_calls && r.dongle->gain.gain_calls == l->gain_calls);
    assert(rtl_device_test_usb_gain_unknown(r.dev) == 1);
    assert(r.posted.count.load() == 0 && errors_take().empty());
    rig_close(r);
}

/* A stall recovery replays the manual gain as the tuner's gain mode, then its gain: a Stop that latches during the
 * mode write ends the replay there, so the gain write does not start. */
void
test_latch_inside_the_replay_stops_its_steps(void) {
    rtl_device_test_set_progress_limit_ms(kStallLimitMs);
    rig r;
    rig_open(r);
    assert(rtl_device_set_gain(r.dev, 240) == 0);
    wait_until([&] { return r.posted.count.load() >= 1; });
    assert(rtl_device_usb_recovery_take(r.dev) == 1);
    const auto l = std::make_unique<latch_in_step>();
    arm_latch_in_step(r, l.get(), RTL_TEST_DONGLE_GAIN_MODE);
    char why[256] = "";
    const int rc = rtl_device_usb_recover_handle(r.dev, why, sizeof why);
    rtl_device_usb_recovery_finish(r.dev, rc, why);
    disarm_latch_in_step(r, l.get());
    assert(rc != 0);
    assert(l->mode_calls >= 0);
    assert(r.dongle->gain.mode_calls == l->mode_calls + 1 && r.dongle->gain.gain_calls == l->gain_calls);
    assert(dsd_input_failure_receiver_ended() == 0);
    rig_close(r);
    rtl_device_test_set_progress_limit_ms(kQuietLimitMs);
}

/* The change exhausts its ten attempts (every gain write fails), and the Stop latches during the first write of the
 * restore of the previous gain: the restore ends there, as a change that ended does. The gain reads as unknown, the
 * call returns -ECANCELED (not the change's own error), and no write follows the latch. */
void
test_latch_in_the_gain_restore_ends_it(void) {
    rig r;
    rig_open(r);
    assert(rtl_device_set_gain(r.dev, 240) == 0);
    r.dongle->gain.gain_fault.fail_from_call = 1;
    const auto l = std::make_unique<latch_on_last_gain>();
    l->latch.dev = r.dev;
    l->last = 11;
    rtl_device_test_set_stop_latched_hook(note_latched, &l->latch);
    r.dongle->on_op = latch_on_last_gain_write;
    r.dongle->on_op_ctx = l.get();
    assert(rtl_device_set_gain(r.dev, 290) == -ECANCELED);
    l->latch.stopper.join();
    r.dongle->on_op = nullptr;
    r.dongle->on_op_ctx = nullptr;
    rtl_device_test_set_stop_latched_hook(nullptr, nullptr);
    assert(l->gain_ops == l->last);
    assert(rtl_device_test_usb_gain_unknown(r.dev) == 1);
    assert(r.posted.count.load() == 0 && errors_take().empty());
    rig_close(r);
}

/* r3 #10: after stop and start, the old stop's latch is gone: a reader that then gives up for good ends the session as
 * the receiver's, which a user Stop would have kept silent. */
void
test_restart_then_wedge_is_the_receivers(void) {
    rig r;
    rig_open(r);
    assert(rtl_device_stop_async(r.dev) == 0);
    rtl_device_test_usb_stream_attach();
    assert(rtl_device_start_async(r.dev, 16U * 32U * 512U) == 0);
    assert(swap_state(r).stop_requested == 0);
    wait_until([&] { return swap_state(r).reader_running != 0; });
    rtl_device_test_usb_stream_return(-ETIMEDOUT);
    expect_receiver_ending(-ETIMEDOUT);
    expect_one_wedge_line("its transfers did not come back");
    rig_close(r);
}

/* ---- D5 ---- */

/* A start after a Stop found the receiver wedged: refused with the receiver's timeout, before the Stop's latch is
 * cleared or any thread starts (librtlsdr would only refuse its read later). */
void
test_start_after_a_stop_found_the_wedge(void) {
    rig r;
    rig_open(r);
    wait_until([&] { return swap_state(r).reader_running != 0; });
    rtl_device_test_usb_dongle_wedge(1);
    assert(rtl_device_stop_async(r.dev) == 0);
    expect_one_wedge_line("its transfers did not come back");
    const unsigned int returns = rtl_device_test_usb_reader_returns();
    rtl_device_test_usb_stream_attach();
    assert(rtl_device_start_async(r.dev, 16U * 32U * 512U) == -ETIMEDOUT);
    const rtl_device_test_usb_swap_state st = swap_state(r);
    assert(st.stop_requested == 1 && st.thread_started == 0 && st.reader_running == 0 && st.running == 0);
    assert(rtl_device_test_usb_reader_returns() == returns);
    assert(rtl_device_set_frequency(r.dev, 853000000U) == -ECANCELED);
    assert(errors_take().empty());
    rig_close(r);
}

/* The reported case: the user's Stop finds the receiver wedged. The wedge is recorded before the reader's return is
 * left alone as a stop's: one line, the connection retired and owing a reset, the session ended by the Stop (not as
 * the receiver's). The close makes no USB write to the retired handle, and only then hands the descriptor back. The
 * engine refuses the retired connection; a fresh one with the same number opens, reset first. */
void
test_user_stop_finds_a_wedge(void) {
    rig r;
    rig_open(r);
    wait_until([&] { return swap_state(r).reader_running != 0; });
    rtl_device_test_usb_dongle_wedge(1);
    const int refused = r.dongle->calls_while_wedged;
    assert(rtl_device_stop_async(r.dev) == 0);
    expect_one_wedge_line("its transfers did not come back");
    assert(rtl_device_preopened_fd_held() == kFd && rtl_device_preopened_fd_reset_owed() == kFd);
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    assert(r.dongle->calls_while_wedged == refused);
    assert(dsd_input_failure_receiver_ended() == 0);
    assert(rtl_device_preopened_fd_held() == -1);
    expect_connection_retired();
    rig_close(r);

    /* A fresh connection the host publishes with the same number is not retired, and its open resets it first. */
    rig fresh;
    fresh.ring = std::make_unique<input_ring_state>();
    assert(input_ring_init(fresh.ring.get(), 1U << 16) == 0);
    dongle_init(fresh.dongle.get());
    rtl_device_test_usb_dongle_install(fresh.dongle.get());
    rtl_device_publish_preopened_fd(kFd, 1);
    assert(rtl_device_preopened_fd_retired() == -1);
    const int resets = g_resets.load();
    fresh.dev = rtl_device_create(0, fresh.ring.get());
    assert(fresh.dev != nullptr && g_resets.load() == resets + 1);
    rig_close(fresh);
}

/* Transfers that never came back while streaming: the reader returns -ETIMEDOUT and the session ends as the
 * receiver's, with the one wedge line (no second "reader stopped" line). */
void
test_bulk_wedge_ends_the_session(void) {
    rig r;
    rig_open(r);
    wait_until([&] { return swap_state(r).reader_running != 0; });
    rtl_device_test_usb_stream_return(-ETIMEDOUT);
    expect_receiver_ending(-ETIMEDOUT);
    expect_one_wedge_line("its transfers did not come back");
    assert(r.posted.count.load() == 0);
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    expect_connection_retired();
    rig_close(r);
}

/* A control that wedges the receiver while it streams: the control stops retrying and fails with -ETIMEDOUT (no Stop
 * was asked for: the receiver's timeout, not a cancel), the wedge is recorded at once, and the progress monitor makes
 * the reader return, whose return ends the session as the receiver's. */
void
test_control_wedge_ends_the_session(void) {
    rig r;
    rig_open(r);
    wait_until([&] { return swap_state(r).reader_running != 0; });
    r.dongle->wedge_on_op = RTL_TEST_DONGLE_FREQ + 1;
    const int before = r.dongle->calls[RTL_TEST_DONGLE_FREQ];
    assert(rtl_device_set_frequency(r.dev, 852000000U) == -ETIMEDOUT);
    assert(r.dongle->calls[RTL_TEST_DONGLE_FREQ] == before);
    assert(rtl_device_preopened_fd_retired() == kFd);
    expect_receiver_ending(-ETIMEDOUT);
    wait_until([&] { return rtl_device_test_usb_stream_reader_exited(r.dev) != 0; });
    expect_one_wedge_line("a control did not complete");
    rig_close(r);
}

/* The progress monitor's clear of the obligation the descriptor came with, held open in the window after its wedge
 * check: a control retires the connection there, and a user Stop then owns the reader's return, so nothing after the
 * clear sets the obligation again. The clear must leave the retirement's reset. */
struct retire_in_clear {
    std::atomic<int> armed{0};
    std::atomic<int> in_clear{0};
    std::atomic<int> released{0};
};

retire_in_clear g_retire_race;

void
hold_the_clear(const rtl_device* dev, void* ctx) {
    (void)dev;
    auto* race = static_cast<retire_in_clear*>(ctx);
    if (race->armed.exchange(0) == 0) {
        return;
    }
    race->in_clear.store(1);
    for (uint64_t waited = 0; waited < kWaitMs && race->released.load() == 0; ++waited) {
        dsd_sleep_ms(1);
    }
}

void
test_retirement_inside_the_owed_clear_keeps_the_reset(void) {
    g_reset_rc.store(-EACCES);
    rig r;
    rig_open(r, 1, 1);
    g_reset_rc.store(0);
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    wait_until([&] { return swap_state(r).reader_running != 0; });
    g_retire_race.in_clear.store(0);
    g_retire_race.released.store(0);
    g_retire_race.armed.store(1);
    rtl_device_test_set_owed_clear_hook(hold_the_clear, &g_retire_race);
    /* Until the monitor, watching, sees samples. */
    for (uint64_t waited = 0; waited < kWaitMs && g_retire_race.in_clear.load() == 0; waited += 10U) {
        rtl_device_test_usb_stream_deliver(r.dev, g_buffer, 512U);
        dsd_sleep_ms(10U);
    }
    assert(g_retire_race.in_clear.load() == 1);
    r.dongle->wedge_on_op = RTL_TEST_DONGLE_FREQ + 1;
    assert(rtl_device_set_frequency(r.dev, 852000000U) == -ETIMEDOUT);
    assert(rtl_device_preopened_fd_retired() == kFd && rtl_device_preopened_fd_reset_owed() == kFd);
    std::thread stopper([&] { (void)rtl_device_stop_async(r.dev); });
    wait_until([&] { return swap_state(r).running == 0; });
    g_retire_race.released.store(1);
    stopper.join();
    rtl_device_test_set_owed_clear_hook(nullptr, nullptr);
    /* The monitor is joined, its clear done; the Stop ended the session. */
    assert(rtl_device_preopened_fd_reset_owed() == kFd);
    assert(dsd_input_failure_receiver_ended() == 0);
    expect_one_wedge_line("a control did not complete");
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    expect_connection_retired();
    rig_close(r);
}

/* Once the wedge is recorded, every control is refused at admission with the receiver's timeout, before a cached value
 * could answer (the PPM correction it holds already) and before anything reaches the dongle. */
void
test_wedged_receiver_takes_no_control(void) {
    rig r;
    rig_open(r);
    wait_until([&] { return swap_state(r).reader_running != 0; });
    r.dongle->wedge_on_op = RTL_TEST_DONGLE_FREQ + 1;
    assert(rtl_device_set_frequency(r.dev, 852000000U) == -ETIMEDOUT);
    expect_receiver_ending(-ETIMEDOUT);
    const int ops = r.dongle->op_count;
    const int refused = r.dongle->calls_while_wedged;
    assert(rtl_device_set_ppm(r.dev, 0) == -ETIMEDOUT);
    assert(rtl_device_set_frequency(r.dev, 853000000U) == -ETIMEDOUT);
    assert(rtl_device_set_sample_rate(r.dev, 2048000U) == -ETIMEDOUT);
    assert(rtl_device_set_gain(r.dev, 240) == -ETIMEDOUT);
    assert(rtl_device_set_tuner_bandwidth(r.dev, 0U) == -ETIMEDOUT);
    assert(rtl_device_set_xtal_freq(r.dev, 28800000U, 0U) == -ETIMEDOUT);
    assert(rtl_device_set_if_gain(r.dev, 1, 60) == -ETIMEDOUT);
    assert(rtl_device_set_testmode(r.dev, 0) == -ETIMEDOUT);
    assert(rtl_device_reset_buffer(r.dev) == -ETIMEDOUT);
    assert(r.dongle->op_count == ops && r.dongle->calls_while_wedged == refused);
    expect_one_wedge_line("a control did not complete");
    rig_close(r);
}

/* A control whose own SDK call meets the wedge answers the receiver's timeout, not a warning and -1: the crystal and
 * the IF gain, which write once with no retry loop. */
void
test_control_meeting_the_wedge_times_out(void) {
    const int ops[] = {RTL_TEST_DONGLE_XTAL, RTL_TEST_DONGLE_IF_GAIN};
    for (const int op : ops) {
        rig r;
        rig_open(r, 0);
        r.dongle->wedge_on_op = op + 1;
        const int rc = op == RTL_TEST_DONGLE_XTAL ? rtl_device_set_xtal_freq(r.dev, 28800000U, 0U)
                                                  : rtl_device_set_if_gain(r.dev, 1, 60);
        assert(rc == -ETIMEDOUT);
        expect_one_wedge_line("a control did not complete");
        rig_close(r);
    }
}

/* #963: a failed recovery's steps: the reader's stop, the old handle's close, then the reopened handle's close, which
 * librtlsdr kept (the wedge), each once and in that order. */
void
expect_failed_recovery_steps(const std::string& infos, const char* what) {
    const std::vector<std::string> steps = rtl_stop_steps::lines(infos);
    const std::vector<std::string> shapes = rtl_stop_steps::shapes(infos);
    std::vector<std::string> want = rtl_stop_steps::whole_stop();
    want.emplace_back("RTL-SDR: closing the receiver");
    want.emplace_back("RTL-SDR: receiver kept after N ms (close rc=-N)");
    const std::string code = "(close rc=" + std::to_string(-ETIMEDOUT) + ")";
    const bool ok = shapes == want && steps.back().size() > code.size()
                    && steps.back().compare(steps.back().size() - code.size(), code.size(), code) == 0;
    if (!ok) {
        DSD_FPRINTF(stderr, "%s: expected the reader's stop and both handles' closes, got %zu:\n", what, steps.size());
        for (const std::string& line : steps) {
            DSD_FPRINTF(stderr, "  %s\n", line.c_str());
        }
        assert(false);
    }
}

/* A stall recovery whose reopened handle meets the wedge in its replay (the frequency it writes back) or in its identity
 * read: the recovery fails with the receiver's timeout, not a generic -EIO, and the session ends as the wedge's. The
 * old handle's close and the reopened handle's are both logged (#963). */
void
test_recovery_meeting_the_wedge_times_out(void) {
    rtl_device_test_set_progress_limit_ms(kStallLimitMs);
    for (int in_identity = 0; in_identity < 2; ++in_identity) {
        rig r;
        rig_open(r);
        wait_until([&] { return r.posted.count.load() >= 1; });
        assert(rtl_device_usb_recovery_take(r.dev) == 1);
        if (in_identity) {
            g_identity_wedges.store(1);
        } else {
            r.dongle->wedge_on_op = RTL_TEST_DONGLE_FREQ + 1;
        }
        (void)infos_take();
        char why[256] = "";
        const int rc = rtl_device_usb_recover_handle(r.dev, why, sizeof why);
        assert(rc == -ETIMEDOUT && strstr(why, kWedgeLine) != nullptr);
        expect_failed_recovery_steps(infos_take(), in_identity ? "identity read" : "replay");
        rtl_device_usb_recovery_finish(r.dev, rc, why);
        expect_receiver_ending(-ETIMEDOUT);
        expect_one_wedge_line("its handle was closed");
        g_identity_wedges.store(0);
        rig_close(r);
    }
    rtl_device_test_set_progress_limit_ms(kQuietLimitMs);
}

/* A stall whose recovery finds the receiver wedged: the old handle is closed as it is, and the dongle is neither reset
 * nor reopened in place; the recovery fails and the session ends, with the one wedge line only. */
void
test_wedge_is_never_recovered_in_place(void) {
    rtl_device_test_set_progress_limit_ms(kStallLimitMs);
    rig r;
    rig_open(r);
    assert(rtl_device_usb_recovery_eligible(r.dev) == 1);
    wait_until([&] { return r.posted.count.load() >= 1; });
    rtl_device_test_usb_dongle_wedge(1);
    const int resets = g_resets.load();
    const int opens = g_opens.load();
    assert(rtl_device_usb_recovery_take(r.dev) == 1);
    char why[256] = "";
    const int rc = rtl_device_usb_recover_handle(r.dev, why, sizeof why);
    assert(rc == -ETIMEDOUT && strstr(why, kWedgeLine) != nullptr);
    rtl_device_usb_recovery_finish(r.dev, rc, why);
    assert(g_resets.load() == resets && g_opens.load() == opens);
    expect_receiver_ending(-ETIMEDOUT);
    expect_one_wedge_line("its transfers did not come back");
    assert(rtl_device_preopened_fd_held() == kFd);
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    expect_connection_retired();
    rig_close(r);
    rtl_device_test_set_progress_limit_ms(kQuietLimitMs);
}

/* The open's serial check on the handle wedges it: the open fails with the wedge, the descriptor handed back retired
 * and owing a reset, recorded against the connection the take found. */
void
test_open_serial_check_wedge(void) {
    rig r;
    r.ring = std::make_unique<input_ring_state>();
    assert(input_ring_init(r.ring.get(), 1U << 16) == 0);
    dongle_init(r.dongle.get());
    rtl_device_test_usb_dongle_install(r.dongle.get());
    rtl_device_select_set_driver_ops(&k_wedging_ops);
    rtl_device_publish_preopened_fd(kFd, 0);
    reset_session();
    (void)errors_take();
    int index = -1;
    assert(rtl_device_create_selected(0, "00000001", r.ring.get(), &index) == nullptr);
    rtl_device_select_set_driver_ops(nullptr);
    expect_one_wedge_line("while it was opened");
    dsd_input_failure failure{};
    dsd_input_failure_get(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_DEVICE && failure.native_code == -ETIMEDOUT);
    assert(rtl_device_last_open_error() == -ETIMEDOUT);
    assert(rtl_device_preopened_fd_held() == -1);
    expect_connection_retired();
    rig_close(r);
}

/* An open by serial whose handle reports another serial, and whose close then meets a wedge: the open fails as any
 * failed open does, its error latched and reported as the session's failure, with the one wedge line. */
void
test_serial_mismatch_close_wedge(void) {
    auto dongle = std::make_unique<rtl_device_test_usb_dongle>();
    auto ring = std::make_unique<input_ring_state>();
    assert(input_ring_init(ring.get(), 1U << 16) == 0);
    dongle_init(dongle.get());
    dongle->wedge_on_op = RTL_TEST_DONGLE_CLOSE + 1;
    rtl_device_test_usb_dongle_install(dongle.get());
    rtl_device_select_set_driver_ops(&k_changed_serial_ops);
    rtl_device_set_preopened_fd(-1);
    reset_session();
    (void)errors_take();
    int index = -1;
    assert(rtl_device_create_selected(0, "00000001", ring.get(), &index) == nullptr);
    rtl_device_select_set_driver_ops(nullptr);
    expect_one_wedge_line("its handle was closed");
    assert(rtl_device_last_open_error() == -ETIMEDOUT);
    dsd_input_failure failure{};
    dsd_input_failure_get(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_DEVICE && failure.native_code == -ETIMEDOUT);
    assert(dongle->open_handles == 0);
    rtl_device_test_usb_dongle_install(nullptr);
    input_ring_destroy(ring.get());
    reset_session();
}

/* The descriptor passes the serial check before the open, but the opened handle reports another serial, or none it
 * can read, and the close of that refused handle meets a wedge in its power-down: the open fails as the wedge's
 * (-ETIMEDOUT latched and reported, not the serial refusal), with the one wedge line, and the connection is retired
 * before the descriptor is handed back. */
void
test_preopened_serial_refusal_close_wedge(void) {
    const rtl_select_driver_ops* const handle_reads[] = {&k_changed_serial_ops, &k_unreadable_serial_ops};
    for (const rtl_select_driver_ops* ops : handle_reads) {
        rig r;
        r.ring = std::make_unique<input_ring_state>();
        assert(input_ring_init(r.ring.get(), 1U << 16) == 0);
        dongle_init(r.dongle.get());
        r.dongle->wedge_on_op = RTL_TEST_DONGLE_CLOSE + 1;
        rtl_device_test_usb_dongle_install(r.dongle.get());
        rtl_device_select_set_driver_ops(ops);
        rtl_device_publish_preopened_fd(kFd, 0);
        reset_session();
        (void)errors_take();
        int index = -1;
        assert(rtl_device_create_selected(0, "00000001", r.ring.get(), &index) == nullptr);
        rtl_device_select_set_driver_ops(nullptr);
        expect_one_wedge_line("its handle was closed");
        assert(rtl_device_last_open_error() == -ETIMEDOUT);
        dsd_input_failure failure{};
        dsd_input_failure_get(&failure);
        assert(failure.kind == DSD_INPUT_FAILURE_DEVICE && failure.native_code == -ETIMEDOUT);
        assert(rtl_device_preopened_fd_held() == -1);
        expect_connection_retired();
        rig_close(r);
    }
}

/* A wedge first seen at the close, with no reader: recorded before the descriptor is handed back. */
void
test_close_wedge(void) {
    rig r;
    rig_open(r, 0);
    rtl_device_test_usb_dongle_wedge(1);
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    expect_one_wedge_line("its handle was closed");
    expect_kept_close(infos_take());
    expect_connection_retired();
    rig_close(r);
}

/* A wedge librtlsdr first meets in the close's own power-down: the close reports it (-ETIMEDOUT, the handle kept), and
 * it is recorded before the descriptor is handed back. */
void
test_close_reports_wedge(void) {
    rig r;
    rig_open(r, 0);
    r.dongle->wedge_on_op = RTL_TEST_DONGLE_CLOSE + 1;
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    expect_one_wedge_line("its handle was closed");
    expect_kept_close(infos_take());
    expect_connection_retired();
    rig_close(r);
}

/* librtlsdr kept a device a control wedged while it opened from the descriptor, leaving no handle: the open fails with
 * the wedge, and the connection is retired before the descriptor is handed back. */
void
test_open_reports_wedge(void) {
    rig r;
    r.ring = std::make_unique<input_ring_state>();
    assert(input_ring_init(r.ring.get(), 1U << 16) == 0);
    dongle_init(r.dongle.get());
    rtl_device_test_usb_dongle_install(r.dongle.get());
    rtl_device_publish_preopened_fd(kFd, 0);
    reset_session();
    (void)errors_take();
    g_open_fd_rc.store(-ETIMEDOUT);
    assert(rtl_device_create(0, r.ring.get()) == nullptr);
    g_open_fd_rc.store(1);
    expect_one_wedge_line("while it was opened");
    assert(rtl_device_last_open_error() == -ETIMEDOUT);
    assert(rtl_device_preopened_fd_held() == -1);
    expect_connection_retired();
    rig_close(r);
}

/* #963 contract: libusb wraps a usbfs descriptor in one context at a time, and never wraps a retired handle's
 * descriptor in another; dsd-neo guarantees it. After a retirement, no path wraps the published descriptor again: a
 * new session's open, the next one (a session configured from the saved settings takes the same slot), an open by
 * serial. Only a fresh publish, the host's new connection, is wrapped. Each wrap goes through the descriptor open seam
 * (fake_open_fd()), so g_opens counts them. */
void
expect_never_wrapped_again(input_ring_state* ring) {
    const int opens = g_opens.load();
    for (int session = 0; session < 2; ++session) {
        dsd_input_failure_clear();
        assert(rtl_device_create(0, ring) == nullptr);
        assert(g_opens.load() == opens && rtl_device_preopened_fd_held() == -1);
    }
    int index = -1;
    assert(rtl_device_create_selected(0, "00000001", ring, &index) == nullptr);
    assert(g_opens.load() == opens && rtl_device_preopened_fd_held() == -1);
    (void)errors_take();
    rtl_device_test_usb_dongle_wedge(0);
    rtl_device_publish_preopened_fd(kFd, 0);
    rtl_device* fresh = rtl_device_create(0, ring);
    assert(fresh != nullptr && g_opens.load() == opens + 1 && rtl_device_preopened_fd_held() == kFd);
    rtl_device_destroy(fresh);
    assert(rtl_device_preopened_fd_held() == -1 && rtl_device_preopened_fd_retired() == -1);
}

/* The contract on the stall recovery's path, then on every later open: a session whose receiver wedged while its
 * recovery was pending is neither reset nor reopened by that recovery, and no later session wraps the descriptor; nor
 * after an open that wedged. */
void
test_retired_descriptor_is_never_wrapped_again(void) {
    rtl_device_test_set_progress_limit_ms(kStallLimitMs);
    {
        rig r;
        rig_open(r);
        wait_until([&] { return r.posted.count.load() >= 1; });
        assert(rtl_device_usb_recovery_take(r.dev) == 1);
        rtl_device_test_usb_dongle_wedge(1);
        const int opens = g_opens.load();
        const int resets = g_resets.load();
        char why[256] = "";
        const int rc = rtl_device_usb_recover_handle(r.dev, why, sizeof why);
        rtl_device_usb_recovery_finish(r.dev, rc, why);
        assert(rc == -ETIMEDOUT && g_opens.load() == opens && g_resets.load() == resets);
        rtl_device_destroy(r.dev);
        r.dev = nullptr;
        assert(rtl_device_preopened_fd_retired() == kFd);
        expect_never_wrapped_again(r.ring.get());
        rig_close(r);
    }
    rtl_device_test_set_progress_limit_ms(kQuietLimitMs);
    {
        rig r;
        r.ring = std::make_unique<input_ring_state>();
        assert(input_ring_init(r.ring.get(), 1U << 16) == 0);
        dongle_init(r.dongle.get());
        rtl_device_test_usb_dongle_install(r.dongle.get());
        rtl_device_publish_preopened_fd(kFd, 0);
        g_open_fd_rc.store(-ETIMEDOUT);
        assert(rtl_device_create(0, r.ring.get()) == nullptr);
        g_open_fd_rc.store(1);
        assert(rtl_device_preopened_fd_retired() == kFd);
        expect_never_wrapped_again(r.ring.get());
        rig_close(r);
    }
}

/* A wedge recorded after the host replaced the connection retires nothing: the slot's connection is the host's new
 * one. */
void
test_wedge_after_replacement_retires_nothing(void) {
    rig r;
    rig_open(r);
    wait_until([&] { return swap_state(r).reader_running != 0; });
    rtl_device_publish_preopened_fd(kFd + 1, 0);
    rtl_device_test_usb_stream_return(-ETIMEDOUT);
    expect_receiver_ending(-ETIMEDOUT);
    expect_one_wedge_line("its transfers did not come back");
    assert(rtl_device_preopened_fd_retired() == -1 && rtl_device_preopened_fd_reset_owed() == -1);
    rig_close(r);
}

} // namespace

int
main(void) {
    dsd_neo_log_set_tap(capture_log, &g_log);
    for (size_t i = 0; i < sizeof g_buffer; ++i) {
        g_buffer[i] = (unsigned char)(127U + (i & 1U));
    }
    rtl_device_test_set_progress_limit_ms(kQuietLimitMs);
    rtl_device_test_set_progress_period_ms(kPeriodMs);
    rtl_device_test_set_open_fd_failure_hook(fake_open_fd);
    rtl_device_test_set_fd_reset_hook(fake_fd_reset);
    rtl_device_test_set_fd_identity_hook(fake_fd_identity);
    rtl_device_test_set_fd_serial_descriptor_hook(fake_serial_descriptor);

    test_reader_applies_the_usb_role();
    test_stop_latch_closes_controls();
    test_start_inside_a_stop_keeps_its_latch();
    test_stop_inside_a_starts_clear_keeps_its_latch();
    test_retry_loop_stops_at_the_latch();
    test_latch_before_the_register_write_keeps_the_agc_flag();
    test_latch_in_the_last_gain_attempt_rolls_nothing_back();
    test_latch_in_the_gain_restore_ends_it();
    test_latch_inside_the_gain_change_stops_its_steps();
    test_latch_inside_the_replay_stops_its_steps();
    test_restart_then_wedge_is_the_receivers();
    test_user_stop_finds_a_wedge();
    test_start_after_a_stop_found_the_wedge();
    test_bulk_wedge_ends_the_session();
    test_control_wedge_ends_the_session();
    test_wedged_receiver_takes_no_control();
    test_control_meeting_the_wedge_times_out();
    test_retirement_inside_the_owed_clear_keeps_the_reset();
    test_wedge_is_never_recovered_in_place();
    test_recovery_meeting_the_wedge_times_out();
    test_open_serial_check_wedge();
    test_serial_mismatch_close_wedge();
    test_preopened_serial_refusal_close_wedge();
    test_close_wedge();
    test_close_reports_wedge();
    test_open_reports_wedge();
    test_wedge_after_replacement_retires_nothing();
    test_retired_descriptor_is_never_wrapped_again();

    dsd_neo_log_set_tap(nullptr, nullptr);
    DSD_FPRINTF(stderr, "IO_RTL_USB_WEDGE: OK\n");
    return 0;
}

// NOLINTEND(cert-dcl03-c,misc-static-assert)
