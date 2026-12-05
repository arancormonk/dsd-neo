// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * librtlsdr's bounded transfer drain and wedge handling (0004-librtlsdr-bound-the-transfer-drain.patch), the vendored
 * Android copy (VENDORED_LIBRTLSDR_REAL_LIBUSB) and the desktop series (DESKTOP_LIBRTLSDR_REAL_LIBUSB), built as a
 * library on the real libusb core with the vendored libusb's retirement patch, over the test backend
 * (usb_test_backend.c). The device's completions can be lost (usbfs drops a completion whose copy to user memory
 * faults), held or delayed: once RTLSDR_DRAIN_TIMEOUT_MS (and a late window) have passed from the reader's first
 * cancellation after the stop (in the vendored copy, after the finish period described below), or at once when a
 * control retired the handle, the reader must give up with -ETIMEDOUT and run no sample callback after it returns; this
 * bounds the drain, not when the reader returns. A wedged device must see no further USB I/O, every control must report
 * the wedge (also one that met it), and close must keep it, while a healthy device stops at once (also from a signal
 * handler), restarts and closes as before, powered down. The vendored copy
 * (0006-librtlsdr-let-a-stopped-stream-finish.patch, DSD_TEST_RTLSDR_STOP_FINISHES) first lets the transfers of a
 * stopped stream finish for up to RTLSDR_FINISH_MS and cancels only what is left, so a healthy stop cancels nothing;
 * the rules of that wait are VENDORED_LIBRTLSDR_TRANSFERS', and the cases here take it end to end through the libusb
 * core.
 *
 * The close's power-down (0008-librtlsdr-repeat-a-refused-tuner-power-down.patch) and the R82xx driver's register
 * cache (0007-librtlsdr-record-an-r82xx-register-once-written.patch), both in the vendored copy and the desktop
 * series, run against a modelled RTL2832U with an R820T behind its I2C repeater (chip_control()): the device is opened
 * and tuned through the public API, the model refuses or cuts short the control transfers a case scripts, and what
 * reached the modelled tuner is the result. Those cases start no stream and no reader thread.
 */

#include "test_env.h"
#include "test_support.h"
#include "usb_test_backend.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <errno.h>
#include <libusb.h>
#include <pthread.h>
#include <rtl-sdr.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#if defined(DSD_TEST_STOCK_LIBUSB) && defined(LIBUSB_HAS_RETIRE_DEVICE_HANDLE)
#error "the _STOCK build must see libusb.h through tests/io/stock_libusb, without the retirement extension"
#endif

#ifndef RTLSDR_HAS_WEDGE_QUERY
#error "rtl-sdr.h declares rtlsdr_is_wedged() with 0004-librtlsdr-bound-the-transfer-drain.patch"
#endif

enum {
    kDrainMs = RTLSDR_DRAIN_TIMEOUT_MS,
    kLateMs = RTLSDR_DRAIN_LATE_MS, /* the late window past the drain's deadline */
    kGraceMs = LIBUSB_SYNC_CONTROL_GRACE_MS,
    kCtrlTimeoutMs = 300, /* librtlsdr's CTRL_TIMEOUT */
    kBufNum = 8,
    kBufLen = 16384,
    kWaitMs = 5000,
    /* the power-down write rtlsdr_deinit_baseband() makes last: DEMOD_CTL in the system block */
    kDemodCtl = 0x3000,
    kSysBlockWrite = (2 << 8) | 0x10,
    /* rtlsdr_reset_buffer()'s writes: USB_EPA_CTL in the USB block; the bias tee's first write: GPD */
    kUsbEpaCtl = 0x2148,
    kUsbBlockWrite = (1 << 8) | 0x10,
    kGpd = 0x3004,
    /* a healthy stop drains in milliseconds; well under the drain timeout and the reader's 1 s poll */
    kHealthyStopMs = 250,
};

/* How long a stopped stream may take to finish before the reader cancels what is left: RTLSDR_FINISH_MS in the vendored
 * copy, nothing in the desktop series, which cancels at once. */
#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
enum { kFinishMs = RTLSDR_FINISH_MS };
#else
enum { kFinishMs = 0 };
#endif

/* The vendored Android libusb, which retires a handle whose control never came back; the _STOCK build sees a desktop
 * release's libusb header without that extension. */
#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
static const int kRetiringLibusb = 1;
#else
static const int kRetiringLibusb = 0;
#endif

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
    return (long long)dsd_realtime_mono_ms();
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
    uint32_t buf_len;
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
    const int rc = rtlsdr_read_async(r->dev, on_samples, r, kBufNum, r->buf_len);
    pthread_mutex_lock(&r->mu);
    r->rc = rc;
    r->returned = 1;
    r->returned_ms = now_ms();
    r->samples_at_return = r->samples;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    return NULL;
}

/* Starts the reader with buffers of buf_len bytes; with pause_at > 0 the sample callback blocks at that count. Both are
 * set before the reader runs. */
static void
reader_start_with(struct reader* r, rtlsdr_dev_t* dev, int pause_at, uint32_t buf_len) {
    DSD_MEMSET(r, 0, sizeof(*r));
    r->dev = dev;
    r->pause_at = pause_at;
    r->buf_len = buf_len;
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);
    if (pthread_create(&r->thread, NULL, reader_main, r) != 0) {
        abort();
    }
}

static void
reader_start(struct reader* r, rtlsdr_dev_t* dev, int pause_at) {
    reader_start_with(r, dev, pause_at, kBufLen);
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

/* When the first bulk cancellation since the last tb_clear_bulk_ops() reached the backend (dsd_realtime_mono_ms()), or
 * -1 when none did. */
static long long
first_bulk_cancel_ms(void) {
    static struct tb_bulk_op ops[TB_MAX_BULK_OPS];
    const int count = tb_get_bulk_ops(ops, TB_MAX_BULK_OPS);
    for (int i = 0; i < count && i < TB_MAX_BULK_OPS; ++i) {
        if (ops[i].kind == TB_OP_CANCEL) {
            return ops[i].at_ms;
        }
    }
    return -1;
}

/* What the library printed on stderr during a stop or a close; echoed to the real stderr once collected. */
struct stop_log {
    dsd_test_capture_stderr cap;
    int capturing;
    char text[8192];
};

static void
stop_log_begin(const char* name, struct stop_log* log) {
    log->text[0] = '\0';
    log->capturing = dsd_test_capture_stderr_begin(&log->cap, "dsd-rtlsdr-stop") == 0;
    expect(name, log->capturing, "stderr captured");
}

static void
stop_log_end(struct stop_log* log) {
    if (!log->capturing) {
        return;
    }
    (void)dsd_test_capture_stderr_end(&log->cap);
    (void)dsd_test_capture_stderr_read(&log->cap, log->text, sizeof(log->text));
    log->capturing = 0;
    DSD_FPRINTF(stderr, "%s", log->text);
}

#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
/* What the backend saw of a stop: */
struct bulk_ops {
    int reaps;
    int cancels;
    int reaps_before_cancel; /* reaps before the first cancellation */
};

/* The bulk reaps and cancellations since the last tb_clear_bulk_ops(). */
static struct bulk_ops
bulk_ops(void) {
    static struct tb_bulk_op ops[TB_MAX_BULK_OPS];
    struct bulk_ops sum;
    DSD_MEMSET(&sum, 0, sizeof(sum));
    const int count = tb_get_bulk_ops(ops, TB_MAX_BULK_OPS);
    for (int i = 0; i < count && i < TB_MAX_BULK_OPS; ++i) {
        if (ops[i].kind == TB_OP_REAP) {
            sum.reaps++;
            sum.reaps_before_cancel += sum.cancels == 0;
        } else {
            sum.cancels++;
        }
    }
    return sum;
}

static int
take_text(const char** p, const char* text) {
    const size_t len = strlen(text);
    if (strncmp(*p, text, len) != 0) {
        return 0;
    }
    *p += len;
    return 1;
}

static int
take_number(const char** p, long* value) {
    char* end = NULL;
    *value = strtol(*p, &end, 10);
    if (end == *p) {
        return 0;
    }
    *p = end;
    return 1;
}

/* The reader's line for a wait that ended with transfers still out, "rtlsdr: N of M transfers not back after T ms
 * (<why>); cancelling them", with this why: 1 and its numbers when the log holds one. */
static int
finish_line(const struct stop_log* log, const char* why, long* n, long* m, long* t) {
    for (const char* line = strstr(log->text, "rtlsdr: "); line; line = strstr(line + 1, "rtlsdr: ")) {
        const char* p = line;
        if (take_text(&p, "rtlsdr: ") && take_number(&p, n) && take_text(&p, " of ") && take_number(&p, m)
            && take_text(&p, " transfers not back after ") && take_number(&p, t) && take_text(&p, " ms (")
            && take_text(&p, why) && take_text(&p, "); cancelling them\n")) {
            return 1;
        }
    }
    return 0;
}

/* How many lines of the wait's the log holds, whatever their reason. */
static int
finish_line_count(const struct stop_log* log) {
    int count = 0;
    for (const char* p = strstr(log->text, "transfers not back after"); p;
         p = strstr(p + 1, "transfers not back after")) {
        count++;
    }
    return count;
}

static int
any_finish_line(const struct stop_log* log) {
    return finish_line_count(log) > 0;
}
#endif

/* ---- cases ---- */

/* The device stops streaming and every transfer is out (each comes back only through its cancellation), so a rule for
 * the next cancellations meets transfers however the threads were scheduled. Returns once the backend has every one of
 * them waiting. */
static void
transfers_out(const char* name) {
    tb_set_bulk_streaming(0);
    const long long deadline = now_ms() + kWaitMs;
    while (tb_bulk_waiting() < kBufNum && now_ms() < deadline) {
        dsd_sleep_us(500);
    }
    expect(name, tb_bulk_waiting() == kBufNum, "every transfer out");
}

#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
/* Stops the stream while the reader is held in the sample callback of a transfer that completed, with the seven
 * others out, and keeps the event pass that runs that callback from reaping anything more: whatever the case completes
 * or arms before reader_release() goes to the reader's next pass, the first poll of its wait, however the threads are
 * scheduled. The bulk operations count from that completion on. */
static void
stop_in_callback(const char* name, rtlsdr_dev_t* dev, struct reader* r) {
    transfers_out(name);
    tb_clear_bulk_ops();
    pthread_mutex_lock(&r->mu);
    r->pause_at = r->samples + 1;
    const int pause_at = r->pause_at;
    pthread_mutex_unlock(&r->mu);
    /* A set-up that cannot hold the reader fails the case here instead of waiting for ever. */
    if (!tb_complete_one_bulk()) {
        DSD_FPRINTF(stderr, "FAIL %s: no transfer out to complete\n", name);
        abort();
    }
    if (!reader_wait_samples(r, pause_at)) {
        DSD_FPRINTF(stderr, "FAIL %s: the completion never reached the sample callback\n", name);
        abort();
    }
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel while the callback runs");
    expect(name, tb_stop_reaping_this_pass() == 1, "the pass that runs the callback reaps nothing more");
}
#endif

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
    /* the wedge first, before a same-value or invalid-argument return */
    expect(name, rtlsdr_set_freq_correction(dev, rtlsdr_get_freq_correction(dev)) == -ETIMEDOUT,
           "a correction to the same value reports the wedge");
    expect(name, rtlsdr_set_sample_rate(dev, 1) == -ETIMEDOUT, "an invalid rate reports the wedge");
    expect(name, rtlsdr_set_xtal_freq(dev, 1, 0) == -ETIMEDOUT, "an invalid crystal reports the wedge");
    uint8_t probe[4] = {0};
    expect(name, rtlsdr_read_eeprom(dev, probe, 255, sizeof(probe)) == -ETIMEDOUT,
           "an EEPROM read out of range reports the wedge");
    expect(name, rtlsdr_write_eeprom(dev, probe, 255, sizeof(probe)) == -ETIMEDOUT,
           "an EEPROM write out of range reports the wedge");
    /* every control that does USB I/O reports the wedge */
    expect(name, rtlsdr_set_agc_mode(dev, 1) == -ETIMEDOUT, "agc mode reports the wedge");
    expect(name, rtlsdr_set_testmode(dev, 1) == -ETIMEDOUT, "test mode reports the wedge");
    expect(name, rtlsdr_reset_buffer(dev) == -ETIMEDOUT, "a FIFO reset reports the wedge");
    expect(name, rtlsdr_set_bias_tee(dev, 1) == -ETIMEDOUT, "the bias tee reports the wedge");
    expect(name, rtlsdr_set_bias_tee_gpio(dev, 5, 0) == -ETIMEDOUT, "a bias tee GPIO reports the wedge");
    expect(name, rtlsdr_set_center_freq(dev, 100000000u) == -ETIMEDOUT, "a retune reports the wedge");
    expect(name, rtlsdr_set_sample_rate(dev, 2400000u) == -ETIMEDOUT, "a rate change reports the wedge");
    expect(name, rtlsdr_set_tuner_gain_mode(dev, 1) == -ETIMEDOUT, "a gain mode reports the wedge");
    expect(name, rtlsdr_set_tuner_gain(dev, 100) == -ETIMEDOUT, "a gain reports the wedge");
    expect(name, rtlsdr_set_tuner_if_gain(dev, 1, 10) == -ETIMEDOUT, "an IF gain reports the wedge");
    expect(name, rtlsdr_set_tuner_bandwidth(dev, 1000000u) == -ETIMEDOUT, "a bandwidth reports the wedge");
    expect(name, rtlsdr_set_direct_sampling(dev, 0) == -ETIMEDOUT, "direct sampling reports the wedge");
    expect(name, rtlsdr_set_freq_correction(dev, 7) == -ETIMEDOUT, "a correction reports the wedge");
    expect(name, rtlsdr_set_xtal_freq(dev, 28800000u, 28000000u) == -ETIMEDOUT, "a crystal change reports the wedge");
    uint8_t eeprom[4] = {0};
    expect(name, rtlsdr_read_eeprom(dev, eeprom, 0, sizeof(eeprom)) == -ETIMEDOUT, "an EEPROM read reports the wedge");
    expect(name, rtlsdr_write_eeprom(dev, eeprom, 0, sizeof(eeprom)) == -ETIMEDOUT,
           "an EEPROM write reports the wedge");
    char manufact[256];
    char product[256];
    expect(name, rtlsdr_get_usb_strings(dev, manufact, product, NULL) == -ETIMEDOUT, "a string read reports the wedge");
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
        reader_start(&r, dev, 0);
        expect(name, reader_wait_samples(&r, 50), "samples");
        const long long stop = now_ms();
        expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
        expect(name, reader_join(&r) == 0, "the reader returns 0");
        expect(name, r.returned_ms - stop < kHealthyStopMs, "a healthy stop returns at once");
        expect_no_late_samples(name, &r);
        reader_destroy(&r);
        /* stop, configure, start */
        expect(name, rtlsdr_set_agc_mode(dev, run) == 0, "a control between stop and start");
        expect(name, rtlsdr_reset_buffer(dev) == 0, "a FIFO reset between stop and start");
        expect(name, rtlsdr_set_bias_tee(dev, run) == 0, "the bias tee between stop and start");
    }
    const int power_downs = tb_control_count(0, kDemodCtl, kSysBlockWrite, 0);
    expect(name, rtlsdr_close(dev) == 0, "close");
    const struct tb_counts counts = tb_get_counts();
    expect(name, tb_control_count(0, kDemodCtl, kSysBlockWrite, 0) == power_downs + 1, "powered down at close");
    expect(name, counts.releases == 1 && counts.closes == 1, "interface released and handle closed");
}

/* A stop, and one cancelled transfer never comes back: the reader returns -ETIMEDOUT about RTLSDR_DRAIN_TIMEOUT_MS
 * after its first cancellation (in the vendored copy that follows the period its transfers had to finish), with no
 * sample callback after, and the device is kept. */
static void
lost_bulk_completion_on_stop(void) {
    const char* name = "lost_bulk_completion_on_stop";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    transfers_out(name);
    tb_lose_next_bulk_cancels(1);
    const long long stop = now_ms();
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
    expect(name, reader_join(&r) == -ETIMEDOUT, "the reader returns -ETIMEDOUT");
    const long long took = r.returned_ms - stop;
    expect(name, took >= kFinishMs + kDrainMs - 50 && took < kFinishMs + kDrainMs + 1500,
           "the drain ended at its deadline");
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
    /* A cancelled run first, long enough ago that its stop's moment would leave the next drain no time at all if it
     * were still about: the next run's drain must count from its own end. */
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 20), "samples");
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
    expect(name, reader_join(&r) == 0, "a healthy stop");
    reader_destroy(&r);
    dsd_sleep_us((uint64_t)(kDrainMs + 200) * 1000U);

    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    tb_fail_next_bulk_reap();
    const long long failed = now_ms();
    const long long deadline = now_ms() + kWaitMs;
    while (!reader_returned(&r) && now_ms() < deadline) {
        dsd_sleep_us(1000);
    }
    expect(name, reader_join(&r) == -ETIMEDOUT, "the reader returns -ETIMEDOUT by itself");
    expect(name, r.returned_ms - failed >= kDrainMs - 100, "its drain counted from its own end");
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

/* Starts the control whose completion is lost, and returns whether its request reached the device within kWaitMs: a
 * control the library refused (a device already wedged) never does, and the case then fails instead of waiting. */
static int
start_control(pthread_t* thread, struct control_call* call, rtlsdr_dev_t* dev) {
    call->dev = dev;
    call->rc = 0;
    call->took_ms = 0;
    tb_control_rule(0, -1, 0x10 | 0, 0, TB_LOSE, 0); /* a demodulator write, page 0 */
    if (pthread_create(thread, NULL, agc_main, call) != 0) {
        abort();
    }
    const long long deadline = now_ms() + kWaitMs;
    while (!tb_control_rule_matched() && now_ms() < deadline) {
        dsd_sleep_us(500);
    }
    return tb_control_rule_matched();
}

/* A control transfer's completion is lost while a stop's drain runs on another thread, and the cancelled bulk
 * transfers are slow to come back: the control fails at its timeout plus the grace and retires the handle, and the
 * drain then ends at once with -ETIMEDOUT. The device sends nothing after the stop, so its transfers are still out
 * when the reader comes to cancel them (after the period they had to finish, in the vendored copy); the control starts
 * only once the drain has cancelled all of them, and the drain is timed from its first cancellation as the backend
 * saw it. The limit: the drain's deadline runs meanwhile, so a test thread held for more than about its 1.5 s before
 * the control is submitted fails the case (the control never reaches the device) rather than passing it. */
static void
lost_control_during_stop(void) {
    const char* name = "lost_control_during_stop";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    transfers_out(name);
    tb_clear_bulk_ops();
    tb_hold_next_bulk_cancels(kBufNum);
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
    const long long deadline = now_ms() + kWaitMs;
    while (tb_held_count() < kBufNum && now_ms() < deadline) {
        dsd_sleep_us(500);
    }
    expect(name, tb_held_count() == kBufNum, "the drain cancelled every transfer before the control started");
    pthread_t controller;
    struct control_call call;
    expect(name, start_control(&controller, &call, dev), "the control reached the device");
    (void)pthread_join(controller, NULL);
    expect(name, call.rc != 0, "the control fails");
    expect(name, call.took_ms >= kCtrlTimeoutMs + kGraceMs - 50, "at its timeout plus the grace");
    expect(name, reader_join(&r) == -ETIMEDOUT, "the reader returns -ETIMEDOUT");
    const long long first_cancel = first_bulk_cancel_ms();
    expect(name, first_cancel >= 0, "the drain's first cancellation recorded");
    expect(name, r.returned_ms - first_cancel < kDrainMs,
           "the retired handle ended the drain before its deadline, counted from its first cancellation");
    expect_no_late_samples(name, &r);
    reader_destroy(&r);
    expect_wedged_and_kept(name, dev);
    tb_release_held();
}

static void
lost_control_while_streaming(void) {
    const char* name = "lost_control_while_streaming";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    pthread_t controller;
    struct control_call call;
    expect(name, start_control(&controller, &call, dev), "the control reached the device");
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
    reader_start(&r, dev, 0);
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

struct close_call {
    rtlsdr_dev_t* dev;
    int rc;
    int done;
    long long done_ms;
    pthread_mutex_t mu;
};

static void*
close_main(void* arg) {
    struct close_call* call = arg;
    const int rc = rtlsdr_close(call->dev);
    pthread_mutex_lock(&call->mu);
    call->rc = rc;
    call->done = 1;
    call->done_ms = now_ms();
    pthread_mutex_unlock(&call->mu);
    return NULL;
}

static int
close_done(struct close_call* call) {
    pthread_mutex_lock(&call->mu);
    const int done = call->done;
    pthread_mutex_unlock(&call->mu);
    return done;
}

/* A resubmission is refused NO_DEVICE (an unplug), and close comes from another thread while the reader still drains
 * transfers that are slow to come back: close must wait for the reader to finish with the device before freeing it. */
static void
close_during_no_device_resubmit(void) {
    const char* name = "close_during_no_device_resubmit";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    transfers_out(name); /* so the drain below has transfers to wait for */
    tb_hold_next_bulk_cancels(kBufNum);
    tb_refuse_bulk_submits_after(0, LIBUSB_ERROR_NO_DEVICE); /* the next resubmission is refused */
    expect(name, tb_complete_one_bulk(), "one transfer completes, and its resubmission meets the unplug");
    const long long deadline = now_ms() + kWaitMs;
    while (tb_refused_bulk_submits() == 0 && now_ms() < deadline) {
        dsd_sleep_us(500);
    }
    dsd_sleep_us(20000);
    const int power_downs = tb_control_count(0, kDemodCtl, kSysBlockWrite, 0);
    pthread_t closer;
    struct close_call call = {dev, 1, 0, 0, PTHREAD_MUTEX_INITIALIZER};
    if (pthread_create(&closer, NULL, close_main, &call) != 0) {
        abort();
    }
    dsd_sleep_us(100000);
    expect(name, !reader_returned(&r), "the reader still drains");
    expect(name, !close_done(&call), "close waits while the reader's transfers are held");
    tb_release_held();
    (void)pthread_join(closer, NULL);
    expect(name, reader_join(&r) == -1, "the reader reports the lost device");
    expect(name, call.rc == 0, "close");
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
    reader_start(&r, dev, 30);
    pthread_mutex_lock(&r.mu);
    while (!r.paused && !r.returned) {
        pthread_cond_wait(&r.cv, &r.mu);
    }
    pthread_mutex_unlock(&r.mu);
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel while the callback runs");
    pthread_t closer;
    struct close_call call = {dev, 1, 0, 0, PTHREAD_MUTEX_INITIALIZER};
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
    expect(name, call.done_ms >= released, "close returned after the callback");
    expect(name, r.samples_at_return == 30, "nothing delivered after the held callback");
    reader_destroy(&r);
}

/* A cancelled transfer comes back only after the drain gave up, and through another context that wraps the same
 * descriptor (an in-session recovery): its callback finds the device wedged and kept, delivers nothing and returns. */
static void
late_completion_through_other_context(void) {
    const char* name = "late_completion_through_other_context";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    transfers_out(name);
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
#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
    expect(name, tb_get_counts().dropped == 1, "and dropped it: a retired handle's transfer is never completed");
#else
    expect(name, tb_get_counts().dropped == 0, "a stock libusb calls the kept transfer back");
#endif
    expect(name, reader_samples(&r) == samples, "nothing delivered");
    libusb_close(handle2);
    libusb_exit(ctx2);
    reader_destroy(&r);
    expect_wedged_and_kept(name, dev);
}

/* A control's own transfer never comes back: rtlsdr_reset_buffer() and the bias tee ignore their writes' results, as
 * upstream does, but must report the wedge that call met. */
static void
lost_control_in_ignored_write(int bias_tee) {
    const char* name = bias_tee ? "lost_control_in_ignored_write (bias tee)" : "lost_control_in_ignored_write (reset)";
    rtlsdr_dev_t* dev = open_case(name);
    if (bias_tee) {
        tb_control_rule(0, kGpd, kSysBlockWrite, 0, TB_LOSE, 0);
    } else {
        tb_control_rule(0, kUsbEpaCtl, kUsbBlockWrite, 0, TB_LOSE, 0);
    }
    const long long start = now_ms();
    const int rc = bias_tee ? rtlsdr_set_bias_tee(dev, 1) : rtlsdr_reset_buffer(dev);
    expect(name, tb_control_rule_matched(), "the write was lost");
    expect(name, now_ms() - start >= kCtrlTimeoutMs + kGraceMs - 50, "after its deadline");
    expect(name, rc == -ETIMEDOUT, "the call reports the wedge");
    expect_wedged_and_kept(name, dev);
}

/* After a stop, the sample callback holds the reader for longer than the drain's whole budget, and the transfers'
 * completions pile up meanwhile: more than one event pass reaps (two per pass here). The drain, whose deadline starts
 * only at its own first cancellation, must take all of them, so the stop is healthy, and adds no wait to it. */
static void
late_backlog_after_held_callback(void) {
    const char* name = "late_backlog_after_held_callback";
    rtlsdr_dev_t* dev = open_case(name);
    tb_set_reap_limit(2);
    struct reader r;
    reader_start(&r, dev, 30);
    pthread_mutex_lock(&r.mu);
    while (!r.paused && !r.returned) {
        pthread_cond_wait(&r.cv, &r.mu);
    }
    pthread_mutex_unlock(&r.mu);
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel while the callback runs");
    dsd_sleep_us((uint64_t)(kDrainMs + 300) * 1000U);
    const long long released = now_ms();
    reader_release(&r);
    expect(name, reader_join(&r) == 0, "a healthy stop");
    expect(name, r.returned_ms - released < 500, "with no wait added");
    expect(name, !rtlsdr_is_wedged(dev), "the device is not wedged");
    reader_destroy(&r);
    expect(name, rtlsdr_close(dev) == 0, "close");
}

/* The sample callback holds the reader past the drain's whole budget before the reader has cancelled anything (the
 * stop only changed its state), with every other transfer still out and one transfer's cancellation lost: the drain's
 * deadline must count from the reader's own first cancellation, so it still waits its whole budget for the others
 * before the wedge. */
static void
callback_held_before_first_cancel(void) {
    const char* name = "callback_held_before_first_cancel";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 20), "samples");
    tb_set_bulk_streaming(0); /* from now on a transfer comes back only through its cancellation */
    dsd_sleep_us(100000);     /* every transfer called back once and resubmitted: all out */
    pthread_mutex_lock(&r.mu);
    r.pause_at = r.samples + 1; /* the reader waits in its poll: nothing completes until the next line */
    pthread_mutex_unlock(&r.mu);
    expect(name, tb_complete_one_bulk(), "one transfer completes");
    pthread_mutex_lock(&r.mu);
    while (!r.paused && !r.returned) {
        pthread_cond_wait(&r.cv, &r.mu);
    }
    pthread_mutex_unlock(&r.mu);
    tb_lose_next_bulk_cancels(1);
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel while the callback runs");
    dsd_sleep_us((uint64_t)(kDrainMs + 300) * 1000U);
    const long long released = now_ms();
    reader_release(&r);
    expect(name, reader_join(&r) == -ETIMEDOUT, "the lost cancellation wedges the device");
    expect(name, r.returned_ms - released >= kFinishMs + kDrainMs - 100,
           "after the drain's whole budget from its first cancel");
    expect_no_late_samples(name, &r);
    reader_destroy(&r);
    if (rtlsdr_is_wedged(dev)) {
        expect_wedged_and_kept(name, dev);
    } else {
        (void)rtlsdr_close(dev);
    }
}

/* Transfers of 512 KiB, 32 URBs each, and usbfs hands back 26 URBs per pass, in the second run one URB of each
 * transfer in turn: the drain's thread is held past its deadline right after it cancels, into the late window, so its
 * polls there reap URBs, and for a while partly reaped transfers only. They must go on until the late window ends, and
 * the stop is healthy. The device sends nothing after the stop, so the reader cancels its transfers (after the period
 * they had to finish, in the vendored copy) and the hold after the first cancellation comes into play. */
static void
urb_backlog_past_deadline(int interleaved) {
    const char* name = interleaved ? "urb_backlog_past_deadline (interleaved)" : "urb_backlog_past_deadline";
    rtlsdr_dev_t* dev = open_case(name);
    tb_set_bulk_urb_bytes(16384);
    tb_set_urb_interleave(interleaved);
    tb_set_reap_limit(26);
    struct reader r;
    reader_start_with(&r, dev, 0, 32 * 16384);
    expect(name, reader_wait_samples(&r, 10), "samples");
    transfers_out(name);
    tb_delay_events_after_next_bulk_cancel(kDrainMs + kLateMs / 3);
    tb_clear_bulk_ops();
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
    expect(name, reader_join(&r) == 0, "a healthy stop");
    const long long first_cancel = first_bulk_cancel_ms();
    expect(name, first_cancel >= 0, "the first cancellation recorded");
    expect(name, r.returned_ms - first_cancel >= kDrainMs + kLateMs / 3 - 50,
           "the hold after the first cancellation came, counted from that cancellation");
    expect(name, !rtlsdr_is_wedged(dev), "the device is not wedged");
    reader_destroy(&r);
    expect(name, rtlsdr_close(dev) == 0, "close");
}

#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
/* The wait through the real libusb core. Its deadline and exit rules, poll by poll, are VENDORED_LIBRTLSDR_TRANSFERS';
 * these cases set up what the wait meets while the reader is held (stop_in_callback()), so what they assert holds
 * however the threads are scheduled. */

/* Completes up to n of the transfers out; returns how many. */
static int
complete_bulk(int n) {
    int done = 0;
    while (done < n && tb_complete_one_bulk()) {
        done++;
    }
    return done;
}

/* A healthy stop: the seven transfers still out have completed when the wait begins, so the wait takes them and none
 * is cancelled. The callbacks after the stop deliver nothing, and none comes after the return. */
static void
healthy_stop_cancels_nothing(void) {
    const char* name = "healthy_stop_cancels_nothing";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    stop_in_callback(name, dev, &r);
    struct stop_log log;
    stop_log_begin(name, &log);
    const int samples_at_stop = reader_samples(&r);
    expect(name, complete_bulk(kBufNum) == kBufNum - 1, "the seven still out complete");
    reader_release(&r);
    const int rc = reader_join(&r);
    stop_log_end(&log);
    const struct bulk_ops ops = bulk_ops();
    expect(name, rc == 0, "the reader returns 0");
    expect(name, ops.cancels == 0, "no cancellation reached the backend");
    expect(name, ops.reaps == kBufNum, "every transfer came back on its own");
    expect(name, r.samples_at_return == samples_at_stop, "nothing delivered after the stop");
    expect(name, !any_finish_line(&log), "nothing to report");
    expect_no_late_samples(name, &r);
    reader_destroy(&r);
    expect(name, rtlsdr_close(dev) == 0, "close");
}

/* A device that sends nothing after the stop: the reader waits out the period with the seven transfers still out,
 * then cancels them, says so once, and the stop ends with 0. */
static void
silent_device_cancelled_after_period(void) {
    const char* name = "silent_device_cancelled_after_period";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    stop_in_callback(name, dev, &r);
    struct stop_log log;
    stop_log_begin(name, &log);
    reader_release(&r);
    const int rc = reader_join(&r);
    stop_log_end(&log);
    long n = 0;
    long m = 0;
    long t = 0;
    expect(name, finish_line_count(&log) == 1, "one line of the wait's");
    expect(name, finish_line(&log, "period over", &n, &m, &t), "the period-over line");
    expect(name, n == kBufNum - 1 && m == kBufNum - 1, "the seven out, from the start of the wait to its end");
    expect(name, t >= kFinishMs, "once the period was over");
    const struct bulk_ops ops = bulk_ops();
    expect(name, ops.reaps_before_cancel == 1, "only the stopping transfer came back before the cancellations");
    expect(name, ops.cancels == kBufNum - 1, "the seven cancelled");
    expect(name, rc == 0, "the stop ends with 0");
    expect_no_late_samples(name, &r);
    reader_destroy(&r);
    expect(name, rtlsdr_close(dev) == 0, "close");
}

/* The wait's first poll takes three transfers and then meets a reap that consumes a completion and fails (usbfs could
 * not copy it out): the reader counts the three as back, reports four of seven with the error, cancels what is out,
 * the consumed transfer never comes back, and the drain ends in the wedge; the device is kept. */
static void
failed_reap_during_finish(void) {
    const char* name = "failed_reap_during_finish";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    stop_in_callback(name, dev, &r);
    struct stop_log log;
    stop_log_begin(name, &log);
    expect(name, complete_bulk(3) == 3, "three complete");
    tb_fail_next_bulk_reap();
    expect(name, complete_bulk(1) == 1, "one completes, to a failed reap");
    reader_release(&r);
    const int rc = reader_join(&r);
    stop_log_end(&log);
    long n = 0;
    long m = 0;
    long t = 0;
    expect(name, finish_line_count(&log) == 1, "one line of the wait's");
    expect(name, finish_line(&log, "event rc=-1", &n, &m, &t), "the event-error line");
    expect(name, n == kBufNum - 4 && m == kBufNum - 1, "the three taken by the failed pass are not counted");
    expect(name, rc == -ETIMEDOUT, "the reader returns -ETIMEDOUT");
    expect(name, tb_get_counts().failed_reap == 1, "one reap failed");
    expect_no_late_samples(name, &r);
    reader_destroy(&r);
    expect_wedged_and_kept(name, dev);
}
#endif

static rtlsdr_dev_t* volatile g_signal_dev;
static volatile sig_atomic_t g_signal_rc = 1;

/* rtl_sdr's and rtl_tcp's SIGINT handler: it may only make async-signal-safe calls. */
static void
on_stop_signal(int sig) {
    (void)sig;
    g_signal_rc = rtlsdr_cancel_async(g_signal_dev);
}

/* A stop from a signal handler on the reader's own thread, which is inside libusb's event handling: the cancel takes
 * no lock and makes no libusb call, and the stream stops at once. */
static void
cancel_from_signal_handler(void) {
    const char* name = "cancel_from_signal_handler";
    rtlsdr_dev_t* dev = open_case(name);
    struct sigaction sa;
    struct sigaction old;
    DSD_MEMSET(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, &old) != 0) {
        abort();
    }
    g_signal_dev = dev;
    g_signal_rc = 1;
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    const long long stop = now_ms();
    expect(name, pthread_kill(r.thread, SIGUSR1) == 0, "signal the reader");
    expect(name, reader_join(&r) == 0, "the reader returns 0");
    expect(name, g_signal_rc == 0, "the handler's cancel took");
    expect(name, r.returned_ms - stop < kHealthyStopMs, "the stop returns at once");
    expect_no_late_samples(name, &r);
    reader_destroy(&r);
    (void)sigaction(SIGUSR1, &old, NULL);
    expect(name, rtlsdr_close(dev) == 0, "close");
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

/* ---- a modelled RTL2832U with an R820T behind its I2C repeater ---- */

/* The close's power-down, which rtlsdr_close() calls and whose result it drops. Not in the library's public header. */
int rtlsdr_deinit_baseband(rtlsdr_dev_t* dev);

enum {
    kTunerAddr = 0x34,  /* the R820T on the I2C bus */
    kR828dAddr = 0x74,  /* the R828D */
    kFc0012Addr = 0xc6, /* the FC0012 (and the FC0013) */
    kE4000Addr = 0xc8,  /* the E4000 */
    kFc2580Addr = 0xac, /* the FC2580 */
    kE4kMaster1 = 0x00, /* the E4000's master register and its normal-operation bit (E4K_MASTER1_NORM_STBY) */
    kE4kNormal = 0x02,
    kSysBlockRead = 2 << 8,
    kGpo = 0x3001, /* the GPIO output and output-enable registers (the direction register is kGpd) */
    kGpoe = 0x3003,
    kIicBlock = 6,
    kRepeaterPage = 1, /* the demodulator register that holds the repeater's bit */
    kRepeaterReg = 0x01,
    kRepeaterOn = 0x08,
    kDemodWrite = 0x10, /* a demodulator write's index: this, with the page in its low nibble */
    kTunerRegs = 32,
    kPipe = -9, /* LIBUSB_ERROR_PIPE, as a refused transfer reaches the tuner driver */
};

/* What the model holds and counts. The counters and the scripted enables run from chip_count(). */
static struct chip {
    int addr;        /* the tuner's I2C address */
    int plain_reads; /* 1: reads start at the register pointer (FC0012, FC0013, FC2580); 0: at 0, reversed (R82xx) */
    uint8_t pointer; /* the register a read starts at */
    const char* manufact; /* USB strings to answer instead of the backend's, or NULL */
    const char* product;
    int repeater;
    int repeater_at_power_off; /* the repeater's bit when DEMOD_CTL = 0x20 arrived; -1: it has not */
    uint8_t demod_ctl;
    int refuse_demod_ctl;      /* 1: DEMOD_CTL writes are refused, and not applied */
    int enables_applied;       /* 1: a refused enable still switches the repeater on, as if only its status was lost */
    uint8_t gpio[3];           /* GPO, GPOE, GPD */
    uint8_t tuner[kTunerRegs]; /* the R820T's registers, as the tuner holds them */
    int writes[kTunerRegs];    /* writes the tuner took, by register */
    int enables;               /* repeater enables submitted, taken or refused */
    int i2c_while_off;         /* I2C transfers to the tuner refused because the repeater was off */
    unsigned refuse_enables;   /* bit k: the (k+1)th enable is refused */
    int fail_reg;              /* a write that starts at this register fails; -1: none */
    int fail_reg_writes;       /* writes that started at fail_reg, taken or failed */
    int fail_min_values;       /* only one of at least this many values (0: any) */
    int fail_skip;             /* once this many more such writes were taken */
    int fail_times;            /* this many times; -1: every time */
    int fail_applied;          /* the tuner takes this many of its values first */
    int fail_short;            /* 1: the transfer is cut short after those (a short count); 0: it is refused */
    int fail2_reg;             /* a second register whose writes (of any length) are refused, applying nothing */
    int fail2_times;           /* this many times */
    int attempts[kTunerRegs];  /* writes that reached the tuner, by the register they started at, taken or failed */
} g_chip;

static uint8_t
bit_reversed(uint8_t byte) {
    uint8_t out = 0;
    for (int bit = 0; bit < 8; ++bit) {
        out = (uint8_t)(out | (((byte >> bit) & 1u) << (7 - bit)));
    }
    return out;
}

/* A fresh chip: the R820T's identity in register 0 (0x69 on the wire, bit-reversed as every tuner read is), its PLL
 * locked (register 2, bit 6) and a filter calibration code the driver accepts (register 4). */
static void
chip_reset(void) {
    DSD_MEMSET(&g_chip, 0, sizeof(g_chip));
    g_chip.addr = kTunerAddr;
    g_chip.tuner[0] = 0x96;
    g_chip.tuner[2] = 0x40;
    g_chip.tuner[4] = 0x25;
    g_chip.fail_reg = -1;
    g_chip.fail2_reg = -1;
    g_chip.repeater_at_power_off = -1;
}

/* Counts, and the scripted enables, start here. */
static void
chip_count(void) {
    DSD_MEMSET(g_chip.writes, 0, sizeof(g_chip.writes));
    g_chip.enables = 0;
    g_chip.i2c_while_off = 0;
    g_chip.fail_reg_writes = 0;
    g_chip.repeater_at_power_off = -1;
    DSD_MEMSET(g_chip.attempts, 0, sizeof(g_chip.attempts));
}

/* Whether the script fails this write of so many values, which starts at reg; consumes one failure when it does. */
static int
chip_fails_write(int reg, int values) {
    if (reg == g_chip.fail2_reg && g_chip.fail2_times > 0) {
        g_chip.fail2_times--;
        return 1;
    }
    g_chip.fail_reg_writes += reg == g_chip.fail_reg;
    if (reg != g_chip.fail_reg || g_chip.fail_times == 0 || values < g_chip.fail_min_values) {
        return 0;
    }
    if (g_chip.fail_skip > 0) {
        g_chip.fail_skip--;
        return 0;
    }
    if (g_chip.fail_times > 0) {
        g_chip.fail_times--;
    }
    return 1;
}

/* The tuner takes so many values, from reg on. */
static void
chip_take(int reg, const unsigned char* values, int count) {
    for (int i = 0; i < count; ++i) {
        if (reg + i < kTunerRegs) {
            g_chip.tuner[reg + i] = values[i];
            g_chip.writes[reg + i]++;
        }
    }
}

/* An I2C transfer: only the tuner answers, and only through the repeater. An R82xx read returns the registers from 0
 * on, bit-reversed, an FC0012's, FC0013's or FC2580's from the register pointer on; a one-byte write is a read's
 * register pointer; a longer one writes the registers that follow its first byte. A write the script fails gives the tuner its first
 * fail_applied values (none by default) and then ends, cut short or refused. */
static int
chip_i2c(const struct tb_control_request* rq, unsigned char* data) {
    if (rq->w_value != g_chip.addr) {
        return TB_STALLED;
    }
    if (!g_chip.repeater) {
        g_chip.i2c_while_off++;
        return TB_STALLED;
    }
    if (rq->bm_request_type & LIBUSB_ENDPOINT_IN) {
        for (int i = 0; i < rq->w_length; ++i) {
            const int at = g_chip.plain_reads ? g_chip.pointer + i : i;
            const uint8_t value = at < kTunerRegs ? g_chip.tuner[at] : 0; // at is never negative
            data[i] = g_chip.plain_reads ? value : bit_reversed(value);
        }
        return rq->w_length;
    }
    if (rq->w_length < 2) {
        g_chip.pointer = rq->w_length == 1 ? (uint8_t)data[0] : 0;
        return rq->w_length;
    }
    const int reg = data[0];
    const int values = rq->w_length - 1;
    if (reg < kTunerRegs) {
        g_chip.attempts[reg]++;
    }
    if (chip_fails_write(reg, values)) {
        const int applied = g_chip.fail_applied < values ? g_chip.fail_applied : values;
        chip_take(reg, data + 1, applied);
        return g_chip.fail_short ? 1 + applied : TB_STALLED;
    }
    chip_take(reg, data + 1, values);
    return rq->w_length;
}

/* A USB string descriptor holding @p text, as the backend writes its own. */
static int
chip_string(const char* text, const struct tb_control_request* rq, unsigned char* data) {
    unsigned char desc[2 + 2 * 64];
    size_t len = 2;
    for (; *text && len + 2 <= sizeof(desc); ++text) {
        desc[len++] = (unsigned char)*text;
        desc[len++] = 0;
    }
    desc[0] = (unsigned char)len;
    desc[1] = LIBUSB_DT_STRING;
    if (len > rq->w_length) {
        len = rq->w_length;
    }
    DSD_MEMCPY(data, desc, len);
    return (int)len;
}

/* The backend's control handler for the modelled chip: the USB strings of a Blog model, the tuner's I2C transfers,
 * the repeater's bit (an enable is refused when the script says so, before anything changes), the GPIO registers and
 * the power-down register; the backend's default answers everything else. */
static int
chip_control(const struct tb_control_request* rq, unsigned char* data) {
    if (rq->bm_request_type == LIBUSB_ENDPOINT_IN && rq->b_request == LIBUSB_REQUEST_GET_DESCRIPTOR
        && (rq->w_value >> 8) == LIBUSB_DT_STRING && g_chip.manufact != NULL) {
        const unsigned index = rq->w_value & 0xffu;
        if (index == 1 || index == 2) {
            return chip_string(index == 1 ? g_chip.manufact : g_chip.product, rq, data);
        }
    }
    if ((rq->bm_request_type & LIBUSB_REQUEST_TYPE_VENDOR) == 0) {
        return TB_UNHANDLED;
    }
    const int in = (rq->bm_request_type & LIBUSB_ENDPOINT_IN) != 0;
    if ((rq->w_index >> 8) == kIicBlock) {
        return chip_i2c(rq, data);
    }
    if (!in && rq->w_index == (kDemodWrite | kRepeaterPage) && (rq->w_value >> 8) == kRepeaterReg) {
        if ((data[0] & kRepeaterOn) == 0) {
            g_chip.repeater = 0;
            return rq->w_length;
        }
        const int nth = g_chip.enables++;
        if (nth < 32 && ((g_chip.refuse_enables >> nth) & 1u) != 0) {
            g_chip.repeater |= g_chip.enables_applied;
            return TB_STALLED;
        }
        g_chip.repeater = 1;
        return rq->w_length;
    }
    const int gpio_reg = rq->w_value == kGpo ? 0 : rq->w_value == kGpoe ? 1 : rq->w_value == kGpd ? 2 : -1;
    if (gpio_reg >= 0 && in && rq->w_index == kSysBlockRead) {
        data[0] = g_chip.gpio[gpio_reg];
        return 1;
    }
    if (gpio_reg >= 0 && !in && rq->w_index == kSysBlockWrite) {
        g_chip.gpio[gpio_reg] = data[0];
        return rq->w_length;
    }
    if (!in && rq->w_index == kSysBlockWrite && rq->w_value == kDemodCtl) {
        if (g_chip.refuse_demod_ctl) {
            return TB_STALLED;
        }
        g_chip.demod_ctl = data[0];
        if (data[0] == 0x20) {
            g_chip.repeater_at_power_off = g_chip.repeater;
        }
        return rq->w_length;
    }
    return TB_UNHANDLED;
}

/* The tuners the model can be. */
enum chip_kind { kChipR820t, kChipR828d, kChipBlogV4, kChipBlogV4l, kChipFc0012, kChipFc0013, kChipE4000, kChipFc2580 };

/* Set before chip_open_as(): a tuner register write to fail during the open (fail_reg, fail_min_values, once), and
 * whether the open's own tune is left to the case. */
static int g_open_fail_reg = -1;
static int g_open_fail_min_values = 0;
/* Set before chip_open_as() too: a second register whose first write of the open is refused (-1: none). */
static int g_open_fail2_reg = -1;
static int g_open_no_tune = 0;

/* Opens the modelled chip as @p kind, which must come up as that tuner, and tunes it. The handler stays installed
 * until chip_done(). The Blog V4 is an R828D and the Blog V4L an R820T as the driver sees them, told apart by their USB
 * strings. */
static rtlsdr_dev_t*
chip_open_as(const char* name, enum chip_kind kind) {
    tb_reset();
    chip_reset();
    enum rtlsdr_tuner want = RTLSDR_TUNER_R820T;
    if (kind == kChipR828d) {
        g_chip.addr = kR828dAddr;
        want = RTLSDR_TUNER_R828D;
    } else if (kind == kChipBlogV4) {
        g_chip.addr = kR828dAddr;
        g_chip.manufact = "RTLSDRBlog";
        g_chip.product = "Blog V4";
        want = RTLSDR_TUNER_R828D;
    } else if (kind == kChipBlogV4l) {
        g_chip.manufact = "RTLSDRBlog";
        g_chip.product = "Blog V4L";
    } else if (kind == kChipFc0012 || kind == kChipFc0013) {
        g_chip.addr = kFc0012Addr;
        g_chip.plain_reads = 1;
        DSD_MEMSET(g_chip.tuner, 0, sizeof(g_chip.tuner));
        g_chip.tuner[0] = kind == kChipFc0012 ? 0xa1 : 0xa3; /* FC0012_CHECK_VAL, FC0013_CHECK_VAL */
        want = kind == kChipFc0012 ? RTLSDR_TUNER_FC0012 : RTLSDR_TUNER_FC0013;
    } else if (kind == kChipE4000) {
        g_chip.addr = kE4000Addr;
        g_chip.plain_reads = 1;
        DSD_MEMSET(g_chip.tuner, 0, sizeof(g_chip.tuner));
        g_chip.tuner[2] = 0x40; /* E4K_CHECK_VAL at E4K_CHECK_ADDR */
        want = RTLSDR_TUNER_E4000;
    } else if (kind == kChipFc2580) {
        g_chip.addr = kFc2580Addr;
        g_chip.plain_reads = 1;
        DSD_MEMSET(g_chip.tuner, 0, sizeof(g_chip.tuner));
        g_chip.tuner[1] = 0x56; /* FC2580_CHECK_VAL at FC2580_CHECK_ADDR */
        want = RTLSDR_TUNER_FC2580;
    }
    if (g_open_fail_reg >= 0) {
        g_chip.fail_reg = g_open_fail_reg;
        g_chip.fail_min_values = g_open_fail_min_values;
        g_chip.fail_times = 1;
        g_open_fail_reg = -1;
        g_open_fail_min_values = 0;
    }
    if (g_open_fail2_reg >= 0) {
        g_chip.fail2_reg = g_open_fail2_reg;
        g_chip.fail2_times = 1;
        g_open_fail2_reg = -1;
    }
    tb_set_control_handler(TB_RTL2832U, chip_control);
    rtlsdr_dev_t* dev = NULL;
    const int rc = rtlsdr_open(&dev, 0);
    if (rc != 0 || !dev) {
        DSD_FPRINTF(stderr, "%s: rtlsdr_open of the modelled chip failed (%d)\n", name, rc);
        abort();
    }
    expect(name, rtlsdr_get_tuner_type(dev) == want, "the model opens as the tuner it models");
    expect(name, g_chip.i2c_while_off == 0, "every tuner transfer of the open went through the repeater");
    /* Only the R82xx and the FC0012 tune in the model; the other tuners' tunes need answers it does not give. */
    const int tunes = kind != kChipFc0013 && kind != kChipE4000 && kind != kChipFc2580;
    if (tunes && !g_open_no_tune) {
        expect(name, rtlsdr_set_center_freq(dev, 100000000u) == 0, "a healthy tune");
    }
    g_open_no_tune = 0;
    return dev;
}

static rtlsdr_dev_t*
chip_open(const char* name) {
    return chip_open_as(name, kChipR820t);
}

static void
chip_done(void) {
    tb_set_control_handler(TB_RTL2832U, NULL);
}

/* The registers r82xx_standby() writes, in its order, and their values. */
static const struct {
    uint8_t reg;
    uint8_t value;
} kStandby[] = {{0x06, 0xb1}, {0x05, 0xa0}, {0x07, 0x3a}, {0x08, 0x40}, {0x09, 0xc0}, {0x0a, 0x36},
                {0x0c, 0x35}, {0x0f, 0x68}, {0x11, 0x03}, {0x17, 0xf4}, {0x19, 0x0c}};

enum { kStandbyCount = sizeof(kStandby) / sizeof(kStandby[0]) };

/* How many of the standby registers hold their standby value. */
static int
chip_asleep_registers(void) {
    int count = 0;
    for (int i = 0; i < kStandbyCount; ++i) {
        count += g_chip.tuner[kStandby[i].reg] == kStandby[i].value;
    }
    return count;
}

/* The library's summary line for a power-down that stayed incomplete: how often the log holds it, and whether one
 * carries this result. */
static int
incomplete_lines(const struct stop_log* log, int rc) {
    char want[64];
    (void)DSD_SNPRINTF(want, sizeof(want), "rtlsdr: tuner power-down incomplete (rc=%d)\n", rc);
    int count = 0;
    int with_rc = 0;
    for (const char* p = strstr(log->text, "rtlsdr: tuner power-down incomplete"); p;
         p = strstr(p + 1, "rtlsdr: tuner power-down incomplete")) {
        count++;
        with_rc += strncmp(p, want, strlen(want)) == 0;
    }
    return with_rc == 1 ? count : -count;
}

/* How a power-down case ends. */
struct power_down {
    const char* name;
    unsigned refuse_enables; /* which of the close's enables are refused */
    int fail_reg;            /* a standby register whose write is refused, or -1 */
    int fail_times;          /* how often (-1: every time) */
    int enables;             /* enables the close must make */
    int asleep;              /* 1: every standby register at its value; 0: the registers from fail_reg on untouched */
    int summary_rc;          /* the summary line's result, or 0 for no line */
    int fail_writes;         /* writes the exits started at fail_reg, taken or failed */
    int i2c_off; /* tuner transfers made with the repeater off: the last attempt's, after a refused enable */
};

/* The close's power-down against the model: the enables it made, that it sent the tuner nothing while the repeater
 * was off, what the tuner holds afterwards, the demodulator's power-off, and the one summary line or none. */
static void
power_down_case(const struct power_down* c) {
    const char* name = c->name;
    rtlsdr_dev_t* dev = chip_open(name);
    uint8_t before[kTunerRegs];
    DSD_MEMCPY(before, g_chip.tuner, sizeof(before));
    expect(name, chip_asleep_registers() < kStandbyCount - 1, "a tuned receiver is not asleep");
    g_chip.refuse_enables = c->refuse_enables;
    g_chip.fail_reg = c->fail_reg;
    g_chip.fail_times = c->fail_times;
    chip_count();
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_close(dev);
    stop_log_end(&log);
    expect(name, rc == 0, "close");
    expect(name, g_chip.enables == c->enables, "the enables the close made");
    expect(name, g_chip.i2c_while_off == c->i2c_off, "tuner transfers with the repeater off: only the last attempt's");
    expect(name, g_chip.demod_ctl == 0x20, "the demodulator powered off");
    expect(name, g_chip.repeater == 0, "the repeater left off");
    expect(name, g_chip.repeater_at_power_off == 0, "the repeater switched off before the demodulator's power-off");
    /* An exit runs only after an enable that was taken: each one starts the failing register's write once. */
    expect(name, g_chip.fail_reg_writes == c->fail_writes, "the exits' writes of the failing register");
    if (c->refuse_enables == 0 && c->fail_reg < 0) {
        expect(name, log.text[0] == '\0', "a fault-free close prints nothing");
    }
    int past_failure = 0;
    for (int i = 0; i < kStandbyCount; ++i) {
        const int reg = kStandby[i].reg;
        past_failure |= !c->asleep && reg == c->fail_reg;
        if (c->refuse_enables == 0x7u || past_failure) {
            expect(name, g_chip.tuner[reg] == before[reg] && g_chip.writes[reg] == 0, "a register left as it was");
        } else {
            expect(name, g_chip.tuner[reg] == kStandby[i].value, "a standby register at its value");
            if (i == 0) {
                /* The first standby register is sent by every exit that ran (0007): a standby that sent nothing
                 * would confirm nothing. Counted as transfers the tuner saw, taken or refused. */
                expect(name, g_chip.attempts[reg] == (c->fail_reg >= 0 ? c->fail_writes : 1),
                       "the first standby register once per exit");
                continue;
            }
            /* Written once when it differed, and not at all when the tuner already held the value. */
            expect(name, g_chip.writes[reg] == (before[reg] != kStandby[i].value), "each differing register once");
        }
    }
    if (c->summary_rc == 0) {
        expect(name, incomplete_lines(&log, 0) == 0, "no summary line");
    } else {
        expect(name, incomplete_lines(&log, c->summary_rc) == 1, "one summary line, with the result");
    }
    chip_done();
}

/* The close's power-down: healthy; the repeater's enable refused once, twice and every time (as the chip refuses the
 * first demodulator write after a stream); a tuner register refused once, which the repeat sends (with the register
 * cache of 0007), and every time; and a refused register followed by a refused enable, whose result is the enable's. */
static void
power_down_cases(void) {
    static const struct power_down cases[] = {
        {"power_down: healthy", 0x0u, -1, 0, 1, 1, 0, 0, 0},
        {"power_down: the first enable refused", 0x1u, -1, 0, 2, 1, 0, 0, 0},
        {"power_down: two enables refused", 0x3u, -1, 0, 3, 1, 0, 0, 0},
        /* The last refused enable may have been applied: the standby is sent all the same, and here the repeater is
         * off, so its first write is refused. */
        {"power_down: every enable refused", 0x7u, -1, 0, 3, 0, -1, 0, 1},
        {"power_down: a tuner register refused once", 0x0u, 0x0a, 1, 2, 1, 0, 2, 0},
        {"power_down: the first standby register refused once", 0x0u, 0x06, 1, 2, 1, 0, 2, 0},
        {"power_down: a tuner register refused every time", 0x0u, 0x0a, -1, 3, 0, kPipe, 3, 0},
        /* The repeater is still on from the second attempt, so the third, after its refused enable, writes the failing
         * register again; the result is the enable's. */
        {"power_down: a tuner register refused, then the last enable", 0x4u, 0x0a, -1, 3, 0, -1, 3, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        power_down_case(&cases[i]);
    }
}

/* The power-down's own result, which rtlsdr_close() drops: 0, -1 when the last attempt's enable was refused, the
 * tuner exit's result when its last attempt failed there. Called directly, then the device is closed healthy. */
static void
power_down_result_case(const char* name, unsigned refuse_enables, int fail_reg, int want) {
    rtlsdr_dev_t* dev = chip_open(name);
    g_chip.refuse_enables = refuse_enables;
    g_chip.fail_reg = fail_reg;
    g_chip.fail_times = -1;
    chip_count();
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_deinit_baseband(dev);
    stop_log_end(&log);
    expect(name, rc == want, "the power-down's own result");
    expect(name, incomplete_lines(&log, want) == (want != 0), "the summary line carries that result, or there is none");
    g_chip.refuse_enables = 0;
    g_chip.fail_reg = -1;
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

static void
power_down_results(void) {
    power_down_result_case("power_down result: healthy", 0x0u, -1, 0);
    power_down_result_case("power_down result: every enable refused", 0x7u, -1, -1);
    power_down_result_case("power_down result: a tuner register refused every time", 0x0u, 0x0a, kPipe);
    power_down_result_case("power_down result: a tuner register refused, then the last enable", 0x4u, 0x0a, -1);
}

/* The demodulator's power-off is refused, the device stays healthy: the tuner's standby went through, so the
 * power-down's result is 0 and no summary line is printed. The power-off's own failure is not the tuner's. */
static void
power_down_refused_power_off(void) {
    const char* name = "power_down: the demodulator's power-off refused";
    rtlsdr_dev_t* dev = chip_open(name);
    chip_count();
    const uint8_t demod_ctl = g_chip.demod_ctl;
    const int power_offs = tb_control_count(0, kDemodCtl, kSysBlockWrite, 0);
    g_chip.refuse_demod_ctl = 1;
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_deinit_baseband(dev);
    stop_log_end(&log);
    g_chip.refuse_demod_ctl = 0;
    expect(name, tb_control_count(0, kDemodCtl, kSysBlockWrite, 0) == power_offs + 1, "one power-off write");
    expect(name, g_chip.demod_ctl == demod_ctl, "refused: DEMOD_CTL as it was");
    expect(name, rc == 0, "the power-down's own result: the tuner's standby went through");
    expect(name, incomplete_lines(&log, 0) == 0, "no summary line");
    expect(name, chip_asleep_registers() == kStandbyCount, "the tuner asleep");
    expect(name, rtlsdr_is_wedged(dev) == 0, "the device is not wedged");
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* An FC0012, whose exit does nothing: the close makes upstream's single pass, the repeater's enable, the exit and the
 * disable, and neither repeats a refused enable nor reports a standby it does not have. */
static void
power_down_fc0012(unsigned refuse_enables) {
    const char* name = refuse_enables ? "power_down: an FC0012 whose enable is refused" : "power_down: an FC0012";
    rtlsdr_dev_t* dev = chip_open_as(name, kChipFc0012);
    g_chip.refuse_enables = refuse_enables;
    chip_count();
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_deinit_baseband(dev);
    stop_log_end(&log);
    expect(name, rc == 0, "the power-down's own result");
    expect(name, g_chip.enables == 1, "one enable, taken or refused");
    expect(name, incomplete_lines(&log, 0) == 0, "no summary line");
    expect(name, g_chip.demod_ctl == 0x20 && g_chip.repeater_at_power_off == 0, "the demodulator powered off");
    g_chip.refuse_enables = 0;
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* A control of the tuner's exit never completes: the close meets the wedge there, keeps the device and prints no
 * summary line of its own. Only where libusb bounds the control and retires its handle. */
static void
power_down_wedged_in_tuner_exit(void) {
    const char* name = "power_down: a tuner write never completes";
    rtlsdr_dev_t* dev = chip_open(name);
    chip_count();
    tb_control_rule(0, kTunerAddr, (kIicBlock << 8) | 0x10, 0, TB_LOSE, 0);
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_close(dev);
    stop_log_end(&log);
    expect(name, rc == -ETIMEDOUT, "close keeps the device");
    expect(name, tb_control_rule_matched(), "the tuner write was lost");
    expect(name, rtlsdr_is_wedged(dev) == 1, "the device is wedged");
    expect(name, incomplete_lines(&log, 0) == 0, "no summary line for a wedged device");
    expect(name, strstr(log.text, "rtlsdr: receiver wedged") != NULL, "the keeper reports the wedge");
    const struct tb_counts counts = tb_get_counts();
    expect(name, counts.releases == 0 && counts.closes == 0, "no interface release, no handle close");
    const int controls = counts.control_submits;
    expect(name, rtlsdr_close(dev) == -ETIMEDOUT, "a repeated close keeps it too");
    expect(name, tb_get_counts().control_submits == controls, "no control once wedged");
    chip_done();
}

/* The tuner's power-down failed in every attempt, and then the demodulator's power-off, the close's last write, never
 * completes: the device is wedged by a write that comes after the tuner's result is known. The keeper reports the
 * wedge, and no summary line is printed for the tuner. Only where libusb bounds the control and retires its handle. */
static void
power_down_wedged_in_power_off(void) {
    const char* name = "power_down: the demodulator's power-off never completes";
    rtlsdr_dev_t* dev = chip_open(name);
    g_chip.fail_reg = 0x0a;
    g_chip.fail_times = -1;
    chip_count();
    tb_control_rule(0, kDemodCtl, kSysBlockWrite, 0, TB_LOSE, 0);
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_close(dev);
    stop_log_end(&log);
    expect(name, rc == -ETIMEDOUT, "close keeps the device");
    expect(name, g_chip.enables == 3, "the tuner's power-down was tried three times first");
    expect(name, tb_control_rule_matched(), "the power-off write was lost");
    expect(name, rtlsdr_is_wedged(dev) == 1, "the device is wedged");
    expect(name, incomplete_lines(&log, 0) == 0, "no summary line for a wedged device");
    expect(name, strstr(log.text, "rtlsdr: receiver wedged") != NULL, "the keeper reports the wedge");
    const struct tb_counts counts = tb_get_counts();
    expect(name, counts.releases == 0 && counts.closes == 0, "no interface release, no handle close");
    chip_done();
}

/* The R82xx register cache holds what the tuner took (0007). A register write that failed, refused or cut short, is
 * sent when the same value is written again: the tracking filter register (0x1b), which every tune writes. */
static void
tuner_failed_write_sent_again(int short_transfer) {
    const char* name =
        short_transfer ? "tuner cache: a short write is sent again" : "tuner cache: a refused write is sent again";
    rtlsdr_dev_t* dev = chip_open(name);
    const uint32_t freq_a = 100000000u;
    const uint32_t freq_b = 400000000u;
    expect(name, rtlsdr_set_center_freq(dev, freq_b) == 0, "tune to the second band");
    const uint8_t filter_b = g_chip.tuner[0x1b];
    expect(name, rtlsdr_set_center_freq(dev, freq_a) == 0, "tune back to the first band");
    const uint8_t filter_a = g_chip.tuner[0x1b];
    expect(name, filter_a != filter_b, "the two bands differ in the tracking filter register");
    g_chip.fail_reg = 0x1b;
    g_chip.fail_times = 1;
    g_chip.fail_short = short_transfer;
    chip_count();
    expect(name, rtlsdr_set_center_freq(dev, freq_b) != 0, "the tune whose register write failed reports it");
    expect(name, g_chip.fail_times == 0, "the write was failed");
    expect(name, g_chip.tuner[0x1b] == filter_a && g_chip.writes[0x1b] == 0, "the tuner still holds the old value");
    expect(name, rtlsdr_set_center_freq(dev, freq_b) == 0, "the same tune again succeeds");
    expect(name, g_chip.tuner[0x1b] == filter_b && g_chip.writes[0x1b] == 1, "and sends the register");
    chip_count();
    expect(name, rtlsdr_set_center_freq(dev, freq_b) == 0, "the same tune a third time");
    expect(name, g_chip.writes[0x1b] == 0, "a register whose write succeeded is not sent again");
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* A failed write can have given the tuner some of its values (0007): the PLL's seven registers go out as one write,
 * and here the tuner takes the first six of them before the transfer is cut short or refused. What the tuner holds of
 * that write is then not known, so the tune back to the first band sends the PLL registers although they are the
 * values the cache held all along, and every register the failed write changed is restored, the later ones too. */
static void
tuner_partial_write_sent_again(int short_transfer) {
    const char* name = short_transfer ? "tuner cache: a short write that reached the tuner"
                                      : "tuner cache: a refused write that reached the tuner";

    enum { kPll = 0x10, kPllRegs = 7 };

    rtlsdr_dev_t* dev = chip_open(name);
    const uint32_t freq_a = 100000000u;
    const uint32_t freq_b = 400000000u;
    uint8_t pll_a[kPllRegs];
    DSD_MEMCPY(pll_a, &g_chip.tuner[kPll], sizeof(pll_a));
    expect(name, rtlsdr_set_center_freq(dev, freq_b) == 0, "tune to the second band");
    uint8_t pll_b[kPllRegs];
    DSD_MEMCPY(pll_b, &g_chip.tuner[kPll], sizeof(pll_b));
    expect(name, rtlsdr_set_center_freq(dev, freq_a) == 0, "tune back to the first band");
    expect(name, memcmp(&g_chip.tuner[kPll], pll_a, sizeof(pll_a)) == 0, "the first band's PLL registers again");
    g_chip.fail_reg = kPll;
    g_chip.fail_min_values = kPllRegs;
    g_chip.fail_times = 1;
    g_chip.fail_applied = kPllRegs - 1;
    g_chip.fail_short = short_transfer;
    chip_count();
    expect(name, rtlsdr_set_center_freq(dev, freq_b) != 0, "the tune whose PLL write failed reports it");
    expect(name, g_chip.fail_times == 0, "the write was failed");
    expect(name, memcmp(&g_chip.tuner[kPll], pll_b, kPllRegs - 1) == 0 && g_chip.tuner[kPll + kPllRegs - 1] == pll_a[6],
           "the tuner took the first six values");
    int later_changed = 0;
    for (int i = 1; i < kPllRegs - 1; ++i) {
        later_changed |= pll_b[i] != pll_a[i];
    }
    expect(name, later_changed, "the failed write changed a register after the first");
    expect(name, rtlsdr_set_center_freq(dev, freq_a) == 0, "the tune back to the first band succeeds");
    expect(name, memcmp(&g_chip.tuner[kPll], pll_a, sizeof(pll_a)) == 0,
           "and restores the register the failed write changed");
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* A masked update after a failed write builds the whole byte on the last value the tuner acknowledged (0007),
 * whether or not the failed transfer reached the tuner: it rolls the failed write back. A manual gain's second write
 * to register 0x05 (the LNA gain, its low nibble) fails; the switch back to automatic gain, a masked write of bit 4 of
 * the same register, leaves the register as automatic gain had it. */
static void
tuner_masked_write_after_failed_write(int reached_tuner) {
    const char* name = reached_tuner ? "tuner cache: a masked write after a failed write the tuner took"
                                     : "tuner cache: a masked write after a failed write";
    rtlsdr_dev_t* dev = chip_open(name);
    expect(name, rtlsdr_set_tuner_gain_mode(dev, 0) == 0, "automatic gain");
    const uint8_t automatic = g_chip.tuner[0x05];
    expect(name, (automatic & 0x10) == 0, "automatic gain clears bit 4");
    g_chip.fail_reg = 0x05;
    g_chip.fail_skip = 1; /* the first write turns the automatic gain off; the second sets the gain */
    g_chip.fail_times = 1;
    g_chip.fail_applied = reached_tuner;
    chip_count();
    expect(name, rtlsdr_set_tuner_gain(dev, 400) != 0, "the gain whose register write failed reports it");
    expect(name, g_chip.fail_times == 0, "the write was failed");
    if (reached_tuner) {
        expect(name, (g_chip.tuner[0x05] & 0x0f) != (automatic & 0x0f), "the tuner took the failed gain");
    } else {
        expect(name, g_chip.tuner[0x05] == (automatic | 0x10), "the tuner took the first write only");
    }
    /* The masked write builds on the value the tuner was last known to take, so a failed write is rolled back, never
     * merged: what the tuner holds afterwards is known again. */
    expect(name, rtlsdr_set_tuner_gain_mode(dev, 0) == 0, "back to automatic gain");
    expect(name, g_chip.tuner[0x05] == automatic, "the register is as automatic gain left it");
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* The R828D's input switch (0007): a tune across 345 MHz writes the input bits of register 0x05, and a switch whose
 * write failed is done again by the next tune, whether or not the tuner took it; a gain change afterwards keeps the
 * new input. */
static void
tuner_r828d_input_switch_failed(int reached_tuner) {
    const char* name = reached_tuner ? "tuner state: an R828D input switch the tuner took but reported failed"
                                     : "tuner state: an R828D input switch refused";
    rtlsdr_dev_t* dev = chip_open_as(name, kChipR828d);
    expect(name, (g_chip.tuner[0x05] & 0x60) == 0x60, "below 345 MHz: cable 1 and air-in");
    g_chip.fail_reg = 0x05;
    g_chip.fail_times = 1;
    g_chip.fail_applied = reached_tuner;
    chip_count();
    expect(name, rtlsdr_set_center_freq(dev, 400000000u) != 0, "the tune whose input switch failed reports it");
    expect(name, g_chip.fail_times == 0, "the switch's write was failed");
    expect(name, rtlsdr_set_center_freq(dev, 400000000u) == 0, "the same tune again succeeds");
    expect(name, (g_chip.tuner[0x05] & 0x60) == 0x00, "and switches the input");
    expect(name, rtlsdr_set_tuner_gain_mode(dev, 1) == 0 && rtlsdr_set_tuner_gain(dev, 200) == 0, "a gain change");
    expect(name, (g_chip.tuner[0x05] & 0x60) == 0x00, "keeps the input");
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* The Blog V4's band switch (0007): a tune from VHF to UHF clears the cable 1 and the air-in bits of register 0x05, in
 * two writes; a switch whose first or second write to that register failed is done again by the next tune, and a
 * gain change keeps it. */
static void
tuner_v4_band_switch_failed(int reached_tuner, int second_write) {
    char name[128];
    (void)DSD_SNPRINTF(name, sizeof(name), "tuner state: a V4 band switch whose %s write to 0x05 %s",
                       second_write ? "second" : "first",
                       reached_tuner ? "the tuner took but reported failed" : "was refused");
    rtlsdr_dev_t* dev = chip_open_as(name, kChipBlogV4);
    expect(name, (g_chip.tuner[0x05] & 0x60) == 0x60, "VHF: cable 1, no air-in");
    g_chip.fail_reg = 0x05;
    g_chip.fail_skip = second_write;
    g_chip.fail_times = 1;
    g_chip.fail_applied = reached_tuner;
    chip_count();
    expect(name, rtlsdr_set_center_freq(dev, 400000000u) != 0, "the tune whose band switch failed reports it");
    expect(name, g_chip.fail_times == 0, "the switch's write was failed");
    expect(name, rtlsdr_set_center_freq(dev, 400000000u) == 0, "the same tune again succeeds");
    expect(name, (g_chip.tuner[0x05] & 0x60) == 0x00, "and switches to the UHF input");
    expect(name, rtlsdr_set_tuner_gain_mode(dev, 1) == 0 && rtlsdr_set_tuner_gain(dev, 200) == 0, "a gain change");
    expect(name, (g_chip.tuner[0x05] & 0x60) == 0x00, "keeps the input");
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* The Blog V4L's band switch (0007): an HF tune sets the cable 1 bit and clears air-in in register 0x05, in two
 * writes; a switch whose first or second write failed is done again by the next tune, and a gain change afterwards
 * keeps it. */
static void
tuner_v4l_band_switch_failed(int reached_tuner, int second_write) {
    char name[128];
    (void)DSD_SNPRINTF(name, sizeof(name), "tuner state: a V4L band switch whose %s write to 0x05 %s",
                       second_write ? "second" : "first",
                       reached_tuner ? "the tuner took but reported failed" : "was refused");
    rtlsdr_dev_t* dev = chip_open_as(name, kChipBlogV4l);
    expect(name, (g_chip.tuner[0x05] & 0x60) == 0x00, "above HF: air-in, no cable 1");
    g_chip.fail_reg = 0x05;
    g_chip.fail_skip = second_write;
    g_chip.fail_times = 1;
    g_chip.fail_applied = reached_tuner;
    chip_count();
    expect(name, rtlsdr_set_center_freq(dev, 14000000u) != 0, "the tune whose band switch failed reports it");
    expect(name, g_chip.fail_times == 0, "the switch's write was failed");
    expect(name, rtlsdr_set_center_freq(dev, 14000000u) == 0, "the same tune again succeeds");
    expect(name, (g_chip.tuner[0x05] & 0x60) == 0x60, "and switches to the HF input");
    expect(name, rtlsdr_set_tuner_gain_mode(dev, 1) == 0 && rtlsdr_set_tuner_gain(dev, 200) == 0, "a gain change");
    expect(name, (g_chip.tuner[0x05] & 0x60) == 0x60, "keeps the input");
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* A failed band switch on an R828D or a Blog dongle that the tuner took (0007), followed at once by a tune back to
 * the first band: the input is unknown after the failure, so the tune back switches it again and the first band's
 * input (and the upconverter GPIO on the Blog dongles) is restored. */
static void
tuner_input_back_after_failed_switch(enum chip_kind kind) {
    const char* name = kind == kChipR828d    ? "tuner state: an R828D switched back after a failed switch"
                       : kind == kChipBlogV4 ? "tuner state: a V4 switched back after a failed switch"
                                             : "tuner state: a V4L switched back after a failed switch";
    rtlsdr_dev_t* dev = chip_open_as(name, kind);
    const uint8_t input_a = g_chip.tuner[0x05] & 0x60;
    const uint8_t gpio_a = g_chip.gpio[0] & 0x20;
    const uint32_t freq_b = kind == kChipBlogV4l ? 14000000u : 400000000u;
    g_chip.fail_reg = 0x05;
    g_chip.fail_times = 1;
    g_chip.fail_applied = 1;
    expect(name, rtlsdr_set_center_freq(dev, freq_b) != 0, "the switch to the second band reports the failure");
    expect(name, g_chip.fail_times == 0, "its write was failed");
    expect(name, (g_chip.tuner[0x05] & 0x60) != input_a, "after the tuner took it");
    expect(name, rtlsdr_set_center_freq(dev, 100000000u) == 0, "the tune back to the first band");
    expect(name, (g_chip.tuner[0x05] & 0x60) == input_a, "restores the first band's input");
    expect(name, (g_chip.gpio[0] & 0x20) == gpio_a, "and its upconverter GPIO");
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* The close of an R82xx whose init stopped at a refused filter calibration write (0007, 0008): the tuner was written
 * to, so the close sends its standby, and reports success only when the tuner took it. With the enable taken the
 * standby goes through; with every enable refused, and not applied, the standby's writes are refused and the enable's
 * failure stays the result. */
static void
power_down_init_incomplete(int enables_refused) {
    const char* name = enables_refused ? "power_down: every enable refused, the tuner's init incomplete"
                                       : "power_down: the tuner's init incomplete";
    g_open_fail_reg = 0x0f; /* the calibration clock's write in the init's filter calibration */
    g_open_no_tune = 1;
    rtlsdr_dev_t* dev = chip_open_as(name, kChipR820t);
    expect(name, g_chip.fail_times == 0, "the calibration write was refused");
    g_chip.refuse_enables = enables_refused ? 0x7u : 0x0u;
    chip_count();
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_deinit_baseband(dev);
    stop_log_end(&log);
    if (enables_refused) {
        expect(name, g_chip.enables == 3, "three enables");
        expect(name, rc == -1, "the enable's failure stands");
        expect(name, incomplete_lines(&log, -1) == 1, "one summary line, with the result");
    } else {
        expect(name, g_chip.enables == 1, "one enable");
        expect(name, rc == 0, "the standby went through");
        expect(name, chip_asleep_registers() == kStandbyCount, "the tuner asleep");
        expect(name, incomplete_lines(&log, 0) == 0, "no summary line");
    }
    g_chip.refuse_enables = 0;
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* The close of an R82xx a switch to direct sampling already put in standby, so the cache holds every standby value,
 * with every enable refused (0007, 0008): the standby still sends its first register, and the result is success only
 * when the tuner took it (the enables applied, as if only their status was lost); otherwise the enable's failure
 * stays the result. */
static void
power_down_cached_standby(int applied) {
    const char* name = applied ? "power_down: a standby already cached, every enable refused but applied"
                               : "power_down: a standby already cached, every enable refused";
    rtlsdr_dev_t* dev = chip_open(name);
    expect(name, rtlsdr_set_direct_sampling(dev, 1) == 0, "a switch to direct sampling");
    expect(name, chip_asleep_registers() == kStandbyCount, "which put the tuner in standby");
    g_chip.refuse_enables = 0x7u;
    g_chip.enables_applied = applied;
    g_chip.repeater = 0;
    chip_count();
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_deinit_baseband(dev);
    stop_log_end(&log);
    expect(name, g_chip.enables == 3, "three enables");
    if (applied) {
        expect(name, g_chip.writes[0x06] == 1, "the standby's first register sent and taken");
        expect(name, rc == 0, "the standby confirmed");
        expect(name, incomplete_lines(&log, 0) == 0, "no summary line");
    } else {
        expect(name, g_chip.i2c_while_off == 1, "the standby's first register sent, and refused");
        expect(name, rc == -1, "the enable's failure stands");
        expect(name, incomplete_lines(&log, -1) == 1, "one summary line, with the result");
    }
    g_chip.refuse_enables = 0;
    g_chip.enables_applied = 0;
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* An open whose init's first table chunk and then the filter calibration's first write (0x0c) were refused (0007):
 * no chunk after the first reached the tuner, so the registers the calibration copies into the shadow as a base (0x0f's
 * among them) are still unknown, and the close's standby sends every one of them. */
static void
power_down_after_unsent_init(void) {
    const char* name = "power_down: an init whose table and calibration were refused";
    g_open_fail_reg = 0x05;
    g_open_fail_min_values = 7; /* the table's first chunk */
    g_open_fail2_reg = 0x0c;    /* the calibration's first write; the table's chunk at 0x0c was never sent */
    g_open_no_tune = 1;
    rtlsdr_dev_t* dev = chip_open_as(name, kChipR820t);
    expect(name, g_chip.fail_times == 0 && g_chip.fail2_times == 0, "both writes were refused");
    expect(name, g_chip.tuner[0x0f] == 0x00, "0x0f never written");
    chip_count();
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_deinit_baseband(dev);
    stop_log_end(&log);
    expect(name, rc == 0, "the close's power-down went through");
    expect(name, chip_asleep_registers() == kStandbyCount, "every standby register at its value, 0x0f included");
    expect(name, incomplete_lines(&log, 0) == 0, "no summary line");
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* A switch from the I to the Q input of direct sampling, its repeater enable refused (0007): the tuner is already in
 * standby, so its exit sends nothing, as upstream's, and the switch goes through; only the close forces a standby
 * write. */
static void
direct_sampling_input_switch_asleep(void) {
    const char* name = "tuner state: a switch from I to Q with the tuner asleep";
    rtlsdr_dev_t* dev = chip_open(name);
    expect(name, rtlsdr_set_direct_sampling(dev, 1) == 0, "direct sampling, I input");
    chip_count();
    g_chip.refuse_enables = 0x1u;
    expect(name, rtlsdr_set_direct_sampling(dev, 2) == 0, "the switch to the Q input goes through");
    expect(name, rtlsdr_get_direct_sampling(dev) == 2, "on the Q input");
    expect(name, g_chip.i2c_while_off == 0, "no tuner transfer");
    g_chip.refuse_enables = 0;
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* A Blog V4 HF switch whose cable 2 write (0x06) the tuner took but reported failed (0007): the input is unknown, so
 * the tune back to 100 MHz switches again and clears cable 2. */
static void
tuner_v4_cable2_switch_failed(void) {
    const char* name = "tuner state: a V4 HF switch whose cable 2 write the tuner took but reported failed";
    rtlsdr_dev_t* dev = chip_open_as(name, kChipBlogV4);
    expect(name, (g_chip.tuner[0x06] & 0x08) == 0, "VHF: cable 2 off");
    g_chip.fail_reg = 0x06;
    g_chip.fail_times = 1;
    g_chip.fail_applied = 1;
    expect(name, rtlsdr_set_center_freq(dev, 14000000u) != 0, "the HF tune whose cable 2 write failed reports it");
    expect(name, g_chip.fail_times == 0 && (g_chip.tuner[0x06] & 0x08) != 0, "after the tuner took it");
    expect(name, rtlsdr_set_center_freq(dev, 100000000u) == 0, "the tune back to 100 MHz");
    expect(name, (g_chip.tuner[0x06] & 0x08) == 0, "clears cable 2");
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* The power-down per tuner, with the first enable refused: the tuners with a standby (R820T, R828D, E4000) repeat the
 * enable and power down; the ones whose exit does nothing (FC0012, FC0013, FC2580) make one unchecked pass. */
static void
power_down_dispatch(enum chip_kind kind, const char* tuner, int has_standby) {
    char name[96];
    (void)DSD_SNPRINTF(name, sizeof(name), "power_down: an %s whose first enable is refused", tuner);
    rtlsdr_dev_t* dev = chip_open_as(name, kind);
    if (kind == kChipE4000) {
        expect(name, (g_chip.tuner[kE4kMaster1] & kE4kNormal) != 0, "the E4000 in normal operation");
    }
    g_chip.refuse_enables = 0x1u;
    chip_count();
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_deinit_baseband(dev);
    stop_log_end(&log);
    expect(name, rc == 0, "the power-down's own result");
    if (kind == kChipE4000) {
        expect(name, (g_chip.tuner[kE4kMaster1] & kE4kNormal) == 0, "the E4000 in standby");
    }
    expect(name, g_chip.enables == (has_standby ? 2 : 1), "two enables with a standby, one without");
    expect(name, incomplete_lines(&log, 0) == 0, "no summary line");
    expect(name, g_chip.demod_ctl == 0x20, "the demodulator powered off");
    if (kind == kChipR820t || kind == kChipR828d) {
        expect(name, chip_asleep_registers() == kStandbyCount, "the tuner asleep");
    }
    g_chip.refuse_enables = 0;
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* An E4000 whose every enable is refused (0008): the last attempt sends its standby all the same, but the E4000's
 * exit confirms nothing (it returns 0 whatever its writes did), so the enable's failure stays the result and the
 * summary line is printed. Here the enables are applied or not; either way the result is the same. */
static void
power_down_e4000_last_enable_refused(int applied) {
    const char* name = applied ? "power_down: an E4000 whose every enable is refused but applied"
                               : "power_down: an E4000 whose every enable is refused";
    rtlsdr_dev_t* dev = chip_open_as(name, kChipE4000);
    g_chip.refuse_enables = 0x7u;
    g_chip.enables_applied = applied;
    g_chip.repeater = 0;
    chip_count();
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_deinit_baseband(dev);
    stop_log_end(&log);
    expect(name, g_chip.enables == 3, "three enables");
    expect(name, rc == -1, "the enable's failure stands");
    expect(name, incomplete_lines(&log, -1) == 1, "one summary line, with the result");
    if (applied) {
        expect(name, (g_chip.tuner[kE4kMaster1] & kE4kNormal) == 0, "the standby was sent all the same");
    }
    expect(name, g_chip.demod_ctl == 0x20 && g_chip.repeater_at_power_off == 0,
           "the repeater off before the demodulator's power-off");
    g_chip.refuse_enables = 0;
    g_chip.enables_applied = 0;
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

/* The first enable never completes and the device wedges (0008): the later attempts' enables are refused at once, and
 * the last attempt does not send the standby to a wedged device; the keeper reports the wedge. Only where libusb bounds
 * the control and retires its handle. */
static void
power_down_wedged_at_enable(void) {
    const char* name = "power_down: the first enable never completes";
    rtlsdr_dev_t* dev = chip_open(name);
    chip_count();
    tb_control_rule(0, (kRepeaterReg << 8) | 0x20, kDemodWrite | kRepeaterPage, 0, TB_LOSE, 0);
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_deinit_baseband(dev);
    const int closed = rtlsdr_close(dev);
    stop_log_end(&log);
    expect(name, tb_control_rule_matched(), "the enable was lost");
    expect(name, rtlsdr_is_wedged(dev) == 1, "the device is wedged");
    expect(name, rc < 0, "the power-down's own result");
    expect(name, strstr(log.text, "i2c wr failed") == NULL, "no tuner exit run on the wedged device");
    expect(name, incomplete_lines(&log, 0) == 0, "no summary line for a wedged device");
    expect(name, closed == -ETIMEDOUT, "close keeps the device");
    expect(name, strstr(log.text, "rtlsdr: receiver wedged") != NULL, "the keeper reports the wedge");
    chip_done();
}

/* Every enable refused, yet each one applied, as when only the transfer's status was lost: the last attempt sends
 * the standby all the same, and it goes through. */
static void
power_down_enables_applied(void) {
    const char* name = "power_down: every enable refused but applied";
    rtlsdr_dev_t* dev = chip_open(name);
    g_chip.refuse_enables = 0x7u;
    g_chip.enables_applied = 1;
    g_chip.repeater = 0;
    chip_count();
    struct stop_log log;
    stop_log_begin(name, &log);
    const int rc = rtlsdr_deinit_baseband(dev);
    stop_log_end(&log);
    expect(name, g_chip.enables == 3, "three enables");
    expect(name, rc == 0, "the standby went through");
    expect(name, chip_asleep_registers() == kStandbyCount, "the tuner asleep");
    expect(name, incomplete_lines(&log, 0) == 0, "no summary line");
    expect(name, g_chip.demod_ctl == 0x20 && g_chip.repeater_at_power_off == 0,
           "the repeater off before the demodulator's power-off");
    g_chip.refuse_enables = 0;
    g_chip.enables_applied = 0;
    expect(name, rtlsdr_close(dev) == 0, "close");
    chip_done();
}

int
main(void) {
    /* libusb's own debug output, which a caller's LIBUSB_DEBUG turns on, would fill the stderr the cases read. */
    if (dsd_test_unsetenv("LIBUSB_DEBUG") != 0) {
        abort();
    }
    tb_start();
    device_strings();
    healthy_stop_restart_close();
    lost_bulk_completion_on_stop();
    failed_reap_while_streaming();
    /* A lost control wedges a device only where libusb bounds the control and retires its handle; a stock libusb
     * waits for it as upstream does. */
    if (kRetiringLibusb) {
        lost_control_during_stop();
        lost_control_while_streaming();
        lost_power_down_at_close();
        lost_control_at_open(0);
        lost_control_at_open(1);
    }
    close_during_no_device_resubmit();
    callback_paused_across_close();
    late_completion_through_other_context();
    late_backlog_after_held_callback();
    callback_held_before_first_cancel();
    urb_backlog_past_deadline(0);
    urb_backlog_past_deadline(1);
#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
    healthy_stop_cancels_nothing();
    silent_device_cancelled_after_period();
    failed_reap_during_finish();
#endif
    if (kRetiringLibusb) {
        lost_control_in_ignored_write(0);
        lost_control_in_ignored_write(1);
    }
    cancel_from_signal_handler();
#ifdef RTLSDR_OPEN_REPORTS_WEDGE
    lost_control_at_open_fd();
#endif
    power_down_cases();
    power_down_results();
    power_down_refused_power_off();
    power_down_fc0012(0);
    power_down_fc0012(1);
    power_down_enables_applied();
    power_down_dispatch(kChipR820t, "R820T", 1);
    power_down_dispatch(kChipR828d, "R828D", 1);
    power_down_dispatch(kChipE4000, "E4000", 1);
    power_down_dispatch(kChipFc0012, "FC0012", 0);
    power_down_dispatch(kChipFc0013, "FC0013", 0);
    power_down_dispatch(kChipFc2580, "FC2580", 0);
    power_down_e4000_last_enable_refused(0);
    power_down_e4000_last_enable_refused(1);
    power_down_init_incomplete(0);
    power_down_init_incomplete(1);
    power_down_cached_standby(0);
    power_down_cached_standby(1);
    power_down_after_unsent_init();
    direct_sampling_input_switch_asleep();
    if (kRetiringLibusb) {
        power_down_wedged_in_tuner_exit();
        power_down_wedged_in_power_off();
        power_down_wedged_at_enable();
    }
    tuner_failed_write_sent_again(0);
    tuner_failed_write_sent_again(1);
    tuner_partial_write_sent_again(0);
    tuner_partial_write_sent_again(1);
    tuner_masked_write_after_failed_write(0);
    tuner_masked_write_after_failed_write(1);
    tuner_r828d_input_switch_failed(0);
    tuner_r828d_input_switch_failed(1);
    for (int second = 0; second < 2; ++second) {
        tuner_v4_band_switch_failed(0, second);
        tuner_v4_band_switch_failed(1, second);
        tuner_v4l_band_switch_failed(0, second);
        tuner_v4l_band_switch_failed(1, second);
    }
    tuner_input_back_after_failed_switch(kChipR828d);
    tuner_input_back_after_failed_switch(kChipBlogV4);
    tuner_v4_cable2_switch_failed();
    tuner_input_back_after_failed_switch(kChipBlogV4l);
    tb_stop();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d expectation(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
