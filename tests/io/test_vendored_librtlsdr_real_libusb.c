// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * librtlsdr's bounded transfer drain and wedge handling (0004-librtlsdr-bound-the-transfer-drain.patch), the vendored
 * Android copy (VENDORED_LIBRTLSDR_REAL_LIBUSB) and the desktop series (DESKTOP_LIBRTLSDR_REAL_LIBUSB), built as a
 * library on the real libusb core with the vendored libusb's retirement patch, over the test backend
 * (usb_test_backend.c). The device's completions can be lost (usbfs drops a completion whose copy to user memory
 * faults), held or delayed: the reader must end within RTLSDR_DRAIN_TIMEOUT_MS of the stop with -ETIMEDOUT and run no
 * sample callback after it returns, a wedged device must see no further USB I/O, and close must keep it, while a
 * healthy device stops, restarts and closes as before, powered down.
 */

#include "usb_test_backend.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/timing.h>
#include <errno.h>
#include <libusb.h>
#include <pthread.h>
#include <rtl-sdr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#ifndef RTLSDR_HAS_WEDGE_QUERY
#error "rtl-sdr.h declares rtlsdr_is_wedged() with 0004-librtlsdr-bound-the-transfer-drain.patch"
#endif

enum {
    kDrainMs = RTLSDR_DRAIN_TIMEOUT_MS,
    kGraceMs = LIBUSB_SYNC_CONTROL_GRACE_MS,
    kCtrlTimeoutMs = 300, /* librtlsdr's CTRL_TIMEOUT */
    kBufNum = 8,
    kBufLen = 16384,
    kWaitMs = 5000,
    /* the power-down write rtlsdr_deinit_baseband() makes last: DEMOD_CTL in the system block */
    kDemodCtl = 0x3000,
    kSysBlockWrite = (2 << 8) | 0x10,
};

static int g_failures;

static void
expect(const char* name, int ok, const char* what) {
    if (!ok) {
        g_failures++;
        DSD_FPRINTF(stderr, "FAIL %s: %s\n", name, what);
    }
}

static long long
now_ms(void) {
    return (long long)dsd_time_monotonic_ms();
}

/* ---- the reader, on a thread of its own ---- */

struct reader {
    rtlsdr_dev_t* dev;
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int samples;
    int pause_at; /* the sample callback blocks at this count until released; 0: never */
    int paused;   /* it is blocked now */
    int release;  /* let it go */
    int returned; /* rtlsdr_read_async() has returned */
    int rc;
    long long returned_ms;
    int samples_at_return;
};

static void
on_samples(unsigned char* buf, uint32_t len, void* ctx) {
    (void)buf;
    (void)len;
    struct reader* r = ctx;
    pthread_mutex_lock(&r->mu);
    r->samples++;
    if (r->pause_at > 0 && r->samples == r->pause_at) {
        r->paused = 1;
        pthread_cond_broadcast(&r->cv);
        while (!r->release) {
            pthread_cond_wait(&r->cv, &r->mu);
        }
        r->paused = 0;
    }
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

static void*
reader_main(void* arg) {
    struct reader* r = arg;
    const int rc = rtlsdr_read_async(r->dev, on_samples, r, kBufNum, kBufLen);
    pthread_mutex_lock(&r->mu);
    r->rc = rc;
    r->returned = 1;
    r->returned_ms = now_ms();
    r->samples_at_return = r->samples;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    return NULL;
}

static void
reader_start(struct reader* r, rtlsdr_dev_t* dev) {
    DSD_MEMSET(r, 0, sizeof(*r));
    r->dev = dev;
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);
    if (pthread_create(&r->thread, NULL, reader_main, r) != 0) {
        abort();
    }
}

/* Waits for this many samples; 0 after kWaitMs. */
static int
reader_wait_samples(struct reader* r, int count) {
    const long long deadline = now_ms() + kWaitMs;
    pthread_mutex_lock(&r->mu);
    while (r->samples < count && !r->returned && now_ms() < deadline) {
        pthread_mutex_unlock(&r->mu);
        dsd_sleep_us(1000);
        pthread_mutex_lock(&r->mu);
    }
    const int ok = r->samples >= count;
    pthread_mutex_unlock(&r->mu);
    return ok;
}

static int
reader_returned(struct reader* r) {
    pthread_mutex_lock(&r->mu);
    const int returned = r->returned;
    pthread_mutex_unlock(&r->mu);
    return returned;
}

static int
reader_samples(struct reader* r) {
    pthread_mutex_lock(&r->mu);
    const int samples = r->samples;
    pthread_mutex_unlock(&r->mu);
    return samples;
}

/* Joins the reader; returns its result. */
static int
reader_join(struct reader* r) {
    (void)pthread_join(r->thread, NULL);
    return r->rc;
}

static void
reader_release(struct reader* r) {
    pthread_mutex_lock(&r->mu);
    r->release = 1;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

static void
reader_destroy(struct reader* r) {
    pthread_mutex_destroy(&r->mu);
    pthread_cond_destroy(&r->cv);
}

/* No sample callback once the reader has returned. */
static void
expect_no_late_samples(const char* name, struct reader* r) {
    dsd_sleep_us(100000);
    expect(name, reader_samples(r) == r->samples_at_return, "no sample callback after the reader returned");
}

/* ---- cases ---- */

static rtlsdr_dev_t*
open_case(const char* name) {
    tb_reset();
    rtlsdr_dev_t* dev = NULL;
    const int rc = rtlsdr_open(&dev, 0);
    if (rc != 0 || !dev) {
        DSD_FPRINTF(stderr, "%s: rtlsdr_open failed (%d)\n", name, rc);
        abort();
    }
    expect(name, !rtlsdr_is_wedged(dev), "a fresh device is not wedged");
    return dev;
}

/* A wedged device: no further USB I/O. Every control funnel fails at once, a reader refuses, a cancel finds nothing,
 * and close keeps the device (it returns -ETIMEDOUT, makes no backend call, and the pointer stays valid). */
static void
expect_wedged_and_kept(const char* name, rtlsdr_dev_t* dev) {
    expect(name, rtlsdr_is_wedged(dev) == 1, "the device is wedged");
    const struct tb_counts before = tb_get_counts();
    expect(name, rtlsdr_set_agc_mode(dev, 1) != 0, "a control fails");
    char manufact[256];
    char product[256];
    expect(name, rtlsdr_get_usb_strings(dev, manufact, product, NULL) != 0, "a string read fails");
    expect(name, rtlsdr_read_async(dev, on_samples, NULL, kBufNum, kBufLen) == -ETIMEDOUT, "a reader refuses");
    expect(name, rtlsdr_cancel_async(dev) == -2, "nothing to cancel");
    expect(name, rtlsdr_close(dev) == -ETIMEDOUT, "close keeps the device");
    expect(name, rtlsdr_is_wedged(dev) == 1, "still wedged after close");
    expect(name, rtlsdr_close(dev) == -ETIMEDOUT, "a repeated close keeps it too");
    const struct tb_counts after = tb_get_counts();
    expect(name, memcmp(&before, &after, sizeof(before)) == 0, "no backend operation once wedged");
}

/* A healthy stop, a restart after a configuration change, and close: rc 0 each time, the dongle powered down, the
 * interface released and the handle closed. */
static void
healthy_stop_restart_close(void) {
    const char* name = "healthy_stop_restart_close";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    for (int run = 0; run < 2; ++run) {
        reader_start(&r, dev);
        expect(name, reader_wait_samples(&r, 50), "samples");
        expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
        expect(name, reader_join(&r) == 0, "the reader returns 0");
        expect_no_late_samples(name, &r);
        reader_destroy(&r);
        /* stop, configure, start */
        expect(name, rtlsdr_set_agc_mode(dev, run) == 0, "a control between stop and start");
    }
    const int power_downs = tb_control_count(0, kDemodCtl, kSysBlockWrite, 0);
    expect(name, rtlsdr_close(dev) == 0, "close");
    const struct tb_counts counts = tb_get_counts();
    expect(name, tb_control_count(0, kDemodCtl, kSysBlockWrite, 0) == power_downs + 1, "powered down at close");
    expect(name, counts.releases == 1 && counts.closes == 1, "interface released and handle closed");
}

/* A stop, and one cancelled transfer never comes back: the reader returns -ETIMEDOUT about RTLSDR_DRAIN_TIMEOUT_MS
 * after the stop, with no sample callback after, and the device is kept. */
static void
lost_bulk_completion_on_stop(void) {
    const char* name = "lost_bulk_completion_on_stop";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev);
    expect(name, reader_wait_samples(&r, 50), "samples");
    tb_lose_next_bulk_cancels(1);
    const long long stop = now_ms();
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
    expect(name, reader_join(&r) == -ETIMEDOUT, "the reader returns -ETIMEDOUT");
    const long long took = r.returned_ms - stop;
    expect(name, took >= kDrainMs - 50 && took < kDrainMs + 1500, "the drain ended at its deadline");
    expect_no_late_samples(name, &r);
    expect(name, tb_get_counts().lost == 1, "one completion lost");
    reader_destroy(&r);
    expect_wedged_and_kept(name, dev);
}

/* A reap fails while streaming (usbfs consumed a completion and could not copy it out): the stream ends with the event
 * error, and the transfer it consumed never comes back, so the drain gives up and the wedge takes precedence. */
static void
failed_reap_while_streaming(void) {
    const char* name = "failed_reap_while_streaming";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev);
    expect(name, reader_wait_samples(&r, 50), "samples");
    tb_fail_next_bulk_reap();
    const long long deadline = now_ms() + kWaitMs;
    while (!reader_returned(&r) && now_ms() < deadline) {
        dsd_sleep_us(1000);
    }
    expect(name, reader_join(&r) == -ETIMEDOUT, "the reader returns -ETIMEDOUT by itself");
    expect(name, tb_get_counts().failed_reap == 1, "one reap failed");
    expect_no_late_samples(name, &r);
    reader_destroy(&r);
    expect_wedged_and_kept(name, dev);
}

struct control_call {
    rtlsdr_dev_t* dev;
    int rc;
    long long took_ms;
};

static void*
agc_main(void* arg) {
    struct control_call* call = arg;
    const long long start = now_ms();
    call->rc = rtlsdr_set_agc_mode(call->dev, 1);
    call->took_ms = now_ms() - start;
    return NULL;
}

static void
start_control(pthread_t* thread, struct control_call* call, rtlsdr_dev_t* dev) {
    call->dev = dev;
    call->rc = 0;
    call->took_ms = 0;
    tb_control_rule(0, -1, 0x10 | 0, 0, TB_LOSE, 0); /* a demodulator write, page 0 */
    if (pthread_create(thread, NULL, agc_main, call) != 0) {
        abort();
    }
    while (!tb_control_rule_matched()) {
        dsd_sleep_us(500);
    }
}

/* A control transfer's completion is lost while a stop runs on another thread, and the cancelled bulk transfers are
 * slow to come back: the control fails at its timeout plus the grace and retires the handle, and the reader's drain
 * then ends at once with -ETIMEDOUT. */
static void
lost_control_during_stop(void) {
    const char* name = "lost_control_during_stop";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev);
    expect(name, reader_wait_samples(&r, 50), "samples");
    pthread_t controller;
    struct control_call call;
    start_control(&controller, &call, dev);
    tb_hold_next_bulk_cancels(kBufNum);
    const long long stop = now_ms();
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
    (void)pthread_join(controller, NULL);
    expect(name, call.rc != 0, "the control fails");
    expect(name, call.took_ms >= kCtrlTimeoutMs + kGraceMs - 50, "at its timeout plus the grace");
    expect(name, reader_join(&r) == -ETIMEDOUT, "the reader returns -ETIMEDOUT");
    expect(name, r.returned_ms - stop < kDrainMs - 200, "the retired handle ended the drain before its deadline");
    expect_no_late_samples(name, &r);
    reader_destroy(&r);
    expect_wedged_and_kept(name, dev);
    tb_release_held();
}

/* A control transfer's completion is lost while streaming, with no stop: once libusb retires the handle no bulk
 * completion comes back, and the reader must leave its loop by itself rather than poll forever. */
static void
lost_control_while_streaming(void) {
    const char* name = "lost_control_while_streaming";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev);
    expect(name, reader_wait_samples(&r, 50), "samples");
    pthread_t controller;
    struct control_call call;
    start_control(&controller, &call, dev);
    (void)pthread_join(controller, NULL);
    const long long retired = now_ms();
    expect(name, call.rc != 0, "the control fails");
    const long long deadline = retired + 3000;
    while (!reader_returned(&r) && now_ms() < deadline) {
        dsd_sleep_us(1000);
    }
    expect(name, reader_join(&r) == -ETIMEDOUT, "the reader returns -ETIMEDOUT by itself");
    expect(name, r.returned_ms - retired < 1500, "soon after the handle retired");
    expect_no_late_samples(name, &r);
    reader_destroy(&r);
    expect_wedged_and_kept(name, dev);
}

/* A healthy stream and stop, then the power-down write's completion is lost at close: close meets the wedge there and
 * keeps the device, without releasing the interface or closing the handle. */
static void
lost_power_down_at_close(void) {
    const char* name = "lost_power_down_at_close";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev);
    expect(name, reader_wait_samples(&r, 50), "samples");
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
    expect(name, reader_join(&r) == 0, "a healthy stop");
    reader_destroy(&r);
    tb_control_rule(0, kDemodCtl, kSysBlockWrite, 0, TB_LOSE, 0);
    const long long start = now_ms();
    expect(name, rtlsdr_close(dev) == -ETIMEDOUT, "close keeps the device");
    expect(name, now_ms() - start >= kCtrlTimeoutMs + kGraceMs - 50, "after the power-down write's deadline");
    const struct tb_counts counts = tb_get_counts();
    expect(name, counts.releases == 0 && counts.closes == 0, "no interface release, no handle close");
    expect_wedged_and_kept(name, dev);
}

/* A control of the open is lost: the dummy write (the first control), or a tuner probe read later on. The open waits
 * out that control's deadline and makes no device reset or further USB I/O. With the Android series it reports the
 * wedge (-ETIMEDOUT, *dev untouched) and keeps the device; the desktop series returns the device, wedged. */
static void
lost_control_at_open(int later_control) {
    const char* name = later_control ? "lost_control_at_open (tuner probe)" : "lost_control_at_open (dummy write)";
    tb_reset();
    if (later_control) {
        tb_control_rule(0, -1, 6 << 8, 1, TB_LOSE, 0); /* the first I2C read */
    } else {
        tb_control_rule(-1, -1, -1, -1, TB_LOSE, 0);
    }
    rtlsdr_dev_t* dev = NULL;
    const long long start = now_ms();
    const int rc = rtlsdr_open(&dev, 0);
    expect(name, now_ms() - start >= kCtrlTimeoutMs + kGraceMs - 50, "after the lost control's deadline");
    expect(name, tb_control_rule_matched(), "the control was lost");
    const struct tb_counts counts = tb_get_counts();
    expect(name, counts.resets == 0, "no device reset");
    expect(name, counts.releases == 0 && counts.closes == 0, "no interface release, no handle close");
    const int controls = counts.control_submits;
    if (!later_control) {
        expect(name, controls == 1, "no control after the lost one");
    }
#ifdef RTLSDR_OPEN_REPORTS_WEDGE
    expect(name, rc == -ETIMEDOUT, "the open reports the wedge");
    expect(name, dev == NULL, "no device returned");
#else
    expect(name, rc == 0 && dev, "the open returns the device");
    if (dev) {
        expect_wedged_and_kept(name, dev);
    }
#endif
    expect(name, tb_get_counts().control_submits == controls, "no USB I/O after the open");
}

#ifdef RTLSDR_OPEN_REPORTS_WEDGE
/* The Android open path, from a descriptor: a lost dummy write is reported the same way. Last in the run, since
 * rtlsdr_open_fd() turns device discovery off for every later context. */
static void
lost_control_at_open_fd(void) {
    const char* name = "lost_control_at_open_fd";
    tb_reset();
    const intptr_t file = tb_open_file(TB_RTL2832U);
    tb_control_rule(-1, -1, -1, -1, TB_LOSE, 0);
    rtlsdr_dev_t* dev = NULL;
    expect(name, rtlsdr_open_fd(&dev, (int)file) == -ETIMEDOUT, "the open reports the wedge");
    expect(name, dev == NULL, "no device returned");
    const struct tb_counts counts = tb_get_counts();
    expect(name, counts.control_submits == 1 && counts.resets == 0, "no USB I/O after the lost control");
    expect(name, counts.releases == 0 && counts.closes == 0, "no interface release, no handle close");

    /* A healthy open from a descriptor still works. */
    tb_reset();
    dev = NULL;
    expect(name, rtlsdr_open_fd(&dev, (int)tb_open_file(TB_RTL2832U)) == 0 && dev, "a healthy open");
    if (dev) {
        expect(name, rtlsdr_close(dev) == 0, "close");
    }
}
#endif

static void*
close_main(void* arg) {
    struct control_call* call = arg;
    call->rc = rtlsdr_close(call->dev);
    call->took_ms = now_ms();
    return NULL;
}

/* A resubmission is refused NO_DEVICE (an unplug), and close comes from another thread while the reader still drains
 * transfers that are slow to come back: close must wait for the reader to finish with the device before freeing it. */
static void
close_during_no_device_resubmit(void) {
    const char* name = "close_during_no_device_resubmit";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev);
    expect(name, reader_wait_samples(&r, 50), "samples");
    tb_hold_next_bulk_cancels(kBufNum);
    tb_refuse_bulk_submits_after(1, LIBUSB_ERROR_NO_DEVICE);
    const long long deadline = now_ms() + kWaitMs;
    while (tb_refused_bulk_submits() == 0 && now_ms() < deadline) {
        dsd_sleep_us(500);
    }
    dsd_sleep_us(20000);
    const int power_downs = tb_control_count(0, kDemodCtl, kSysBlockWrite, 0);
    pthread_t closer;
    struct control_call call = {dev, 1, 0};
    if (pthread_create(&closer, NULL, close_main, &call) != 0) {
        abort();
    }
    dsd_sleep_us(100000);
    expect(name, !reader_returned(&r), "the reader still drains");
    tb_release_held();
    (void)pthread_join(closer, NULL);
    expect(name, reader_join(&r) == -1, "the reader reports the lost device");
    expect(name, call.rc == 0, "close");
    expect(name, call.took_ms >= r.returned_ms, "close returned after the reader");
    expect(name, tb_control_count(0, kDemodCtl, kSysBlockWrite, 0) == power_downs, "no power-down on a lost device");
    reader_destroy(&r);
}

/* The last sample callback is still running in the application when close comes after a stop: close must wait for it,
 * and free nothing before it returns. */
static void
callback_paused_across_close(void) {
    const char* name = "callback_paused_across_close";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev);
    pthread_mutex_lock(&r.mu);
    r.pause_at = 30;
    while (!r.paused && !r.returned) {
        pthread_cond_wait(&r.cv, &r.mu);
    }
    pthread_mutex_unlock(&r.mu);
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel while the callback runs");
    pthread_t closer;
    struct control_call call = {dev, 1, 0};
    if (pthread_create(&closer, NULL, close_main, &call) != 0) {
        abort();
    }
    dsd_sleep_us(150000);
    expect(name, !reader_returned(&r), "the reader waits for the callback");
    const long long released = now_ms();
    reader_release(&r);
    (void)pthread_join(closer, NULL);
    expect(name, reader_join(&r) == 0, "a healthy stop");
    expect(name, call.rc == 0, "close");
    expect(name, call.took_ms >= released, "close returned after the callback");
    reader_destroy(&r);
}

/* A cancelled transfer comes back only after the drain gave up, and through another context that wraps the same
 * descriptor (an in-session recovery): its callback finds the device wedged and kept, delivers nothing and returns. */
static void
late_completion_through_other_context(void) {
    const char* name = "late_completion_through_other_context";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev);
    expect(name, reader_wait_samples(&r, 50), "samples");
    tb_hold_next_bulk_cancels(1);
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
    expect(name, reader_join(&r) == -ETIMEDOUT, "the reader returns -ETIMEDOUT");
    const int samples = reader_samples(&r);

    libusb_context* ctx2 = NULL;
    libusb_device_handle* handle2 = NULL;
    expect(name, libusb_init(&ctx2) == 0, "second context");
    expect(name, libusb_wrap_sys_device(ctx2, tb_last_file(TB_RTL2832U), &handle2) == 0, "wrap the descriptor");
    const int reaped = tb_get_counts().reaped;
    tb_release_held();
    for (int i = 0; i < 10; ++i) {
        struct timeval tv = {0, 20000};
        (void)libusb_handle_events_timeout_completed(ctx2, &tv, NULL);
    }
    expect(name, tb_get_counts().reaped == reaped + 1, "the second context reaped the late completion");
    expect(name, reader_samples(&r) == samples, "the late callback delivered nothing");
    libusb_close(handle2);
    libusb_exit(ctx2);
    reader_destroy(&r);
    expect_wedged_and_kept(name, dev);
}

/* Device strings by index and by serial, through a handle of their own, and the open receiver's own strings. */
static void
device_strings(void) {
    const char* name = "device_strings";
    tb_reset();
    char manufact[256];
    char product[256];
    char serial[256];
    expect(name, rtlsdr_get_device_count() == 1, "one RTL2832U");
    expect(name, rtlsdr_get_device_usb_strings(0, manufact, product, serial) == 0, "strings by index");
    expect(name,
           strcmp(manufact, "Realtek") == 0 && strcmp(product, "RTL2838UHIDIR") == 0 && strcmp(serial, "00000001") == 0,
           "the device's strings");
    expect(name, rtlsdr_get_index_by_serial("00000001") == 0, "index by serial");
    rtlsdr_dev_t* dev = open_case(name);
    expect(name, rtlsdr_get_usb_strings(dev, manufact, product, serial) == 0, "the open receiver's strings");
    expect(name, strcmp(serial, "00000001") == 0, "its serial");
    expect(name, rtlsdr_close(dev) == 0, "close");
}

int
main(void) {
    tb_start();
    device_strings();
    healthy_stop_restart_close();
    lost_bulk_completion_on_stop();
    failed_reap_while_streaming();
    lost_control_during_stop();
    lost_control_while_streaming();
    lost_power_down_at_close();
    lost_control_at_open(0);
    lost_control_at_open(1);
    close_during_no_device_resubmit();
    callback_paused_across_close();
    late_completion_through_other_context();
#ifdef RTLSDR_OPEN_REPORTS_WEDGE
    lost_control_at_open_fd();
#endif
    tb_stop();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d expectation(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
