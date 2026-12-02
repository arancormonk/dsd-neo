// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The vendored libairspy's teardown of its USB transfers (android/third_party/libairspy), and the same patched source
 * as the desktop releases build it (DESKTOP_LIBAIRSPY_TRANSFERS, tests/CMakeLists.txt). airspy.c is compiled against
 * stub libusb entry points: a submitted transfer waits in a queue, and whichever thread polls for events calls it back,
 * one poller at a time, as libusb does under its event lock. libairspy's own transfer thread polls while it streams,
 * and its stop, close, restart and packing change run on the caller's thread. A cancel returns at once and its
 * CANCELLED callback comes later; libusb owns a transfer from its submission to its callback, so freeing it or its
 * buffer before then is undefined behaviour, and submitting it again is refused as busy. After a wedge the transfers
 * still out are called back late, as a stock libusb may: nothing may come of it. The _STOCK build sees libusb.h
 * without the retirement extension (tests/io/stock_libusb), as the desktop releases do.
 */

/* Every system header airspy.c uses comes in here, before its heap calls are renamed below. */
#ifdef _WIN32
/* struct timeval, which WIN32_LEAN_AND_MEAN keeps out of windows.h; libusb.h then brings windows.h. */
#include <winsock2.h> // IWYU pragma: keep
#endif
#ifdef _MSC_VER
/* As airspy.c does before it: the CRT's time.h has struct timespec, so PThreads4W's pthread.h must not declare it. */
#define HAVE_STRUCT_TIMESPEC
#endif
#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <errno.h>
#include <libusb.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h> // IWYU pragma: keep
#include <sys/types.h>
#ifdef _WIN32
#include <windows.h> // IWYU pragma: keep
/* timeBeginPeriod() */
#include <timeapi.h>
#else
#include <sys/time.h> // IWYU pragma: keep
#include <unistd.h>   // IWYU pragma: keep
#endif
/* The SDK's own headers come in through airspy.c below. */
// IWYU pragma: no_include <airspy.h>
// IWYU pragma: no_include <airspy_commands.h>
// IWYU pragma: no_include <iqconverter_float.h>
// IWYU pragma: no_include <iqconverter_int16.h>

#if defined(DSD_TEST_STOCK_LIBUSB) && defined(LIBUSB_HAS_RETIRE_DEVICE_HANDLE)
#error "the _STOCK build must see libusb.h through tests/io/stock_libusb, without the retirement extension"
#endif

enum { kMaxQueued = 64, kMaxLive = 128, kMaxQuarantined = 128 };

/* g_events_mu is libusb's event lock: a poll holds it, callbacks included, so one thread handles events at a time.
 * g_mu guards the queue, the heap accounting and the counters. Lock order: g_events_mu, then g_mu. */
static pthread_mutex_t g_events_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

/* A transfer libusb owns: submitted, its callback not yet started. */
struct queued_transfer {
    struct libusb_transfer* transfer;
    unsigned char* buffer;
    int cancel_requested;
    long long cancel_due_ms; /* when its CANCELLED callback comes */
};

static struct queued_transfer g_queue[kMaxQueued];
static int g_queued;

/* Heap blocks the library holds (the device, the transfers, their buffers and the sample queue). */
static void* g_live[kMaxLive];
static int g_live_count;

/* Blocks the library freed while libusb still owned them: kept allocated, so a later callback never touches freed
 * memory, and released once the case is over. */
static void* g_quarantined[kMaxQuarantined];
static int g_quarantined_count;

static long long
now_ms(void) {
    return (long long)dsd_realtime_mono_ms();
}

static void
sleep_us(long us) {
    dsd_sleep_us((uint64_t)us);
}

static void
track_locked(void* p) {
    assert(g_live_count < kMaxLive);
    g_live[g_live_count++] = p;
}

static void
untrack_locked(const void* p) {
    for (int i = 0; i < g_live_count; ++i) {
        if (g_live[i] == p) {
            g_live[i] = g_live[--g_live_count];
            return;
        }
    }
    /* A block freed twice, or one the library never allocated. */
    assert(0 && "free of an untracked block");
}

static int
queued_index_locked(const struct libusb_transfer* transfer) {
    for (int i = 0; i < g_queued; ++i) {
        if (g_queue[i].transfer == transfer) {
            return i;
        }
    }
    return -1;
}

static int
queued_buffer_locked(const void* buffer) {
    for (int i = 0; i < g_queued; ++i) {
        if (g_queue[i].buffer == buffer) {
            return 1;
        }
    }
    return 0;
}

static void
quarantine_locked(void* p) {
    assert(g_quarantined_count < kMaxQuarantined);
    g_quarantined[g_quarantined_count++] = p;
}

/* What the library got wrong in the case running now. */
static int g_early_transfer_frees; /* transfers freed while libusb owned them */
static int g_early_buffer_frees;   /* buffers freed while their transfer was in flight */
static int g_busy_submits;         /* submissions of a transfer still in flight */

/* External, so a source revision that never calls one of them still builds. */
// NOLINTBEGIN(misc-use-internal-linkage)
void* test_malloc(size_t size);
void* test_calloc(size_t count, size_t size);
void test_free(void* p);
// NOLINTEND(misc-use-internal-linkage)

void*
test_malloc(size_t size) {
    void* p = malloc(size);
    assert(p);
    pthread_mutex_lock(&g_mu);
    track_locked(p);
    pthread_mutex_unlock(&g_mu);
    return p;
}

void*
test_calloc(size_t count, size_t size) {
    void* p = calloc(count, size);
    assert(p);
    pthread_mutex_lock(&g_mu);
    track_locked(p);
    pthread_mutex_unlock(&g_mu);
    return p;
}

void
test_free(void* p) {
    if (!p) {
        return;
    }
    pthread_mutex_lock(&g_mu);
    untrack_locked(p);
    if (queued_buffer_locked(p)) {
        g_early_buffer_frees++;
        quarantine_locked(p);
        p = NULL;
    }
    pthread_mutex_unlock(&g_mu);
    free(p);
}

/* Thread starts and thread attributes. The start numbered g_fail_thread_at (0-based, per case) fails with EAGAIN, as
 * one does when the system is out of threads; -1: none. PThreads4W allocates an attribute object in
 * pthread_attr_init(), so every init needs its destroy, on the error paths too. */
static int g_fail_thread_at = -1;
static int g_thread_starts;
static int g_attr_inits;
static int g_attr_destroys;

static int
test_pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*), void* arg) {
    pthread_mutex_lock(&g_mu);
    const int fail = g_thread_starts == g_fail_thread_at;
    g_thread_starts++;
    pthread_mutex_unlock(&g_mu);
    return fail ? EAGAIN : pthread_create(thread, attr, start, arg);
}

static int
test_pthread_attr_init(pthread_attr_t* attr) {
    const int rc = pthread_attr_init(attr);
    if (rc == 0) {
        pthread_mutex_lock(&g_mu);
        g_attr_inits++;
        pthread_mutex_unlock(&g_mu);
    }
    return rc;
}

static int
test_pthread_attr_destroy(pthread_attr_t* attr) {
    pthread_mutex_lock(&g_mu);
    g_attr_destroys++;
    pthread_mutex_unlock(&g_mu);
    return pthread_attr_destroy(attr);
}

/* Holds for the close-wins case (close_wins_teardown): a request to switch the receiver off waits while
 * g_hold_receiver_off is set, and a call refused the teardown waits at AIRSPY_TEARDOWN_REFUSED() while
 * g_hold_refused is set, each until released. */
static pthread_mutex_t g_hold_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_hold_cv = PTHREAD_COND_INITIALIZER;
static int g_hold_receiver_off;
static int g_receiver_off_held;
static int g_hold_refused;
static int g_refused_held;

static void
hold_here(const int* hold, int* held) {
    pthread_mutex_lock(&g_hold_mu);
    if (*hold) {
        *held = 1;
        pthread_cond_broadcast(&g_hold_cv);
        while (*hold) {
            pthread_cond_wait(&g_hold_cv, &g_hold_mu);
        }
    }
    pthread_mutex_unlock(&g_hold_mu);
}

static void
test_teardown_refused(void) {
    hold_here(&g_hold_refused, &g_refused_held);
}

/* The library source, with its heap calls and thread starts routed through the accounting above. It keeps upstream
 * style, so only the warnings it raises under the project's flags are silenced, and only for it. */
/* The drain's deadline, kept short so a lost completion ends a case in about a second and a half. It counts from the
 * stop's first cancel, through the thread joins, so it leaves a loaded machine room for a join and a late
 * cancellation (kCancelDelayMs) before a healthy drain must be done. */
#define AIRSPY_DRAIN_TIMEOUT_MS 1500
/* and the late window past it, kept short too */
#define AIRSPY_DRAIN_LATE_MS    100
#define AIRSPY_TEARDOWN_REFUSED test_teardown_refused
#define malloc                  test_malloc
#define calloc                  test_calloc
#define free                    test_free
#define pthread_create          test_pthread_create
#define pthread_attr_init       test_pthread_attr_init
#define pthread_attr_destroy    test_pthread_attr_destroy
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
/* Upstream's open-by-descriptor path returns early off Android and keeps the rest of the function after the return;
 * the level-0 push above did not keep MSVC's C4702 (unreachable code) for it out of the build. */
#pragma warning(disable : 4702)
#endif
// The test needs the source's private struct airspy_device and static helpers, so it compiles the file itself:
// DSD_TEST_LIBAIRSPY_SOURCE names the vendored or the desktop airspy.c.
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include DSD_TEST_LIBAIRSPY_SOURCE
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif
#undef malloc
#undef calloc
#undef free
#undef pthread_create
#undef pthread_attr_init
#undef pthread_attr_destroy

/* ---- the case running now (all under g_mu) ---- */

enum { kSamplesPerRun = 20, kWaitMs = 5000, kCancelDelayMs = 50, kTransfers = 16 };

static int g_holding;          /* transfers come back only when cancelled */
static int g_fail_next;        /* the next completion fails with ERROR, and every one after it is held */
static int g_refuse_submit_at; /* this submission (0-based, per case) is refused with LIBUSB_ERROR_NO_MEM; -1: none */
static int g_submits;          /* submission calls, refused ones included */
static int g_submits_at_hold;  /* submissions when the stream was last held */
static int g_completions;      /* callbacks with a status other than CANCELLED */
static int g_cancelled_callbacks;
static int g_samples; /* sample blocks the library handed to the consumer callback */
/* The next resubmission from a callback is refused with LIBUSB_ERROR_IO, and every transfer after it is held. */
static int g_refuse_next_resubmit;
static int g_refused_resubmits;
/* The next resubmission from a callback (on g_park_thread when g_park_on_thread is set) waits until this many full
 * passes of cancels have gone by, then goes in; 0: none. */
static int g_park_cancel_passes;
static int g_park_on_thread;
static pthread_t g_park_thread;
static int g_parked; /* a resubmission is waiting */
static int g_cancels_while_parked;
static int g_late_resubmits;    /* resubmissions that went in after those cancels */
static int g_park_done;         /* the parked resubmission has gone in */
static int g_park_release;      /* the parked resubmission goes in now, whatever the cancels */
static int g_idle_polls;        /* polls in a row with nothing to deliver and no cancellation to come */
static int g_receiver_mode;     /* the last receiver mode requested (RECEIVER_MODE_OFF or _RX); -1: none yet */
static int g_lose_next_cancel;  /* the next transfer cancelled never comes back: its completion was lost */
static int g_fail_receiver_off; /* a request to switch the receiver off fails */
static int g_handle_retired;    /* libusb retired the handle (a control transfer missed its deadline) */
static int g_retire_calls;
static int g_usb_calls; /* control requests, clear-halts, interface releases, closes and exits */
static const char* g_case_name = "";
static pthread_t g_main_thread;

/* With nothing to deliver and no cancellation to come for this many polls (about 1 ms each), whoever polls waits on a
 * transfer libusb will never call back: the library lost count of one. The case reports it instead of hanging. */
enum { kIdlePollsBeforeAbort = 3000 };

/* The status of the next completion that is not a cancellation. */
static enum libusb_transfer_status
completion_status_locked(void) {
    g_completions++;
    if (g_fail_next) {
        g_fail_next = 0;
        g_holding = 1;
        return LIBUSB_TRANSFER_ERROR;
    }
    return LIBUSB_TRANSFER_COMPLETED;
}

/* The queue entry the poll delivers next: a cancellation that is due, else (unless the stream is held) the oldest
 * transfer not cancelled; -1 when neither. */
static int
next_delivery_locked(void) {
    const long long now = now_ms();
    for (int i = 0; i < g_queued; ++i) {
        if (g_queue[i].cancel_requested && g_queue[i].cancel_due_ms <= now) {
            return i;
        }
    }
    if (g_holding) {
        return -1;
    }
    for (int i = 0; i < g_queued; ++i) {
        if (!g_queue[i].cancel_requested) {
            return i;
        }
    }
    return -1;
}

/* ---- libusb stubs ---- */

static void
count_usb_call(void) {
    pthread_mutex_lock(&g_mu);
    g_usb_calls++;
    pthread_mutex_unlock(&g_mu);
}

static char g_fake_context;
static char g_fake_handle;
static char g_fake_device;
static libusb_device* g_device_list[] = {(libusb_device*)(void*)&g_fake_device, NULL};

struct libusb_transfer* LIBUSB_CALL
libusb_alloc_transfer(int iso_packets) {
    (void)iso_packets;
    return (struct libusb_transfer*)test_calloc(1, sizeof(struct libusb_transfer));
}

void LIBUSB_CALL
libusb_free_transfer(struct libusb_transfer* transfer) {
    if (!transfer) {
        return;
    }
    pthread_mutex_lock(&g_mu);
    untrack_locked(transfer);
    if (queued_index_locked(transfer) >= 0) {
        g_early_transfer_frees++;
        quarantine_locked(transfer);
        transfer = NULL;
    }
    pthread_mutex_unlock(&g_mu);
    free(transfer);
}

/* libusb refuses a transfer that is already in flight with LIBUSB_ERROR_BUSY. */
int LIBUSB_CALL
libusb_submit_transfer(struct libusb_transfer* transfer) {
    assert(transfer && transfer->buffer && transfer->callback);
    pthread_mutex_lock(&g_mu);
    const int index = g_submits++;
    if (g_refuse_submit_at == index) {
        pthread_mutex_unlock(&g_mu);
        return LIBUSB_ERROR_NO_MEM;
    }
    const int resubmit = !pthread_equal(pthread_self(), g_main_thread);
    if (resubmit && g_refuse_next_resubmit) {
        g_refuse_next_resubmit = 0;
        g_refused_resubmits++;
        g_holding = 1;
        pthread_mutex_unlock(&g_mu);
        return LIBUSB_ERROR_IO;
    }
    if (resubmit && g_park_cancel_passes > 0 && (!g_park_on_thread || pthread_equal(pthread_self(), g_park_thread))) {
        /* The callback has passed its streaming check; the stop's cancels run while it waits here. */
        const int passes = g_park_cancel_passes;
        g_park_cancel_passes = 0;
        g_parked = 1;
        g_cancels_while_parked = 0;
        /* A library that never makes those passes gets the resubmission after kWaitMs, so the case reports. */
        const long long deadline = now_ms() + kWaitMs;
        while (g_cancels_while_parked < passes * kTransfers && !g_park_release && now_ms() <= deadline) {
            pthread_mutex_unlock(&g_mu);
            sleep_us(200);
            pthread_mutex_lock(&g_mu);
        }
        g_late_resubmits += g_cancels_while_parked >= passes * kTransfers;
        g_parked = 0;
        g_park_done = 1;
    }
    if (queued_index_locked(transfer) >= 0) {
        g_busy_submits++;
        pthread_mutex_unlock(&g_mu);
        return LIBUSB_ERROR_BUSY;
    }
    assert(g_queued < kMaxQueued);
    g_queue[g_queued].transfer = transfer;
    g_queue[g_queued].buffer = transfer->buffer;
    g_queue[g_queued].cancel_requested = 0;
    g_queue[g_queued].cancel_due_ms = 0;
    g_queued++;
    pthread_mutex_unlock(&g_mu);
    return 0;
}

/* libusb's contract: a cancel returns at once and the CANCELLED callback comes later; a transfer that is not in flight
 * (never submitted, already called back or already cancelled) is LIBUSB_ERROR_NOT_FOUND, with no callback for it. */
int LIBUSB_CALL
libusb_cancel_transfer(struct libusb_transfer* transfer) {
    int r = LIBUSB_ERROR_NOT_FOUND;
    pthread_mutex_lock(&g_mu);
    if (g_parked) {
        g_cancels_while_parked++;
    }
    const int i = queued_index_locked(transfer);
    if (i >= 0 && !g_queue[i].cancel_requested) {
        g_queue[i].cancel_requested = 1;
        /* A lost completion: the cancel is accepted, and no callback ever comes. */
        g_queue[i].cancel_due_ms = g_lose_next_cancel ? LLONG_MAX : now_ms() + kCancelDelayMs;
        g_lose_next_cancel = 0;
        r = 0;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

/* An event poll: under the event lock, it calls back one transfer that is due on the polling thread, or waits about
 * 1 ms when none is. While another thread handles events it waits about 1 ms for the lock and returns, as a libusb
 * event waiter does. */
int LIBUSB_CALL
libusb_handle_events_timeout_completed(libusb_context* ctx, struct timeval* tv, int* completed) {
    (void)ctx;
    (void)tv;
    (void)completed;
    int locked = 0;
    for (int i = 0; i < 20 && !locked; ++i) {
        locked = pthread_mutex_trylock(&g_events_mu) == 0;
        if (!locked) {
            sleep_us(50);
        }
    }
    if (!locked) {
        return 0;
    }
    pthread_mutex_lock(&g_mu);
    /* A retired handle's event source is gone: nothing of it is called back. */
    const int pick = g_handle_retired ? -1 : next_delivery_locked();
    if (pick < 0) {
        int cancel_to_come = 0;
        for (int i = 0; i < g_queued; ++i) {
            cancel_to_come |= g_queue[i].cancel_requested;
        }
        g_idle_polls = cancel_to_come || g_handle_retired ? 0 : g_idle_polls + 1;
        if (g_idle_polls >= kIdlePollsBeforeAbort) {
            DSD_FPRINTF(stderr, "FAIL %s: still polling with %d transfer(s) in flight and no cancellation to come\n",
                        g_case_name, g_queued);
            abort();
        }
        pthread_mutex_unlock(&g_mu);
        sleep_us(1000);
        pthread_mutex_unlock(&g_events_mu);
        return 0;
    }
    struct libusb_transfer* transfer = g_queue[pick].transfer;
    const int cancelled = g_queue[pick].cancel_requested;
    for (int i = pick; i + 1 < g_queued; ++i) {
        g_queue[i] = g_queue[i + 1];
    }
    g_queued--;
    const enum libusb_transfer_status status = cancelled ? LIBUSB_TRANSFER_CANCELLED : completion_status_locked();
    if (cancelled) {
        g_cancelled_callbacks++;
    }
    g_idle_polls = 0;
    pthread_mutex_unlock(&g_mu);

    /* libusb hands the transfer back here; from now on the library owns it. */
    transfer->status = status;
    transfer->actual_length = status == LIBUSB_TRANSFER_COMPLETED ? transfer->length : 0;
    transfer->callback(transfer);
    pthread_mutex_unlock(&g_events_mu);
    /* Pace the stream a little, outside the lock, so a stop does not wait behind a busy poller. */
    sleep_us(100);
    return 0;
}

/* Receiver-mode and other OUT requests succeed, as does the packing request; the IN reads fail, so the open falls back
 * to its default sample rates. The firmware's receiver mode is the last one requested. */
int LIBUSB_CALL
libusb_control_transfer(libusb_device_handle* dev_handle, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue,
                        uint16_t wIndex, unsigned char* data, uint16_t wLength, unsigned int timeout) {
    (void)dev_handle;
    (void)wIndex;
    (void)timeout;
    count_usb_call();
    if ((bmRequestType & LIBUSB_ENDPOINT_IN) == 0) {
        if (bRequest == AIRSPY_RECEIVER_MODE) {
            if (wValue == RECEIVER_MODE_OFF) {
                hold_here(&g_hold_receiver_off, &g_receiver_off_held);
            }
            pthread_mutex_lock(&g_mu);
            const int fail = g_fail_receiver_off && wValue == RECEIVER_MODE_OFF;
            if (!fail) {
                g_receiver_mode = (int)wValue;
            }
            pthread_mutex_unlock(&g_mu);
            if (fail) {
                return LIBUSB_ERROR_PIPE;
            }
        }
        return (int)wLength;
    }
    if (bRequest == AIRSPY_SET_PACKING && wLength == 1) {
        data[0] = 1;
        return 1;
    }
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL
libusb_clear_halt(libusb_device_handle* dev_handle, unsigned char endpoint) {
    (void)dev_handle;
    (void)endpoint;
    count_usb_call();
    return 0;
}

#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
/* With a stock libusb (the _STOCK build) these do not exist: the library must not reach them. */
int LIBUSB_CALL
libusb_device_handle_retired(libusb_device_handle* dev_handle) {
    (void)dev_handle;
    pthread_mutex_lock(&g_mu);
    const int retired = g_handle_retired;
    pthread_mutex_unlock(&g_mu);
    return retired;
}

/* libusb's contract: from here on nothing of this handle is called back, and transfers in flight stay listed. */
int LIBUSB_CALL
libusb_retire_device_handle(libusb_device_handle* dev_handle) {
    (void)dev_handle;
    pthread_mutex_lock(&g_mu);
    g_retire_calls++;
    g_handle_retired = 1;
    pthread_mutex_unlock(&g_mu);
    return 0;
}
#endif

int LIBUSB_CALL
libusb_init(libusb_context** ctx) {
    *ctx = (libusb_context*)(void*)&g_fake_context;
    return 0;
}

void LIBUSB_CALL
libusb_exit(libusb_context* ctx) {
    (void)ctx;
    count_usb_call();
}

ssize_t LIBUSB_CALL
libusb_get_device_list(libusb_context* ctx, libusb_device*** list) {
    (void)ctx;
    *list = g_device_list;
    return 1;
}

void LIBUSB_CALL
libusb_free_device_list(libusb_device** list, int unref_devices) {
    (void)list;
    (void)unref_devices;
}

int LIBUSB_CALL
libusb_get_device_descriptor(libusb_device* dev, struct libusb_device_descriptor* desc) {
    (void)dev;
    DSD_MEMSET(desc, 0, sizeof(*desc));
    desc->idVendor = airspy_usb_vid;
    desc->idProduct = airspy_usb_pid;
    return 0;
}

int LIBUSB_CALL
libusb_open(libusb_device* dev, libusb_device_handle** dev_handle) {
    (void)dev;
    *dev_handle = (libusb_device_handle*)(void*)&g_fake_handle;
    return 0;
}

void LIBUSB_CALL
libusb_close(libusb_device_handle* dev_handle) {
    (void)dev_handle;
    count_usb_call();
}

int LIBUSB_CALL
libusb_kernel_driver_active(libusb_device_handle* dev_handle, int interface_number) {
    (void)dev_handle;
    (void)interface_number;
    return 0;
}

int LIBUSB_CALL
libusb_detach_kernel_driver(libusb_device_handle* dev_handle, int interface_number) {
    (void)dev_handle;
    (void)interface_number;
    return 0;
}

int LIBUSB_CALL
libusb_set_configuration(libusb_device_handle* dev_handle, int configuration) {
    (void)dev_handle;
    (void)configuration;
    return 0;
}

int LIBUSB_CALL
libusb_claim_interface(libusb_device_handle* dev_handle, int interface_number) {
    (void)dev_handle;
    (void)interface_number;
    return 0;
}

int LIBUSB_CALL
libusb_release_interface(libusb_device_handle* dev_handle, int interface_number) {
    (void)dev_handle;
    (void)interface_number;
    count_usb_call();
    return 0;
}

int LIBUSB_CALL
libusb_get_string_descriptor_ascii(libusb_device_handle* dev_handle, uint8_t desc_index, unsigned char* data,
                                   int length) {
    (void)dev_handle;
    (void)desc_index;
    (void)data;
    (void)length;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

/* The IQ converters live in their own upstream files; with raw samples the consumer never runs them. */
static iqconverter_float_t g_cnv_f;
static iqconverter_int16_t g_cnv_i;

iqconverter_float_t*
iqconverter_float_create(const float* hb_kernel, int len) {
    (void)hb_kernel;
    (void)len;
    return &g_cnv_f;
}

void
iqconverter_float_free(iqconverter_float_t* cnv) {
    (void)cnv;
}

void
iqconverter_float_reset(iqconverter_float_t* cnv) {
    (void)cnv;
}

void
iqconverter_float_process(iqconverter_float_t* cnv, float* samples, int len) {
    (void)cnv;
    (void)samples;
    (void)len;
}

iqconverter_int16_t*
iqconverter_int16_create(const int16_t* hb_kernel, int len) {
    (void)hb_kernel;
    (void)len;
    return &g_cnv_i;
}

void
iqconverter_int16_free(iqconverter_int16_t* cnv) {
    (void)cnv;
}

void
iqconverter_int16_reset(iqconverter_int16_t* cnv) {
    (void)cnv;
}

void
iqconverter_int16_process(iqconverter_int16_t* cnv, int16_t* samples, int len) {
    (void)cnv;
    (void)samples;
    (void)len;
}

/* ---- harness ---- */

static int
on_samples(airspy_transfer* transfer) {
    (void)transfer;
    pthread_mutex_lock(&g_mu);
    g_samples++;
    pthread_mutex_unlock(&g_mu);
    return 0;
}

static int g_failures;

static void
expect(const char* name, int ok, const char* what) {
    if (ok) {
        return;
    }
    g_failures++;
    pthread_mutex_lock(&g_mu);
    DSD_FPRINTF(stderr,
                "FAIL %s: %s (in_flight=%d early_frees=%d/%d busy_submits=%d submits=%d (at hold %d) completions=%d "
                "cancelled=%d samples=%d)\n",
                name, what, g_queued, g_early_transfer_frees, g_early_buffer_frees, g_busy_submits, g_submits,
                g_submits_at_hold, g_completions, g_cancelled_callbacks, g_samples);
    pthread_mutex_unlock(&g_mu);
}

static int
read_counter(const int* counter) {
    pthread_mutex_lock(&g_mu);
    const int value = *counter;
    pthread_mutex_unlock(&g_mu);
    return value;
}

/* Opens the stub device with raw samples, so the consumer only counts blocks, and resets the accounting. */
static airspy_device_t*
open_case(const char* name) {
    pthread_mutex_lock(&g_mu);
    g_queued = 0;
    g_holding = 0;
    g_fail_next = 0;
    g_refuse_submit_at = -1;
    g_submits = 0;
    g_submits_at_hold = -1;
    g_completions = 0;
    g_cancelled_callbacks = 0;
    g_samples = 0;
    g_early_transfer_frees = 0;
    g_early_buffer_frees = 0;
    g_busy_submits = 0;
    g_refuse_next_resubmit = 0;
    g_refused_resubmits = 0;
    g_park_cancel_passes = 0;
    g_park_on_thread = 0;
    g_park_release = 0;
    g_park_done = 0;
    g_parked = 0;
    g_cancels_while_parked = 0;
    g_late_resubmits = 0;
    g_idle_polls = 0;
    g_receiver_mode = -1;
    g_lose_next_cancel = 0;
    g_fail_receiver_off = 0;
    g_handle_retired = 0;
    g_retire_calls = 0;
    g_usb_calls = 0;
    g_fail_thread_at = -1;
    g_thread_starts = 0;
    g_attr_inits = 0;
    g_attr_destroys = 0;
    g_case_name = name;
    pthread_mutex_unlock(&g_mu);

    airspy_device_t* dev = NULL;
    const int rc = airspy_open(&dev);
    if (rc != AIRSPY_SUCCESS || dev == NULL) {
        DSD_FPRINTF(stderr, "%s: airspy_open failed (%d)\n", name, rc);
        abort();
    }
    (void)airspy_set_sample_type(dev, AIRSPY_SAMPLE_RAW);
    return dev;
}

/* Waits until the consumer has seen this many sample blocks; 0 after kWaitMs. */
static int
wait_for_samples(int count) {
    const long long deadline = now_ms() + kWaitMs;
    while (read_counter(&g_samples) < count) {
        if (now_ms() > deadline) {
            return 0;
        }
        sleep_us(1000);
    }
    return 1;
}

/* Waits until the stream has ended by itself; 0 after kWaitMs. */
static int
wait_for_stream_end(airspy_device_t* dev) {
    const long long deadline = now_ms() + kWaitMs;
    while (airspy_is_streaming(dev)) {
        if (now_ms() > deadline) {
            return 0;
        }
        sleep_us(1000);
    }
    return 1;
}

/* From now on transfers come back only when cancelled, kCancelDelayMs after the cancel. Taking the event lock waits
 * out a callback under way, so every transfer is in flight here. */
static void
hold_stream(void) {
    pthread_mutex_lock(&g_events_mu);
    pthread_mutex_lock(&g_mu);
    g_holding = 1;
    g_submits_at_hold = g_submits;
    pthread_mutex_unlock(&g_mu);
    pthread_mutex_unlock(&g_events_mu);
}

static void
release_stream(void) {
    pthread_mutex_lock(&g_mu);
    g_holding = 0;
    pthread_mutex_unlock(&g_mu);
}

/* The next completion fails with ERROR, which ends the stream; the transfers still out come back only when cancelled. */
static void
fail_next_completion(void) {
    pthread_mutex_lock(&g_mu);
    g_fail_next = 1;
    pthread_mutex_unlock(&g_mu);
}

/* Starts the stream and waits for one run of sample blocks; a failed start or missing blocks fail the case. */
static void
stream_run(const char* name, airspy_device_t* dev, const char* what) {
    const int base = read_counter(&g_samples);
    const int rc = airspy_start_rx(dev, on_samples, NULL);
    expect(name, rc == AIRSPY_SUCCESS, what);
    if (rc == AIRSPY_SUCCESS) {
        expect(name, wait_for_samples(base + kSamplesPerRun), "the stream delivered samples");
    }
}

/* Closes the device and checks what every case needs: nothing freed while libusb owned it, nothing left in flight, no
 * busy resubmission, and every block released. Then drops whatever the case left, so the next one starts clean. */
static void finish_case(const char* name);

static void
close_case(const char* name, airspy_device_t* dev) {
    (void)airspy_close(dev);
    finish_case(name);
}

static void
finish_case(const char* name) {
    expect(name, read_counter(&g_queued) == 0, "no transfer in flight after close");
    expect(name, read_counter(&g_early_transfer_frees) == 0, "no transfer freed before its callback");
    expect(name, read_counter(&g_early_buffer_frees) == 0, "no buffer freed before its transfer's callback");
    expect(name, read_counter(&g_busy_submits) == 0, "no transfer submitted while still in flight");
    expect(name, read_counter(&g_live_count) == 0, "every block released");

    pthread_mutex_lock(&g_mu);
    g_queued = 0;
    for (int i = 0; i < g_quarantined_count; ++i) {
        free(g_quarantined[i]);
    }
    g_quarantined_count = 0;
    for (int i = 0; i < g_live_count; ++i) {
        free(g_live[i]);
    }
    g_live_count = 0;
    pthread_mutex_unlock(&g_mu);
}

/* ---- a close that wins the teardown ---- */

static const float kRefusedFloatKernel[3] = {0.25f, 0.5f, 0.25f};
static const int16_t kRefusedInt16Kernel[3] = {8192, 16384, 8192};

enum refused_call { kRefusedStop, kRefusedStart, kRefusedPacking, kRefusedFloat, kRefusedInt16, kRefusedCalls };

struct teardown_call {
    airspy_device_t* dev;
    int which; /* enum refused_call; -1: close */
    int rc;
};

static void*
teardown_call_main(void* arg) {
    struct teardown_call* call = arg;
    switch (call->which) {
        case kRefusedStop: call->rc = airspy_stop_rx(call->dev); break;
        case kRefusedStart: call->rc = airspy_start_rx(call->dev, on_samples, NULL); break;
        case kRefusedPacking: call->rc = airspy_set_packing(call->dev, 1); break;
        case kRefusedFloat: call->rc = airspy_set_conversion_filter_float32(call->dev, kRefusedFloatKernel, 3); break;
        case kRefusedInt16: call->rc = airspy_set_conversion_filter_int16(call->dev, kRefusedInt16Kernel, 3); break;
        default: call->rc = airspy_close(call->dev); break;
    }
    return NULL;
}

/* Waits until *flag is set; 0 after kWaitMs. */
static int
wait_held(const int* flag) {
    const long long deadline = now_ms() + kWaitMs;
    pthread_mutex_lock(&g_hold_mu);
    int held = *flag;
    pthread_mutex_unlock(&g_hold_mu);
    while (!held && now_ms() < deadline) {
        sleep_us(1000);
        pthread_mutex_lock(&g_hold_mu);
        held = *flag;
        pthread_mutex_unlock(&g_hold_mu);
    }
    return held;
}

static void
release_hold(int* hold) {
    pthread_mutex_lock(&g_hold_mu);
    *hold = 0;
    pthread_cond_broadcast(&g_hold_cv);
    pthread_mutex_unlock(&g_hold_mu);
}

/* A close of a healthy device owns the teardown (held in its receiver-off request) when a stop, a start, a packing
 * change or a filter change is refused it; that call is held right after the refusal while the close finishes and
 * frees the device. The refused call must then answer AIRSPY_ERROR_BUSY from its admission alone, without touching the
 * freed device (the address sanitizer reports any read). */
static void
close_wins_teardown(int which) {
    static const char* const kNames[kRefusedCalls] = {
        "close_wins_teardown (stop)",         "close_wins_teardown (start)",        "close_wins_teardown (packing)",
        "close_wins_teardown (float filter)", "close_wins_teardown (int16 filter)",
    };
    const char* name = kNames[which];
    airspy_device_t* dev = open_case(name);
    pthread_mutex_lock(&g_hold_mu);
    g_hold_receiver_off = 1;
    g_receiver_off_held = 0;
    g_hold_refused = 1;
    g_refused_held = 0;
    pthread_mutex_unlock(&g_hold_mu);
    struct teardown_call close_call = {dev, -1, 1};
    pthread_t closer;
    if (pthread_create(&closer, NULL, teardown_call_main, &close_call) != 0) {
        abort();
    }
    expect(name, wait_held(&g_receiver_off_held), "the close owns the teardown, held in its receiver-off request");
    struct teardown_call refused = {dev, which, 1};
    pthread_t caller;
    if (pthread_create(&caller, NULL, teardown_call_main, &refused) != 0) {
        abort();
    }
    expect(name, wait_held(&g_refused_held), "the other call is refused the teardown and held there");
    release_hold(&g_hold_receiver_off);
    (void)pthread_join(closer, NULL);
    expect(name, close_call.rc == AIRSPY_SUCCESS, "the close frees the device");
    release_hold(&g_hold_refused);
    (void)pthread_join(caller, NULL);
    expect(name, refused.rc == AIRSPY_ERROR_BUSY, "the refused call answers AIRSPY_ERROR_BUSY");
    finish_case(name);
}

/* A stop while streaming: every transfer is in flight, and each comes back only as cancelled, 50 ms after its cancel.
 * The stop must return only after all of them have, with nothing resubmitted. */
static void
stop_waits_for_deferred_cancel(void) {
    const char* name = "stop_waits_for_deferred_cancel";
    airspy_device_t* dev = open_case(name);
    stream_run(name, dev, "start");
    hold_stream();
    const int rc = airspy_stop_rx(dev);
    expect(name, rc == AIRSPY_SUCCESS, "stop");
    expect(name, read_counter(&g_queued) == 0, "no transfer in flight when the stop returned");
    expect(name, read_counter(&g_cancelled_callbacks) == kTransfers,
           "every transfer called back as cancelled before the stop returned");
    expect(name, read_counter(&g_submits) == read_counter(&g_submits_at_hold), "no submission after the stop");
    expect(name, !airspy_is_streaming(dev), "not streaming after the stop");
    close_case(name, dev);
}

/* Close after a stop, and close that stops by itself, both with cancellations still to come: neither may free a
 * transfer or a buffer libusb still owns. */
static void
close_after_stop_frees_nothing_outstanding(int explicit_stop) {
    const char* name = explicit_stop ? "close_after_stop_frees_nothing_outstanding (explicit stop)"
                                     : "close_after_stop_frees_nothing_outstanding (stop inside close)";
    airspy_device_t* dev = open_case(name);
    stream_run(name, dev, "start");
    hold_stream();
    if (explicit_stop) {
        (void)airspy_stop_rx(dev);
    }
    close_case(name, dev);
    expect(name, read_counter(&g_cancelled_callbacks) == kTransfers, "every transfer called back as cancelled");
}

/* A restart, as a retune does: stop, then start again. The start must submit only transfers libusb has returned, both
 * after a stop whose cancellations come late and after a stream that ended by itself (one transfer failed, the rest
 * still out) with no stop in between. */
static void
restart_reuses_only_returned_transfers(int after_stop) {
    const char* name = after_stop ? "restart_reuses_only_returned_transfers (after a stop)"
                                  : "restart_reuses_only_returned_transfers (after the stream ended by itself)";
    airspy_device_t* dev = open_case(name);
    stream_run(name, dev, "start");
    if (after_stop) {
        hold_stream();
        (void)airspy_stop_rx(dev);
    } else {
        fail_next_completion();
        expect(name, wait_for_stream_end(dev), "the stream ended after the failed transfer");
    }
    release_stream();
    stream_run(name, dev, "restart");
    expect(name, read_counter(&g_busy_submits) == 0, "the restart submitted no transfer still in flight");
    hold_stream();
    (void)airspy_stop_rx(dev);
    close_case(name, dev);
}

/* The third submission of a start is refused: the two in flight come back only when cancelled, 50 ms later. The failed
 * start must take both back before it returns and switch the receiver it switched on off again, so the device is idle:
 * a start can follow at once, and the stop that airspy_source makes after a failed start finds nothing to do. */
static void
partial_start_submit(int stop_first) {
    const char* name = stop_first ? "partial_start_submit (stop, then start)" : "partial_start_submit (start again)";
    airspy_device_t* dev = open_case(name);
    pthread_mutex_lock(&g_mu);
    g_refuse_submit_at = 2;
    g_holding = 1;
    pthread_mutex_unlock(&g_mu);
    const int rc = airspy_start_rx(dev, on_samples, NULL);
    expect(name, rc == AIRSPY_ERROR_LIBUSB, "the start fails");
    expect(name, read_counter(&g_submits) == 3, "the start stopped at the refused submission");
    expect(name, read_counter(&g_queued) == 0, "no transfer in flight when the failed start returned");
    expect(name, read_counter(&g_cancelled_callbacks) == 2,
           "both submitted transfers called back as cancelled before the failed start returned");
    expect(name, !airspy_is_streaming(dev), "not streaming after the failed start");
    expect(name, read_counter(&g_receiver_mode) == RECEIVER_MODE_OFF, "the receiver is off after the failed start");
    if (stop_first) {
        expect(name, airspy_stop_rx(dev) == AIRSPY_SUCCESS, "stop after the failed start");
    }
    release_stream();
    stream_run(name, dev, "start after the failed start");
    expect(name, read_counter(&g_receiver_mode) == RECEIVER_MODE_RX, "the receiver is on after the start");
    expect(name, read_counter(&g_busy_submits) == 0, "the start after the failed one submitted no transfer in flight");
    hold_stream();
    (void)airspy_stop_rx(dev);
    close_case(name, dev);
}

/* A start whose consumer thread (the first) or transfer thread (the second) cannot start, as when the system is out of
 * threads. The failed start must leave the device idle, so a start can follow at once, and destroy the thread
 * attributes it initialised: a caller that keeps retrying on the same device would otherwise leak them every time. */
static void
thread_start_failure(int fail_at) {
    const char* name =
        fail_at == 0 ? "thread_start_failure (consumer thread)" : "thread_start_failure (transfer thread)";
    airspy_device_t* dev = open_case(name);
    pthread_mutex_lock(&g_mu);
    g_fail_thread_at = fail_at;
    pthread_mutex_unlock(&g_mu);
    const int rc = airspy_start_rx(dev, on_samples, NULL);
    expect(name, rc == AIRSPY_ERROR_THREAD, "the start fails");
    expect(name, read_counter(&g_thread_starts) == fail_at + 1, "the start stopped at the thread that failed");
    expect(name, read_counter(&g_attr_inits) == 1, "the start initialised the thread attributes once");
    expect(name, read_counter(&g_attr_destroys) == 1, "the failed start destroyed the thread attributes");
    expect(name, read_counter(&g_queued) == 0, "no transfer in flight when the failed start returned");
    expect(name, !airspy_is_streaming(dev), "not streaming after the failed start");
    stream_run(name, dev, "start after the failed start");
    expect(name, read_counter(&g_attr_destroys) == read_counter(&g_attr_inits),
           "every thread attribute object destroyed after the start");
    hold_stream();
    (void)airspy_stop_rx(dev);
    close_case(name, dev);
}

/* A packing change reallocates the transfers. After a stream that ended by itself, with transfers still out, it must
 * wait for them before freeing any. */
static void
packing_change_waits_for_ended_stream(void) {
    const char* name = "packing_change_waits_for_ended_stream";
    airspy_device_t* dev = open_case(name);
    stream_run(name, dev, "start");
    fail_next_completion();
    expect(name, wait_for_stream_end(dev), "the stream ended after the failed transfer");
    const int rc = airspy_set_packing(dev, 1);
    expect(name, rc == AIRSPY_SUCCESS, "packing change");
    expect(name, read_counter(&g_queued) == 0, "no transfer in flight after the packing change");
    expect(name, read_counter(&g_early_transfer_frees) == 0, "no transfer freed before its callback");
    expect(name, read_counter(&g_early_buffer_frees) == 0, "no buffer freed before its transfer's callback");
    release_stream();
    stream_run(name, dev, "start with packing");
    hold_stream();
    (void)airspy_stop_rx(dev);
    close_case(name, dev);
}

/* A resubmission from a callback is refused: that transfer is back for good, and the others are held. The stream ends
 * by itself, and the stop must still drain to zero, which it cannot if the refused transfer kept its slot. */
static void
failed_resubmit_returns_its_slot(void) {
    const char* name = "failed_resubmit_returns_its_slot";
    airspy_device_t* dev = open_case(name);
    stream_run(name, dev, "start");
    pthread_mutex_lock(&g_mu);
    g_refuse_next_resubmit = 1;
    pthread_mutex_unlock(&g_mu);
    expect(name, wait_for_stream_end(dev), "the stream ended after the refused resubmission");
    expect(name, read_counter(&g_refused_resubmits) == 1, "one resubmission refused");
    (void)airspy_stop_rx(dev);
    expect(name, read_counter(&g_queued) == 0, "no transfer in flight when the stop returned");
    expect(name, read_counter(&g_cancelled_callbacks) == kTransfers - 1,
           "the other transfers called back as cancelled before the stop returned");
    close_case(name, dev);
}

/* Polls for events from outside libairspy, as a synchronous control transfer on another thread does, until its
 * parked resubmission has gone in. */
static void*
other_poller_main(void* arg) {
    (void)arg;
    while (read_counter(&g_park_done) == 0) {
        (void)libusb_handle_events_timeout_completed(NULL, NULL, NULL);
    }
    return NULL;
}

/* A completion passes the callback's streaming check just before a stop, and its resubmission goes in only after the
 * stop has cancelled every transfer: on the transfer thread, after the stop's first cancels (the drain must cancel it
 * again), or on another polling thread, after the drain's first pass too (each pass must cancel again). */
static void
drain_cancels_a_late_resubmit(int on_other_thread) {
    const char* name = on_other_thread ? "drain_cancels_a_late_resubmit (on another polling thread)"
                                       : "drain_cancels_a_late_resubmit (on the transfer thread)";
    airspy_device_t* dev = open_case(name);
    stream_run(name, dev, "start");
    /* A value on every path, for compilers that cannot tell the join below is as conditional as the start. */
    pthread_t poller = g_main_thread;
    pthread_mutex_lock(&g_mu);
    g_park_cancel_passes = on_other_thread ? 2 : 1;
    g_park_on_thread = on_other_thread;
    if (on_other_thread) {
        /* Before the thread runs, so its first resubmission is the parked one. */
        if (pthread_create(&poller, NULL, other_poller_main, NULL) != 0) {
            DSD_FPRINTF(stderr, "%s: could not start the polling thread\n", name);
            abort();
        }
        g_park_thread = poller;
    }
    pthread_mutex_unlock(&g_mu);
    const long long deadline = now_ms() + kWaitMs;
    while (!read_counter(&g_parked) && now_ms() <= deadline) {
        sleep_us(200);
    }
    expect(name, read_counter(&g_parked), "a resubmission waits inside the callback");
    /* The callback under way holds the event lock, so hold the rest without it: they come back only when cancelled. */
    pthread_mutex_lock(&g_mu);
    g_holding = 1;
    pthread_mutex_unlock(&g_mu);
    const int rc = airspy_stop_rx(dev);
    expect(name, rc == AIRSPY_SUCCESS, "stop");
    expect(name, read_counter(&g_late_resubmits) == 1, "the resubmission went in after the stop's cancels");
    expect(name, read_counter(&g_queued) == 0, "no transfer in flight when the stop returned");
    expect(name, read_counter(&g_cancelled_callbacks) == kTransfers,
           "every transfer, the late one too, called back as cancelled");
    if (on_other_thread) {
        (void)pthread_join(poller, NULL);
    }
    close_case(name, dev);
}

/* The next transfer cancelled never comes back (usbfs dropped its completion). */
static void
lose_next_cancel(void) {
    pthread_mutex_lock(&g_mu);
    g_lose_next_cancel = 1;
    pthread_mutex_unlock(&g_mu);
}

/* The harness drops the blocks a wedged device kept, so the next case starts clean. */
static void
drop_kept_blocks(void) {
    pthread_mutex_lock(&g_mu);
    g_queued = 0;
    for (int i = 0; i < g_quarantined_count; ++i) {
        free(g_quarantined[i]);
    }
    g_quarantined_count = 0;
    for (int i = 0; i < g_live_count; ++i) {
        free(g_live[i]);
    }
    g_live_count = 0;
    pthread_mutex_unlock(&g_mu);
}

static void expect_kept(const char* name, int usb_calls);

/* A wedged device's transfers are kept, and libusb may still call one back after the stop returned (a stock libusb,
 * with no retirement, keeps polling its descriptor): each callback must queue no samples and resubmit nothing. */
static void
expect_late_callbacks_deliver_nothing(const char* name) {
    struct libusb_transfer* late[kMaxQueued];
    int late_count = 0;
    pthread_mutex_lock(&g_events_mu);
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_queued; ++i) {
        late[late_count++] = g_queue[i].transfer;
    }
    g_queued = 0;
    const int submits = g_submits;
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < late_count; ++i) {
        late[i]->status = LIBUSB_TRANSFER_COMPLETED;
        late[i]->actual_length = late[i]->length;
        late[i]->callback(late[i]);
    }
    pthread_mutex_unlock(&g_events_mu);
    const int samples = read_counter(&g_samples);
    sleep_us(20000);
    expect(name, read_counter(&g_submits) == submits, "a late callback after the wedge resubmits nothing");
    expect(name, read_counter(&g_samples) == samples, "and queues no samples");
}

/* What a wedged device must show once the call under test returned @p rc: AIRSPY_ERROR_WEDGED, the device marked wedged
 * and its handle retired, nothing freed while libusb owned it, no sample callback after the return (the consumer was
 * joined), and no further USB I/O: a second stop, a start, a packing change and close each return the wedge at once,
 * and close keeps the device instead of releasing the interface, closing the handle or exiting the context. Close
 * comes last: the device is not used after it (VENDORED_LIBAIRSPY_REAL_LIBUSB checks a repeated close). */
static void
expect_wedged(const char* name, airspy_device_t* dev, int rc, const char* what) {
    expect(name, rc == AIRSPY_ERROR_WEDGED, what);
    expect(name, airspy_is_wedged(dev) == 1, "device wedged");
#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
    expect(name, read_counter(&g_retire_calls) >= 1, "libusb handle retired");
#else
    expect(name, read_counter(&g_retire_calls) == 0, "no retirement asked of a stock libusb");
#endif
    expect(name, !airspy_is_streaming(dev), "not streaming");
    expect_late_callbacks_deliver_nothing(name);
    const int samples = read_counter(&g_samples);
    const int usb_calls = read_counter(&g_usb_calls);
    sleep_us(50000);
    expect(name, read_counter(&g_samples) == samples, "no sample callback after the wedge was reported");
    expect(name, airspy_stop_rx(dev) == AIRSPY_ERROR_WEDGED, "a second stop returns the wedge");
    expect(name, airspy_start_rx(dev, on_samples, NULL) == AIRSPY_ERROR_WEDGED, "a start returns the wedge");
    expect(name, airspy_set_packing(dev, 1) == AIRSPY_ERROR_WEDGED, "a packing change returns the wedge");
    expect(name, airspy_set_sample_type(dev, AIRSPY_SAMPLE_INT16_IQ) == AIRSPY_ERROR_WEDGED,
           "a sample type change returns the wedge");
    static const float kFilterFloat[3] = {0.25f, 0.5f, 0.25f};
    static const int16_t kFilterInt16[3] = {8192, 16384, 8192};
    expect(name, airspy_set_conversion_filter_float32(dev, kFilterFloat, 3) == AIRSPY_ERROR_WEDGED,
           "a float filter change returns the wedge");
    expect(name, airspy_set_conversion_filter_int16(dev, kFilterInt16, 3) == AIRSPY_ERROR_WEDGED,
           "an int16 filter change returns the wedge");
    uint8_t board_id = 0;
    expect(name, airspy_board_id_read(dev, &board_id) != AIRSPY_SUCCESS, "a control request fails");
    expect(name, airspy_close(dev) == AIRSPY_ERROR_WEDGED, "close keeps the device");
    expect_kept(name, usb_calls);
}

/* After close kept the device: no USB I/O since @p usb_calls, nothing freed while libusb owned it, the device and its
 * buffers still allocated. */
static void
expect_kept(const char* name, int usb_calls) {
    expect(name, read_counter(&g_usb_calls) == usb_calls, "no USB I/O once wedged");
    expect(name, read_counter(&g_early_transfer_frees) == 0, "no transfer freed before its callback");
    expect(name, read_counter(&g_early_buffer_frees) == 0, "no buffer freed before its transfer's callback");
    expect(name, read_counter(&g_live_count) > 0, "the device and its buffers kept");
    drop_kept_blocks();
}

/* A stop while streaming, and one cancelled transfer never comes back: the stop gives up AIRSPY_DRAIN_TIMEOUT_MS into
 * its drain instead of waiting forever. */
static void
stop_with_lost_completion_wedges(int fail_receiver_off) {
    const char* name = fail_receiver_off ? "stop_with_lost_completion_wedges (receiver-off request fails too)"
                                         : "stop_with_lost_completion_wedges";
    airspy_device_t* dev = open_case(name);
    stream_run(name, dev, "start");
    hold_stream();
    lose_next_cancel();
    pthread_mutex_lock(&g_mu);
    g_fail_receiver_off = fail_receiver_off;
    pthread_mutex_unlock(&g_mu);
    const long long started = now_ms();
    const int rc = airspy_stop_rx(dev);
    const long long took = now_ms() - started;
    expect(name, took >= AIRSPY_DRAIN_TIMEOUT_MS - 50, "the drain waited out its deadline");
    expect(name, took < AIRSPY_DRAIN_TIMEOUT_MS + 3000, "the drain ended near its deadline");
    expect(name, read_counter(&g_queued) == 1, "only the lost transfer is still in flight");
    expect_wedged(name, dev, rc, "the stop returns the wedge, not the receiver-off error");
}

/* Close that stops by itself meets the lost completion: it must decide after its stop, before it frees anything. */
static void
close_discovers_wedge(void) {
    const char* name = "close_discovers_wedge";
    airspy_device_t* dev = open_case(name);
    stream_run(name, dev, "start");
    hold_stream();
    lose_next_cancel();
    const int usb_calls = read_counter(&g_usb_calls);
    expect(name, airspy_close(dev) == AIRSPY_ERROR_WEDGED, "close returns the wedge");
    /* Only the stop's receiver-off request: no interface release, handle close or context exit. */
    expect_kept(name, usb_calls + 1);
}

/* A stream ends by itself (a transfer failed) with a cancelled transfer lost: the packing change, and in the second
 * run a restart, reap it first, and must return the wedge instead of freeing or resubmitting the transfers. */
static void
ended_stream_with_lost_completion(int restart) {
    const char* name =
        restart ? "ended_stream_with_lost_completion (restart)" : "ended_stream_with_lost_completion (packing change)";
    airspy_device_t* dev = open_case(name);
    stream_run(name, dev, "start");
    lose_next_cancel();
    fail_next_completion();
    expect(name, wait_for_stream_end(dev), "the stream ended after the failed transfer");
    const int submits = read_counter(&g_submits);
    const int rc = restart ? airspy_start_rx(dev, on_samples, NULL) : airspy_set_packing(dev, 1);
    expect(name, read_counter(&g_submits) == submits, "nothing resubmitted");
    expect_wedged(name, dev, rc, restart ? "the restart returns the wedge" : "the packing change returns the wedge");
}

/* The third submission of a start is refused and one of the two in flight is lost: the failed start returns the wedge
 * in preference to its own error. */
static void
partial_start_with_lost_completion(void) {
    const char* name = "partial_start_with_lost_completion";
    airspy_device_t* dev = open_case(name);
    pthread_mutex_lock(&g_mu);
    g_refuse_submit_at = 2;
    g_holding = 1;
    g_lose_next_cancel = 1;
    pthread_mutex_unlock(&g_mu);
    const int rc = airspy_start_rx(dev, on_samples, NULL);
    expect_wedged(name, dev, rc, "the failed start returns the wedge");
}

/* A control transfer on another thread missed its deadline while streaming and libusb retired the handle: nothing
 * comes back any more. The transfer thread must end the stream by itself, and the stop must still join both threads
 * and return the wedge at once, with no USB I/O. */
static void
retired_handle_while_streaming(void) {
    const char* name = "retired_handle_while_streaming";
    airspy_device_t* dev = open_case(name);
    stream_run(name, dev, "start");
    pthread_mutex_lock(&g_mu);
    g_handle_retired = 1;
    pthread_mutex_unlock(&g_mu);
    expect(name, wait_for_stream_end(dev), "the stream ended by itself");
    const int usb_calls = read_counter(&g_usb_calls);
    const long long started = now_ms();
    const int rc = airspy_stop_rx(dev);
    expect(name, now_ms() - started < AIRSPY_DRAIN_TIMEOUT_MS, "the stop did not wait for the drain deadline");
    expect(name, read_counter(&g_usb_calls) == usb_calls, "the stop made no USB I/O");
    expect_wedged(name, dev, rc, "the stop returns the wedge");
}

/* A control transfer on another thread misses its deadline while the transfer thread is still inside a callback, so
 * the stream is still on when libusb retires the handle: a packing change must report the wedge, not that the device
 * is busy. */
static void
packing_change_reports_wedge_first(void) {
    const char* name = "packing_change_reports_wedge_first";
    airspy_device_t* dev = open_case(name);
    stream_run(name, dev, "start");
    pthread_mutex_lock(&g_mu);
    g_park_cancel_passes = 1;
    pthread_mutex_unlock(&g_mu);
    const long long deadline = now_ms() + kWaitMs;
    while (!read_counter(&g_parked) && now_ms() < deadline) {
        sleep_us(500);
    }
    expect(name, read_counter(&g_parked), "the transfer thread is inside a callback");
    pthread_mutex_lock(&g_mu);
    g_handle_retired = 1;
    pthread_mutex_unlock(&g_mu);
    expect(name, airspy_is_streaming(dev), "the stream has not noticed yet");
    const int usb_calls = read_counter(&g_usb_calls);
    expect(name, airspy_set_packing(dev, 1) == AIRSPY_ERROR_WEDGED, "the packing change reports the wedge");
    expect(name, read_counter(&g_usb_calls) == usb_calls, "with no USB I/O");
    pthread_mutex_lock(&g_mu);
    g_park_release = 1;
    pthread_mutex_unlock(&g_mu);
    expect(name, wait_for_stream_end(dev), "the stream ended by itself");
    expect_wedged(name, dev, airspy_stop_rx(dev), "the stop returns the wedge");
}

int
main(void) {
#ifdef _WIN32
    /* The harness paces in steps of about 1 ms, which Windows stretches to its 15.6 ms timer tick unless asked. */
    (void)timeBeginPeriod(1);
#endif
    g_main_thread = pthread_self();
    stop_waits_for_deferred_cancel();
    close_after_stop_frees_nothing_outstanding(1);
    close_after_stop_frees_nothing_outstanding(0);
    restart_reuses_only_returned_transfers(1);
    restart_reuses_only_returned_transfers(0);
    partial_start_submit(0);
    partial_start_submit(1);
    thread_start_failure(0);
    thread_start_failure(1);
    packing_change_waits_for_ended_stream();
    failed_resubmit_returns_its_slot();
    drain_cancels_a_late_resubmit(0);
    drain_cancels_a_late_resubmit(1);
    stop_with_lost_completion_wedges(0);
    stop_with_lost_completion_wedges(1);
    close_discovers_wedge();
    ended_stream_with_lost_completion(0);
    ended_stream_with_lost_completion(1);
    partial_start_with_lost_completion();
    for (int which = 0; which < kRefusedCalls; ++which) {
        close_wins_teardown(which);
    }
#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
    const int retiring_libusb = 1;
#else
    const int retiring_libusb = 0;
#endif
    if (retiring_libusb) { /* with a stock libusb nothing retires a handle */
        retired_handle_while_streaming();
        packing_change_reports_wedge_first();
    }

    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d expectation(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
