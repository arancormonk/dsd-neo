// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * libairspy's bounded transfer drain and wedge handling (0002-libairspy-bound-the-transfer-drain.patch), the vendored
 * Android copy (VENDORED_LIBAIRSPY_REAL_LIBUSB) and the desktop series (DESKTOP_LIBAIRSPY_REAL_LIBUSB), built as a
 * library on the real libusb core with the vendored libusb's retirement patch, over the test backend
 * (usb_test_backend.c). A stop, close, packing change or restart that meets a lost completion must return
 * AIRSPY_ERROR_WEDGED in preference to any other error, within AIRSPY_DRAIN_TIMEOUT_MS of the stop's first
 * cancellation, and after joining the transfer and consumer threads, so no sample callback runs once it returned; a
 * wedged device must see no further USB I/O and close must keep it. A healthy device streams, stops and closes as
 * before, also when the consumer returns only after the drain's deadline.
 */

#include "usb_test_backend.h"

#include <airspy.h>
#include <airspy_commands.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <libusb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(DSD_TEST_STOCK_LIBUSB) && defined(LIBUSB_HAS_RETIRE_DEVICE_HANDLE)
#error "the _STOCK build must see libusb.h through tests/io/stock_libusb, without the retirement extension"
#endif

struct airspy_device;

#ifndef AIRSPY_HAS_WEDGE_QUERY
#error "airspy.h declares airspy_is_wedged() with 0002-libairspy-bound-the-transfer-drain.patch"
#endif

enum {
    kDrainMs = AIRSPY_DRAIN_TIMEOUT_MS,
    kLateMs = AIRSPY_DRAIN_LATE_MS, /* the late window past the drain's deadline */
    kGraceMs = LIBUSB_SYNC_CONTROL_GRACE_MS,
    kCtrlTimeoutMs = 500, /* libairspy's LIBUSB_CTRL_TIMEOUT_MS */
    kWaitMs = 5000,
    kSerial = 0x12345678,
};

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

/* The firmware's sample rate list, which the open reads: its length, then the rates. */
static int
airspy_control(const struct tb_control_request* rq, unsigned char* data) {
    static const uint32_t kRates[2] = {10000000u, 2500000u};
    if (rq->b_request != AIRSPY_GET_SAMPLERATES) {
        return TB_UNHANDLED;
    }
    if (rq->w_index == 0) {
        const uint32_t count = 2;
        DSD_MEMCPY(data, &count, sizeof(count));
        return (int)sizeof(count);
    }
    DSD_MEMCPY(data, kRates, sizeof(kRates));
    return (int)sizeof(kRates);
}

/* ---- the consumer's sample callback ---- */

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_samples;
static int g_pause_at; /* the callback blocks at this count until released; 0: never */
static int g_paused;
static int g_release;
static int g_calls_from_callback; /* the paused callback, once released, calls the library itself (2: a stop only) */
static int g_callback_stop_rc = 1;
static long long g_callback_stop_ms;
static int g_callback_finished;
static int g_callback_rc[6];
static int g_callback_done;

/* Conversion filters for the setters that replace a converter */
static const float kFilterFloat[3] = {0.25f, 0.5f, 0.25f};
static const int16_t kFilterInt16[3] = {8192, 16384, 8192};

static int
on_samples(airspy_transfer* transfer) {
    pthread_mutex_lock(&g_mu);
    g_samples++;
    int from_callback = 0;
    if (g_pause_at > 0 && g_samples == g_pause_at) {
        g_paused = 1;
        pthread_cond_broadcast(&g_cv);
        while (!g_release) {
            pthread_cond_wait(&g_cv, &g_mu);
        }
        g_paused = 0;
        from_callback = g_calls_from_callback;
    }
    pthread_mutex_unlock(&g_mu);
    if (from_callback == 2) {
        /* the application stops the stream from its own sample callback */
        const long long start = now_ms();
        const int rc = airspy_stop_rx(transfer->device);
        const long long took = now_ms() - start;
        pthread_mutex_lock(&g_mu);
        g_callback_stop_rc = rc;
        g_callback_stop_ms = took;
        pthread_mutex_unlock(&g_mu);
    } else if (from_callback) {
        /* the application calls the library from its own sample callback, on the consumer thread */
        int rc[6];
        rc[0] = airspy_set_conversion_filter_float32(transfer->device, kFilterFloat, 3);
        rc[1] = airspy_set_conversion_filter_int16(transfer->device, kFilterInt16, 3);
        rc[2] = airspy_set_packing(transfer->device, 1);
        rc[3] = airspy_start_rx(transfer->device, on_samples, NULL);
        rc[4] = airspy_close(transfer->device);
        rc[5] = airspy_stop_rx(transfer->device); /* never joins the calling consumer */
        pthread_mutex_lock(&g_mu);
        DSD_MEMCPY(g_callback_rc, rc, sizeof(rc));
        g_callback_done = 1;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
    }
    if (from_callback) {
        pthread_mutex_lock(&g_mu);
        g_callback_finished = 1; /* the callback's last step */
        pthread_mutex_unlock(&g_mu);
    }
    return 0;
}

static int
samples(void) {
    pthread_mutex_lock(&g_mu);
    const int count = g_samples;
    pthread_mutex_unlock(&g_mu);
    return count;
}

static int
wait_samples(int count) {
    const long long deadline = now_ms() + kWaitMs;
    while (samples() < count) {
        if (now_ms() > deadline) {
            return 0;
        }
        dsd_sleep_us(1000);
    }
    return 1;
}

static void
release_consumer(void) {
    pthread_mutex_lock(&g_mu);
    g_release = 1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

/* ---- cases ---- */

/* The device stops streaming and every transfer is out (each comes back only through its cancellation), so a rule for
 * the next cancellations meets transfers however the threads were scheduled. */
static void
transfers_out(void) {
    tb_set_bulk_streaming(0);
    dsd_sleep_us(100000);
}

static struct airspy_device*
open_case(const char* name) {
    tb_reset();
    pthread_mutex_lock(&g_mu);
    g_samples = 0;
    g_pause_at = 0;
    g_paused = 0;
    g_release = 0;
    g_calls_from_callback = 0;
    g_callback_done = 0;
    g_callback_stop_rc = 1;
    g_callback_stop_ms = 0;
    g_callback_finished = 0;
    pthread_mutex_unlock(&g_mu);
    struct airspy_device* dev = NULL;
    const int rc = airspy_open_sn(&dev, kSerial);
    if (rc != AIRSPY_SUCCESS || !dev) {
        DSD_FPRINTF(stderr, "%s: airspy_open_sn failed (%d)\n", name, rc);
        abort();
    }
    (void)airspy_set_sample_type(dev, AIRSPY_SAMPLE_RAW);
    expect(name, !airspy_is_wedged(dev), "a fresh device is not wedged");
    return dev;
}

static void
stream(const char* name, struct airspy_device* dev) {
    const int base = samples();
    expect(name, airspy_start_rx(dev, on_samples, NULL) == AIRSPY_SUCCESS, "start");
    expect(name, wait_samples(base + 20), "samples");
}

/* What a wedged device must show once the call under test returned @p rc: AIRSPY_ERROR_WEDGED, no sample callback
 * after the return, and no further USB I/O: a second stop, a start, a packing change, a control and close each fail
 * at once, and close keeps the device (no interface release, no handle close) and stays callable. */
static void
expect_wedged(const char* name, struct airspy_device* dev, int rc, const char* what) {
    expect(name, rc == AIRSPY_ERROR_WEDGED, what);
    expect(name, airspy_is_wedged(dev) == 1, "the device is wedged");
    expect(name, !airspy_is_streaming(dev), "not streaming");
    const int count = samples();
    dsd_sleep_us(100000);
    expect(name, samples() == count, "no sample callback after the wedge was reported");
    const struct tb_counts before = tb_get_counts();
    expect(name, airspy_stop_rx(dev) == AIRSPY_ERROR_WEDGED, "a second stop returns the wedge");
    expect(name, airspy_start_rx(dev, on_samples, NULL) == AIRSPY_ERROR_WEDGED, "a start returns the wedge");
    expect(name, airspy_set_packing(dev, 1) == AIRSPY_ERROR_WEDGED, "a packing change returns the wedge");
    expect(name, airspy_set_sample_type(dev, AIRSPY_SAMPLE_INT16_IQ) == AIRSPY_ERROR_WEDGED,
           "a sample type change returns the wedge");
    expect(name, airspy_set_conversion_filter_float32(dev, kFilterFloat, 3) == AIRSPY_ERROR_WEDGED,
           "a float filter change returns the wedge");
    expect(name, airspy_set_conversion_filter_int16(dev, kFilterInt16, 3) == AIRSPY_ERROR_WEDGED,
           "an int16 filter change returns the wedge");
    expect(name, airspy_set_freq(dev, 100000000u) != AIRSPY_SUCCESS, "a control fails");
    expect(name, airspy_close(dev) == AIRSPY_ERROR_WEDGED, "close keeps the device");
    expect(name, airspy_close(dev) == AIRSPY_ERROR_WEDGED, "a repeated close keeps it too");
    const struct tb_counts after = tb_get_counts();
    expect(name, memcmp(&before, &after, sizeof(before)) == 0, "no backend operation once wedged");
}

static void
healthy_stream_stop_close(void) {
    const char* name = "healthy_stream_stop_close";
    struct airspy_device* dev = open_case(name);
    for (int run = 0; run < 2; ++run) {
        stream(name, dev);
        expect(name, airspy_stop_rx(dev) == AIRSPY_SUCCESS, "stop");
        const int count = samples();
        dsd_sleep_us(50000);
        expect(name, samples() == count, "no sample callback after the stop");
    }
    expect(name, airspy_set_packing(dev, 1) == AIRSPY_SUCCESS, "a packing change on an idle device");
    stream(name, dev);
    expect(name, airspy_close(dev) == AIRSPY_SUCCESS, "close stops and closes");
    const struct tb_counts counts = tb_get_counts();
    expect(name, counts.releases == 1 && counts.closes == 1, "interface released and handle closed");
}

/* A stop, and one cancelled transfer never comes back; in the second run the receiver-off request fails too, and the
 * wedge must take precedence over that error. */
static void
lost_completion_on_stop(int receiver_off_fails) {
    const char* name =
        receiver_off_fails ? "lost_completion_on_stop (receiver-off fails too)" : "lost_completion_on_stop";
    struct airspy_device* dev = open_case(name);
    stream(name, dev);
    if (receiver_off_fails) {
        tb_control_rule(AIRSPY_RECEIVER_MODE, RECEIVER_MODE_OFF, -1, 0, TB_STALL, 0);
    }
    transfers_out();
    tb_lose_next_bulk_cancels(1);
    const long long start = now_ms();
    const int rc = airspy_stop_rx(dev);
    const long long took = now_ms() - start;
    expect(name, took >= kDrainMs - 50 && took < kDrainMs + 2000, "the drain ended at its deadline");
    expect(name, !receiver_off_fails || tb_control_rule_matched(), "the receiver-off request failed");
    expect_wedged(name, dev, rc, "the stop returns the wedge");
}

/* Close stops by itself and meets the lost completion: it must decide after its stop, before it frees anything. */
static void
close_discovers_wedge(void) {
    const char* name = "close_discovers_wedge";
    struct airspy_device* dev = open_case(name);
    stream(name, dev);
    transfers_out();
    tb_lose_next_bulk_cancels(1);
    const int rc = airspy_close(dev);
    const struct tb_counts counts = tb_get_counts();
    expect(name, counts.releases == 0 && counts.closes == 0, "no interface release, no handle close");
    expect_wedged(name, dev, rc, "close returns the wedge");
}

/* A stream that ends by itself (a resubmission refused), with a cancelled transfer lost: the packing change, and in the
 * second run a restart, reap it first, and must return the wedge rather than free or resubmit the transfers. */
static void
ended_stream_with_lost_completion(int restart) {
    const char* name =
        restart ? "ended_stream_with_lost_completion (restart)" : "ended_stream_with_lost_completion (packing change)";
    struct airspy_device* dev = open_case(name);
    stream(name, dev);
    transfers_out();
    tb_lose_next_bulk_cancels(1);
    tb_refuse_bulk_submits_after(0, LIBUSB_ERROR_IO); /* the next resubmission is refused */
    expect(name, tb_complete_one_bulk(), "one transfer completes, and its resubmission is refused");
    const long long deadline = now_ms() + kWaitMs;
    while (airspy_is_streaming(dev) && now_ms() < deadline) {
        dsd_sleep_us(1000);
    }
    expect(name, !airspy_is_streaming(dev), "the stream ended by itself");
    const int rc = restart ? airspy_start_rx(dev, on_samples, NULL) : airspy_set_packing(dev, 1);
    expect_wedged(name, dev, rc, restart ? "the restart returns the wedge" : "the packing change returns the wedge");
}

struct call {
    struct airspy_device* dev;
    int rc;
    int done;
    long long took_ms;
    int callback_finished_at_return; /* a stop: whether the sample callback had finished when it returned */
};

static void*
set_freq_main(void* arg) {
    struct call* call = arg;
    const long long start = now_ms();
    call->rc = airspy_set_freq(call->dev, 100000000u);
    call->took_ms = now_ms() - start;
    return NULL;
}

static void*
stop_main(void* arg) {
    struct call* call = arg;
    const int rc = airspy_stop_rx(call->dev);
    pthread_mutex_lock(&g_mu);
    call->rc = rc;
    call->done = 1;
    call->callback_finished_at_return = g_callback_finished;
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

/* A control transfer's completion is lost while streaming, with the consumer inside the application's sample callback.
 * Once libusb retires the handle the stream ends by itself; the stop must still wait for the consumer, return the
 * wedge, and let no sample callback run after it. */
static void
lost_control_with_paused_consumer(void) {
    const char* name = "lost_control_with_paused_consumer";
    struct airspy_device* dev = open_case(name);
    pthread_mutex_lock(&g_mu);
    g_pause_at = 30;
    pthread_mutex_unlock(&g_mu);
    stream(name, dev);
    pthread_mutex_lock(&g_mu);
    while (!g_paused) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    pthread_mutex_unlock(&g_mu);

    tb_control_rule(AIRSPY_SET_FREQ, -1, -1, 0, TB_LOSE, 0);
    struct call control = {dev, 0, 0, 0, 0};
    pthread_t controller;
    if (pthread_create(&controller, NULL, set_freq_main, &control) != 0) {
        abort();
    }
    (void)pthread_join(controller, NULL);
    expect(name, control.rc != AIRSPY_SUCCESS, "the control fails");
    expect(name, control.took_ms >= kCtrlTimeoutMs + kGraceMs - 50, "at its timeout plus the grace");
    expect(name, airspy_is_wedged(dev) == 1, "the device is wedged");

    struct call stop = {dev, 0, 0, 0, 0};
    pthread_t stopper;
    if (pthread_create(&stopper, NULL, stop_main, &stop) != 0) {
        abort();
    }
    dsd_sleep_us(150000);
    pthread_mutex_lock(&g_mu);
    const int stopped_early = stop.done;
    pthread_mutex_unlock(&g_mu);
    expect(name, !stopped_early, "the stop waits for the consumer");
    release_consumer();
    (void)pthread_join(stopper, NULL);
    expect_wedged(name, dev, stop.rc, "the stop returns the wedge");
}

/* The consumer is inside the application's sample callback when the stop comes, and returns only a second later; one
 * cancelled transfer never comes back. The stop still joins the consumer, but its drain's deadline counts from its
 * first cancellation, not from the joins. */
static void
slow_consumer_lost_completion(void) {
    const char* name = "slow_consumer_lost_completion";
    struct airspy_device* dev = open_case(name);
    pthread_mutex_lock(&g_mu);
    g_pause_at = 30;
    pthread_mutex_unlock(&g_mu);
    stream(name, dev);
    pthread_mutex_lock(&g_mu);
    while (!g_paused) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    pthread_mutex_unlock(&g_mu);
    transfers_out();
    tb_lose_next_bulk_cancels(1);
    struct call stop = {dev, 0, 0, 0, 0};
    const long long start = now_ms();
    pthread_t stopper;
    if (pthread_create(&stopper, NULL, stop_main, &stop) != 0) {
        abort();
    }
    dsd_sleep_us(1000000U);
    release_consumer();
    (void)pthread_join(stopper, NULL);
    const long long took = now_ms() - start;
    expect(name, took >= kDrainMs + kLateMs - 50, "the drain waited out its deadline and the late window");
    expect(name, took < kDrainMs + kLateMs + 400,
           "a deadline counted from the stop's first cancellation, through the joins");
    expect_wedged(name, dev, stop.rc, "the stop returns the wedge");
}

/* The consumer returns only after the drain's deadline, within its late window, and every cancelled transfer came back
 * meanwhile, more of them than one event pass reaps: the stop's polls in the late window take them all, and the device
 * is healthy. */
static void
slow_consumer_past_deadline(int past_window) {
    const char* name =
        past_window ? "slow_consumer_past_deadline (past the late window)" : "slow_consumer_past_deadline";
    struct airspy_device* dev = open_case(name);
    /* more completions than one event pass takes (two per pass here) */
    tb_set_reap_limit(2);
    pthread_mutex_lock(&g_mu);
    g_pause_at = 30;
    pthread_mutex_unlock(&g_mu);
    stream(name, dev);
    pthread_mutex_lock(&g_mu);
    while (!g_paused) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    pthread_mutex_unlock(&g_mu);
    struct call stop = {dev, 0, 0, 0, 0};
    pthread_t stopper;
    if (pthread_create(&stopper, NULL, stop_main, &stop) != 0) {
        abort();
    }
    /* past the deadline, within the late window; or past the window too, when the stop has drained the transfers
     * while it waited for the consumer */
    dsd_sleep_us((uint64_t)(past_window ? kDrainMs + kLateMs + 500 : kDrainMs + kLateMs / 3) * 1000U);
    release_consumer();
    (void)pthread_join(stopper, NULL);
    expect(name, stop.rc == AIRSPY_SUCCESS, "the stop succeeds");
    expect(name, !airspy_is_wedged(dev), "the device is not wedged");
    stream(name, dev);
    expect(name, airspy_close(dev) == AIRSPY_SUCCESS, "close");
}

/* Transfers of 16 URBs, and usbfs hands back 10 per pass here, in the second run one URB of each transfer in turn: the
 * event pass right after the stop's first cancellation holds its thread past the drain's deadline, into the late
 * window, so the drain's polls there reap URBs, and for a while partly reaped transfers only. They must go on until the
 * late window ends, and the stop is healthy. */
static void
urb_backlog_past_deadline(int interleaved) {
    const char* name = interleaved ? "urb_backlog_past_deadline (interleaved)" : "urb_backlog_past_deadline";
    struct airspy_device* dev = open_case(name);
    tb_set_bulk_urb_bytes(16384);
    tb_set_urb_interleave(interleaved);
    tb_set_reap_limit(10);
    stream(name, dev);
    tb_delay_events_after_next_bulk_cancel(kDrainMs + kLateMs / 3);
    const int rc = airspy_stop_rx(dev);
    expect(name, rc == AIRSPY_SUCCESS, "the stop succeeds");
    expect(name, !airspy_is_wedged(dev), "the device is not wedged");
    expect(name, airspy_close(dev) == AIRSPY_SUCCESS, "close");
}

struct filter_call {
    struct airspy_device* dev;
    int int16;
    int rc;
    int done;
};

static void*
filter_main(void* arg) {
    struct filter_call* call = arg;
    const int rc = call->int16 ? airspy_set_conversion_filter_int16(call->dev, kFilterInt16, 3)
                               : airspy_set_conversion_filter_float32(call->dev, kFilterFloat, 3);
    pthread_mutex_lock(&g_mu);
    call->rc = rc;
    call->done = 1;
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

/* The stream ends by itself (a resubmission refused) while the consumer is inside the application's sample callback:
 * a filter change replaces a converter that consumer uses, so it must first join the consumer, as a start does. */
static void
filter_change_joins_ended_stream(int int16) {
    const char* name = int16 ? "filter_change_joins_ended_stream (int16)" : "filter_change_joins_ended_stream (float)";
    struct airspy_device* dev = open_case(name);
    pthread_mutex_lock(&g_mu);
    g_pause_at = 30;
    pthread_mutex_unlock(&g_mu);
    stream(name, dev);
    pthread_mutex_lock(&g_mu);
    while (!g_paused) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    pthread_mutex_unlock(&g_mu);
    tb_refuse_bulk_submits_after(1, LIBUSB_ERROR_IO);
    const long long deadline = now_ms() + kWaitMs;
    while (airspy_is_streaming(dev) && now_ms() < deadline) {
        dsd_sleep_us(1000);
    }
    expect(name, !airspy_is_streaming(dev), "the stream ended by itself");
    struct filter_call call = {dev, int16, 1, 0};
    pthread_t setter;
    if (pthread_create(&setter, NULL, filter_main, &call) != 0) {
        abort();
    }
    dsd_sleep_us(150000);
    pthread_mutex_lock(&g_mu);
    const int early = call.done;
    pthread_mutex_unlock(&g_mu);
    expect(name, !early, "the filter change waits for the consumer");
    release_consumer();
    (void)pthread_join(setter, NULL);
    expect(name, call.rc == AIRSPY_SUCCESS, "the filter change succeeds");
    expect(name, !airspy_is_wedged(dev), "the device is not wedged");
    tb_allow_bulk_submits();
    stream(name, dev);
    expect(name, airspy_close(dev) == AIRSPY_SUCCESS, "close");
}

/* A stop from another thread drains a healthy stream while the consumer is held inside the application's sample
 * callback, so the stop has already cleared its stop request and the streaming flag and waits for the consumer. Every
 * other call that tears the stream down or replaces what the consumer uses (both filter setters, a packing change, a
 * start, a second stop and close) must answer AIRSPY_ERROR_BUSY at once rather than join the same threads a second
 * time; once the stop returns they work as usual. */
static void
calls_during_a_stop(void) {
    const char* name = "calls_during_a_stop";
    struct airspy_device* dev = open_case(name);
    pthread_mutex_lock(&g_mu);
    g_pause_at = 30;
    pthread_mutex_unlock(&g_mu);
    stream(name, dev);
    pthread_mutex_lock(&g_mu);
    while (!g_paused) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    pthread_mutex_unlock(&g_mu);
    struct call stop = {dev, 0, 0, 0, 0};
    pthread_t stopper;
    if (pthread_create(&stopper, NULL, stop_main, &stop) != 0) {
        abort();
    }
    const long long stopping_by = now_ms() + kWaitMs;
    while (airspy_is_streaming(dev) && now_ms() < stopping_by) {
        dsd_sleep_us(1000);
    }
    dsd_sleep_us(100000);
    pthread_mutex_lock(&g_mu);
    const int stopped_early = stop.done;
    pthread_mutex_unlock(&g_mu);
    expect(name, !stopped_early, "the stop waits for the consumer");
    const long long start = now_ms();
    int rc[6];
    rc[0] = airspy_set_conversion_filter_float32(dev, kFilterFloat, 3);
    rc[1] = airspy_set_conversion_filter_int16(dev, kFilterInt16, 3);
    rc[2] = airspy_set_packing(dev, 1);
    rc[3] = airspy_start_rx(dev, on_samples, NULL);
    rc[4] = airspy_stop_rx(dev);
    rc[5] = airspy_close(dev);
    const long long took = now_ms() - start;
    for (int i = 0; i < 6; ++i) {
        if (rc[i] != AIRSPY_ERROR_BUSY) {
            g_failures++;
            DSD_FPRINTF(stderr, "FAIL %s: call %d during the stop returned %d, not AIRSPY_ERROR_BUSY\n", name, i,
                        rc[i]);
        }
    }
    expect(name, took < 500, "at once");
    pthread_mutex_lock(&g_mu);
    const int stopped_meanwhile = stop.done;
    pthread_mutex_unlock(&g_mu);
    expect(name, !stopped_meanwhile, "the stop was still waiting for the consumer");
    release_consumer();
    (void)pthread_join(stopper, NULL);
    expect(name, stop.rc == AIRSPY_SUCCESS, "the stop succeeds");
    expect(name, !airspy_is_wedged(dev), "the device is not wedged");
    expect(name, airspy_set_conversion_filter_float32(dev, kFilterFloat, 3) == AIRSPY_SUCCESS,
           "a float filter change after the stop");
    expect(name, airspy_set_conversion_filter_int16(dev, kFilterInt16, 3) == AIRSPY_SUCCESS,
           "an int16 filter change after the stop");
    stream(name, dev);
    expect(name, airspy_close(dev) == AIRSPY_SUCCESS, "close");
}

/* The stream ends by itself (a resubmission refused) while the consumer is inside the application's sample callback,
 * and that callback then calls the library on the consumer thread: the filter setters, a packing change, a start and
 * close must answer AIRSPY_ERROR_BUSY rather than reap the stream they run in (which joins the calling thread itself).
 * A close from another thread afterwards joins the consumer and closes as usual. */
static void
calls_from_the_sample_callback(void) {
    const char* name = "calls_from_the_sample_callback";
    struct airspy_device* dev = open_case(name);
    pthread_mutex_lock(&g_mu);
    g_pause_at = 30;
    g_calls_from_callback = 1;
    pthread_mutex_unlock(&g_mu);
    stream(name, dev);
    pthread_mutex_lock(&g_mu);
    while (!g_paused) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    pthread_mutex_unlock(&g_mu);
    tb_refuse_bulk_submits_after(1, LIBUSB_ERROR_IO);
    const long long deadline = now_ms() + kWaitMs;
    while (airspy_is_streaming(dev) && now_ms() < deadline) {
        dsd_sleep_us(1000);
    }
    expect(name, !airspy_is_streaming(dev), "the stream ended by itself");
    release_consumer();
    pthread_mutex_lock(&g_mu);
    while (!g_callback_done) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    int rc[6];
    DSD_MEMCPY(rc, g_callback_rc, sizeof(rc));
    pthread_mutex_unlock(&g_mu);
    expect(name, rc[0] == AIRSPY_ERROR_BUSY, "a float filter change from the callback is refused");
    expect(name, rc[1] == AIRSPY_ERROR_BUSY, "an int16 filter change from the callback is refused");
    expect(name, rc[2] == AIRSPY_ERROR_BUSY, "a packing change from the callback is refused");
    expect(name, rc[3] == AIRSPY_ERROR_BUSY, "a start from the callback is refused");
    expect(name, rc[4] == AIRSPY_ERROR_BUSY, "a close from the callback is refused");
    expect(name, rc[5] == AIRSPY_SUCCESS, "a stop from the callback returns, leaving its own thread to a later close");
    tb_allow_bulk_submits();
    expect(name, airspy_close(dev) == AIRSPY_SUCCESS, "close from another thread");
    const struct tb_counts counts = tb_get_counts();
    expect(name, counts.releases == 1 && counts.closes == 1, "interface released and handle closed");
}

/* A stop from the sample callback, and a stop from another thread, in both orders. A stop from the stream's own thread
 * only asks the stream to end and returns at once; the other thread's stop owns the teardown and returns only once
 * the consumer has left the callback and exited. In the second order the other stop is still joining the transfer
 * thread (held in an event pass) when the callback stops. */
static void
stop_from_callback_and_another_thread(int external_first) {
    const char* name = external_first ? "stop_from_callback_and_another_thread (other thread first)"
                                      : "stop_from_callback_and_another_thread (callback first)";
    struct airspy_device* dev = open_case(name);
    pthread_mutex_lock(&g_mu);
    g_pause_at = 30;
    g_calls_from_callback = 2;
    pthread_mutex_unlock(&g_mu);
    stream(name, dev);
    pthread_mutex_lock(&g_mu);
    while (!g_paused) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    pthread_mutex_unlock(&g_mu);
    struct call stop = {dev, 1, 0, 0, 0};
    pthread_t stopper;
    if (external_first) {
        tb_delay_events_after_next_bulk_cancel(400); /* the transfer thread's next pass, which the stop joins */
        if (pthread_create(&stopper, NULL, stop_main, &stop) != 0) {
            abort();
        }
        dsd_sleep_us(100000);
        release_consumer();
    } else {
        release_consumer();
        const long long deadline = now_ms() + kWaitMs;
        for (;;) {
            pthread_mutex_lock(&g_mu);
            const int finished = g_callback_finished;
            pthread_mutex_unlock(&g_mu);
            if (finished || now_ms() > deadline) {
                break;
            }
            dsd_sleep_us(1000);
        }
        if (pthread_create(&stopper, NULL, stop_main, &stop) != 0) {
            abort();
        }
    }
    (void)pthread_join(stopper, NULL);
    pthread_mutex_lock(&g_mu);
    const int callback_rc = g_callback_stop_rc;
    const long long callback_ms = g_callback_stop_ms;
    pthread_mutex_unlock(&g_mu);
    expect(name, callback_rc == AIRSPY_SUCCESS, "the callback's stop succeeds");
    expect(name, callback_ms < 200, "and returns at once: it joins nothing");
    expect(name, stop.rc == AIRSPY_SUCCESS, "the other thread's stop succeeds");
    expect(name, stop.callback_finished_at_return, "and returns only once the callback has finished");
    const int count = samples();
    dsd_sleep_us(100000);
    expect(name, samples() == count, "no sample callback after the stop");
    expect(name, airspy_close(dev) == AIRSPY_SUCCESS, "close");
}

/* The consumer is held past the drain's deadline and late window with one cancelled transfer still out; it comes back
 * only after the window, before the consumer returns. The drain was decided at the end of the window: the stop
 * returns the wedge, and the late completion does not reopen it. */
static void
completion_after_window_stays_wedged(void) {
    const char* name = "completion_after_window_stays_wedged";
    struct airspy_device* dev = open_case(name);
    pthread_mutex_lock(&g_mu);
    g_pause_at = 30;
    pthread_mutex_unlock(&g_mu);
    stream(name, dev);
    pthread_mutex_lock(&g_mu);
    while (!g_paused) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    pthread_mutex_unlock(&g_mu);
    transfers_out();
    tb_hold_next_bulk_cancels(1);
    struct call stop = {dev, 1, 0, 0, 0};
    pthread_t stopper;
    if (pthread_create(&stopper, NULL, stop_main, &stop) != 0) {
        abort();
    }
    dsd_sleep_us((uint64_t)(kDrainMs + kLateMs + 300) * 1000U);
    tb_release_held(); /* the held cancellation comes back now, after the window */
    dsd_sleep_us(100000);
    release_consumer();
    (void)pthread_join(stopper, NULL);
    expect_wedged(name, dev, stop.rc, "the stop returns the wedge decided at the window");
}

/* A control of the open is lost: the firmware's sample rate read, or (by serial) the serial string read. The open
 * returns AIRSPY_ERROR_WEDGED, leaves the device pointer NULL and keeps the device: no interface release or handle
 * close. */
static void
lost_control_at_open(int serial_read) {
    const char* name = serial_read ? "lost_control_at_open (serial read)" : "lost_control_at_open (sample rates)";
    tb_reset();
    if (serial_read) {
        tb_control_rule(LIBUSB_REQUEST_GET_DESCRIPTOR, (LIBUSB_DT_STRING << 8) | 3, -1, 1, TB_LOSE, 0);
    } else {
        tb_control_rule(AIRSPY_GET_SAMPLERATES, -1, -1, 1, TB_LOSE, 0);
    }
    struct airspy_device* dev = (struct airspy_device*)&g_mu; /* any non-NULL value */
    const long long start = now_ms();
    const int rc = airspy_open_sn(&dev, kSerial);
    expect(name, now_ms() - start >= kGraceMs - 50, "after the lost control's deadline");
    expect(name, tb_control_rule_matched(), "the control was lost");
    expect(name, rc == AIRSPY_ERROR_WEDGED, "the open reports the wedge");
    expect(name, dev == NULL, "no device returned");
    const struct tb_counts counts = tb_get_counts();
    expect(name, counts.releases == 0 && counts.closes == 0, "no interface release, no handle close");
}

int
main(void) {
    tb_set_control_handler(TB_AIRSPY, airspy_control);
    tb_start();
    healthy_stream_stop_close();
    lost_completion_on_stop(0);
    lost_completion_on_stop(1);
    close_discovers_wedge();
    ended_stream_with_lost_completion(0);
    ended_stream_with_lost_completion(1);
    if (kRetiringLibusb) { /* a stock libusb waits for a lost control as upstream does */
        lost_control_with_paused_consumer();
    }
    slow_consumer_lost_completion();
    slow_consumer_past_deadline(0);
    slow_consumer_past_deadline(1);
    calls_from_the_sample_callback();
    calls_during_a_stop();
    stop_from_callback_and_another_thread(0);
    stop_from_callback_and_another_thread(1);
    completion_after_window_stays_wedged();
    filter_change_joins_ended_stream(0);
    filter_change_joins_ended_stream(1);
    urb_backlog_past_deadline(0);
    urb_backlog_past_deadline(1);
    if (kRetiringLibusb) {
        lost_control_at_open(0);
        lost_control_at_open(1);
    }
    tb_stop();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d expectation(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
