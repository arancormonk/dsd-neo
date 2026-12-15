// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * #963: the native Airspy adapter over the SDK double (airspy_sdk_double.h) when the device stops completing USB
 * transfers, as libairspy retires a device whose transfer or control missed its deadline. No USB access.
 *
 * The wedge is recorded once, with one error line, wherever the adapter sees it first: a stop, the close, a change's
 * write or its restart, a control change, or the stream monitor's poll. From then on the stream reads as stopped and
 * no USB write reaches the device: no rollback, no restart, no bias tee at the close; only the SDK's stop, which joins
 * its consumer. Built with AIRSPY_SOURCE_TEST_OPEN_FD the adapter opens from a published descriptor, as on Android:
 * the close retires the connection it took (never opened again; a fresh publish of the same number is), while the
 * host still publishes it.
 */

#include <atomic>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <string>
#include <vector>
#include "airspy_sdk_double.h"
#include "airspy_source.h"

using namespace airspy_double;

struct airspy_source;

namespace {

/* ---- Log tap: the error lines ---- */

std::mutex g_log_lock;
std::vector<std::string> g_errors;

void
capture_log(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (level != LOG_LEVEL_ERROR) {
        return;
    }
    const std::lock_guard<std::mutex> guard(g_log_lock);
    g_errors.emplace_back(text != nullptr ? text : "");
}

std::vector<std::string>
errors_take() {
    const std::lock_guard<std::mutex> guard(g_log_lock);
    std::vector<std::string> out;
    out.swap(g_errors);
    return out;
}

/* Exactly one error line, the wedge's, naming @p when. */
void
expect_one_wedge_line(const char* when) {
    const std::vector<std::string> errors = errors_take();
    const bool one = errors.size() == 1U && errors[0].find("stopped completing USB transfers") != std::string::npos
                     && errors[0].find(when) != std::string::npos;
    if (!one) {
        DSD_FPRINTF(stderr, "expected one wedge line (%s), got %zu:\n", when, errors.size());
        for (const std::string& e : errors) {
            DSD_FPRINTF(stderr, "  %s", e.c_str());
        }
    }
    CHECK(one);
}

void
discard(void* context, const float* samples, size_t count, uint64_t dropped) {
    (void)context;
    (void)samples;
    (void)count;
    (void)dropped;
}

#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
constexpr int kFd = 52;
#endif

/* A clean double, the device published (the FD build), and the adapter opened and started on it. */
airspy_source*
open_started() {
    wedge_at = WEDGE_NONE;
    wedged = false;
    calls_while_wedged = 0;
    failure = 0;
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    CHECK(airspy_source_set_fd(kFd) == 0);
#endif
    dsd_airspy_config cfg;
    dsd_airspy_config_defaults(&cfg);
    cfg.bias_tee = 1;
    airspy_source* s = airspy_source_open(&cfg, discard, nullptr);
    CHECK(s != nullptr && bias == 1);
    CHECK(airspy_source_frequency(s, 851375000) == 0);
    CHECK(airspy_source_start(s) == 0 && airspy_source_running(s));
    (void)errors_take();
    return s;
}

/* The close after a wedge: no USB write, only the SDK's close and, for a stream still started, its stop (@p joins: 1),
 * which joins the consumer; the connection retired (the FD build). */
void
close_retired(airspy_source* s, int joins = 0) {
    const int closed = closes;
    const int refused = calls_while_wedged;
    airspy_source_close(s);
    CHECK(closes == closed + 1 && calls_while_wedged == refused + joins && bias == 1);
    CHECK(errors_take().empty());
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    CHECK(airspy_source_fd_held() == -1 && airspy_source_fd_retired() == kFd);
#endif
}

/* A stop that finds the device retired (the user's Stop, the reported case): one line, the stream stopped. */
void
test_stop_finds_a_wedge() {
    airspy_source* s = open_started();
    wedge_at = WEDGE_STOP;
    CHECK(airspy_source_stop(s) != 0 && !streaming);
    expect_one_wedge_line("stop");
    CHECK(airspy_source_wedged(s) && !airspy_source_running(s) && airspy_source_start(s) != 0);
    CHECK(calls_while_wedged == 0 && errors_take().empty());
    close_retired(s);
}

/* The close itself discovers the wedge, in its stop: recorded there, before the device is closed. */
void
test_close_finds_a_wedge() {
    airspy_source* s = open_started();
    wedge_at = WEDGE_STOP;
    const int closed = closes;
    airspy_source_close(s);
    expect_one_wedge_line("stop");
    CHECK(closes == closed + 1 && calls_while_wedged == 0 && bias == 1);
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    CHECK(airspy_source_fd_held() == -1 && airspy_source_fd_retired() == kFd);
#endif
}

/* A frequency change whose write retires the device: no rollback write and no restart, the stream left stopped. */
void
test_change_write_wedge() {
    airspy_source* s = open_started();
    wedge_at = WEDGE_FREQ;
    const int started = starts;
    CHECK(airspy_source_frequency(s, 852000000) == -ETIMEDOUT);
    expect_one_wedge_line("frequency");
    CHECK(calls_while_wedged == 0 && starts == started && !streaming && !airspy_source_running(s));
    close_retired(s);
}

/* A rate change whose restart retires the device: the SDK's stop joins what the start left, the stream stays
 * stopped, one line. */
void
test_change_restart_wedge() {
    airspy_source* s = open_started();
    wedge_at = WEDGE_START;
    CHECK(airspy_source_rate(s, 2500000) == -ETIMEDOUT);
    expect_one_wedge_line("restart");
    CHECK(calls_while_wedged == 1 && !streaming && !airspy_source_running(s));
    close_retired(s);
}

/* Once the wedge is recorded, every control is refused at admission with the receiver's timeout, before the same-value
 * shortcut could answer success (the frequency and rate it holds, the controls it runs), and nothing reaches the SDK. */
void
test_wedged_source_takes_no_control() {
    airspy_source* s = open_started();
    dsd_airspy_info info{};
    CHECK(airspy_source_info(s, &info) == 0);
    wedge_at = WEDGE_FREQ;
    CHECK(airspy_source_frequency(s, 852000000) == -ETIMEDOUT);
    expect_one_wedge_line("frequency");
    const int refused = calls_while_wedged;
    CHECK(airspy_source_frequency(s, 851375000) == -ETIMEDOUT);
    CHECK(airspy_source_rate(s, info.sample_rate) == -ETIMEDOUT);
    dsd_airspy_config cfg;
    dsd_airspy_config_defaults(&cfg);
    cfg.bias_tee = 1;
    CHECK(airspy_source_controls(s, &cfg) == -ETIMEDOUT);
    CHECK(airspy_source_start(s) == -ETIMEDOUT);
    CHECK(calls_while_wedged == refused && errors_take().empty());
    close_retired(s);
}

/* A control change that retires the device: the old controls are not written back; the stream is stopped. */
void
test_controls_wedge() {
    airspy_source* s = open_started();
    wedge_at = WEDGE_BIAS;
    dsd_airspy_config cfg;
    dsd_airspy_config_defaults(&cfg);
    cfg.bias_tee = 0;
    CHECK(airspy_source_controls(s, &cfg) == -ETIMEDOUT);
    expect_one_wedge_line("controls");
    CHECK(calls_while_wedged == 1 && !streaming && !airspy_source_running(s));
    close_retired(s);
}

/* A bulk drain that missed its deadline while streaming shows only through the query: the monitor's poll records it,
 * once however often it polls, and the stream reads as stopped. */
void
test_monitor_poll_finds_a_wedge() {
    airspy_source* s = open_started();
    wedged = true;
    CHECK(!airspy_source_running(s) && !airspy_source_running(s));
    expect_one_wedge_line("it was streaming");
    close_retired(s, 1);
}

/* A control change and its rollback both fail for ordinary reasons, and the cleanup's stop is what first finds the
 * device retired: recorded there, with one wedge line after the two control failures, the stream stopped, and the
 * close writes nothing more (no bias tee). */
void
test_controls_cleanup_stop_finds_a_wedge() {
    airspy_source* s = open_started();
    dsd_airspy_config cfg;
    dsd_airspy_config_defaults(&cfg);
    cfg.bias_tee = 1;
    cfg.vga_gain = cfg.vga_gain == 5 ? 6 : 5;
    failure = 5;
    wedge_at = WEDGE_STOP;
    CHECK(airspy_source_controls(s, &cfg) != 0);
    failure = 0;
    std::vector<std::string> errors = errors_take();
    CHECK(errors.size() == 3U);
    CHECK(errors[0].find("stopped completing USB transfers") == std::string::npos);
    CHECK(errors[1].find("stopped completing USB transfers") == std::string::npos);
    CHECK(errors[2].find("stopped completing USB transfers") != std::string::npos
          && errors[2].find("stop after failed controls") != std::string::npos);
    CHECK(airspy_source_wedged(s) == 1 && !airspy_source_running(s));
    close_retired(s, 0);
}

/* The first start, before any monitor runs, finds the device retired (its start refused, or the stop that cleans up a
 * start that failed): the wedge is recorded once and reported as the session's device failure, nothing else would. */
void
test_failed_start_reports_a_wedge() {
    const int how[] = {WEDGE_START, WEDGE_STOP};
    for (const int at : how) {
        wedge_at = WEDGE_NONE;
        wedged = false;
        calls_while_wedged = 0;
        failure = 0;
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
        CHECK(airspy_source_set_fd(kFd) == 0);
#endif
        dsd_airspy_config cfg;
        dsd_airspy_config_defaults(&cfg);
        cfg.bias_tee = 1;
        airspy_source* s = airspy_source_open(&cfg, discard, nullptr);
        CHECK(s != nullptr && bias == 1);
        (void)errors_take();
        /* A start refused by the wedge; or one whose thread failed after it submitted transfers, the cleanup's stop
           then finding the wedge. */
        wedge_at = at;
        failure = at == WEDGE_STOP ? 2 : 0;
        CHECK(airspy_source_start(s) == -ETIMEDOUT);
        failure = 0;
        if (at == WEDGE_STOP) {
            /* The start's own failure first, then the wedge its cleanup found. */
            std::vector<std::string> errors = errors_take();
            CHECK(errors.size() == 2U && errors[0].find("stopped completing USB transfers") == std::string::npos
                  && errors[1].find("stopped completing USB transfers") != std::string::npos
                  && errors[1].find("stop after failed start") != std::string::npos);
        } else {
            expect_one_wedge_line("start");
        }
        CHECK(airspy_source_wedged(s) == 1 && !airspy_source_running(s));
        dsd_input_failure failure_seen{};
        dsd_input_failure_get(&failure_seen);
        CHECK(failure_seen.kind == DSD_INPUT_FAILURE_DEVICE && failure_seen.native_code == -ETIMEDOUT);
        close_retired(s, 0);
        /* Issue #1027: reported after the device opened, the wedge is no open's failure: a later open that succeeds
           (the receiver plugged in again) leaves it, and the run still ends as the receiver's failure. */
        wedge_at = WEDGE_NONE;
        wedged = false;
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
        CHECK(airspy_source_set_fd(kFd + 1) == 0);
#endif
        airspy_source* again = airspy_source_open(&cfg, discard, nullptr);
        CHECK(again != nullptr);
        dsd_input_failure_get(&failure_seen);
        CHECK(failure_seen.kind == DSD_INPUT_FAILURE_DEVICE && failure_seen.native_code == -ETIMEDOUT);
        airspy_source_close(again);
        (void)errors_take();
        dsd_input_failure_clear();
    }
}

/* The configuration after a good open meets the wedge (the bias-tee write of the controls fails, retired): the open
 * fails as the receiver's timeout, not the SDK's generic code, with the one wedge line; the open's own latch keeps
 * the open's success, and the connection is retired. */
void
test_configure_wedge_reports_the_timeout() {
    wedge_at = WEDGE_BIAS;
    wedged = false;
    calls_while_wedged = 0;
    failure = 0;
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    CHECK(airspy_source_set_fd(kFd) == 0);
#endif
    dsd_airspy_config cfg;
    dsd_airspy_config_defaults(&cfg);
    cfg.bias_tee = 1;
    dsd_input_failure_clear();
    CHECK(airspy_source_open(&cfg, discard, nullptr) == nullptr);
    expect_one_wedge_line("controls");
    dsd_input_failure failure_seen{};
    dsd_input_failure_get(&failure_seen);
    CHECK(failure_seen.kind == DSD_INPUT_FAILURE_DEVICE && failure_seen.native_code == -ETIMEDOUT);
    CHECK(airspy_source_last_open_error() == 0);
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    CHECK(airspy_source_fd_held() == -1 && airspy_source_fd_retired() == kFd);
#endif
    wedge_at = WEDGE_NONE;
    wedged = false;
    dsd_input_failure_clear();
}

/* A close from the source's own sample callback (libairspy's stream thread) is refused before anything is released:
 * nothing stopped or closed, the descriptor still held, the source still streaming; the owner then closes it from its
 * own thread. A close the SDK answers busy keeps the device and the descriptor too. */
airspy_source* g_closing_source = nullptr;

void
close_from_callback(void* context, const float* samples, size_t count, uint64_t dropped) {
    (void)context;
    (void)samples;
    (void)count;
    (void)dropped;
    airspy_source_close(g_closing_source);
}

void
test_close_from_the_callback_is_refused() {
    wedge_at = WEDGE_NONE;
    wedged = false;
    failure = 0;
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    CHECK(airspy_source_set_fd(kFd) == 0);
#endif
    dsd_airspy_config cfg;
    dsd_airspy_config_defaults(&cfg);
    airspy_source* s = airspy_source_open(&cfg, close_from_callback, nullptr);
    CHECK(s != nullptr);
    g_closing_source = s;
    CHECK(airspy_source_start(s) == 0);
    (void)errors_take();
    const int closed = closes;
    const int stopped = stops;
    const float samples[4] = {0.0F, 0.0F, 0.0F, 0.0F};
    CHECK(deliver(samples, 2));
    CHECK(closes == closed && stops == stopped && streaming && airspy_source_running(s));
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    CHECK(airspy_source_fd_held() == kFd);
#endif
    std::vector<std::string> errors = errors_take();
    CHECK(errors.size() == 1U && errors[0].find("sample callback") != std::string::npos);
    /* The SDK answers busy: the source keeps the device and its descriptor. */
    close_busy = 1;
    airspy_source_close(s);
    close_busy = 0;
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    CHECK(airspy_source_fd_held() == kFd);
#endif
    errors = errors_take();
    CHECK(errors.size() == 1U && errors[0].find("busy") != std::string::npos);
    g_closing_source = nullptr;
    airspy_source_close(s);
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    CHECK(airspy_source_fd_held() == -1 && airspy_source_fd_retired() == -1);
#endif
    CHECK(errors_take().empty());
}

/* A wedge libairspy first meets inside its close: the close reports it and keeps the device; the adapter records it
 * once, after the healthy bias-tee write, and retires the connection before the held marker clears. */
void
test_close_reports_wedge() {
    airspy_source* s = open_started();
    wedge_at = WEDGE_CLOSE;
    airspy_source_close(s);
    CHECK(bias == 0);
    expect_one_wedge_line("it was closed");
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    CHECK(airspy_source_fd_held() == -1 && airspy_source_fd_retired() == kFd);
#endif
}

#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
/* libairspy kept a device a control wedged while it opened from the descriptor, leaving none: the open fails, with one
 * wedge line, and the connection is retired before the held marker clears. */
void
test_open_reports_wedge() {
    wedge_at = WEDGE_OPEN;
    wedged = false;
    failure = 0;
    CHECK(airspy_source_set_fd(kFd) == 0);
    dsd_airspy_config cfg;
    dsd_airspy_config_defaults(&cfg);
    (void)errors_take();
    CHECK(airspy_source_open(&cfg, discard, nullptr) == nullptr);
    expect_one_wedge_line("while it was opened");
    CHECK(airspy_source_fd_held() == -1 && airspy_source_fd_retired() == kFd);
    wedge_at = WEDGE_NONE;
}
#endif

/* A healthy close writes the bias tee off and retires nothing. */
void
test_healthy_close() {
    airspy_source* s = open_started();
    airspy_source_close(s);
    CHECK(bias == 0 && errors_take().empty());
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    CHECK(airspy_source_fd_held() == -1 && airspy_source_fd_retired() == -1);
#endif
}

#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
/* The retired connection is never opened again; a fresh publish, of the same number too, is. A wedge after the host
 * replaced the connection retires nothing: the published one is the host's new one. */
void
test_retired_connection() {
    airspy_source* s = open_started();
    CHECK(opened_fd == kFd && airspy_source_fd_held() == kFd);
    wedge_at = WEDGE_STOP;
    airspy_source_close(s);
    expect_one_wedge_line("stop");
    CHECK(airspy_source_fd_retired() == kFd);

    wedge_at = WEDGE_NONE;
    wedged = false;
    const int opened = fd_opens;
    dsd_airspy_config cfg;
    dsd_airspy_config_defaults(&cfg);
    dsd_input_failure_clear();
    CHECK(airspy_source_open(&cfg, discard, nullptr) == nullptr && fd_opens == opened);
    CHECK(airspy_source_fd_held() == -1 && airspy_source_last_open_error() != 0);
    dsd_input_failure failure_seen{};
    dsd_input_failure_get(&failure_seen);
    CHECK(failure_seen.kind == DSD_INPUT_FAILURE_DEVICE);
    const std::vector<std::string> errors = errors_take();
    CHECK(!errors.empty() && errors[0].find("is not opened again") != std::string::npos);

    CHECK(airspy_source_set_fd(kFd) == 0 && airspy_source_fd_retired() == -1);
    s = airspy_source_open(&cfg, discard, nullptr);
    CHECK(s != nullptr && fd_opens == opened + 1 && airspy_source_fd_held() == kFd);
    CHECK(airspy_source_start(s) == 0);
    CHECK(airspy_source_set_fd(kFd + 1) == 0);
    wedge_at = WEDGE_STOP;
    airspy_source_close(s);
    expect_one_wedge_line("stop");
    CHECK(airspy_source_fd_held() == -1 && airspy_source_fd_retired() == -1);
    CHECK(airspy_source_set_fd(-1) == 0 && airspy_source_fd_retired() == -1);
}

/* #963 contract: libusb wraps a usbfs descriptor in one context at a time, and never wraps a retired handle's
 * descriptor in another; dsd-neo guarantees it. Retired by a stop at the close, by the close itself or by an open that
 * wedged, the published descriptor is not wrapped again by the next two sessions' opens (a session configured from the
 * saved settings takes the same slot); only a fresh publish is. Every wrap is an airspy_open_fd() (fd_opens). */
void
test_retired_descriptor_is_never_wrapped_again() {
    const int retire_at[] = {WEDGE_STOP, WEDGE_CLOSE, WEDGE_OPEN};
    for (const int how : retire_at) {
        if (how == WEDGE_OPEN) {
            wedge_at = WEDGE_OPEN;
            wedged = false;
            failure = 0;
            CHECK(airspy_source_set_fd(kFd) == 0);
            dsd_airspy_config cfg;
            dsd_airspy_config_defaults(&cfg);
            CHECK(airspy_source_open(&cfg, discard, nullptr) == nullptr);
        } else {
            airspy_source* s = open_started();
            wedge_at = how;
            airspy_source_close(s);
        }
        (void)errors_take();
        CHECK(airspy_source_fd_retired() == kFd && airspy_source_fd_held() == -1);
        wedge_at = WEDGE_NONE;
        wedged = false;
        const int opened = fd_opens;
        dsd_airspy_config cfg;
        dsd_airspy_config_defaults(&cfg);
        for (int session = 0; session < 2; ++session) {
            CHECK(airspy_source_open(&cfg, discard, nullptr) == nullptr);
            CHECK(fd_opens == opened && airspy_source_fd_held() == -1);
        }
        (void)errors_take();
        CHECK(airspy_source_set_fd(kFd) == 0 && airspy_source_fd_retired() == -1);
        airspy_source* fresh = airspy_source_open(&cfg, discard, nullptr);
        CHECK(fresh != nullptr && fd_opens == opened + 1 && airspy_source_fd_held() == kFd);
        airspy_source_close(fresh);
        CHECK(airspy_source_fd_held() == -1 && airspy_source_fd_retired() == -1);
    }
    CHECK(airspy_source_set_fd(-1) == 0);
    (void)errors_take();
}
#endif

} // namespace

int
main() {
    dsd_neo_log_set_tap(capture_log, nullptr);
    test_stop_finds_a_wedge();
    test_close_finds_a_wedge();
    test_change_write_wedge();
    test_change_restart_wedge();
    test_controls_wedge();
    test_wedged_source_takes_no_control();
    test_monitor_poll_finds_a_wedge();
    test_close_reports_wedge();
    test_controls_cleanup_stop_finds_a_wedge();
    test_failed_start_reports_a_wedge();
    test_configure_wedge_reports_the_timeout();
    test_close_from_the_callback_is_refused();
    test_healthy_close();
#ifdef AIRSPY_SOURCE_TEST_OPEN_FD
    test_open_reports_wedge();
    test_retired_connection();
    test_retired_descriptor_is_never_wrapped_again();
#else
    CHECK(airspy_source_fd_retired() == -1);
#endif
    dsd_neo_log_set_tap(nullptr, nullptr);
    return 0;
}
