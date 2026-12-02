// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The vendored libusb's bounded synchronous control wait and handle retirement
 * (android/third_party/patches/0001-libusb-bound-the-synchronous-control-wait.patch), run on the real libusb core
 * over the test backend (usb_test_backend.c). A control transfer whose completion never comes back must end at its
 * timeout plus LIBUSB_SYNC_CONTROL_GRACE_MS with LIBUSB_ERROR_TIMEOUT and retire the handle; one that comes back late
 * but before that deadline must not, also while another thread handles events, since libusb's own timeout handling
 * still cancels it at its timeout; one that comes back after it, through another context on the same descriptor, is
 * dropped there. A retired handle must refuse every later submission and direct backend call without reaching the
 * backend, leave the context's poll set (every retirement call, a repeated or concurrent one too, returns only once it
 * has), and survive libusb_close() and libusb_exit().
 */

#include "usb_test_backend.h"

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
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

enum {
    kGraceMs = LIBUSB_SYNC_CONTROL_GRACE_MS,
    kLateMs = LIBUSB_SYNC_CONTROL_LATE_MS,
    kVendorOut = LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_ENDPOINT_OUT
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
    return (long long)dsd_realtime_mono_ms();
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
    expect(name, tb_get_counts().dropped == 1, "and dropped it: a retired handle's transfer is never completed");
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
    long poll_s; /* each poll's length; 0: 5 s */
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
        struct timeval tv = {call->poll_s ? call->poll_s : 5, 0};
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

    struct events_call events = {ctx, 0, PTHREAD_MUTEX_INITIALIZER, 0};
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

static void
events_stop(struct events_call* events, pthread_t poller) {
    pthread_mutex_lock(&events->mu);
    events->quit = 1;
    pthread_mutex_unlock(&events->mu);
    libusb_interrupt_event_handler(events->ctx);
    (void)pthread_join(poller, NULL);
}

/* Another thread is in a 1 s event poll that began before the control was submitted, so only the control's waiter can
 * notice its 100 ms timeout. libusb's ordinary timeout handling must still cancel it then, and the completion that comes
 * back 250 ms after the submission, ignoring that cancellation, must end the wait as a timeout. The grace only bounds a
 * cancellation that never calls back: the handle stays usable. */
static void
control_timeout_while_another_thread_polls(void) {
    const char* name = "control_timeout_while_another_thread_polls";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    struct events_call events = {ctx, 0, PTHREAD_MUTEX_INITIALIZER, 1};
    pthread_t poller;
    if (pthread_create(&poller, NULL, events_main, &events) != 0) {
        abort();
    }
    dsd_sleep_us(50000);
    tb_control_rule(0, 0x1234, -1, 0, TB_DELAY, 250);
    const int cancels = tb_get_counts().cancels;
    struct control_call call = {handle, 100, 0, 0};
    pthread_t controller;
    if (pthread_create(&controller, NULL, control_main, &call) != 0) {
        abort();
    }
    while (!tb_control_rule_matched()) {
        dsd_sleep_us(500);
    }
    dsd_sleep_us(200000);
    expect(name, tb_get_counts().cancels > cancels, "the control was cancelled at its own timeout");
    (void)pthread_join(controller, NULL);
    expect(name, call.result == LIBUSB_ERROR_TIMEOUT, "the control reports its timeout");
    expect(name, call.took_ms >= 230 && call.took_ms < 100 + kGraceMs, "it returned at the late completion");
    expect(name, !libusb_device_handle_retired(handle), "the handle is not retired");
    expect(name, vendor_write(handle, 0x1235, 1000) == 1, "the next control succeeds");
    events_stop(&events, poller);
    close_healthy(ctx, handle);
}

/* Two retirements of one handle: the second comes while the first is still taking the event source out (paused inside
 * the backend). It must not return before that is done, and the source is taken out once. */
static void
concurrent_retire_waits_for_removal(void) {
    const char* name = "concurrent_retire_waits_for_removal";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    tb_pause_next_retire();
    struct retire_call first = {handle, 0, PTHREAD_MUTEX_INITIALIZER};
    pthread_t first_thread;
    if (pthread_create(&first_thread, NULL, retire_main, &first) != 0) {
        abort();
    }
    expect(name, tb_wait_retire_paused(2000), "the first retirement is taking the event source out");
    expect(name, libusb_device_handle_retired(handle) == 1, "admission is closed");
    struct retire_call second = {handle, 0, PTHREAD_MUTEX_INITIALIZER};
    pthread_t second_thread;
    if (pthread_create(&second_thread, NULL, retire_main, &second) != 0) {
        abort();
    }
    dsd_sleep_us(150000);
    expect(name, !retire_done(&second), "the second retirement waits for the removal");
    expect(name, !retire_done(&first), "the first is still removing");
    tb_resume_retire();
    (void)pthread_join(first_thread, NULL);
    (void)pthread_join(second_thread, NULL);
    expect(name, retire_done(&first) && retire_done(&second), "both returned");
    expect(name, tb_get_counts().retires == 1, "the event source was taken out once");
    expect(name, libusb_retire_device_handle(handle) == 0 && tb_get_counts().retires == 1, "a later call is a no-op");
    keep_context(ctx);
}

struct callback_retire {
    libusb_device_handle* handle;
    struct retire_call other; /* the retirement another thread started from the callback */
    pthread_t other_thread;
    int calls;
    int admission_closed; /* the other thread had closed admission when the callback retired */
    int result;
    int retires; /* backend retirements when the callback's own call returned */
    long long took_ms;
};

static void LIBUSB_CALL
retire_from_callback(struct libusb_transfer* transfer) {
    struct callback_retire* cr = transfer->user_data;
    if (cr->calls++ > 0) {
        return;
    }
    if (pthread_create(&cr->other_thread, NULL, retire_main, &cr->other) != 0) {
        abort();
    }
    const long long deadline = now_ms() + 2000;
    while (!libusb_device_handle_retired(cr->handle) && now_ms() < deadline) {
        dsd_sleep_us(500);
    }
    cr->admission_closed = libusb_device_handle_retired(cr->handle);
    dsd_sleep_us(20000); /* the other thread now waits for the event handling lock this thread holds */
    const long long start = now_ms();
    cr->result = libusb_retire_device_handle(cr->handle);
    cr->took_ms = now_ms() - start;
    cr->retires = tb_get_counts().retires;
}

static struct libusb_transfer* g_callback_transfer;
static unsigned char g_callback_buffer[512];
static struct callback_retire g_callback_retire;

/* A transfer callback, on the thread that handles events, retires the handle while another thread's retirement, which
 * closed admission first, waits for the event handling lock that thread holds: the callback's call takes the event
 * source out itself and returns, rather than wait on its own lock, and the other call then returns too. */
static void
retire_from_callback_while_another_retires(void) {
    const char* name = "retire_from_callback_while_another_retires";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    struct callback_retire* cr = &g_callback_retire;
    DSD_MEMSET(cr, 0, sizeof(*cr));
    cr->handle = handle;
    cr->other.handle = handle;
    pthread_mutex_init(&cr->other.mu, NULL);
    g_callback_transfer = libusb_alloc_transfer(0);
    libusb_fill_bulk_transfer(g_callback_transfer, handle, 0x81, g_callback_buffer, sizeof(g_callback_buffer),
                              retire_from_callback, cr, 0);
    tb_set_bulk_streaming(1);
    expect(name, libusb_submit_transfer(g_callback_transfer) == 0, "a bulk transfer in flight");
    const long long deadline = now_ms() + 2000;
    while (cr->calls == 0 && now_ms() < deadline) {
        struct timeval tv = {0, 100000};
        (void)libusb_handle_events_timeout_completed(ctx, &tv, NULL);
    }
    expect(name, cr->calls == 1, "the callback ran");
    expect(name, cr->admission_closed, "the other thread had closed admission");
    expect(name, cr->result == 0 && cr->took_ms < 1000, "the callback's retirement returned at once");
    expect(name, cr->retires == 1, "having taken the event source out itself");
    (void)pthread_join(cr->other_thread, NULL);
    expect(name, retire_done(&cr->other), "the other retirement returned");
    expect(name, tb_get_counts().retires == 1, "the event source was taken out once");
    keep_context(ctx);
}

/* A thread looks at the handle (not retired), the retirement then runs to completion, and only then does that thread
 * poll for events: the poll must return at once, so the thread sees the retirement, rather than sleep out its timeout
 * because the pass took the event source change in before it polled. */
static void
poll_after_retirement_returns_at_once(void) {
    const char* name = "poll_after_retirement_returns_at_once";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    expect(name, !libusb_device_handle_retired(handle), "in service when the thread looked");
    expect(name, libusb_retire_device_handle(handle) == 0, "retire");
    struct timeval tv = {1, 0};
    const long long start = now_ms();
    (void)libusb_handle_events_timeout_completed(ctx, &tv, NULL);
    expect(name, now_ms() - start < 500, "the next poll returned at once");
    expect(name, libusb_device_handle_retired(handle) == 1, "and the thread sees the retirement");
    keep_context(ctx);
}

/* ---- a synchronous control in flight when another thread retires the handle ---- */

struct sync_call {
    libusb_device_handle* handle;
    int result;
    int done;
    pthread_mutex_t mu;
};

static void*
sync_main(void* arg) {
    struct sync_call* call = arg;
    const int r = vendor_write(call->handle, 0x1234, 5000);
    pthread_mutex_lock(&call->mu);
    call->result = r;
    call->done = 1;
    pthread_mutex_unlock(&call->mu);
    return NULL;
}

static int
sync_done(struct sync_call* call) {
    pthread_mutex_lock(&call->mu);
    const int done = call->done;
    pthread_mutex_unlock(&call->mu);
    return done;
}

/* A synchronous control is in flight, with no completion to come, when another thread retires the handle: the call must
 * return LIBUSB_ERROR_IO soon after rather than wait out its 5 s timeout plus the grace. (A synchronous bulk or
 * interrupt transfer keeps upstream's wait, a documented limit.) The watchdog ends the whole run rather than leave a
 * thread behind that still points into this frame. */
static void
sync_control_in_flight_when_retired(void) {
    const char* name = "sync_control_in_flight_when_retired";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    tb_control_rule(0, 0x1234, -1, 0, TB_HOLD, 0);
    struct sync_call call = {handle, 1, 0, PTHREAD_MUTEX_INITIALIZER};
    pthread_t thread;
    if (pthread_create(&thread, NULL, sync_main, &call) != 0) {
        abort();
    }
    long long deadline = now_ms() + 2000;
    while (!tb_control_rule_matched() && now_ms() < deadline) {
        dsd_sleep_us(500);
    }
    dsd_sleep_us(50000);
    expect(name, !sync_done(&call), "the call waits for its completion");
    const long long retired = now_ms();
    expect(name, libusb_retire_device_handle(handle) == 0, "another thread retires the handle");
    deadline = now_ms() + 3000;
    while (!sync_done(&call) && now_ms() < deadline) {
        dsd_sleep_us(1000);
    }
    if (!sync_done(&call)) {
        DSD_FPRINTF(stderr, "FAIL %s: the call did not return after the retirement; ending the run\n", name);
        abort();
    }
    (void)pthread_join(thread, NULL);
    expect(name, call.result == LIBUSB_ERROR_IO, "with LIBUSB_ERROR_IO");
    expect(name, now_ms() - retired < 1000, "soon after the retirement");
    keep_context(ctx);
}

/* ---- a control's completion ready at its deadline ---- */

static void LIBUSB_CALL
slow_callback(struct libusb_transfer* transfer) {
    (void)transfer;
    dsd_sleep_us(700000); /* past the control's deadline: 100 ms + the grace */
}

enum { kBacklogTransfers = 10, kBacklogBytes = 16 * 16384 }; /* 160 URBs, more than six passes of 26 */

static struct libusb_transfer* g_slow_transfer;
static unsigned char g_slow_buffer[512];
static struct libusb_transfer* g_backlog_transfers[kBacklogTransfers];
static unsigned char g_backlog_buffers[kBacklogTransfers][kBacklogBytes];

/* The control waiter is the only thread handling events. A bulk transfer on another handle of the context completes
 * first, and its callback holds that thread past the control's deadline, while the control's own completion, 50 ms after
 * its submission, waits ready on its file behind a backlog of bulk transfers: 160 URBs, which usbfs hands back 26 per
 * pass. The thread is free again within the late window past the deadline, and the waiter's polls in that window must
 * take the backlog and the completion: the control ends with its own timeout, and the handle stays in service. */
static void
control_completion_ready_at_deadline(void) {
    const char* name = "control_completion_ready_at_deadline";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    libusb_device_handle* other = NULL;
    expect(name, libusb_wrap_sys_device(ctx, tb_open_file(TB_RTL2832U), &other) == 0, "a second handle");
    if (!other) {
        return;
    }
    g_slow_transfer = libusb_alloc_transfer(0);
    libusb_fill_bulk_transfer(g_slow_transfer, other, 0x81, g_slow_buffer, sizeof(g_slow_buffer), slow_callback, NULL,
                              0);
    tb_set_bulk_urb_bytes(16384);
    tb_set_reap_limit(26);
    tb_set_bulk_streaming(1);
    for (int i = 0; i < kBacklogTransfers; ++i) {
        g_backlog_transfers[i] = libusb_alloc_transfer(0);
        libusb_fill_bulk_transfer(g_backlog_transfers[i], handle, 0x81, g_backlog_buffers[i], kBacklogBytes,
                                  ignore_callback, NULL, 0);
        expect(name, libusb_submit_transfer(g_backlog_transfers[i]) == 0, "a bulk transfer queued ahead");
    }
    expect(name, libusb_submit_transfer(g_slow_transfer) == 0, "a bulk transfer on the second handle");
    tb_control_rule(0, 0x1234, -1, 0, TB_DELAY, 50);
    const long long start = now_ms();
    const int r = vendor_write(handle, 0x1234, 100);
    expect(name, now_ms() - start >= 100 + kGraceMs, "the waiter was held past the deadline");
    /* libusb handles the expired timeout first, so the completion it then takes reports the control's own timeout */
    expect(name, r == LIBUSB_ERROR_TIMEOUT, "the ready completion was taken, as a timeout");
    expect(name, !libusb_device_handle_retired(handle), "the completion was not taken as lost: the handle stays");
    expect(name, vendor_write(handle, 0x1235, 1000) == 1, "the next control succeeds");
    libusb_free_transfer(g_slow_transfer);
    g_slow_transfer = NULL;
    for (int i = 0; i < kBacklogTransfers; ++i) {
        libusb_free_transfer(g_backlog_transfers[i]);
        g_backlog_transfers[i] = NULL;
    }
    libusb_close(other);
    close_healthy(ctx, handle);
}

/* A retired handle whose device is then unplugged is still refused as retired, by every direct backend call. */
static void
retired_then_unplugged(void) {
    const char* name = "retired_then_unplugged";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    expect(name, libusb_retire_device_handle(handle) == 0, "retire");
    tb_mark_detached(handle);
    expect(name, libusb_claim_interface(handle, 0) == LIBUSB_ERROR_IO, "claim refused as retired");
    expect(name, libusb_set_interface_alt_setting(handle, 0, 0) == LIBUSB_ERROR_IO, "alt setting refused as retired");
    expect(name, libusb_clear_halt(handle, 0x81) == LIBUSB_ERROR_IO, "clear halt refused as retired");
    expect(name, libusb_reset_device(handle) == LIBUSB_ERROR_IO, "reset refused as retired");
    unsigned char endpoint = 0x81;
    expect(name, libusb_alloc_streams(handle, 1, &endpoint, 1) == LIBUSB_ERROR_IO, "streams refused as retired");
    expect(name, libusb_free_streams(handle, &endpoint, 1) == LIBUSB_ERROR_IO, "stream release refused as retired");
    expect(name, libusb_kernel_driver_active(handle, 0) == LIBUSB_ERROR_IO, "kernel driver query refused as retired");
    expect(name, libusb_detach_kernel_driver(handle, 0) == LIBUSB_ERROR_IO, "kernel driver detach refused as retired");
    expect(name, libusb_attach_kernel_driver(handle, 0) == LIBUSB_ERROR_IO, "kernel driver attach refused as retired");
    expect(name, libusb_dev_mem_alloc(handle, 64) == NULL, "device memory refused");
    keep_context(ctx);
}

/* ---- the late window against live traffic and an event lock owner ---- */

struct traffic {
    int stop;
    int callbacks;
    int in_flight;
};

static struct traffic g_traffic;
static struct libusb_transfer* g_traffic_transfer;
static unsigned char g_traffic_buffer[512];

/* Streams on its own: resubmits itself until told to stop. */
static void LIBUSB_CALL
traffic_callback(struct libusb_transfer* transfer) {
    struct traffic* t = transfer->user_data;
    t->callbacks++;
    t->in_flight = !t->stop && libusb_submit_transfer(transfer) == 0;
}

/* A lost control while another handle of the context streams, its completions arriving every millisecond through the
 * waiter's own polls: the traffic must not stretch the late window, and the control returns within its timeout, the
 * grace and the window. */
static void
lost_control_under_live_traffic(void) {
    const char* name = "lost_control_under_live_traffic";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    libusb_device_handle* other = NULL;
    expect(name, libusb_wrap_sys_device(ctx, tb_open_file(TB_RTL2832U), &other) == 0, "a second handle");
    if (!other) {
        return;
    }
    DSD_MEMSET(&g_traffic, 0, sizeof(g_traffic));
    g_traffic_transfer = libusb_alloc_transfer(0);
    libusb_fill_bulk_transfer(g_traffic_transfer, other, 0x81, g_traffic_buffer, sizeof(g_traffic_buffer),
                              traffic_callback, &g_traffic, 0);
    tb_set_bulk_streaming(1);
    g_traffic.in_flight = libusb_submit_transfer(g_traffic_transfer) == 0;
    expect(name, g_traffic.in_flight, "the second handle streams");
    tb_control_rule(0, 0x1234, -1, 0, TB_LOSE, 0);
    const long long start = now_ms();
    const int r = vendor_write(handle, 0x1234, 100);
    const long long took = now_ms() - start;
    expect(name, r == LIBUSB_ERROR_TIMEOUT, "the lost control times out");
    expect(name, took >= 100 + kGraceMs + kLateMs - 20, "after its deadline and the late window");
    expect(name, took < 100 + kGraceMs + kLateMs + 250, "which the traffic did not stretch");
    expect(name, g_traffic.callbacks > 100, "with traffic all along");
    expect(name, libusb_device_handle_retired(handle) == 1, "the handle is retired");
    g_traffic.stop = 1;
    const long long deadline = now_ms() + 2000;
    while (g_traffic.in_flight && now_ms() < deadline) {
        struct timeval tv = {0, 10000};
        (void)libusb_handle_events_timeout_completed(ctx, &tv, NULL);
    }
    expect(name, !g_traffic.in_flight, "the traffic stopped");
    libusb_free_transfer(g_traffic_transfer);
    g_traffic_transfer = NULL;
    libusb_close(other);
    keep_context(ctx);
}

static void LIBUSB_CALL
owner_slow_callback(struct libusb_transfer* transfer) {
    (void)transfer;
    /* past the control's deadline (100 ms + the grace), within the late window */
    dsd_sleep_us((uint64_t)(100 + kGraceMs + kLateMs / 2) * 1000U);
}

static struct libusb_transfer* g_owner_transfer;
static unsigned char g_owner_buffer[512];

/* Another thread owns the event lock and is held in a callback across the control's deadline, while the control's
 * completion waits ready; the waiter cannot poll for itself. The owner is free again within the late window and takes
 * the completion: the control ends with its own timeout, and the handle stays in service. */
static void
event_lock_owner_across_deadline(void) {
    const char* name = "event_lock_owner_across_deadline";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    libusb_device_handle* other = NULL;
    expect(name, libusb_wrap_sys_device(ctx, tb_open_file(TB_RTL2832U), &other) == 0, "a second handle");
    if (!other) {
        return;
    }
    struct events_call events = {ctx, 0, PTHREAD_MUTEX_INITIALIZER, 1};
    pthread_t owner;
    if (pthread_create(&owner, NULL, events_main, &events) != 0) {
        abort();
    }
    dsd_sleep_us(50000);
    g_owner_transfer = libusb_alloc_transfer(0);
    libusb_fill_bulk_transfer(g_owner_transfer, other, 0x81, g_owner_buffer, sizeof(g_owner_buffer),
                              owner_slow_callback, NULL, 0);
    tb_set_bulk_streaming(1);
    expect(name, libusb_submit_transfer(g_owner_transfer) == 0, "a bulk transfer the owner calls back slowly");
    tb_control_rule(0, 0x1234, -1, 0, TB_DELAY, 50);
    const long long start = now_ms();
    const int r = vendor_write(handle, 0x1234, 100);
    const long long took = now_ms() - start;
    expect(name, took >= 100 + kGraceMs, "the waiter was held past the deadline");
    expect(name, took < 100 + kGraceMs + kLateMs, "and was answered within the late window");
    expect(name, r == LIBUSB_ERROR_TIMEOUT, "the ready completion was taken, as a timeout");
    expect(name, !libusb_device_handle_retired(handle), "the completion was not taken as lost: the handle stays");
    expect(name, vendor_write(handle, 0x1235, 1000) == 1, "the next control succeeds");
    events_stop(&events, owner);
    libusb_free_transfer(g_owner_transfer);
    g_owner_transfer = NULL;
    libusb_close(other);
    close_healthy(ctx, handle);
}

/* An application callback that blocks until a release, past any deadline. */
static pthread_mutex_t g_blocked_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_blocked_cv = PTHREAD_COND_INITIALIZER;
static int g_blocked_entered;
static int g_blocked_released;

static void LIBUSB_CALL
blocked_callback(struct libusb_transfer* transfer) {
    (void)transfer;
    pthread_mutex_lock(&g_blocked_mu);
    g_blocked_entered = 1;
    pthread_cond_broadcast(&g_blocked_cv);
    while (!g_blocked_released) {
        pthread_cond_wait(&g_blocked_cv, &g_blocked_mu);
    }
    pthread_mutex_unlock(&g_blocked_mu);
}

static int
blocked_flag(const int* flag) {
    pthread_mutex_lock(&g_blocked_mu);
    const int value = *flag;
    pthread_mutex_unlock(&g_blocked_mu);
    return value;
}

/* The event thread is held in an application callback on another handle, which never returns on its own, while a
 * control on this handle loses its completion. libusb holds its event waiters lock around that callback, so the
 * control's wait must not depend on it: the control returns LIBUSB_ERROR_TIMEOUT at its deadline and late window,
 * with the callback still held, and its handle is retired. Once the callback is released, the next event handling
 * pass takes the retired handle's event source out of the poll set. */
static void
lost_control_while_a_callback_is_held(void) {
    const char* name = "lost_control_while_a_callback_is_held";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    libusb_device_handle* other = NULL;
    expect(name, libusb_wrap_sys_device(ctx, tb_open_file(TB_RTL2832U), &other) == 0, "a second handle");
    if (!other) {
        return;
    }
    pthread_mutex_lock(&g_blocked_mu);
    g_blocked_entered = 0;
    g_blocked_released = 0;
    pthread_mutex_unlock(&g_blocked_mu);
    struct events_call events = {ctx, 0, PTHREAD_MUTEX_INITIALIZER, 1};
    pthread_t owner;
    if (pthread_create(&owner, NULL, events_main, &events) != 0) {
        abort();
    }
    static unsigned char buffer[512];
    struct libusb_transfer* blocked = libusb_alloc_transfer(0);
    libusb_fill_bulk_transfer(blocked, other, 0x81, buffer, sizeof(buffer), blocked_callback, NULL, 0);
    tb_set_bulk_streaming(1);
    expect(name, libusb_submit_transfer(blocked) == 0, "a bulk transfer on the other handle");
    const long long entered_by = now_ms() + 2000;
    while (!blocked_flag(&g_blocked_entered) && now_ms() < entered_by) {
        dsd_sleep_us(1000);
    }
    expect(name, blocked_flag(&g_blocked_entered), "the event thread is held in the callback");
    tb_control_rule(0, 0x1234, -1, 0, TB_LOSE, 0);
    const long long start = now_ms();
    const int r = vendor_write(handle, 0x1234, 100);
    const long long took = now_ms() - start;
    expect(name, r == LIBUSB_ERROR_TIMEOUT, "the lost control times out");
    expect(name, took < 100 + kGraceMs + kLateMs + 250, "at its deadline and late window");
    expect(name, !blocked_flag(&g_blocked_released), "while the callback was still held");
    expect(name, libusb_device_handle_retired(handle) == 1, "the handle is retired");
    expect(name, vendor_write(handle, 0x1235, 100) == LIBUSB_ERROR_IO, "and refuses the next control");
    const int retires_held = tb_get_counts().retires;
    pthread_mutex_lock(&g_blocked_mu);
    g_blocked_released = 1;
    pthread_cond_broadcast(&g_blocked_cv);
    pthread_mutex_unlock(&g_blocked_mu);
    tb_set_bulk_streaming(0);
    const long long removed_by = now_ms() + 2000;
    while (tb_get_counts().retires == 0 && now_ms() < removed_by) {
        dsd_sleep_us(1000);
    }
    expect(name, retires_held == 0, "the event source stayed while the event thread was held");
    expect(name, tb_get_counts().retires == 1, "and was taken out by the next event handling pass");
    events_stop(&events, owner);
    libusb_free_transfer(blocked);
    libusb_close(other);
    keep_context(ctx);
}

/* ---- a retired handle answers LIBUSB_ERROR_IO before any transient state ---- */

static struct libusb_transfer* g_cancelling_transfer;
static unsigned char g_cancelling_buffer[512];
static libusb_device_handle* g_retired_for_callback;
static int g_callback_sync_result = 1;

static void LIBUSB_CALL
sync_call_from_callback(struct libusb_transfer* transfer) {
    (void)transfer;
    g_callback_sync_result = vendor_write(g_retired_for_callback, 0x1234, 100);
}

/* A transfer whose cancellation is under way on a handle that is then retired: a second cancel and a resubmission
 * answer LIBUSB_ERROR_IO, not NOT_FOUND or BUSY, and so does a synchronous control on the retired handle from another
 * handle's event callback (not BUSY). */
static void
retired_handle_answers_io_first(void) {
    const char* name = "retired_handle_answers_io_first";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx); /* bulk transfers held */
    g_cancelling_transfer = libusb_alloc_transfer(0);
    libusb_fill_bulk_transfer(g_cancelling_transfer, handle, 0x81, g_cancelling_buffer, sizeof(g_cancelling_buffer),
                              ignore_callback, NULL, 0);
    expect(name, libusb_submit_transfer(g_cancelling_transfer) == 0, "a bulk transfer in flight");
    tb_hold_next_bulk_cancels(1);
    expect(name, libusb_cancel_transfer(g_cancelling_transfer) == 0, "its cancellation is under way");
    expect(name, libusb_retire_device_handle(handle) == 0, "retire");
    expect(name, libusb_cancel_transfer(g_cancelling_transfer) == LIBUSB_ERROR_IO, "a second cancel answers IO");
    expect(name, libusb_submit_transfer(g_cancelling_transfer) == LIBUSB_ERROR_IO, "a resubmission answers IO");

    libusb_device_handle* other = NULL;
    expect(name, libusb_wrap_sys_device(ctx, tb_open_file(TB_RTL2832U), &other) == 0, "a second handle");
    if (other) {
        g_retired_for_callback = handle;
        g_callback_sync_result = 1;
        struct libusb_transfer* t = libusb_alloc_transfer(0);
        static unsigned char buffer[512];
        libusb_fill_bulk_transfer(t, other, 0x81, buffer, sizeof(buffer), sync_call_from_callback, NULL, 0);
        tb_set_bulk_streaming(1);
        expect(name, libusb_submit_transfer(t) == 0, "a bulk transfer on the second handle");
        const long long deadline = now_ms() + 2000;
        while (g_callback_sync_result == 1 && now_ms() < deadline) {
            struct timeval tv = {0, 10000};
            (void)libusb_handle_events_timeout_completed(ctx, &tv, NULL);
        }
        expect(name, g_callback_sync_result == LIBUSB_ERROR_IO, "a synchronous control from a callback answers IO");
        libusb_free_transfer(t);
        libusb_close(other);
    }
    keep_context(ctx);
}

static int g_completed_callbacks;

static void LIBUSB_CALL
count_callback(struct libusb_transfer* transfer) {
    (void)transfer;
    g_completed_callbacks++;
}

/* A transfer completes, its handle is closed (healthy, so the close leaves the transfer's handle pointer as it is),
 * then the transfer is cancelled: the cancel must answer from the transfer's own state, without reading the freed
 * handle (an address sanitizer build reports such a read). */
static void
cancel_after_complete_and_close(void) {
    const char* name = "cancel_after_complete_and_close";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    struct libusb_transfer* transfer = libusb_alloc_transfer(0);
    static unsigned char buffer[512];
    libusb_fill_bulk_transfer(transfer, handle, 0x81, buffer, sizeof(buffer), count_callback, NULL, 0);
    g_completed_callbacks = 0;
    tb_set_bulk_streaming(1);
    expect(name, libusb_submit_transfer(transfer) == 0, "a bulk transfer");
    const long long deadline = now_ms() + 2000;
    while (g_completed_callbacks == 0 && now_ms() < deadline) {
        struct timeval tv = {0, 10000};
        (void)libusb_handle_events_timeout_completed(ctx, &tv, NULL);
    }
    expect(name, g_completed_callbacks == 1, "it completed");
    libusb_close(handle);
    expect(name, libusb_cancel_transfer(transfer) == LIBUSB_ERROR_NOT_FOUND, "a cancel finds nothing in flight");
    libusb_free_transfer(transfer);
    libusb_exit(ctx);
}

/* A lost control is in its late window when another thread retires its handle: the control must take the outcome of a
 * control in flight at a retirement, LIBUSB_ERROR_IO, at once, not wait the window out and report a timeout. */
static void
retired_during_late_window(void) {
    const char* name = "retired_during_late_window";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    tb_control_rule(0, 0x1234, -1, 0, TB_LOSE, 0);
    struct control_call call = {handle, 100, 0, 0};
    pthread_t controller;
    if (pthread_create(&controller, NULL, control_main, &call) != 0) {
        abort();
    }
    while (!tb_control_rule_matched()) {
        dsd_sleep_us(500);
    }
    dsd_sleep_us((uint64_t)(100 + kGraceMs + kLateMs / 3) * 1000U); /* into the late window */
    expect(name, libusb_retire_device_handle(handle) == 0, "another thread retires the handle");
    (void)pthread_join(controller, NULL);
    expect(name, call.result == LIBUSB_ERROR_IO, "the control in flight at the retirement answers IO");
    expect(name, call.took_ms < 100 + kGraceMs + kLateMs, "before its late window ended");
    keep_context(ctx);
}

/* Two controls on one handle lose their completions and reach their deadlines together: only the one whose retirement
 * retires the handle reports the timeout; the other one's handle was retired while it was in flight, and it answers
 * LIBUSB_ERROR_IO. */
static void
two_controls_at_one_deadline(void) {
    const char* name = "two_controls_at_one_deadline";
    libusb_context* ctx = NULL;
    libusb_device_handle* handle = open_rtl(&ctx);
    struct control_call calls[2] = {{handle, 100, 0, 0}, {handle, 100, 0, 0}};
    pthread_t threads[2];
    for (int i = 0; i < 2; ++i) {
        tb_control_rule(0, 0x1234, -1, 0, TB_LOSE, 0);
        if (pthread_create(&threads[i], NULL, control_main, &calls[i]) != 0) {
            abort();
        }
        while (!tb_control_rule_matched()) {
            dsd_sleep_us(200);
        }
    }
    for (int i = 0; i < 2; ++i) {
        (void)pthread_join(threads[i], NULL);
    }
    const int timeouts = (calls[0].result == LIBUSB_ERROR_TIMEOUT) + (calls[1].result == LIBUSB_ERROR_TIMEOUT);
    const int ios = (calls[0].result == LIBUSB_ERROR_IO) + (calls[1].result == LIBUSB_ERROR_IO);
    expect(name, timeouts == 1, "one control reports the timeout that retired the handle");
    expect(name, ios == 1, "the other answers IO, its handle retired while it was in flight");
    expect(name, libusb_device_handle_retired(handle) == 1, "the handle is retired");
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
    control_timeout_while_another_thread_polls();
    concurrent_retire_waits_for_removal();
    retire_from_callback_while_another_retires();
    poll_after_retirement_returns_at_once();
    sync_control_in_flight_when_retired();
    retired_then_unplugged();
    lost_control_under_live_traffic();
    event_lock_owner_across_deadline();
    lost_control_while_a_callback_is_held();
    retired_handle_answers_io_first();
    cancel_after_complete_and_close();
    retired_during_late_window();
    two_controls_at_one_deadline();
    control_completion_ready_at_deadline();
    tb_stop();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d expectation(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
