// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The vendored librtlsdr's async reader (android/third_party/librtlsdr) accounting for its USB transfers, and the same
 * patched reader as the desktop releases build it (DESKTOP_LIBRTLSDR_TRANSFERS, tests/CMakeLists.txt).
 * rtlsdr_read_async() is compiled against stub libusb entry points: a submitted transfer waits in a queue, and a second
 * thread calls it back with the status the case picks. It does so while the reader polls for events, as libusb runs
 * callbacks inside an event poll, and in one case while the reader is still submitting, as a synchronous control
 * transfer polling on another thread does. A reader with no transfer left must return -1 instead of waiting forever,
 * and whatever ends it, it must keep handling events until every transfer it submitted has been called back: libusb
 * owns a transfer from its submission to its callback, so freeing it or its buffer before then is undefined behaviour.
 * After a wedge the transfers still out are called back late, as a stock libusb may: nothing may come of it. The _STOCK
 * build sees libusb.h without the retirement extension (tests/io/stock_libusb), as the desktop releases do. The
 * vendored copy lets the transfers of a stopped stream finish for up to RTLSDR_FINISH_MS before it cancels what is left
 * (DSD_TEST_RTLSDR_STOP_FINISHES); the desktop series cancels them at once. The rules of that wait are checked with
 * scripted polls: each poll of the wait runs on the reader's own thread, takes the time the case gives it, calls back
 * the transfers the case names and returns what the case says, and the timeout each one asked for, every cancellation
 * and every line the library printed are recorded, so no second thread decides the outcome. In those cases the
 * library's clock is the test's own, which only the scripted polls advance, so no thread schedule changes what the
 * library sees of time. Each poll of the wait must hold libusb's event lock; a case can have another thread hold it
 * for a while (lock_busy_ms), and the reader's millisecond sleeps on finding it held advance that clock too.
 */

/* Every system header librtlsdr.c uses comes in here, before its heap calls are renamed below. */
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
#include <rtl-sdr.h>
#include <signal.h> // IWYU pragma: keep
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h> // IWYU pragma: keep
#include <sys/types.h>
#include <time.h> // IWYU pragma: keep
#ifdef _WIN32
#include <windows.h> // IWYU pragma: keep
/* timeBeginPeriod() */
#include <timeapi.h>
#else
#include <sys/time.h> // IWYU pragma: keep
#include <unistd.h>   // IWYU pragma: keep
#endif

#if defined(DSD_TEST_STOCK_LIBUSB) && defined(LIBUSB_HAS_RETIRE_DEVICE_HANDLE)
#error "the _STOCK build must see libusb.h through tests/io/stock_libusb, without the retirement extension"
#endif

enum { kMaxQueued = 64, kMaxLive = 128, kMaxQuarantined = 128 };

/* g_deliver_mu is held while a callback runs, by every free and by the end of an event poll, so neither a free nor the
 * reader's next step lands inside a callback; g_mu guards the queue and the counters. Lock order: g_deliver_mu, then
 * g_mu. */
static pthread_mutex_t g_deliver_mu = PTHREAD_MUTEX_INITIALIZER;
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

/* Heap blocks the reader holds (transfers, the arrays and the buffers). */
static void* g_live[kMaxLive];
static int g_live_count;

/* Blocks the reader freed while libusb still owned them: kept allocated, so the completing thread never touches freed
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
    /* A block freed twice, or one the reader never allocated. */
    assert(0 && "free of an untracked block");
}

static int
queued_transfer_locked(const struct libusb_transfer* transfer) {
    for (int i = 0; i < g_queued; ++i) {
        if (g_queue[i].transfer == transfer) {
            return 1;
        }
    }
    return 0;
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

/* What the reader got wrong in the case running now. */
static int g_early_transfer_frees; /* transfers freed while libusb owned them */
static int g_early_buffer_frees;   /* buffers freed while their transfer was in flight */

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
    pthread_mutex_lock(&g_deliver_mu);
    pthread_mutex_lock(&g_mu);
    untrack_locked(p);
    if (queued_buffer_locked(p)) {
        g_early_buffer_frees++;
        quarantine_locked(p);
        p = NULL;
    }
    pthread_mutex_unlock(&g_mu);
    pthread_mutex_unlock(&g_deliver_mu);
    free(p);
}

/* The library's clock, routed through the test's: the real one, or in a scripted case one that only the script
 * advances. */
#ifdef _WIN32
static ULONGLONG test_tick_count64(void);
#else
static int test_clock_gettime(clockid_t clock, struct timespec* ts);
#endif

/* The library's stderr lines, routed through test_fprintf() so that a case can count what the library printed. */
#ifdef __GNUC__
static int test_fprintf(FILE* stream, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
#else
static int test_fprintf(FILE* stream, const char* fmt, ...);
#endif

/* The library source, with its heap calls routed through the accounting above and its zero-copy buffers enabled
 * (libusb_dev_mem_alloc() below hands them out or refuses, per case). It keeps upstream style, so only the warnings
 * it raises under the project's flags are silenced, and only for it. */
#define ENABLE_ZEROCOPY       1
/* The period a stopped stream has to finish (the vendored copy), kept short too. */
#define RTLSDR_FINISH_MS      200
/* and each of its polls, under the library's 50 ms, so the slice the polls keep to is this file's */
#define RTLSDR_FINISH_POLL_MS 40
/* A poll that finds libusb's event lock held sleeps through the test, which counts it and moves the scripted clock. */
#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
static void test_finish_busy_sleep(void);
#define RTLSDR_FINISH_BUSY_SLEEP() test_finish_busy_sleep()
#endif
/* The drain's deadline, kept short so a lost completion ends a case in about a second. */
#define RTLSDR_DRAIN_TIMEOUT_MS 1000
/* and the late window past it, kept short too */
#define RTLSDR_DRAIN_LATE_MS    100
#define malloc                  test_malloc
#define calloc                  test_calloc
#define free                    test_free
#define fprintf                 test_fprintf
#ifdef _WIN32
#define GetTickCount64 test_tick_count64
#else
#define clock_gettime test_clock_gettime
#endif
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#if defined(__GNUC__) && !defined(__clang__)
/* Upstream reads reply bytes after a failed transfer: rtlsdr_read_reg() and rtlsdr_demod_read_reg() their reply
 * buffer, rtlsdr_write_eeprom() the byte it read back. tools/gcc_fanalyzer.sh reports it, and so does GCC 13's
 * -Wuninitialized (-O1) or -Wmaybe-uninitialized (-O2), since this file's libusb stubs never fill the buffer. */
#pragma GCC diagnostic ignored "-Wanalyzer-use-of-uninitialized-value"
#pragma GCC diagnostic ignored "-Wuninitialized"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#if defined(_WIN32) && !defined(min)
/* librtlsdr.c takes min() from windows.h on Windows, where NOMINMAX (cmake/Platform.cmake) keeps it out. */
#define min(a, b) (((a) < (b)) ? (a) : (b))
#endif
// The test needs the source's private struct rtlsdr_dev and static helpers, so it compiles the file itself:
// DSD_TEST_LIBRTLSDR_SOURCE names the vendored or the desktop librtlsdr.c.
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include DSD_TEST_LIBRTLSDR_SOURCE
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif
#undef malloc
#undef calloc
#undef free
#undef fprintf
#ifdef _WIN32
#undef GetTickCount64
#else
#undef clock_gettime
#endif

/* The scripted clock: while g_scripted_clock is set the library reads g_clock_ms. */
static pthread_mutex_t g_clock_mu = PTHREAD_MUTEX_INITIALIZER;

enum { kScriptedClockStartMs = 1000000 };

static int g_scripted_clock;
static long long g_clock_ms;

static int
scripted_clock(long long* ms) {
    pthread_mutex_lock(&g_clock_mu);
    const int scripted = g_scripted_clock;
    *ms = g_clock_ms;
    pthread_mutex_unlock(&g_clock_mu);
    return scripted;
}

static void
advance_clock(long long ms) {
    pthread_mutex_lock(&g_clock_mu);
    g_clock_ms += ms;
    pthread_mutex_unlock(&g_clock_mu);
}

#ifdef _WIN32
static ULONGLONG
test_tick_count64(void) {
    long long ms = 0;
    return scripted_clock(&ms) ? (ULONGLONG)ms : GetTickCount64();
}
#else
static int
test_clock_gettime(clockid_t clock, struct timespec* ts) {
    long long ms = 0;
    if (!scripted_clock(&ms)) {
        return clock_gettime(clock, ts);
    }
    ts->tv_sec = (time_t)(ms / 1000);
    ts->tv_nsec = (long)(ms % 1000) * 1000000L;
    return 0;
}
#endif

/* What the library printed in the case running now. */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_log[8192];
static size_t g_log_len;

static int
test_fprintf(FILE* stream, const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    const int n = DSD_VSNPRINTF(line, sizeof(line), fmt, ap);
    va_end(ap);
    const size_t len = strlen(line);
    pthread_mutex_lock(&g_log_mu);
    if (g_log_len + len < sizeof(g_log)) {
        DSD_MEMCPY(g_log + g_log_len, line, len + 1);
        g_log_len += len;
    }
    pthread_mutex_unlock(&g_log_mu);
    DSD_FPRINTF(stream, "%s", line);
    return n;
}

/* How long a stopped stream may take to finish before the reader cancels what is left: nothing in the desktop series. */
#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
enum { kFinishMs = RTLSDR_FINISH_MS };
#else
enum { kFinishMs = 0 };
#endif

/* ---- the case running now ---- */

/* One poll of the wait (scenario.scripted_wait), run on the reader's thread. */
struct poll_step {
    int before;   /* transfers called back as the poll starts, as another thread's event handling takes them just
                     before the reader's poll: the poll itself then finds nothing */
    int sleep_ms; /* how long the poll takes on the scripted clock (no real sleep); -1: the timeout the reader asked
                     for */
    int complete; /* transfers called back in the poll, after that time, oldest first */
    enum libusb_transfer_status status; /* the status of those callbacks (LIBUSB_TRANSFER_COMPLETED by default) */
    int ret;                            /* what the poll returns */
    int retire;                         /* the handle is retired as the poll returns, as a control timing out on
                                           another thread retires it */
};

struct scenario {
    const char* name;
    uint32_t buf_num;
    int fail_every;                /* every n-th completion fails, rotating STALL, ERROR, OVERFLOW; 0: none */
    int fail_after;                /* every completion after the first n fails with ERROR; -1: none */
    int refuse_resubmit_after;     /* once n completions are in, every resubmission is refused; -1: none */
    int refuse_submit_index;       /* this submission (0-based) is refused with LIBUSB_ERROR_NO_MEM; -1: none */
    int hold_completions;          /* from the start, a transfer comes back only when cancelled */
    int cancel_delay_ms;           /* a cancelled transfer's callback comes this much later */
    int events_error;              /* one event poll fails with this code, the next with LIBUSB_ERROR_OTHER; 0: none */
    int no_device_at;              /* this completion (0-based) is NO_DEVICE, and the rest are held; -1: none */
    int first_fails_during_submit; /* transfer 0 completes with ERROR before the second submission */
    int cancel_after_samples;      /* the sample callback calls rtlsdr_cancel_async() at this count; 0: never;
                                      after it the transfers come back only when cancelled or scripted */
    int scripted_wait;             /* the polls of the wait follow wait_script, then take their whole timeout and
                                      call nothing back; the non-blocking one follows final_step */
    const struct poll_step* wait_script;
    int wait_script_len;
    struct poll_step final_step;
    int zerocopy;                 /* libusb_dev_mem_alloc() hands out buffers; otherwise it refuses */
    int cancelled_as_no_device;   /* a cancelled transfer comes back NO_DEVICE, as on a device unplugged meanwhile */
    int lose_first_cancelled;     /* the first transfer cancelled never comes back: its completion was lost */
    int no_device_resubmit_after; /* once n completions are in, resubmissions are refused NO_DEVICE; -1: none */
    int retire_after_samples;     /* the handle is retired at this sample count, as a control timeout does; 0: never */
    int cancel_from_signal;       /* that cancel comes from a signal handler, as rtl_sdr and rtl_tcp make it (POSIX) */
    int second_reader_at_cancel;  /* that cancel starts a second reader, held between its wedge check and its claim */
    int lock_busy_ms;             /* from the wait's first try another thread holds libusb's event lock for this long on
                                     the scripted clock, as a control's synchronous wait does while it runs a callback */
    int busy_takes;               /* transfers that thread calls back as the reader first finds the lock held */
};

enum { kBufLen = 512, kEventsErrorAfterSamples = 20 };

/* With nothing delivered for this many event polls (about 1 ms each) the reader is waiting on transfers that will
 * never come back: the harness cancels it once, as a stop would, so the case reports instead of hanging; much longer
 * and the reader hangs even after a cancel. */
enum { kIdlePollsBeforeCancel = 2000, kIdlePollsBeforeAbort = 10000 };

/* Between cases the completing thread reads this stand-in, never a finished case's scenario. */
static const struct scenario g_idle = {
    .name = "idle",
    .buf_num = 1,
    .fail_after = -1,
    .refuse_resubmit_after = -1,
    .refuse_submit_index = -1,
    .no_device_at = -1,
    .no_device_resubmit_after = -1,
};
/* The running case's scenario, copied in: a caller's scenario lives on its stack. */
static struct scenario g_case;
static const struct scenario* g_sc = &g_idle;
static rtlsdr_dev_t* g_dev;
static pthread_t g_completer;
static int g_active;      /* the completing thread delivers callbacks */
static int g_window_open; /* the reader is polling for events */
static int g_quit;        /* the completing thread exits */
static int g_submits;     /* submission calls, refused ones included */
static int g_refused_resubmits;
static int g_completions; /* callbacks with a status other than CANCELLED */
static int g_cancelled_callbacks;
static int g_deliveries; /* every callback */
static int g_first_failed;
static int g_samples;
static int g_events_errors_sent;
static int g_idle_polls;
static int g_last_deliveries;
static int g_forced_cancel;
/* Transfers come back only when cancelled: from the start when the case holds them, and once a stop or an event error
 * ends the stream, so that the reader's drain has cancellations to wait for. */
static int g_holding;
static int g_lost;           /* transfers whose completion was lost: never called back */
static int g_handle_retired; /* libusb retired the handle */
static int g_retire_calls;
static int g_teardown_calls;    /* control requests, interface releases, closes and exits */
static long long g_cancel_ms;   /* when the reader was cancelled (rtlsdr_cancel_async() from the sample callback) */
static int g_submits_at_cancel; /* submissions when the sample callback cancelled; -1: it did not */
static int g_interrupt_calls;   /* libusb_interrupt_event_handler() calls: it takes a libusb lock */
static int g_cancels;           /* cancellations accepted (a transfer in flight) */
static volatile sig_atomic_t g_signal_cancel_rc = 1;

/* The polls of the wait: those the reader made with the stream stopped and before its first cancellation. Only the
 * reader's thread touches them. */
struct wait_poll {
    long long entry_ms; /* on the library's clock */
    long long exit_ms;
    int timeout_ms; /* the timeout the reader asked for */
    int ret;
};

enum { kMaxWaitPolls = 64 };
static struct wait_poll g_wait_polls[kMaxWaitPolls];
static int g_wait_poll_count;     /* every poll of the wait; the first kMaxWaitPolls are kept */
static int g_wait_step;           /* the next step of wait_script */
static long long g_wait_entry_ms; /* the wait's first try of the event lock or first poll, on the library's clock; -1 */
static int g_busy_tries;          /* tries of the event lock in the wait that found it held */
static int g_busy_sleeps;         /* the reader's sleeps on finding it held */
static int g_waiter_polls;        /* polls of the wait through libusb_handle_events_timeout_completed(), which can queue
                                behind another thread's transfer callback */
static int g_lock_depth;          /* the reader holds the event lock (try succeeded, not yet unlocked) */
static int g_lock_misuse;         /* a locked poll without the lock, or an unlock without it */

/* The status of the next completion that is not a cancellation. */
static enum libusb_transfer_status
completion_status_locked(void) {
    const int k = g_completions++;
    if (g_sc->first_fails_during_submit && k == 0) {
        return LIBUSB_TRANSFER_ERROR;
    }
    if (g_sc->no_device_at == k) {
        /* Unplugged: what is still out comes back only through its cancel. */
        g_holding = 1;
        return LIBUSB_TRANSFER_NO_DEVICE;
    }
    if (g_sc->fail_every > 0 && (k + 1) % g_sc->fail_every == 0) {
        static const enum libusb_transfer_status kRotation[] = {
            LIBUSB_TRANSFER_STALL,
            LIBUSB_TRANSFER_ERROR,
            LIBUSB_TRANSFER_OVERFLOW,
        };

        return kRotation[((k + 1) / g_sc->fail_every - 1) % 3];
    }
    if (g_sc->fail_after >= 0 && k >= g_sc->fail_after) {
        return LIBUSB_TRANSFER_ERROR;
    }
    return LIBUSB_TRANSFER_COMPLETED;
}

/* The queue entry the completing thread delivers next: a cancellation that is due, else (unless the case holds them)
 * the oldest transfer not cancelled; -1 when neither. */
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

/* Takes this entry out of the queue: libusb hands its transfer back. */
static struct libusb_transfer*
take_queued_locked(int pick) {
    struct libusb_transfer* transfer = g_queue[pick].transfer;
    for (int i = pick; i + 1 < g_queued; ++i) {
        g_queue[i] = g_queue[i + 1];
    }
    g_queued--;
    return transfer;
}

static void*
completer_main(void* arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_deliver_mu);
        pthread_mutex_lock(&g_mu);
        if (g_quit) {
            pthread_mutex_unlock(&g_mu);
            pthread_mutex_unlock(&g_deliver_mu);
            return NULL;
        }
        /* Outside an event poll, only the first transfer's failure while the reader is still submitting. */
        const int may_deliver =
            g_active && !g_handle_retired && (g_window_open || (g_sc->first_fails_during_submit && !g_first_failed));
        const int pick = may_deliver ? next_delivery_locked() : -1;
        if (pick < 0) {
            pthread_mutex_unlock(&g_mu);
            pthread_mutex_unlock(&g_deliver_mu);
            sleep_us(200);
            continue;
        }
        const int cancelled = g_queue[pick].cancel_requested;
        struct libusb_transfer* transfer = take_queued_locked(pick);
        const enum libusb_transfer_status status =
            cancelled ? (g_sc->cancelled_as_no_device ? LIBUSB_TRANSFER_NO_DEVICE : LIBUSB_TRANSFER_CANCELLED)
                      : completion_status_locked();
        if (cancelled) {
            g_cancelled_callbacks++;
        }
        g_deliveries++;
        pthread_mutex_unlock(&g_mu);

        /* libusb hands the transfer back here; from now on the reader owns it. */
        transfer->status = status;
        transfer->actual_length = status == LIBUSB_TRANSFER_COMPLETED ? transfer->length : 0;
        transfer->callback(transfer);

        if (g_sc->first_fails_during_submit && status == LIBUSB_TRANSFER_ERROR) {
            pthread_mutex_lock(&g_mu);
            g_first_failed = 1;
            pthread_mutex_unlock(&g_mu);
        }
        pthread_mutex_unlock(&g_deliver_mu);
    }
}

/* ---- libusb stubs ---- */

static void
count_teardown(void) {
    pthread_mutex_lock(&g_mu);
    g_teardown_calls++;
    pthread_mutex_unlock(&g_mu);
}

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
    pthread_mutex_lock(&g_deliver_mu);
    pthread_mutex_lock(&g_mu);
    untrack_locked(transfer);
    if (queued_transfer_locked(transfer)) {
        g_early_transfer_frees++;
        quarantine_locked(transfer);
        transfer = NULL;
    }
    pthread_mutex_unlock(&g_mu);
    pthread_mutex_unlock(&g_deliver_mu);
    free(transfer);
}

int LIBUSB_CALL
libusb_submit_transfer(struct libusb_transfer* transfer) {
    /* A filled transfer carries the buffer the reader allocated for it and the reader's callback. */
    assert(transfer && transfer->buffer && transfer->callback);
    const int resubmit = pthread_equal(pthread_self(), g_completer);
    pthread_mutex_lock(&g_mu);
    const int index = g_submits++;
    if (g_sc->refuse_submit_index == index) {
        pthread_mutex_unlock(&g_mu);
        return LIBUSB_ERROR_NO_MEM;
    }
    if (resubmit && g_sc->refuse_resubmit_after >= 0 && g_completions >= g_sc->refuse_resubmit_after) {
        g_refused_resubmits++;
        pthread_mutex_unlock(&g_mu);
        return LIBUSB_ERROR_IO;
    }
    if (resubmit && g_sc->no_device_resubmit_after >= 0 && g_completions >= g_sc->no_device_resubmit_after) {
        /* Unplugged: what is still out comes back only through its cancel. */
        g_refused_resubmits++;
        g_holding = 1;
        pthread_mutex_unlock(&g_mu);
        return LIBUSB_ERROR_NO_DEVICE;
    }
    /* Hold the second submission until the first transfer has failed on the completing thread. */
    while (g_sc->first_fails_during_submit && index == 1 && !g_first_failed) {
        pthread_mutex_unlock(&g_mu);
        sleep_us(200);
        pthread_mutex_lock(&g_mu);
    }
    assert(g_queued < kMaxQueued);
    assert(!queued_transfer_locked(transfer));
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
    for (int i = 0; i < g_queued; ++i) {
        if (g_queue[i].transfer == transfer && !g_queue[i].cancel_requested) {
            g_queue[i].cancel_requested = 1;
            /* A lost completion: the cancel is accepted, and no callback ever comes. */
            g_queue[i].cancel_due_ms =
                g_sc->lose_first_cancelled && g_lost == 0 ? LLONG_MAX : now_ms() + g_sc->cancel_delay_ms;
            g_lost += g_queue[i].cancel_due_ms == LLONG_MAX;
            g_cancels++;
            r = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

void LIBUSB_CALL
libusb_interrupt_event_handler(libusb_context* ctx) {
    (void)ctx;
    pthread_mutex_lock(&g_mu);
    g_interrupt_calls++;
    pthread_mutex_unlock(&g_mu);
}

/* A second reader started while the first drains (second_reader_at_cancel): it is held inside its first wedge check,
 * which asks libusb whether the handle is retired, until the case lets it go after the first reader returned. */
static pthread_t g_second_reader;
static int g_second_started;
static int g_second_go;
static int g_second_held; /* 1 while held in its wedge check, 2 once the case lets it go */
static int g_second_rc = 1;

#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
/* With a stock libusb (the _STOCK build) these do not exist: the library must not reach them. */
int LIBUSB_CALL
libusb_device_handle_retired(libusb_device_handle* dev_handle) {
    (void)dev_handle;
    pthread_mutex_lock(&g_mu);
    /* read first, so the held second reader goes on with the answer from before the first reader's wedge */
    const int retired = g_handle_retired;
    if (g_second_go && !g_second_held && pthread_equal(pthread_self(), g_second_reader)) {
        g_second_held = 1;
        while (g_second_held == 1) {
            pthread_mutex_unlock(&g_mu);
            sleep_us(200);
            pthread_mutex_lock(&g_mu);
        }
    }
    pthread_mutex_unlock(&g_mu);
    return retired;
}

/* libusb's contract: from here on nothing of this handle is called back through its context, and transfers in flight
 * stay listed. */
int LIBUSB_CALL
libusb_retire_device_handle(libusb_device_handle* dev_handle) {
    (void)dev_handle;
    pthread_mutex_lock(&g_mu);
    g_retire_calls++;
    g_handle_retired = 1;
    g_holding = 1;
    pthread_mutex_unlock(&g_mu);
    return 0;
}
#endif

/* Calls back up to n transfers in flight and not cancelled, oldest first, on the calling thread (the reader's, inside
 * its poll), as libusb runs callbacks inside an event poll. */
static void
complete_on_reader(int n, enum libusb_transfer_status status) {
    for (int k = 0; k < n; ++k) {
        pthread_mutex_lock(&g_deliver_mu);
        pthread_mutex_lock(&g_mu);
        int pick = -1;
        for (int i = 0; i < g_queued && pick < 0; ++i) {
            if (!g_queue[i].cancel_requested) {
                pick = i;
            }
        }
        if (pick < 0) {
            pthread_mutex_unlock(&g_mu);
            pthread_mutex_unlock(&g_deliver_mu);
            return;
        }
        struct libusb_transfer* transfer = take_queued_locked(pick);
        g_completions++;
        g_deliveries++;
        pthread_mutex_unlock(&g_mu);
        transfer->status = status;
        transfer->actual_length = status == LIBUSB_TRANSFER_COMPLETED ? transfer->length : 0;
        transfer->callback(transfer);
        pthread_mutex_unlock(&g_deliver_mu);
    }
}

/* A poll of the wait in a scripted case: the next step of the script for a blocking poll (once it is used up, a poll
 * that takes its whole timeout and calls nothing back), final_step for the non-blocking pass. */
static int
scripted_wait_poll(int timeout_ms) {
    static const struct poll_step kSilent = {.sleep_ms = -1};
    const struct poll_step* step = &kSilent;
    if (timeout_ms == 0) {
        step = &g_sc->final_step;
    } else if (g_wait_step < g_sc->wait_script_len) {
        step = &g_sc->wait_script[g_wait_step++];
    }
    complete_on_reader(step->before, step->status);
    const int took_ms = step->sleep_ms < 0 ? timeout_ms : step->sleep_ms;
    if (took_ms > 0) {
        advance_clock(took_ms);
    }
    complete_on_reader(step->complete, step->status);
    if (step->retire) {
        pthread_mutex_lock(&g_mu);
        g_handle_retired = 1;
        g_holding = 1;
        pthread_mutex_unlock(&g_mu);
    }
    return step->ret;
}

static int stream_poll(void);

/* What the library reads as the time now. */
static long long
library_now_ms(void) {
    long long ms = 0;
    return scripted_clock(&ms) ? ms : now_ms();
}

/* Whether the reader is in the wait: the stream stopped and nothing cancelled yet. */
static int
in_wait(void) {
    pthread_mutex_lock(&g_mu);
    const int waiting = async_state(g_dev) != RTLSDR_RUNNING && g_cancels == 0;
    pthread_mutex_unlock(&g_mu);
    return waiting;
}

static void
note_wait_entry(void) {
    if (g_wait_entry_ms < 0) {
        g_wait_entry_ms = library_now_ms();
    }
}

/* An event poll of the reader's. One in the wait is recorded, and in a scripted case it follows the script; any other
 * runs callbacks on the completing thread while it waits a little. */
static int
reader_poll(const struct timeval* tv, int waiting) {
    const int timeout_ms = tv ? (int)(tv->tv_sec * 1000 + tv->tv_usec / 1000) : -1;
    if (!waiting) {
        return stream_poll();
    }
    note_wait_entry();
    struct wait_poll rec;
    rec.entry_ms = library_now_ms();
    rec.timeout_ms = timeout_ms;
    rec.ret = g_sc->scripted_wait ? scripted_wait_poll(timeout_ms) : stream_poll();
    rec.exit_ms = library_now_ms();
    if (g_wait_poll_count < kMaxWaitPolls) {
        g_wait_polls[g_wait_poll_count] = rec;
    }
    g_wait_poll_count++;
    return rec.ret;
}

/* The streaming loop's and the drain's poll. In the wait it is the waiter path, which the wait must not take: with the
 * event lock held elsewhere it waits on libusb's event-waiters lock, which a transfer callback holds. */
int LIBUSB_CALL
libusb_handle_events_timeout_completed(libusb_context* ctx, struct timeval* tv, int* completed) {
    (void)ctx;
    (void)completed;
    const int waiting = in_wait();
    if (waiting) {
        g_waiter_polls++;
    }
    return reader_poll(tv, waiting);
}

/* The wait's poll takes the event lock first. In a case with lock_busy_ms another thread holds it for that long from
 * the wait's first try, and calls back busy_takes transfers when the reader first finds it held. */
int LIBUSB_CALL
libusb_try_lock_events(libusb_context* ctx) {
    (void)ctx;
    if (in_wait()) {
        note_wait_entry();
        if (library_now_ms() - g_wait_entry_ms < g_sc->lock_busy_ms) {
            if (g_busy_tries++ == 0) {
                complete_on_reader(g_sc->busy_takes, LIBUSB_TRANSFER_COMPLETED);
            }
            return 1;
        }
    }
    g_lock_depth++;
    return 0;
}

int LIBUSB_CALL
libusb_handle_events_locked(libusb_context* ctx, struct timeval* tv) {
    (void)ctx;
    if (g_lock_depth != 1) {
        g_lock_misuse++;
    }
    return reader_poll(tv, in_wait());
}

void LIBUSB_CALL
libusb_unlock_events(libusb_context* ctx) {
    (void)ctx;
    if (g_lock_depth != 1) {
        g_lock_misuse++;
    }
    g_lock_depth = 0;
}

#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
/* RTLSDR_FINISH_BUSY_SLEEP(): a millisecond, on the scripted clock in a scripted case. */
static void
test_finish_busy_sleep(void) {
    g_busy_sleeps++;
    long long ms = 0;
    if (scripted_clock(&ms)) {
        advance_clock(1);
    } else {
        sleep_us(1000);
    }
}
#endif

/* An unscripted poll: callbacks run on the completing thread while it waits a little. Closing the poll waits for a
 * callback under way, so the reader goes on only once that callback has returned, as it would from a real poll. */
static int
stream_poll(void) {
    int r = 0;
    pthread_mutex_lock(&g_mu);
    if (g_sc->events_error && g_samples >= kEventsErrorAfterSamples && g_events_errors_sent < 2) {
        r = g_events_errors_sent++ == 0 ? g_sc->events_error : LIBUSB_ERROR_OTHER;
        g_holding = 1;
    }
    if (g_deliveries == g_last_deliveries) {
        g_idle_polls++;
    } else {
        g_last_deliveries = g_deliveries;
        g_idle_polls = 0;
    }
    const int cancel = g_idle_polls == kIdlePollsBeforeCancel;
    const int hung = g_idle_polls >= kIdlePollsBeforeAbort;
    if (cancel) {
        g_forced_cancel = 1;
    }
    pthread_mutex_unlock(&g_mu);
    if (hung) {
        DSD_FPRINTF(stderr, "%s: the reader still waits on transfers after a cancel\n", g_sc->name);
        abort();
    }
    if (cancel) {
        (void)rtlsdr_cancel_async(g_dev);
    }
    advance_clock(1); /* the scripted clock, if it runs, moves on with each poll after the wait */
    if (r == 0) {
        pthread_mutex_lock(&g_mu);
        g_window_open = 1;
        pthread_mutex_unlock(&g_mu);
        sleep_us(1000);
        pthread_mutex_lock(&g_deliver_mu);
        pthread_mutex_lock(&g_mu);
        g_window_open = 0;
        pthread_mutex_unlock(&g_mu);
        pthread_mutex_unlock(&g_deliver_mu);
    }
    return r;
}

/* Zero-copy buffers: zeroed (so the source's usbfs mmap() check accepts them) when the case wants them, else refused,
 * which sends the source to ordinary buffers. */
unsigned char* LIBUSB_CALL
libusb_dev_mem_alloc(libusb_device_handle* dev_handle, size_t length) {
    (void)dev_handle;
    if (!g_sc->zerocopy) {
        return NULL;
    }
    return (unsigned char*)test_calloc(1, length);
}

int LIBUSB_CALL
libusb_dev_mem_free(libusb_device_handle* dev_handle, unsigned char* buffer, size_t length) {
    (void)dev_handle;
    (void)length;
    test_free(buffer);
    return 0;
}

/* Entry points the rest of the source links against; the reader under test never reaches them. */
int LIBUSB_CALL
libusb_bulk_transfer(libusb_device_handle* dev_handle, unsigned char endpoint, unsigned char* data, int length,
                     int* transferred, unsigned int timeout) {
    (void)dev_handle;
    (void)endpoint;
    (void)data;
    (void)length;
    (void)transferred;
    (void)timeout;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL
libusb_control_transfer(libusb_device_handle* dev_handle, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue,
                        uint16_t wIndex, unsigned char* data, uint16_t wLength, unsigned int timeout) {
    (void)dev_handle;
    (void)bmRequestType;
    (void)bRequest;
    (void)wValue;
    (void)wIndex;
    (void)data;
    (void)wLength;
    (void)timeout;
    count_teardown();
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL
libusb_claim_interface(libusb_device_handle* dev_handle, int interface_number) {
    (void)dev_handle;
    (void)interface_number;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL
libusb_release_interface(libusb_device_handle* dev_handle, int interface_number) {
    (void)dev_handle;
    (void)interface_number;
    count_teardown();
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

void LIBUSB_CALL
libusb_close(libusb_device_handle* dev_handle) {
    (void)dev_handle;
    count_teardown();
}

libusb_device* LIBUSB_CALL
libusb_get_device(libusb_device_handle* dev_handle) {
    (void)dev_handle;
    return NULL;
}

/* The open receiver's string descriptors (string_reads_case): indexes 1, 2 and 3. */
int LIBUSB_CALL
libusb_get_device_descriptor(libusb_device* dev, struct libusb_device_descriptor* desc) {
    (void)dev;
    DSD_MEMSET(desc, 0, sizeof(*desc));
    desc->iManufacturer = 1;
    desc->iProduct = 2;
    desc->iSerialNumber = 3;
    return 0;
}

ssize_t LIBUSB_CALL
libusb_get_device_list(libusb_context* ctx, libusb_device*** list) {
    (void)ctx;
    (void)list;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

void LIBUSB_CALL
libusb_free_device_list(libusb_device** list, int unref_devices) {
    (void)list;
    (void)unref_devices;
}

static int g_string_reads;
static int g_wedge_at_first_string; /* the first string read wedges the device, as a drain on another thread may */

int LIBUSB_CALL
libusb_get_string_descriptor_ascii(libusb_device_handle* dev_handle, uint8_t desc_index, unsigned char* data,
                                   int length) {
    (void)dev_handle;
    (void)desc_index;
    (void)data;
    (void)length;
    pthread_mutex_lock(&g_mu);
    const int first = g_string_reads++ == 0;
    const int wedge = first && g_wedge_at_first_string;
    pthread_mutex_unlock(&g_mu);
    if (wedge) {
        shared_store(&g_dev->wedged, 1);
    }
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL
libusb_init(libusb_context** ctx) {
    (void)ctx;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

void LIBUSB_CALL
libusb_exit(libusb_context* ctx) {
    (void)ctx;
    count_teardown();
}

int LIBUSB_CALL
libusb_open(libusb_device* dev, libusb_device_handle** dev_handle) {
    (void)dev;
    (void)dev_handle;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL
libusb_reset_device(libusb_device_handle* dev_handle) {
    (void)dev_handle;
    return LIBUSB_ERROR_NOT_SUPPORTED;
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
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL
libusb_attach_kernel_driver(libusb_device_handle* dev_handle, int interface_number) {
    (void)dev_handle;
    (void)interface_number;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL
libusb_wrap_sys_device(libusb_context* ctx, intptr_t sys_dev, libusb_device_handle** dev_handle) {
    (void)ctx;
    (void)sys_dev;
    (void)dev_handle;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALLV
libusb_set_option(libusb_context* ctx, enum libusb_option option, ...) {
    (void)ctx;
    (void)option;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

/* ---- harness ---- */

static int
read_counter(const int* counter) {
    pthread_mutex_lock(&g_mu);
    const int value = *counter;
    pthread_mutex_unlock(&g_mu);
    return value;
}

static void* second_reader_main(void* arg);

static void
on_samples(unsigned char* buf, uint32_t len, void* ctx) {
    (void)buf;
    (void)len;
    (void)ctx;
    pthread_mutex_lock(&g_mu);
    const int samples = ++g_samples;
    const int cancel = g_sc->cancel_after_samples > 0 && samples == g_sc->cancel_after_samples;
    if (cancel) {
        g_holding = 1;
        g_submits_at_cancel = g_submits;
        g_cancel_ms = now_ms();
    }
    if (g_sc->retire_after_samples > 0 && samples == g_sc->retire_after_samples) {
        /* A control transfer on another thread missed its deadline: libusb retired the handle, so nothing of this
         * stream is called back any more. */
        g_handle_retired = 1;
        g_holding = 1;
    }
    pthread_mutex_unlock(&g_mu);
    if (cancel && g_sc->second_reader_at_cancel) {
        pthread_mutex_lock(&g_mu);
        if (pthread_create(&g_second_reader, NULL, second_reader_main, NULL) != 0) {
            abort();
        }
        g_second_started = 1;
        g_second_go = 1;
        pthread_mutex_unlock(&g_mu);
        const long long deadline = now_ms() + 5000;
        while (!read_counter(&g_second_held) && now_ms() < deadline) {
            sleep_us(200);
        }
    }
    if (cancel) {
#ifndef _WIN32
        if (g_sc->cancel_from_signal) {
            (void)raise(SIGUSR1);
            return;
        }
#endif
        (void)rtlsdr_cancel_async(g_dev);
    }
}

static void*
second_reader_main(void* arg) {
    (void)arg;
    pthread_mutex_lock(&g_mu);
    while (!g_second_go) {
        pthread_mutex_unlock(&g_mu);
        sleep_us(200);
        pthread_mutex_lock(&g_mu);
    }
    pthread_mutex_unlock(&g_mu);
    /* another buffer count than the first reader's */
    const int rc = rtlsdr_read_async(g_dev, on_samples, NULL, 3, kBufLen);
    pthread_mutex_lock(&g_mu);
    g_second_rc = rc;
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

#ifndef _WIN32
/* rtl_sdr's and rtl_tcp's SIGINT handler: it may only make async-signal-safe calls. */
static void
on_cancel_signal(int sig) {
    (void)sig;
    g_signal_cancel_rc = rtlsdr_cancel_async(g_dev);
}
#endif

struct outcome {
    int rc;
    int dev_lost;
    int status;
    int arrays_freed;   /* dev->xfer and dev->xfer_buf are NULL again */
    int live;           /* blocks the reader still holds */
    int left_in_flight; /* transfers still submitted when the reader returned */
    int early_transfer_frees;
    int early_buffer_frees;
    int forced_cancel;
    int submits;
    int submits_at_cancel;
    int refused_resubmits;
    int completions;
    int cancelled_callbacks;
    int samples;
    int use_zerocopy;
    int no_xfer_left;
    int wedged;
    int retire_calls;
    long long ms_after_cancel; /* from the sample callback's cancel to the reader's return */
    int second_rc;             /* a wedged device: a second rtlsdr_read_async() */
    int cancel_rc;             /* then rtlsdr_cancel_async() */
    int io_after_wedge;        /* submissions, control requests and libusb teardown calls those made */
    int interrupt_calls;
    int cancels;
    int wait_polls; /* polls with the stream stopped and before the first cancellation */
    int busy_tries;
    int busy_sleeps;
    int waiter_polls;
    int second_reader_held;
    int second_reader_rc;
    int late_samples; /* a wedged device: samples and submissions from callbacks after the reader returned */
    int late_submits;
};

static void expect(const char* name, int ok, const char* what, const struct outcome* out);

static struct outcome
run_case(const struct scenario* sc) {
    static rtlsdr_dev_t dev;
    static char fake_ctx;
    static char fake_handle;
    DSD_MEMSET(&dev, 0, sizeof(dev));
    dev.ctx = (libusb_context*)(void*)&fake_ctx;
    dev.devh = (libusb_device_handle*)(void*)&fake_handle;
    dev.async_status = RTLSDR_INACTIVE;

    pthread_mutex_lock(&g_deliver_mu);
    pthread_mutex_lock(&g_mu);
    g_case = *sc;
    g_sc = &g_case;
    g_dev = &dev;
    g_queued = 0;
    g_submits = 0;
    g_refused_resubmits = 0;
    g_completions = 0;
    g_cancelled_callbacks = 0;
    g_deliveries = 0;
    g_first_failed = 0;
    g_samples = 0;
    g_events_errors_sent = 0;
    g_submits_at_cancel = -1;
    g_idle_polls = 0;
    g_last_deliveries = 0;
    g_forced_cancel = 0;
    g_holding = sc->hold_completions;
    g_wait_poll_count = 0;
    g_wait_step = 0;
    g_wait_entry_ms = -1;
    g_busy_tries = 0;
    g_busy_sleeps = 0;
    g_waiter_polls = 0;
    g_lock_depth = 0;
    g_lock_misuse = 0;
    g_window_open = 0;
    g_early_transfer_frees = 0;
    g_early_buffer_frees = 0;
    g_lost = 0;
    g_handle_retired = 0;
    g_retire_calls = 0;
    g_teardown_calls = 0;
    g_cancel_ms = 0;
    g_interrupt_calls = 0;
    g_cancels = 0;
    g_active = 1;
    pthread_mutex_unlock(&g_mu);
    pthread_mutex_unlock(&g_deliver_mu);
    pthread_mutex_lock(&g_log_mu);
    g_log[0] = '\0';
    g_log_len = 0;
    pthread_mutex_unlock(&g_log_mu);
    pthread_mutex_lock(&g_clock_mu);
    g_scripted_clock = sc->scripted_wait;
    g_clock_ms = kScriptedClockStartMs;
    pthread_mutex_unlock(&g_clock_mu);

    struct outcome out;
    DSD_MEMSET(&out, 0, sizeof(out));
    out.rc = rtlsdr_read_async(&dev, on_samples, NULL, sc->buf_num, kBufLen);
    const long long returned_ms = now_ms();
    pthread_mutex_lock(&g_clock_mu);
    g_scripted_clock = 0;
    pthread_mutex_unlock(&g_clock_mu);
    if (read_counter(&g_second_started)) {
        /* the first reader let go of the device: the second one goes on from its wedge check */
        out.second_reader_held = read_counter(&g_second_held);
        pthread_mutex_lock(&g_mu);
        g_second_held = 2;
        pthread_mutex_unlock(&g_mu);
        (void)pthread_join(g_second_reader, NULL);
        out.second_reader_rc = read_counter(&g_second_rc);
        pthread_mutex_lock(&g_mu);
        g_second_started = 0;
        g_second_go = 0;
        g_second_held = 0;
        g_second_rc = 1;
        pthread_mutex_unlock(&g_mu);
    }
    out.wedged = rtlsdr_is_wedged(&dev);
    /* A wedged device takes no further USB I/O: a second run refuses at once, without a submission or a control
     * request. (Close, which keeps such a device, is VENDORED_LIBRTLSDR_REAL_LIBUSB's: the device is static here.) */
    if (rtlsdr_is_wedged(&dev)) {
        const int submits = read_counter(&g_submits);
        const int teardown = read_counter(&g_teardown_calls);
        out.second_rc = rtlsdr_read_async(&dev, on_samples, NULL, sc->buf_num, kBufLen);
        out.cancel_rc = rtlsdr_cancel_async(&dev);
        out.io_after_wedge = read_counter(&g_submits) - submits + read_counter(&g_teardown_calls) - teardown;
    }

    /* Stop delivering; whatever is still queued was in flight when the reader returned. */
    struct libusb_transfer* late[kMaxQueued];
    int late_count = 0;
    pthread_mutex_lock(&g_deliver_mu);
    pthread_mutex_lock(&g_mu);
    g_active = 0;
    g_sc = &g_idle;
    out.left_in_flight = g_queued;
    for (int i = 0; i < g_queued; ++i) {
        late[late_count++] = g_queue[i].transfer;
    }
    g_queued = 0;
    const int samples_before_late = g_samples;
    const int submits_before_late = g_submits;
    pthread_mutex_unlock(&g_mu);
    pthread_mutex_unlock(&g_deliver_mu);

    /* A wedged device's transfers are kept, and libusb may still call one back after the reader returned (a stock
     * libusb, with no retirement, keeps polling its descriptor): the callback must deliver nothing and resubmit
     * nothing. */
    if (out.wedged) {
        for (int i = 0; i < late_count; ++i) {
            late[i]->status = LIBUSB_TRANSFER_COMPLETED;
            late[i]->actual_length = late[i]->length;
            late[i]->callback(late[i]);
        }
    }

    pthread_mutex_lock(&g_deliver_mu);
    pthread_mutex_lock(&g_mu);
    out.late_samples = g_samples - samples_before_late;
    out.late_submits = g_submits - submits_before_late;
    out.dev_lost = dev.dev_lost;
    out.status = (int)dev.async_status;
    out.arrays_freed = dev.xfer == NULL && dev.xfer_buf == NULL;
    out.live = g_live_count;
    out.early_transfer_frees = g_early_transfer_frees;
    out.early_buffer_frees = g_early_buffer_frees;
    out.forced_cancel = g_forced_cancel;
    out.submits = g_submits;
    out.submits_at_cancel = g_submits_at_cancel;
    out.refused_resubmits = g_refused_resubmits;
    out.completions = g_completions;
    out.cancelled_callbacks = g_cancelled_callbacks;
    out.samples = g_samples;
    out.use_zerocopy = dev.use_zerocopy;
    out.no_xfer_left = dev.no_xfer_left;
    out.retire_calls = g_retire_calls;
    out.interrupt_calls = g_interrupt_calls;
    out.cancels = g_cancels;
    out.wait_polls = g_wait_poll_count;
    out.busy_tries = g_busy_tries;
    out.busy_sleeps = g_busy_sleeps;
    out.waiter_polls = g_waiter_polls;
    const int lock_ok = g_lock_misuse == 0 && g_lock_depth == 0;
    out.ms_after_cancel = g_cancel_ms ? returned_ms - g_cancel_ms : -1;
    for (int i = 0; i < g_quarantined_count; ++i) {
        free(g_quarantined[i]);
    }
    g_quarantined_count = 0;
    /* A reader that returned holding blocks leaks them; drop them here so the next case starts clean. */
    for (int i = 0; i < g_live_count; ++i) {
        free(g_live[i]);
    }
    g_live_count = 0;
    pthread_mutex_unlock(&g_mu);
    pthread_mutex_unlock(&g_deliver_mu);
    /* Every case, whatever else it checks: each poll that needs the event lock held it, and the reader let go of
     * every lock it took. */
    expect(sc->name, lock_ok, "the reader let go of every event lock it took, and polled only while holding one", &out);
#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
    expect(sc->name, out.waiter_polls == 0, "no poll of the wait through libusb_handle_events_timeout_completed()",
           &out);
#endif
    return out;
}

static int g_failures;

static void
expect(const char* name, int ok, const char* what, const struct outcome* out) {
    if (ok) {
        return;
    }
    g_failures++;
    DSD_FPRINTF(stderr,
                "FAIL %s: %s (rc=%d dev_lost=%d status=%d live=%d left_in_flight=%d early_frees=%d/%d forced_cancel=%d "
                "submits=%d (at stop %d) refused_resubmits=%d completions=%d cancelled=%d samples=%d zerocopy=%d)\n",
                name, what, out->rc, out->dev_lost, out->status, out->live, out->left_in_flight,
                out->early_transfer_frees, out->early_buffer_frees, out->forced_cancel, out->submits,
                out->submits_at_cancel, out->refused_resubmits, out->completions, out->cancelled_callbacks,
                out->samples, out->use_zerocopy);
}

/* What every case needs: the reader went back to inactive and released everything, after libusb had returned every
 * transfer, and it ended by itself rather than by the harness's cancel. */
static void
expect_clean_exit(const char* name, const struct outcome* out) {
    expect(name, !out->forced_cancel, "the reader returned by itself", out);
    expect(name, out->left_in_flight == 0, "no transfer in flight when the reader returned", out);
    expect(name, out->early_transfer_frees == 0, "no transfer freed before its callback", out);
    expect(name, out->early_buffer_frees == 0, "no buffer freed before its transfer's callback", out);
    expect(name, out->live == 0, "every block released", out);
    expect(name, out->arrays_freed, "transfer and buffer arrays released", out);
    expect(name, out->status == RTLSDR_INACTIVE, "back to inactive", out);
    expect(name, out->interrupt_calls == 0, "no libusb wake from the cancel, which takes no lock", out);
}

static struct scenario
base_scenario(const char* name, uint32_t buf_num) {
    struct scenario sc;
    DSD_MEMSET(&sc, 0, sizeof(sc));
    sc.name = name;
    sc.buf_num = buf_num;
    sc.fail_after = -1;
    sc.refuse_resubmit_after = -1;
    sc.refuse_submit_index = -1;
    sc.no_device_at = -1;
    sc.no_device_resubmit_after = -1;
    return sc;
}

/* A stop at the 20th sample: the transfer whose callback stopped the stream is not resubmitted, so seven of the eight
 * are out when the wait begins, and its polls follow these steps. */
enum { kStopAt = 20 };

static struct scenario
stopped_scenario(const char* name, const struct poll_step* steps, int count) {
    struct scenario sc = base_scenario(name, 8);
    sc.cancel_after_samples = kStopAt;
    sc.scripted_wait = 1;
    sc.wait_script = steps;
    sc.wait_script_len = count;
    return sc;
}

/* The wait's lines in what the library printed, "rtlsdr: N of M transfers not back after T ms (<why>); cancelling
 * them": how many, and the last one's numbers. A line that does not parse counts, with why "malformed". */
struct finish_line_info {
    int count;
    long n;
    long m;
    long t;
    char why[32];
};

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
take_long(const char** p, long* value) {
    char* end = NULL;
    *value = strtol(*p, &end, 10);
    if (end == *p) {
        return 0;
    }
    *p = end;
    return 1;
}

static void
parse_finish_line(const char* line, struct finish_line_info* info) {
    const char* p = line;
    DSD_SNPRINTF(info->why, sizeof(info->why), "%s", "malformed");
    if (!(take_text(&p, "rtlsdr: ") && take_long(&p, &info->n) && take_text(&p, " of ") && take_long(&p, &info->m)
          && take_text(&p, " transfers not back after ") && take_long(&p, &info->t) && take_text(&p, " ms ("))) {
        return;
    }
    const char* close = strstr(p, "); cancelling them");
    if (!close || strcmp(close, "); cancelling them") != 0 || close - p >= (long)sizeof(info->why)) {
        return;
    }
    DSD_SNPRINTF(info->why, sizeof(info->why), "%.*s", (int)(close - p), p);
}

static struct finish_line_info
finish_lines(void) {
    struct finish_line_info info;
    DSD_MEMSET(&info, 0, sizeof(info));
    pthread_mutex_lock(&g_log_mu);
    for (const char* line = g_log; *line != '\0';) {
        const char* eol = strchr(line, '\n');
        const size_t len = eol ? (size_t)(eol - line) : strlen(line);
        char buf[256];
        const size_t keep = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        DSD_MEMCPY(buf, line, keep);
        buf[keep] = '\0';
        if (strstr(buf, "transfers not back after")) {
            info.count++;
            parse_finish_line(buf, &info);
        }
        line += len + (eol ? 1 : 0);
    }
    pthread_mutex_unlock(&g_log_mu);
    return info;
}

#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
/* Every poll of the wait held libusb's event lock: none went through the waiter path, which can wait out another
 * thread's transfer callback. (run_case() checks in every case that each lock taken was let go.) */
static void
expect_wait_polls_locked(const char* name, const struct outcome* out) {
    expect(name, out->waiter_polls == 0, "no poll of the wait through libusb_handle_events_timeout_completed()", out);
}

/* The wait's polls kept to the period that began with the wait, on the scripted clock, which only the polls (and the
 * sleeps on a held event lock) move: each blocking poll began where the one before it returned and asked for exactly
 * the smaller of RTLSDR_FINISH_POLL_MS and what was left of the period then, and the non-blocking pass, when there is
 * one, came last and only once the period was over. */
static void
expect_polls_within_period(const char* name, int final_passes, const struct outcome* out) {
    const int count = g_wait_poll_count < kMaxWaitPolls ? g_wait_poll_count : kMaxWaitPolls;
    expect_wait_polls_locked(name, out);
    expect(name, g_wait_poll_count <= kMaxWaitPolls, "every poll of the wait recorded", out);
    expect(name, count > 0, "the wait polled", out);
    if (count == 0) {
        return;
    }
    const long long start = g_wait_entry_ms;
    int zero = 0;
    for (int i = 0; i < count; ++i) {
        const struct wait_poll* p = &g_wait_polls[i];
        const long long used = p->entry_ms - start;
        if (i > 0) {
            expect(name, p->entry_ms == g_wait_polls[i - 1].exit_ms, "each poll began where the one before returned",
                   out);
        }
        if (p->timeout_ms == 0) {
            zero++;
            expect(name, i == count - 1, "the non-blocking pass came last", out);
            expect(name, used >= kFinishMs, "the non-blocking pass only once the period was over", out);
            continue;
        }
        const long long left = kFinishMs - used;
        const long long want = left < RTLSDR_FINISH_POLL_MS ? left : RTLSDR_FINISH_POLL_MS;
        expect(name, left > 0, "no blocking poll once the period was over", out);
        expect(name, p->timeout_ms == want, "each blocking poll asked for the slice or what was left of the period",
               out);
    }
    expect(name, zero == final_passes, final_passes ? "one non-blocking pass" : "no non-blocking pass", out);
}

/* How many polls of the wait returned this. */
static int
wait_polls_returning(int ret) {
    const int count = g_wait_poll_count < kMaxWaitPolls ? g_wait_poll_count : kMaxWaitPolls;
    int n = 0;
    for (int i = 0; i < count; ++i) {
        n += g_wait_polls[i].ret == ret;
    }
    return n;
}

/* Exactly one line of the wait's, for this reason, with these counts still out and out when the wait began. */
static void
expect_one_finish_line(const char* name, const char* why, long n, long m, const struct outcome* out) {
    const struct finish_line_info info = finish_lines();
    expect(name, info.count == 1, "exactly one line of the wait's", out);
    expect(name, strcmp(info.why, why) == 0, why, out);
    expect(name, info.n == n, "N: the transfers still out", out);
    expect(name, info.m == m, "M: the transfers out when the wait began", out);
}
#endif

/* One bad completion in seven (STALL, ERROR, OVERFLOW in turn), none of which the reader resubmits: all 16 transfers
 * are gone after 112 completions, and with nothing left to complete the reader returns -1. ERROR alone never reaches
 * the 16 consecutive errors that upstream's own check counts, so the device is not marked lost (on Windows, where
 * upstream counts no errors, the first ERROR marks it lost). */
static void
depletes_to_minus_one(void) {
    struct scenario sc = base_scenario("depletes_to_minus_one", 16);
    sc.fail_every = 7;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == -1, "rc == -1", &out);
#ifdef _WIN32
    expect(sc.name, out.dev_lost == 1, "device lost", &out);
#else
    /* No transfer left is not a lost device: the dongle is still there, and close must still power it down. */
    expect(sc.name, out.dev_lost == 0, "device not marked lost", &out);
    expect(sc.name, out.no_xfer_left == 1, "no transfer left", &out);
#endif
#ifndef _WIN32
    /* Upstream's Windows build has no error count: its first failed completion marks the device lost, and how many
     * completions come in before the reader sees that depends on timing. */
    expect(sc.name, out.completions == 16 * 7, "every transfer gone after 112 completions", &out);
#endif
    expect(sc.name, out.wait_polls == 0, "no poll after the stream ended", &out);
    expect_clean_exit(sc.name, &out);
}

static void
completions_then_all_fail(void) {
    struct scenario sc = base_scenario("completions_then_all_fail", 16);
    sc.fail_after = 100;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == -1, "rc == -1", &out);
    expect(sc.name, out.dev_lost == 1, "device lost", &out);
#ifndef _WIN32
    /* As above: on Windows the first ERROR marks the device lost. */
    expect(sc.name, out.completions == 100 + 16, "each transfer failed once after 100 completions", &out);
#endif
    expect_clean_exit(sc.name, &out);
}

/* A refused resubmission takes its transfer out of the pool as surely as a failed completion. */
static void
failed_resubmit_counts(void) {
    struct scenario sc = base_scenario("failed_resubmit_counts", 16);
    sc.refuse_resubmit_after = 30;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == -1, "rc == -1", &out);
    expect(sc.name, out.dev_lost == 0, "device not marked lost", &out);
    expect(sc.name, out.no_xfer_left == 1, "no transfer left", &out);
    expect(sc.name, out.refused_resubmits == 16, "each transfer's resubmission refused once", &out);
    expect(sc.name, out.wait_polls == 0, "no poll after the stream ended", &out);
    expect_clean_exit(sc.name, &out);
}

/* The third submission is refused: the two in flight come back only when cancelled, 50 ms later, and the reader returns
 * the submission's error once both have. */
static void
partial_initial_submit(void) {
    struct scenario sc = base_scenario("partial_initial_submit", 8);
    sc.refuse_submit_index = 2;
    sc.hold_completions = 1;
    sc.cancel_delay_ms = 50;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == LIBUSB_ERROR_NO_MEM, "rc == LIBUSB_ERROR_NO_MEM", &out);
    expect(sc.name, out.dev_lost == 0, "device not lost", &out);
    expect(sc.name, out.submits == 3, "submission stopped at the refused one", &out);
    expect(sc.name, out.cancelled_callbacks == 2, "both submitted transfers called back as cancelled", &out);
    expect(sc.name, out.cancels == 2 && out.wait_polls == 0, "both cancelled before any poll", &out);
    expect_clean_exit(sc.name, &out);
}

/* The third submission is refused, and the device is unplugged meanwhile: the two in flight come back NO_DEVICE
 * during the drain, which marks the device lost, but the reader still returns the submission's error, the first. */
static void
partial_initial_submit_then_unplug(void) {
    struct scenario sc = base_scenario("partial_initial_submit_then_unplug", 8);
    sc.refuse_submit_index = 2;
    sc.hold_completions = 1;
    sc.cancel_delay_ms = 20;
    sc.cancelled_as_no_device = 1;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == LIBUSB_ERROR_NO_MEM, "rc == LIBUSB_ERROR_NO_MEM", &out);
    expect(sc.name, out.dev_lost == 1, "device lost while draining", &out);
    expect(sc.name, out.submits == 3, "submission stopped at the refused one", &out);
    expect(sc.name, out.cancelled_callbacks == 2, "both submitted transfers called back", &out);
    expect(sc.name, out.cancels == 2 && out.wait_polls == 0, "both cancelled before any poll", &out);
    expect_clean_exit(sc.name, &out);
}

/* A stop while streaming: the stream stops with it, so each transfer still out comes back only as cancelled, 50 ms
 * after its cancel (in the vendored copy, once the period they had to finish is over). */
static void
deferred_cancellation(int zerocopy) {
    struct scenario sc =
        base_scenario(zerocopy ? "deferred_cancellation (zero-copy)" : "deferred_cancellation (ordinary)", 8);
    sc.cancel_after_samples = 20;
    sc.cancel_delay_ms = 50;
    sc.zerocopy = zerocopy;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == 0, "rc == 0", &out);
    expect(sc.name, out.dev_lost == 0, "device not lost", &out);
    expect(sc.name, out.use_zerocopy == zerocopy, "buffer kind as set up", &out);
    expect(sc.name, out.cancelled_callbacks > 0, "transfers called back as cancelled", &out);
    /* The transfer whose callback stopped the stream is not resubmitted, nor is any after it. */
    expect(sc.name, out.submits == out.submits_at_cancel, "no submission after the stop", &out);
    expect_clean_exit(sc.name, &out);
}

/* A stop while streaming, and the device goes on sending: the seven transfers still out complete in the polls after
 * the stop, three, three and one. The vendored copy waits for them and cancels nothing; the desktop series has
 * cancelled them before it polls. Either way nothing is delivered or submitted after the stop. */
static void
healthy_finish_on_stop(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = 10, .complete = 3},
        {.sleep_ms = 10, .complete = 3},
        {.sleep_ms = 10, .complete = 1},
    };
    struct scenario sc = stopped_scenario("healthy_finish_on_stop", kSteps, 3);
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == 0, "rc == 0", &out);
    expect(sc.name, out.dev_lost == 0, "device not lost", &out);
    expect(sc.name, out.samples == kStopAt, "nothing delivered after the stop", &out);
    expect(sc.name, out.submits == out.submits_at_cancel, "no submission after the stop", &out);
    expect(sc.name, finish_lines().count == 0, "no line of the wait's", &out);
#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
    expect(sc.name, out.wait_polls == 3, "the wait ended with the poll that took the last one", &out);
    expect_polls_within_period(sc.name, 0, &out);
    expect(sc.name, out.cancels == 0 && out.cancelled_callbacks == 0, "every transfer finished, none cancelled", &out);
    expect(sc.name, out.completions == kStopAt + 7, "the seven still out completed", &out);
#else
    expect(sc.name, out.wait_polls == 0, "no poll before the first cancellation", &out);
    expect(sc.name, out.cancels == 7 && out.cancelled_callbacks == 7, "the seven still out cancelled at once", &out);
#endif
    expect_clean_exit(sc.name, &out);
}

#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
static void expect_wedged_exit(const char* name, const struct outcome* out);

/* Progress does not extend the period: three transfers come back in the first three polls, 40 ms each, and the device
 * is then silent. The polls stay within the period that began with the wait, the non-blocking pass comes once at its
 * end, one line reports the four still out of the seven, and those four are cancelled. */
static void
finish_progress_keeps_deadline(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = 40, .complete = 1},
        {.sleep_ms = 40, .complete = 1},
        {.sleep_ms = 40, .complete = 1},
    };
    struct scenario sc = stopped_scenario("finish_progress_keeps_deadline", kSteps, 3);
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == 0, "rc == 0", &out);
    expect(sc.name, out.wait_polls == 6, "three polls that took one, two silent ones, the non-blocking pass", &out);
    expect_polls_within_period(sc.name, 1, &out);
    expect_one_finish_line(sc.name, "period over", 4, 7, &out);
    expect(sc.name, finish_lines().t == kFinishMs, "once the period was over", &out);
    expect(sc.name, out.completions == kStopAt + 3, "three came back in the period", &out);
    expect(sc.name, out.cancels == 4 && out.cancelled_callbacks == 4, "the four still out cancelled", &out);
    expect_clean_exit(sc.name, &out);
}

/* Two polls are interrupted (a stray signal), late in the period: neither is an error nor starts the period again, so
 * the polls still end with the period that began with the wait; an interrupted non-blocking pass is no error either. */
static void
finish_interrupted_keeps_deadline(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = 50, .ret = LIBUSB_ERROR_INTERRUPTED},
        {.sleep_ms = 50, .ret = LIBUSB_ERROR_INTERRUPTED},
        {.sleep_ms = 10, .complete = 1},
    };
    struct scenario sc = stopped_scenario("finish_interrupted_keeps_deadline", kSteps, 3);
    sc.final_step.ret = LIBUSB_ERROR_INTERRUPTED;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == 0, "rc == 0", &out);
    expect(sc.name, wait_polls_returning(LIBUSB_ERROR_INTERRUPTED) == 3, "the wait went on after each interruption",
           &out);
    expect(sc.name, out.wait_polls == 7, "the script, three silent polls to the end, the non-blocking pass", &out);
    expect_polls_within_period(sc.name, 1, &out);
    expect_one_finish_line(sc.name, "period over", 6, 7, &out);
    expect(sc.name, finish_lines().t == kFinishMs, "once the period was over", &out);
    expect(sc.name, out.cancels == 6, "the six still out cancelled", &out);
    expect_clean_exit(sc.name, &out);
}

/* A blocking poll of the wait fails, after taking one transfer: the wait ends there, its line gives the error and the
 * five still out, and once those come back through their cancellations the reader returns 0, not the error. */
static void
finish_event_error_ends_wait(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = 10, .complete = 1},
        {.sleep_ms = 10, .complete = 1, .ret = LIBUSB_ERROR_PIPE},
    };
    struct scenario sc = stopped_scenario("finish_event_error_ends_wait", kSteps, 2);
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.wait_polls == 2, "no poll of the wait after the failed one", &out);
    expect_polls_within_period(sc.name, 0, &out);
    expect_one_finish_line(sc.name, "event rc=-9", 5, 7, &out);
    expect(sc.name, finish_lines().t == 20, "as the failed poll returned", &out);
    expect(sc.name, out.rc == 0, "the wait's error is not the reader's result", &out);
    expect(sc.name, out.cancels == 5 && out.cancelled_callbacks == 5, "the five still out cancelled", &out);
    expect_clean_exit(sc.name, &out);
}

/* The period ends with transfers out, and the non-blocking pass takes one and fails: the line gives that pass's error
 * and the four still out, and the reader still returns 0. */
static void
finish_final_pass_error(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = 10, .complete = 2},
    };
    struct scenario sc = stopped_scenario("finish_final_pass_error", kSteps, 1);
    sc.final_step.complete = 1;
    sc.final_step.ret = LIBUSB_ERROR_IO;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.wait_polls == 7, "the script, five silent polls to the end, the non-blocking pass", &out);
    expect_polls_within_period(sc.name, 1, &out);
    expect_one_finish_line(sc.name, "event rc=-1", 4, 7, &out);
    expect(sc.name, finish_lines().t == kFinishMs, "once the period was over", &out);
    expect(sc.name, out.rc == 0, "the pass's error is not the reader's result", &out);
    expect(sc.name, out.cancels == 4, "the four still out cancelled", &out);
    expect_clean_exit(sc.name, &out);
}

/* The non-blocking pass at the end of the period takes every transfer still out, which came back while the reader's
 * last poll held its thread: nothing is cancelled and nothing reported. */
static void
finish_final_pass_takes_the_rest(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = kFinishMs + 50},
    };
    struct scenario sc = stopped_scenario("finish_final_pass_takes_the_rest", kSteps, 1);
    sc.final_step.complete = 7;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.wait_polls == 2, "one held poll, then the non-blocking pass", &out);
    expect(sc.name, g_wait_polls[1].timeout_ms == 0, "the second was the non-blocking pass", &out);
    expect(sc.name, finish_lines().count == 0, "nothing to report", &out);
    expect(sc.name, out.cancels == 0, "nothing cancelled", &out);
    expect(sc.name, out.rc == 0, "rc == 0", &out);
    expect_clean_exit(sc.name, &out);
}

/* A transfer comes back NO_DEVICE in a poll of the wait: the device is lost, so the wait makes no further poll and
 * prints no line of its own, the five still out are cancelled, and the reader returns -1. */
static void
finish_device_lost(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = 10, .complete = 1},
        {.sleep_ms = 10, .complete = 1, .status = LIBUSB_TRANSFER_NO_DEVICE},
    };
    struct scenario sc = stopped_scenario("finish_device_lost", kSteps, 2);
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.wait_polls == 2, "no poll of the wait after the loss", &out);
    expect(sc.name, finish_lines().count == 0, "no line of the wait's own", &out);
    expect(sc.name, out.rc == -1, "rc == -1", &out);
    expect(sc.name, out.dev_lost == 1, "device lost", &out);
    expect(sc.name, out.cancels == 5, "the five still out cancelled", &out);
    expect_clean_exit(sc.name, &out);
}

#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
/* The handle is retired as a poll of the wait returns, with six transfers still out: the device is wedged, so the
 * wait makes no further poll and prints no line, nothing is cancelled, and the reader returns -ETIMEDOUT. */
static void
finish_wedge(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = 10, .complete = 1, .retire = 1},
    };
    struct scenario sc = stopped_scenario("finish_wedge", kSteps, 1);
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.wait_polls == 1, "no poll of the wait after the wedge", &out);
    expect(sc.name, out.cancels == 0, "nothing cancelled", &out);
    expect(sc.name, finish_lines().count == 0, "no line of the wait's own", &out);
    expect_wedged_exit(sc.name, &out);
    expect(sc.name, out.left_in_flight == 6, "the six still out kept", &out);
}

/* As finish_wedge, but the poll that brings the retirement returns past the end of the period: the reader goes
 * straight to the drain, with no non-blocking pass and no line of the wait's own. */
static void
finish_wedge_at_deadline(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = -1},
        {.sleep_ms = -1},
        {.sleep_ms = -1},
        {.sleep_ms = -1},
        {.sleep_ms = RTLSDR_FINISH_POLL_MS + 20, .complete = 1, .retire = 1},
    };
    struct scenario sc = stopped_scenario("finish_wedge_at_deadline", kSteps, 5);
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.wait_polls == 5, "no non-blocking pass after the wedge", &out);
    expect_polls_within_period(sc.name, 0, &out);
    expect(sc.name, out.cancels == 0, "nothing cancelled", &out);
    expect(sc.name, finish_lines().count == 0, "no line of the wait's own", &out);
    expect_wedged_exit(sc.name, &out);
    expect(sc.name, out.left_in_flight == 6, "the six still out kept", &out);
}
#endif

/* As finish_device_lost, but the poll that brings the loss returns just as the period ends: the reader goes straight
 * to the drain, with no non-blocking pass and no line of the wait's own. */
static void
finish_device_lost_at_deadline(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = -1},
        {.sleep_ms = -1},
        {.sleep_ms = -1},
        {.sleep_ms = -1},
        {.sleep_ms = -1, .complete = 1, .status = LIBUSB_TRANSFER_NO_DEVICE},
    };
    struct scenario sc = stopped_scenario("finish_device_lost_at_deadline", kSteps, 5);
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.wait_polls == 5, "no non-blocking pass after the loss", &out);
    expect_polls_within_period(sc.name, 0, &out);
    expect(sc.name, g_wait_polls[4].exit_ms - g_wait_polls[0].entry_ms == kFinishMs,
           "the loss came as the period ended", &out);
    expect(sc.name, finish_lines().count == 0, "no line of the wait's own", &out);
    expect(sc.name, out.rc == -1, "rc == -1", &out);
    expect(sc.name, out.dev_lost == 1, "device lost", &out);
    expect(sc.name, out.cancels == 6, "the six still out cancelled", &out);
    expect_clean_exit(sc.name, &out);
}

/* Another thread's event handling (a control's synchronous wait) takes the last four transfers just as the reader
 * starts a poll, which then finds nothing and takes its whole timeout: that poll is one slice, so the reader sees them
 * back as it returns, and cancels nothing. */
static void
finish_completion_taken_elsewhere(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = 10, .complete = 3},
        {.before = 4, .sleep_ms = -1},
    };
    struct scenario sc = stopped_scenario("finish_completion_taken_elsewhere", kSteps, 2);
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.wait_polls == 2, "the wait ended with that poll", &out);
    expect_polls_within_period(sc.name, 0, &out);
    expect(sc.name, finish_lines().count == 0, "nothing to report", &out);
    expect(sc.name, out.cancels == 0, "nothing cancelled", &out);
    expect(sc.name, out.completions == kStopAt + 7, "the seven still out completed", &out);
    expect(sc.name, out.rc == 0, "rc == 0", &out);
    expect_clean_exit(sc.name, &out);
}

/* Another thread holds libusb's event lock for the wait's first 30 ms (a control's synchronous wait running a
 * callback) and takes two transfers meanwhile. The reader does not queue behind it: it sleeps a millisecond per try,
 * 30 in all, then polls with the lock itself and takes the other five; nothing is cancelled. */
static void
finish_waits_out_a_held_event_lock(void) {
    static const struct poll_step kSteps[] = {
        {.sleep_ms = 10, .complete = 5},
    };
    struct scenario sc = stopped_scenario("finish_waits_out_a_held_event_lock", kSteps, 1);
    sc.lock_busy_ms = 30;
    sc.busy_takes = 2;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.busy_tries == 30 && out.busy_sleeps == 30, "a millisecond's sleep per try while it was held",
           &out);
    expect(sc.name, out.wait_polls == 1, "then one poll took the rest", &out);
    expect(sc.name, g_wait_polls[0].entry_ms - g_wait_entry_ms == 30, "as soon as the lock was free", &out);
    expect_polls_within_period(sc.name, 0, &out);
    expect(sc.name, finish_lines().count == 0, "nothing to report", &out);
    expect(sc.name, out.cancels == 0, "nothing cancelled", &out);
    expect(sc.name, out.completions == kStopAt + 7, "the seven still out completed", &out);
    expect(sc.name, out.rc == 0, "rc == 0", &out);
    expect_clean_exit(sc.name, &out);
}

/* The lock stays held past the period and nothing comes back: the wait still ends with the period, its last pass
 * tries the lock once more without sleeping, and the seven are reported and cancelled as on a silent device. */
static void
finish_event_lock_held_all_period(void) {
    struct scenario sc = stopped_scenario("finish_event_lock_held_all_period", NULL, 0);
    sc.lock_busy_ms = kFinishMs + 1000;
    const struct outcome out = run_case(&sc);
    expect_wait_polls_locked(sc.name, &out);
    expect(sc.name, out.wait_polls == 0, "no poll: the lock was never free", &out);
    expect(sc.name, out.busy_sleeps == kFinishMs, "a millisecond's sleep per try, to the end of the period", &out);
    expect(sc.name, out.busy_tries == kFinishMs + 1, "and one more try, without a sleep, in the last pass", &out);
    expect_one_finish_line(sc.name, "period over", 7, 7, &out);
    expect(sc.name, finish_lines().t == kFinishMs, "once the period was over", &out);
    expect(sc.name, out.cancels == 7, "the seven cancelled", &out);
    expect(sc.name, out.rc == 0, "rc == 0", &out);
    expect_clean_exit(sc.name, &out);
}

/* The thread that holds the lock takes every transfer still out: the reader sees them back after one try and one
 * millisecond, without a poll, and cancels nothing. */
static void
finish_event_lock_holder_takes_the_rest(void) {
    struct scenario sc = stopped_scenario("finish_event_lock_holder_takes_the_rest", NULL, 0);
    sc.lock_busy_ms = 100;
    sc.busy_takes = 7;
    const struct outcome out = run_case(&sc);
    expect_wait_polls_locked(sc.name, &out);
    expect(sc.name, out.busy_tries == 1 && out.busy_sleeps == 1, "one try and one sleep", &out);
    expect(sc.name, out.wait_polls == 0, "no poll", &out);
    expect(sc.name, finish_lines().count == 0, "nothing to report", &out);
    expect(sc.name, out.cancels == 0, "nothing cancelled", &out);
    expect(sc.name, out.completions == kStopAt + 7, "the seven still out completed", &out);
    expect(sc.name, out.rc == 0, "rc == 0", &out);
    expect_clean_exit(sc.name, &out);
}
#endif

/* An unplug while streaming: one transfer completes with NO_DEVICE, which marks the device lost, and the other seven
 * come back only as cancelled, 50 ms after their cancels. The reader must wait for them before it frees anything. */
static void
unplug_drains(void) {
    struct scenario sc = base_scenario("unplug_drains", 8);
    sc.no_device_at = 30;
    sc.cancel_delay_ms = 50;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == -1, "rc == -1", &out);
    expect(sc.name, out.dev_lost == 1, "device lost", &out);
    expect(sc.name, out.cancelled_callbacks == 7, "the seven transfers still out called back as cancelled", &out);
    expect(sc.name, out.wait_polls == 0, "cancelled before any further poll", &out);
    expect_clean_exit(sc.name, &out);
}

/* An event poll fails while streaming; the reader drains (another poll failing on the way) and returns the first. The
 * brief's LIBUSB_ERROR_IO equals -1, a lost device's return, so a second run fails with LIBUSB_ERROR_PIPE. */
static void
events_error_keeps_first_error(int error) {
    struct scenario sc = base_scenario(
        error == LIBUSB_ERROR_IO ? "events_error_keeps_first_error (IO)" : "events_error_keeps_first_error (PIPE)", 8);
    sc.events_error = error;
    sc.cancel_delay_ms = 20;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == error, "rc == the first event error", &out);
    expect(sc.name, out.dev_lost == 0, "device not lost", &out);
    expect(sc.name, out.cancelled_callbacks > 0, "transfers called back as cancelled", &out);
    expect(sc.name, out.wait_polls == 0, "cancelled before any further poll", &out);
    expect_clean_exit(sc.name, &out);
}

/* The first transfer fails on the other thread while the reader is still submitting the rest: three transfers are
 * still out, so the stream goes on until a stop. On Windows that failure marks the device lost, and the reader must
 * still drain the three before it returns. */
static void
error_during_initial_submission_on_other_thread(void) {
    struct scenario sc = base_scenario("error_during_initial_submission_on_other_thread", 4);
    sc.first_fails_during_submit = 1;
    sc.cancel_after_samples = 40;
    const struct outcome out = run_case(&sc);
#ifdef _WIN32
    expect(sc.name, out.rc == -1, "rc == -1", &out);
    expect(sc.name, out.dev_lost == 1, "device lost", &out);
#else
    expect(sc.name, out.rc == 0, "rc == 0", &out);
    expect(sc.name, out.dev_lost == 0, "device not lost", &out);
    expect(sc.name, out.samples >= 40, "stream continued", &out);
#endif
    expect_clean_exit(sc.name, &out);
}

/* A resubmission refused with NO_DEVICE: the dongle is gone, so the device is marked lost (not merely out of
 * transfers), and the reader drains what is still out. */
static void
no_device_resubmit_marks_lost(void) {
    struct scenario sc = base_scenario("no_device_resubmit_marks_lost", 8);
    sc.no_device_resubmit_after = 30;
    sc.cancel_delay_ms = 20;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.rc == -1, "rc == -1", &out);
    expect(sc.name, out.dev_lost == 1, "device lost", &out);
    expect(sc.name, out.no_xfer_left == 0, "not taken for an empty pool", &out);
    expect(sc.name, out.wait_polls == 0, "cancelled before any further poll", &out);
    expect_clean_exit(sc.name, &out);
}

/* What a wedged reader leaves: -ETIMEDOUT, the device marked wedged and its handle retired, nothing freed (the lost
 * transfer is still libusb's), inactive again, and no further USB I/O: a second run refuses at once and a cancel finds
 * nothing running. */
static void
expect_wedged_exit(const char* name, const struct outcome* out) {
    expect(name, out->rc == -ETIMEDOUT, "rc == -ETIMEDOUT", out);
    expect(name, !out->forced_cancel, "the reader returned by itself", out);
    expect(name, out->wedged == 1, "device wedged", out);
#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
    expect(name, out->retire_calls >= 1, "libusb handle retired", out);
#else
    expect(name, out->retire_calls == 0, "no retirement asked of a stock libusb", out);
#endif
    expect(name, out->late_samples == 0 && out->late_submits == 0,
           "a late callback after the wedge delivers and resubmits nothing", out);
    expect(name, out->early_transfer_frees == 0, "no transfer freed before its callback", out);
    expect(name, out->early_buffer_frees == 0, "no buffer freed before its transfer's callback", out);
    expect(name, !out->arrays_freed && out->live > 0, "transfers and buffers kept", out);
    expect(name, out->status == RTLSDR_INACTIVE, "back to inactive", out);
    expect(name, out->second_rc == -ETIMEDOUT, "a second run refused at once", out);
    expect(name, out->cancel_rc == -2, "nothing to cancel", out);
    expect(name, out->io_after_wedge == 0, "no USB I/O once wedged", out);
    expect(name, out->interrupt_calls == 0, "no libusb wake from the cancel, which takes no lock", out);
}

/* A stop while streaming, and one cancelled transfer never comes back (usbfs dropped its completion). The drain gives
 * up RTLSDR_DRAIN_TIMEOUT_MS after its first cancellation (in the vendored copy that follows the period the transfers
 * had to finish) instead of waiting forever. */
static void
lost_completion_on_stop_wedges(void) {
    struct scenario sc = base_scenario("lost_completion_on_stop_wedges", 8);
    sc.cancel_after_samples = 20;
    sc.cancel_delay_ms = 20;
    sc.lose_first_cancelled = 1;
    const struct outcome out = run_case(&sc);
    expect_wedged_exit(sc.name, &out);
    expect(sc.name, out.left_in_flight == 1, "the lost transfer is still in flight", &out);
    expect(sc.name, out.ms_after_cancel >= kFinishMs + RTLSDR_DRAIN_TIMEOUT_MS - 50,
           "the drain waited out its deadline", &out);
    expect(sc.name, out.ms_after_cancel < kFinishMs + RTLSDR_DRAIN_TIMEOUT_MS + 2000,
           "the drain ended near its deadline", &out);
}

/* A second reader passes its wedge check while the first one drains, and claims the device only after the first one
 * wedged it and let go: the wedge must hold at the claim. The second reader returns -ETIMEDOUT without touching the
 * kept transfers and buffers (another buffer count would walk past them), and nothing is freed. */
static void
second_reader_after_wedge(void) {
    struct scenario sc = base_scenario("second_reader_after_wedge", 8);
    sc.cancel_after_samples = 20;
    sc.cancel_delay_ms = 20;
    sc.lose_first_cancelled = 1;
    sc.second_reader_at_cancel = 1;
    const struct outcome out = run_case(&sc);
    expect(sc.name, out.second_reader_held, "the second reader was held between its wedge check and its claim", &out);
    expect(sc.name, out.second_reader_rc == -ETIMEDOUT, "the second reader returns -ETIMEDOUT", &out);
    expect_wedged_exit(sc.name, &out);
    expect(sc.name, out.left_in_flight == 1, "the lost transfer is still in flight", &out);
}

/* An event poll fails while streaming, then a cancelled transfer never comes back: the wedge takes precedence over the
 * stream's first error. */
static void
events_error_then_lost_completion(void) {
    struct scenario sc = base_scenario("events_error_then_lost_completion", 8);
    sc.events_error = LIBUSB_ERROR_PIPE;
    sc.cancel_delay_ms = 20;
    sc.lose_first_cancelled = 1;
    const struct outcome out = run_case(&sc);
    expect_wedged_exit(sc.name, &out);
}

/* A control transfer on another thread missed its deadline while streaming, and libusb retired the handle: no bulk
 * completion comes back any more, and the reader must leave its loop by itself and keep everything. */
static void
retired_handle_ends_stream(void) {
    struct scenario sc = base_scenario("retired_handle_ends_stream", 8);
    sc.retire_after_samples = 20;
    const struct outcome out = run_case(&sc);
    expect_wedged_exit(sc.name, &out);
    expect(sc.name, out.left_in_flight == 8, "every transfer still in flight", &out);
    expect(sc.name, out.wait_polls == 0, "no poll after the wedge", &out);
}

/* The open receiver's string descriptors: a healthy device gets all three requests; one that a drain wedges during
 * the manufacturer request (on another thread) gets no product or serial request, and the call reports the wedge. */
static void
string_reads_case(void) {
    const char* name = "string_reads_case";
    static rtlsdr_dev_t dev;
    static char fake_ctx;
    static char fake_handle;
    for (int wedge = 0; wedge < 2; ++wedge) {
        DSD_MEMSET(&dev, 0, sizeof(dev));
        dev.ctx = (libusb_context*)(void*)&fake_ctx;
        dev.devh = (libusb_device_handle*)(void*)&fake_handle;
        g_dev = &dev;
        pthread_mutex_lock(&g_mu);
        /* This case runs no run_case(), which resets the libusb stand-ins: an earlier case's retired handle
         * (second_reader_after_wedge(), whose libusb answer the wedge query reads) must not carry over. */
        g_handle_retired = 0;
        g_string_reads = 0;
        g_wedge_at_first_string = wedge;
        pthread_mutex_unlock(&g_mu);
        char manufact[256];
        char product[256];
        char serial[256];
        const int rc = rtlsdr_get_usb_strings(&dev, manufact, product, serial);
        const int reads = read_counter(&g_string_reads);
        if (wedge) {
            if (rc != -ETIMEDOUT || reads != 1) {
                g_failures++;
                DSD_FPRINTF(stderr,
                            "FAIL %s: a wedge met at the first request: rc=%d, %d requests (want -ETIMEDOUT, 1)\n",
                            name, rc, reads);
            }
        } else if (rc != 0 || reads != 3) {
            g_failures++;
            DSD_FPRINTF(stderr, "FAIL %s: a healthy device: rc=%d, %d requests (want 0, 3)\n", name, rc, reads);
        }
    }
    pthread_mutex_lock(&g_mu);
    g_wedge_at_first_string = 0;
    pthread_mutex_unlock(&g_mu);
}

#ifndef _WIN32
/* The stop comes from a signal handler on the reader's own thread, inside the sample callback: the cancel must work
 * there, with no lock and no libusb call (a signal that lands while the thread holds a libusb lock would otherwise
 * deadlock it). */
static void
cancel_from_signal_handler(void) {
    struct sigaction sa;
    struct sigaction old;
    DSD_MEMSET(&sa, 0, sizeof(sa));
    sa.sa_handler = on_cancel_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, &old) != 0) {
        abort();
    }
    struct scenario sc = base_scenario("cancel_from_signal_handler", 8);
    sc.cancel_after_samples = 20;
    sc.cancel_delay_ms = 20;
    sc.cancel_from_signal = 1;
    g_signal_cancel_rc = 1;
    const struct outcome out = run_case(&sc);
    (void)sigaction(SIGUSR1, &old, NULL);
    expect(sc.name, g_signal_cancel_rc == 0, "the handler's cancel took", &out);
    expect(sc.name, out.rc == 0, "rc == 0", &out);
    expect(sc.name, out.submits == out.submits_at_cancel, "no submission after the stop", &out);
    expect_clean_exit(sc.name, &out);
}
#endif

int
main(void) {
#ifdef _WIN32
    /* The harness paces in steps of about 1 ms, which Windows stretches to its 15.6 ms timer tick unless asked. */
    (void)timeBeginPeriod(1);
#endif
    if (pthread_create(&g_completer, NULL, completer_main, NULL) != 0) {
        DSD_FPRINTF(stderr, "could not start the completing thread\n");
        return 1;
    }

    depletes_to_minus_one();
    completions_then_all_fail();
    failed_resubmit_counts();
    partial_initial_submit();
    partial_initial_submit_then_unplug();
    deferred_cancellation(0);
#ifdef __linux__
    /* librtlsdr has zero-copy buffers on Linux only. */
    deferred_cancellation(1);
#endif
    healthy_finish_on_stop();
#ifdef DSD_TEST_RTLSDR_STOP_FINISHES
    finish_progress_keeps_deadline();
    finish_interrupted_keeps_deadline();
    finish_event_error_ends_wait();
    finish_final_pass_error();
    finish_final_pass_takes_the_rest();
    finish_device_lost();
    finish_device_lost_at_deadline();
    finish_completion_taken_elsewhere();
    finish_waits_out_a_held_event_lock();
    finish_event_lock_held_all_period();
    finish_event_lock_holder_takes_the_rest();
#endif
    unplug_drains();
    events_error_keeps_first_error(LIBUSB_ERROR_IO);
    events_error_keeps_first_error(LIBUSB_ERROR_PIPE);
    error_during_initial_submission_on_other_thread();
    no_device_resubmit_marks_lost();
    lost_completion_on_stop_wedges();
    events_error_then_lost_completion();
#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
    const int retiring_libusb = 1;
#else
    const int retiring_libusb = 0;
#endif
    if (retiring_libusb) { /* with a stock libusb nothing retires a handle */
        retired_handle_ends_stream();
        /* the wedge check asks libusb, where the second reader is held */
        second_reader_after_wedge();
#if defined(DSD_TEST_RTLSDR_STOP_FINISHES) && defined(LIBUSB_HAS_RETIRE_DEVICE_HANDLE)
        finish_wedge();
        finish_wedge_at_deadline();
#endif
    }
#ifndef _WIN32
    cancel_from_signal_handler();
#endif
    string_reads_case();

    pthread_mutex_lock(&g_mu);
    g_quit = 1;
    pthread_mutex_unlock(&g_mu);
    (void)pthread_join(g_completer, NULL);

    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d expectation(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
