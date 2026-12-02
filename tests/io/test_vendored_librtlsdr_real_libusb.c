// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * librtlsdr's bounded transfer drain and wedge handling (0004-librtlsdr-bound-the-transfer-drain.patch), the vendored
 * Android copy (VENDORED_LIBRTLSDR_REAL_LIBUSB) and the desktop series (DESKTOP_LIBRTLSDR_REAL_LIBUSB), built as a
 * library on the real libusb core with the vendored libusb's retirement patch, over the test backend
 * (usb_test_backend.c). The device's completions can be lost (usbfs drops a completion whose copy to user memory
 * faults), held or delayed: the reader must end within RTLSDR_DRAIN_TIMEOUT_MS of the stop with -ETIMEDOUT and run no
 * sample callback after it returns, a wedged device must see no further USB I/O, every control must report the wedge
 * (also one that met it), and close must keep it, while a healthy device stops at once (also from a signal handler),
 * restarts and closes as before, powered down. The vendored copy (0006-librtlsdr-let-a-stopped-stream-finish.patch,
 * DSD_TEST_RTLSDR_STOP_FINISHES) first lets the transfers of a stopped stream finish for up to RTLSDR_FINISH_MS and
 * cancels only what is left, so a healthy stop cancels nothing; a stream that an error, a lost device or an empty pool
 * ended is cancelled at once, as in the desktop series.
 */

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

/* ---- what the backend saw of a stop ---- */

struct bulk_ops {
    int reaps;
    int cancels;
    int reaps_before_cancel; /* reaps before the first cancellation */
    long long first_reap_ms;
    long long first_cancel_ms;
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
            if (sum.reaps == 0) {
                sum.first_reap_ms = ops[i].ms;
            }
            sum.reaps++;
            sum.reaps_before_cancel += sum.cancels == 0;
        } else {
            if (sum.cancels == 0) {
                sum.first_cancel_ms = ops[i].ms;
            }
            sum.cancels++;
        }
    }
    return sum;
}

/* What the reader printed on stderr during a stop; echoed to the real stderr once collected. */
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

#endif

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

/* Stops a stream whose transfers are out (transfers_out()) and wakes the reader, which waits in a poll that nothing
 * completes: one transfer completes, so the reader sees the stop at once, with the others still out. Returns once the
 * event pass that took that completion has returned: the reader has left its stream, and nothing the case completes
 * from here on goes to that pass. */
static void
stop_parked_stream(const char* name, rtlsdr_dev_t* dev) {
    const int reaped = tb_get_counts().reaped;
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
    expect(name, tb_complete_one_bulk(), "one transfer completes");
    /* The reader may start its next pass at once, so the two are seen together, once. */
    const long long deadline = now_ms() + kWaitMs;
    int returned = 0;
    while (!returned && now_ms() < deadline) {
        returned = tb_get_counts().reaped > reaped && tb_passes_under_way() == 0;
        if (!returned) {
            dsd_sleep_us(500);
        }
    }
    expect(name, returned, "the reader took that completion, and its event pass returned");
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
    pthread_mutex_unlock(&r->mu);
    expect(name, tb_complete_one_bulk(), "one transfer completes");
    pthread_mutex_lock(&r->mu);
    while (!r->paused && !r->returned) {
        pthread_cond_wait(&r->cv, &r->mu);
    }
    pthread_mutex_unlock(&r->mu);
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
 * then ends at once with -ETIMEDOUT. The device sends nothing after the stop, and the control starts once the reader
 * has cancelled its transfers (after the period they had to finish, in the vendored copy), so it meets the drain. */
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
    stop_parked_stream(name, dev);
    const long long deadline = now_ms() + kWaitMs;
    while (tb_held_count() < kBufNum - 1 && now_ms() < deadline) {
        dsd_sleep_us(500);
    }
    expect(name, tb_held_count() == kBufNum - 1, "every transfer still out was cancelled, and held");
    pthread_t controller;
    struct control_call call;
    start_control(&controller, &call, dev);
    (void)pthread_join(controller, NULL);
    expect(name, call.rc != 0, "the control fails");
    expect(name, call.took_ms >= kCtrlTimeoutMs + kGraceMs - 50, "at its timeout plus the grace");
    expect(name, reader_join(&r) == -ETIMEDOUT, "the reader returns -ETIMEDOUT");
    expect(name, r.returned_ms - bulk_ops().first_cancel_ms < kDrainMs - 200,
           "the retired handle ended the drain before its deadline");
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
    reader_start(&r, dev, 0);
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
    /* a lost device ends the stream with no period to finish: its transfers are cancelled, and held */
    const long long held_by = now_ms() + kWaitMs;
    while (tb_held_count() < kBufNum - 1 && now_ms() < held_by) {
        dsd_sleep_us(500);
    }
    expect(name, tb_held_count() == kBufNum - 1, "the transfers still out were cancelled");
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
    const long long stop = now_ms();
    stop_parked_stream(name, dev);
    expect(name, reader_join(&r) == 0, "a healthy stop");
    expect(name, r.returned_ms - stop >= kDrainMs + kLateMs / 3 - 50, "the hold after the first cancellation came");
    expect(name, !rtlsdr_is_wedged(dev), "the device is not wedged");
    reader_destroy(&r);
    expect(name, rtlsdr_close(dev) == 0, "close");
}

/* A stream that an error ended gets no period to finish: an event poll fails while the transfers are out (the
 * completion it woke for stays queued), and the reader cancels every transfer, with nothing taken before, and returns
 * the error. (That no poll comes between is VENDORED_LIBRTLSDR_TRANSFERS'.) */
static void
stream_error_cancels_at_once(void) {
    const char* name = "stream_error_cancels_at_once";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    transfers_out(name);
    tb_clear_bulk_ops();
    struct stop_log log;
    stop_log_begin(name, &log);
    tb_fail_next_event_pass(LIBUSB_ERROR_PIPE);
    expect(name, tb_complete_one_bulk(), "one transfer completes");
    const int rc = reader_join(&r);
    stop_log_end(&log);
    const struct bulk_ops ops = bulk_ops();
    expect(name, rc == LIBUSB_ERROR_PIPE, "the reader returns the event error");
    expect(name, ops.cancels == kBufNum && ops.reaps_before_cancel == 0, "every transfer cancelled, none taken first");
    expect(name, !any_finish_line(&log), "no period to finish");
    expect_no_late_samples(name, &r);
    reader_destroy(&r);
    expect(name, rtlsdr_close(dev) == 0, "close");
}

/* Nor does a stream that ran out of transfers: every resubmission is refused, and the reader returns -1, with nothing
 * left to cancel or to wait for. */
static void
no_transfer_left_returns_at_once(void) {
    const char* name = "no_transfer_left_returns_at_once";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    tb_clear_bulk_ops();
    struct stop_log log;
    stop_log_begin(name, &log);
    tb_refuse_bulk_submits_after(0, LIBUSB_ERROR_IO);
    const int rc = reader_join(&r);
    stop_log_end(&log);
    expect(name, rc == -1, "the reader returns -1");
    expect(name, bulk_ops().cancels == 0, "nothing to cancel");
    expect(name, !any_finish_line(&log), "no period to finish");
    reader_destroy(&r);
    tb_allow_bulk_submits();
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
    struct stop_log log;
    stop_log_begin(name, &log);
    stop_in_callback(name, dev, &r);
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

/* A device that sends nothing after the stop: the reader waits out the period, then cancels every transfer, says so
 * once, and the stop ends with 0. */
static void
silent_device_cancelled_after_period(void) {
    const char* name = "silent_device_cancelled_after_period";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    transfers_out(name);
    tb_clear_bulk_ops();
    struct stop_log log;
    stop_log_begin(name, &log);
    expect(name, rtlsdr_cancel_async(dev) == 0, "cancel");
    const int rc = reader_join(&r);
    stop_log_end(&log);
    long n = 0;
    long m = 0;
    long t = 0;
    expect(name, finish_line_count(&log) == 1, "one line of the wait's");
    expect(name, finish_line(&log, "period over", &n, &m, &t), "the period-over line");
    expect(name, n == kBufNum && m == kBufNum, "every transfer out, from the start of the wait to its end");
    expect(name, t >= kFinishMs, "once the period was over");
    const struct bulk_ops ops = bulk_ops();
    expect(name, ops.cancels == kBufNum && ops.reaps_before_cancel == 0, "every transfer cancelled");
    expect(name, rc == 0, "the stop ends with 0");
    expect_no_late_samples(name, &r);
    reader_destroy(&r);
    expect(name, rtlsdr_close(dev) == 0, "close");
}

/* A device that stops sending part-way: three of the seven transfers still out have completed when the wait begins,
 * and the other four never do. The three are taken with no cancellation, and the four are cancelled once the period
 * is over, with one line saying four of seven. */
static void
device_stops_part_way(void) {
    const char* name = "device_stops_part_way";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    struct stop_log log;
    stop_log_begin(name, &log);
    stop_in_callback(name, dev, &r);
    expect(name, complete_bulk(3) == 3, "three complete");
    reader_release(&r);
    const int rc = reader_join(&r);
    stop_log_end(&log);
    long n = 0;
    long m = 0;
    long t = 0;
    expect(name, finish_line_count(&log) == 1, "one line of the wait's");
    expect(name, finish_line(&log, "period over", &n, &m, &t), "the period-over line");
    expect(name, n == kBufNum - 4 && m == kBufNum - 1, "four of the seven not back");
    expect(name, t >= kFinishMs, "once the period was over");
    const struct bulk_ops ops = bulk_ops();
    expect(name, ops.reaps_before_cancel == 4, "the stopping one and the three taken before any cancellation");
    expect(name, ops.cancels == kBufNum - 4, "only the four cancelled");
    expect(name, rc == 0, "the stop ends with 0");
    reader_destroy(&r);
    expect(name, rtlsdr_close(dev) == 0, "close");
}

/* The seven transfers still out have completed, and the wait's first poll is held past the end of the period and
 * reaps nothing: the reader's last pass, which does not block, takes them, and nothing is cancelled. */
static void
completions_after_last_poll(void) {
    const char* name = "completions_after_last_poll";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    struct stop_log log;
    stop_log_begin(name, &log);
    stop_in_callback(name, dev, &r);
    tb_hold_back_next_passes(1, kFinishMs + 100);
    expect(name, complete_bulk(kBufNum) == kBufNum - 1, "the seven still out complete");
    reader_release(&r);
    const int rc = reader_join(&r);
    stop_log_end(&log);
    const struct bulk_ops ops = bulk_ops();
    expect(name, ops.cancels == 0, "the last pass took them before any cancellation");
    expect(name, ops.reaps == kBufNum, "every transfer came back");
    expect(name, !any_finish_line(&log), "nothing to report");
    expect(name, rc == 0, "a healthy stop");
    reader_destroy(&r);
    expect(name, rtlsdr_close(dev) == 0, "close");
}

static volatile sig_atomic_t g_poll_signalled;

static void
on_poll_signal(int sig) {
    (void)sig;
    g_poll_signalled = 1;
}

/* A smoke check of a real signal during the wait: the reader is signalled while its transfers are out, and the stop
 * still ends with 0 and reports no event error. Where the signal lands is not asserted; that an interrupted poll is no
 * error and keeps the deadline is VENDORED_LIBRTLSDR_TRANSFERS'. */
static void
signal_during_finish(void) {
    const char* name = "signal_during_finish";
    rtlsdr_dev_t* dev = open_case(name);
    struct sigaction sa;
    struct sigaction old;
    DSD_MEMSET(&sa, 0, sizeof(sa));
    sa.sa_handler = on_poll_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, &old) != 0) {
        abort();
    }
    g_poll_signalled = 0;
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    transfers_out(name);
    struct stop_log log;
    stop_log_begin(name, &log);
    stop_parked_stream(name, dev);
    expect(name, pthread_kill(r.thread, SIGUSR1) == 0, "signal the reader");
    dsd_sleep_us(50000); /* time for the signal to land, most likely in a poll of the wait */
    tb_set_bulk_streaming(1);
    const int rc = reader_join(&r);
    stop_log_end(&log);
    (void)sigaction(SIGUSR1, &old, NULL);
    expect(name, g_poll_signalled == 1, "the signal came");
    expect(name, rc == 0, "a healthy stop");
    expect(name, strstr(log.text, "(event rc=") == NULL, "no event error reported");
    expect(name, !rtlsdr_is_wedged(dev), "the device is not wedged");
    reader_destroy(&r);
    expect(name, rtlsdr_close(dev) == 0, "close");
}

/* The wait's first poll fails, with a completion ready that it leaves queued: the reader says so, with the seven
 * still out, and cancels them; the drain takes everything back, and the stop ends with 0: the error is the drain's,
 * not the stream's. */
static void
event_error_during_finish(void) {
    const char* name = "event_error_during_finish";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    struct stop_log log;
    stop_log_begin(name, &log);
    stop_in_callback(name, dev, &r);
    tb_fail_next_event_pass(LIBUSB_ERROR_IO);
    expect(name, complete_bulk(1) == 1, "one transfer completes");
    reader_release(&r);
    const int rc = reader_join(&r);
    stop_log_end(&log);
    long n = 0;
    long m = 0;
    long t = 0;
    expect(name, finish_line_count(&log) == 1, "one line of the wait's");
    expect(name, finish_line(&log, "event rc=-1", &n, &m, &t), "the event-error line");
    expect(name, n == kBufNum - 1 && m == kBufNum - 1, "the queued completion still out");
    expect(name, bulk_ops().reaps_before_cancel == 1, "the failed poll took nothing");
    expect(name, rc == 0, "the stop ends with 0");
    expect(name, !rtlsdr_is_wedged(dev), "the device is not wedged");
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
    struct stop_log log;
    stop_log_begin(name, &log);
    stop_in_callback(name, dev, &r);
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

/* The device is unplugged during the wait: a transfer comes back NO_DEVICE, the reader says nothing of its own (the
 * lost device reports itself), cancels the six still out and returns -1. */
static void
lost_device_during_finish(void) {
    const char* name = "lost_device_during_finish";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    struct stop_log log;
    stop_log_begin(name, &log);
    stop_in_callback(name, dev, &r);
    expect(name, tb_complete_one_bulk_as(LIBUSB_TRANSFER_NO_DEVICE), "a transfer comes back NO_DEVICE");
    reader_release(&r);
    const int rc = reader_join(&r);
    stop_log_end(&log);
    expect(name, rc == -1, "the reader reports the lost device");
    expect(name, bulk_ops().cancels == kBufNum - 2, "the rest cancelled");
    expect(name, !any_finish_line(&log), "no line of the wait's own");
    reader_destroy(&r);
    expect(name, rtlsdr_close(dev) == 0, "close");
}

/* During the wait a second stop finds nothing to cancel, and a close from another thread stays blocked while the
 * reader's transfers are out and their cancellations held. Once they come back, the reader returns 0 and close
 * returns 0, after their release. */
static void
second_stop_and_close_during_finish(void) {
    const char* name = "second_stop_and_close_during_finish";
    rtlsdr_dev_t* dev = open_case(name);
    struct reader r;
    reader_start(&r, dev, 0);
    expect(name, reader_wait_samples(&r, 50), "samples");
    transfers_out(name);
    tb_hold_next_bulk_cancels(kBufNum);
    stop_parked_stream(name, dev);
    expect(name, rtlsdr_cancel_async(dev) == -2, "a second stop finds the stream stopping");
    pthread_t closer;
    struct close_call call = {dev, 1, 0, 0, PTHREAD_MUTEX_INITIALIZER};
    if (pthread_create(&closer, NULL, close_main, &call) != 0) {
        abort();
    }
    dsd_sleep_us(100000);
    expect(name, !reader_returned(&r), "the reader still waits for its transfers");
    expect(name, !close_done(&call), "close waits while they are out");
    const long long released = now_ms();
    tb_hold_next_bulk_cancels(0);
    tb_set_bulk_streaming(1);
    tb_release_held();
    (void)pthread_join(closer, NULL);
    expect(name, reader_join(&r) == 0, "a healthy stop");
    expect(name, call.rc == 0, "close");
    expect(name, call.done_ms >= released, "close returned after the transfers were released");
    reader_destroy(&r);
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

int
main(void) {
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
    stream_error_cancels_at_once();
    no_transfer_left_returns_at_once();
#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
    healthy_stop_cancels_nothing();
    silent_device_cancelled_after_period();
    device_stops_part_way();
    completions_after_last_poll();
    signal_during_finish();
    event_error_during_finish();
    failed_reap_during_finish();
    lost_device_during_finish();
    second_stop_and_close_during_finish();
#endif
    if (kRetiringLibusb) {
        lost_control_in_ignored_write(0);
        lost_control_in_ignored_write(1);
    }
    cancel_from_signal_handler();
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
