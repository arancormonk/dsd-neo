// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The vendored libusb's bounded synchronous control wait and handle retirement
 * (android/third_party/patches/0001-libusb-bound-the-synchronous-control-wait.patch), run on the real libusb core
 * over the test backend (usb_test_backend.c). A control transfer whose completion never comes back must end at its
 * timeout plus LIBUSB_SYNC_CONTROL_GRACE_MS with LIBUSB_ERROR_TIMEOUT and retire the handle; one that comes back late
 * but before that deadline must not; one that comes back after it, through another context on the same descriptor,
 * must find its state kept. A retired handle must refuse every later submission and direct backend call without
 * reaching the backend, leave the context's poll set, and survive libusb_close() and libusb_exit().
 */

#include "usb_test_backend.h"

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/timing.h>
#include <libusb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#ifndef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
#error "the vendored libusb.h declares libusb_retire_device_handle()"
#endif

enum { kGraceMs = LIBUSB_SYNC_CONTROL_GRACE_MS, kVendorOut = LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_ENDPOINT_OUT };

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

/* Contexts and handles a case retired: kept, as the contract says, and reachable for the leak checker. */
static libusb_context* g_kept_contexts[16];
static int g_kept;

static void
keep_context(libusb_context* ctx) {
    assert(g_kept < (int)(sizeof(g_kept_contexts) / sizeof(g_kept_contexts[0])));
    g_kept_contexts[g_kept++] = ctx;
}

/* Opens the RTL2832U on a fresh context. */
static libusb_device_handle*
open_rtl(libusb_context** ctx) {
    tb_reset();
    tb_set_bulk_streaming(0);
    if (libusb_init(ctx) != 0) {
        abort();
    }
    libusb_device_handle* handle = libusb_open_device_with_vid_pid(*ctx, 0x0bda, 0x2838);
    if (!handle) {
        abort();
    }
    return handle;
}

static int
vendor_write(libusb_device_handle* handle, uint16_t value, unsigned int timeout) {
    unsigned char data[1] = {0x5a};
    return libusb_control_transfer(handle, kVendorOut, 0, value, 0x10, data, 1, timeout);
}

static void
close_healthy(libusb_context* ctx, libusb_device_handle* handle) {
    libusb_close(handle);
    libusb_exit(ctx);
}

/* A control transfer that comes back 50 ms late, within its own timeout: an ordinary success. */
static void
control_completes_late(void) {
    const char* name = "control_completes_late";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    tb_control_rule(0, 0x1234, -1, 0, TB_DELAY, 50);
    expect(name, vendor_write(handle, 0x1234, 1000) == 1, "the control succeeds");
    expect(name, !libusb_device_handle_retired(handle), "the handle is not retired");
    expect(name, vendor_write(handle, 0x1235, 1000) == 1, "the next control succeeds");
    close_healthy(ctx, handle);
}

/* A control transfer that comes back after its own timeout but before the deadline: libusb's timeout cancels it, the
 * cancellation does not take, and the late completion ends the wait as a timeout. The handle stays usable. */
static void
control_completes_after_timeout_before_deadline(void) {
    const char* name = "control_completes_after_timeout_before_deadline";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    tb_control_rule(0, 0x1234, -1, 0, TB_DELAY, 100 + kGraceMs / 2);
    const long long start = now_ms();
    const int r = vendor_write(handle, 0x1234, 100);
    const long long took = now_ms() - start;
    expect(name, r == LIBUSB_ERROR_TIMEOUT, "the control reports its timeout");
    expect(name, took >= 100 + kGraceMs / 2 - 20 && took < 100 + kGraceMs, "it returned at the late completion");
    expect(name, !libusb_device_handle_retired(handle), "the handle is not retired");
    expect(name, vendor_write(handle, 0x1235, 1000) == 1, "the next control succeeds");
    close_healthy(ctx, handle);
}

/* A control transfer that never comes back: the wait ends at its timeout plus the grace, the handle is retired, and
 * from then on nothing of it reaches the backend; close and exit keep it. */
static void
lost_control_retires_the_handle(void) {
    const char* name = "lost_control_retires_the_handle";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    expect(name, libusb_claim_interface(handle, 0) == 0, "claim before");
    tb_control_rule(0, 0x1234, -1, 0, TB_LOSE, 0);
    const long long start = now_ms();
    const int r = vendor_write(handle, 0x1234, 100);
    const long long took = now_ms() - start;
    expect(name, r == LIBUSB_ERROR_TIMEOUT, "the control times out");
    expect(name, took >= 100 + kGraceMs - 20 && took < 100 + kGraceMs + 1000, "at its timeout plus the grace");
    expect(name, libusb_device_handle_retired(handle) == 1, "the handle is retired");
    expect(name, libusb_device_handle_retired(NULL) == 0, "NULL is not retired");
    expect(name, libusb_retire_device_handle(handle) == 0, "retiring again is a no-op");

    const struct tb_counts before = tb_get_counts();
    expect(name, vendor_write(handle, 0x1235, 100) == LIBUSB_ERROR_IO, "a later control is refused");
    unsigned char buf[4];
    int transferred = 0;
    expect(name, libusb_bulk_transfer(handle, 0x81, buf, sizeof(buf), &transferred, 100) == LIBUSB_ERROR_IO,
           "a synchronous bulk transfer is refused");
    struct libusb_transfer* transfer = libusb_alloc_transfer(0);
    libusb_fill_bulk_transfer(transfer, handle, 0x81, buf, sizeof(buf), NULL, NULL, 0);
    expect(name, libusb_submit_transfer(transfer) == LIBUSB_ERROR_IO, "a submission is refused");
    libusb_free_transfer(transfer);
    expect(name, libusb_claim_interface(handle, 1) == LIBUSB_ERROR_IO, "claim refused");
    expect(name, libusb_release_interface(handle, 0) == LIBUSB_ERROR_IO, "release refused");
    expect(name, libusb_set_configuration(handle, 1) == LIBUSB_ERROR_IO, "set configuration refused");
    expect(name, libusb_set_interface_alt_setting(handle, 0, 0) == LIBUSB_ERROR_IO, "alt setting refused");
    expect(name, libusb_clear_halt(handle, 0x81) == LIBUSB_ERROR_IO, "clear halt refused");
    expect(name, libusb_reset_device(handle) == LIBUSB_ERROR_IO, "reset refused");
    expect(name, libusb_kernel_driver_active(handle, 0) == LIBUSB_ERROR_IO, "kernel driver query refused");
    expect(name, libusb_detach_kernel_driver(handle, 0) == LIBUSB_ERROR_IO, "kernel driver detach refused");
    expect(name, libusb_attach_kernel_driver(handle, 0) == LIBUSB_ERROR_IO, "kernel driver attach refused");
    int config = 0;
    expect(name, libusb_get_configuration(handle, &config) == LIBUSB_ERROR_IO, "get configuration refused");
    expect(name, libusb_dev_mem_alloc(handle, 64) == NULL, "device memory refused");
    libusb_close(handle);
    libusb_exit(ctx);
    const struct tb_counts after = tb_get_counts();
    expect(name, memcmp(&before, &after, sizeof(before)) == 0, "no backend operation once retired");
    keep_context(ctx);
}

struct control_call {
    libusb_device_handle* handle;
    unsigned int timeout;
    int result;
    long long took_ms;
};

static void*
control_main(void* arg) {
    struct control_call* call = arg;
    const long long start = now_ms();
    call->result = vendor_write(call->handle, 0x1234, call->timeout);
    call->took_ms = now_ms() - start;
    return NULL;
}

/* Drives a context's event handling for a while, as another receiver session on the same descriptor would. */
static void
poll_context(libusb_context* ctx, int passes) {
    for (int i = 0; i < passes; ++i) {
        struct timeval tv = {0, 20000};
        (void)libusb_handle_events_timeout_completed(ctx, &tv, NULL);
    }
}

/* A control transfer that comes back only after its deadline, and through another context wrapping the same
 * descriptor (an in-session recovery): its waiter has abandoned it, so the late callback finds its state kept and
 * leaves it. */
static void
late_control_through_other_context(void) {
    const char* name = "late_control_through_other_context";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    tb_control_rule(0, 0x1234, -1, 0, TB_HOLD, 0);
    expect(name, vendor_write(handle, 0x1234, 100) == LIBUSB_ERROR_TIMEOUT, "the control times out");
    expect(name, libusb_device_handle_retired(handle) == 1, "the handle is retired");

    libusb_context* ctx2 = NULL;
    libusb_device_handle* handle2 = NULL;
    expect(name, libusb_init(&ctx2) == 0, "second context");
    expect(name, libusb_wrap_sys_device(ctx2, tb_last_file(TB_RTL2832U), &handle2) == 0, "wrap the descriptor");
    const int reaped = tb_get_counts().reaped;
    tb_release_held();
    poll_context(ctx, 5); /* the retired handle's context reaps nothing */
    expect(name, tb_get_counts().reaped == reaped, "the first context no longer reaps the descriptor");
    poll_context(ctx2, 10);
    expect(name, tb_get_counts().reaped == reaped + 1, "the second context reaped the late completion");
    expect(name, vendor_write(handle2, 0x1236, 1000) == 1, "the second handle works");
    close_healthy(ctx2, handle2);
    libusb_close(handle);
    libusb_exit(ctx);
    keep_context(ctx);
}

/* A control transfer that completes through another context while its waiter is still within its timeout: the waiter
 * notices within one of its short polls, rather than at its deadline. */
static void
control_completes_through_other_context(void) {
    const char* name = "control_completes_through_other_context";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    libusb_context* ctx2 = NULL;
    libusb_device_handle* handle2 = NULL;
    expect(name, libusb_init(&ctx2) == 0, "second context");
    expect(name, libusb_wrap_sys_device(ctx2, tb_last_file(TB_RTL2832U), &handle2) == 0, "wrap the descriptor");
    tb_control_rule(0, 0x1234, -1, 0, TB_HOLD, 0);
    struct control_call call = {handle, 2000, 0, 0};
    pthread_t thread;
    if (pthread_create(&thread, NULL, control_main, &call) != 0) {
        abort();
    }
    while (!tb_control_rule_matched()) {
        dsd_sleep_us(1000);
    }
    dsd_sleep_us(50000);
    tb_release_held();
    poll_context(ctx2, 10);
    (void)pthread_join(thread, NULL);
    expect(name, call.result == 1, "the control succeeds");
    expect(name, call.took_ms < 1500, "the waiter noticed within its timeout");
    expect(name, !libusb_device_handle_retired(handle), "the handle is not retired");
    close_healthy(ctx2, handle2);
    close_healthy(ctx, handle);
}

struct submit_call {
    struct libusb_transfer* transfer;
    int result;
};

static void*
submit_main(void* arg) {
    struct submit_call* call = arg;
    call->result = libusb_submit_transfer(call->transfer);
    return NULL;
}

struct retire_call {
    libusb_device_handle* handle;
    int done;
    pthread_mutex_t mu;
};

static void*
retire_main(void* arg) {
    struct retire_call* call = arg;
    (void)libusb_retire_device_handle(call->handle);
    pthread_mutex_lock(&call->mu);
    call->done = 1;
    pthread_mutex_unlock(&call->mu);
    return NULL;
}

static int
retire_done(struct retire_call* call) {
    pthread_mutex_lock(&call->mu);
    const int done = call->done;
    pthread_mutex_unlock(&call->mu);
    return done;
}

static void LIBUSB_CALL
ignore_callback(struct libusb_transfer* transfer) {
    (void)transfer;
}

/* The transfers of the case below: kept with their context, since one is in flight on the retired handle. */
static struct libusb_transfer* g_kept_transfers[2];
static unsigned char g_kept_buffers[2][512];

/* A submission pauses inside the backend, admitted (on the in-flight list) before another thread retires the
 * handle: the retirement must not wait for it, the paused submission completes as admitted, and the next one is
 * refused without reaching the backend. */
static void
paused_submit_then_retire(void) {
    const char* name = "paused_submit_then_retire";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    for (int i = 0; i < 2; ++i) {
        g_kept_transfers[i] = libusb_alloc_transfer(0);
        libusb_fill_bulk_transfer(g_kept_transfers[i], handle, 0x81, g_kept_buffers[i], sizeof(g_kept_buffers[i]),
                                  ignore_callback, NULL, 0);
    }
    tb_pause_next_submit(1);
    struct submit_call submit = {g_kept_transfers[0], 1};
    pthread_t submitter;
    if (pthread_create(&submitter, NULL, submit_main, &submit) != 0) {
        abort();
    }
    expect(name, tb_wait_submit_paused(2000), "the submission paused inside the backend");

    struct retire_call retire = {handle, 0, PTHREAD_MUTEX_INITIALIZER};
    pthread_t retirer;
    if (pthread_create(&retirer, NULL, retire_main, &retire) != 0) {
        abort();
    }
    const long long deadline = now_ms() + 2000;
    while (!retire_done(&retire) && now_ms() < deadline) {
        dsd_sleep_us(1000);
    }
    expect(name, retire_done(&retire), "the retirement did not wait for the paused submission");
    tb_resume_submit();
    (void)pthread_join(submitter, NULL);
    (void)pthread_join(retirer, NULL);
    expect(name, submit.result == 0, "the admitted submission went in");

    const int submits = tb_get_counts().bulk_submits;
    expect(name, libusb_submit_transfer(g_kept_transfers[1]) == LIBUSB_ERROR_IO, "the next submission is refused");
    expect(name, tb_get_counts().bulk_submits == submits, "it did not reach the backend");
    expect(name, libusb_cancel_transfer(g_kept_transfers[0]) == LIBUSB_ERROR_IO, "a cancel is refused");
    keep_context(ctx);
}

struct events_call {
    libusb_context* ctx;
    int quit;
    pthread_mutex_t mu;
};

static void*
events_main(void* arg) {
    struct events_call* call = arg;
    for (;;) {
        pthread_mutex_lock(&call->mu);
        const int quit = call->quit;
        pthread_mutex_unlock(&call->mu);
        if (quit) {
            return NULL;
        }
        struct timeval tv = {5, 0};
        (void)libusb_handle_events_timeout_completed(call->ctx, &tv, NULL);
    }
}

static struct libusb_transfer* g_polled_transfer;
static unsigned char g_polled_buffer[512];

/* Retiring while another thread blocks in the event poll: the retirement interrupts it and returns at once, and from
 * then on that thread reaps nothing on the descriptor, though a transfer of the handle completes onto it. */
static void
retire_while_another_thread_polls(void) {
    const char* name = "retire_while_another_thread_polls";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    g_polled_transfer = libusb_alloc_transfer(0);
    libusb_fill_bulk_transfer(g_polled_transfer, handle, 0x81, g_polled_buffer, sizeof(g_polled_buffer),
                              ignore_callback, NULL, 0);
    expect(name, libusb_submit_transfer(g_polled_transfer) == 0, "a bulk transfer in flight");

    struct events_call events = {ctx, 0, PTHREAD_MUTEX_INITIALIZER};
    pthread_t poller;
    if (pthread_create(&poller, NULL, events_main, &events) != 0) {
        abort();
    }
    dsd_sleep_us(50000);
    const long long start = now_ms();
    expect(name, libusb_retire_device_handle(handle) == 0, "retire");
    expect(name, now_ms() - start < 1000, "the retirement did not wait out the poll");

    const intptr_t file = tb_last_file(TB_RTL2832U);
    tb_set_bulk_streaming(1);
    const long long deadline = now_ms() + 2000;
    while (tb_file_completed(file) == 0 && now_ms() < deadline) {
        dsd_sleep_us(1000);
    }
    dsd_sleep_us(100000);
    expect(name, tb_file_completed(file) == 1, "the completion stays on the descriptor, unreaped");

    pthread_mutex_lock(&events.mu);
    events.quit = 1;
    pthread_mutex_unlock(&events.mu);
    libusb_interrupt_event_handler(ctx);
    (void)pthread_join(poller, NULL);
    keep_context(ctx);
}

int
main(void) {
    tb_start();
    control_completes_late();
    control_completes_after_timeout_before_deadline();
    lost_control_retires_the_handle();
    late_control_through_other_context();
    control_completes_through_other_context();
    paused_submit_then_retire();
    retire_while_another_thread_polls();
    tb_stop();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d expectation(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
