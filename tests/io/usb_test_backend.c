// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The libusb OS backend of the host USB tests: see usb_test_backend.h. It is libusb's usbi_backend, linked in place
 * of linux_usbfs.c, and it follows linux_usbfs.c wherever libusb's core can tell the difference: a handle's event
 * source is its file's pipe, a reap runs under the context's open_devs_lock and takes each transfer's lock before it
 * hands the transfer back, and a reap that fails ends the event poll with that error.
 */

/* libusbi.h pulls in the build configuration (host_libusb/config.h) ahead of every system header. */
#include "libusbi.h"

#include "usb_test_backend.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <fcntl.h>
#include <libusb.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

enum { kMaxFiles = 32, kMaxControlLog = 4096 };

enum tb_state {
    TB_IDLE = 0, /* not submitted, or reaped */
    TB_PENDING,  /* submitted, not completed */
    TB_DONE,     /* completed, waiting for a reap */
    TB_LOST,     /* will never complete */
};

/* One open file description: the transfers submitted through it and its completion queue. */
struct tb_file {
    intptr_t id;
    enum tb_model model;
    int pipe_r;
    int pipe_w;
    int refs; /* handles on it, plus one for a file the test opened itself, plus the device thread's while it drains */
    int signalled; /* the pipe holds a byte: readable, so every context polling it handles events */
    struct list_head pending;
    struct list_head completed;
};

struct tb_transfer_priv {
    struct list_head node;
    struct tb_file* file;
    enum tb_state state;
    int bulk;
    int ignore_cancel; /* TB_HOLD, TB_DELAY, a held cancellation */
    int held;
    int fail_reap;
    int urbs_reaped;  /* URBs of this completion handed back so far (the URB model) */
    long long due_ms; /* completes then (a streaming bulk transfer, TB_DELAY); 0: no time set */
    enum libusb_transfer_status status;
    int length;
};

struct tb_device_priv {
    enum tb_model model;
};

struct tb_handle_priv {
    struct tb_file* file;
    int source_removed;
};

/* g_mu guards every field below, every file and every transfer's backend state. libusb's locks come first: submit and
 * cancel run under the transfer's lock, and the reap takes that lock only after it has let g_mu go. */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;

static struct tb_file* g_files[kMaxFiles];
static intptr_t g_next_file_id = 1;
static intptr_t g_last_file[TB_MODEL_COUNT];
static tb_control_handler g_handlers[TB_MODEL_COUNT];
static struct tb_counts g_counts;

static int g_streaming = 1;
static int g_lose_bulk_cancels;
static int g_hold_bulk_cancels;
static int g_fail_bulk_reap;
static int g_bulk_completions;
static int g_refuse_after;
static int g_refuse_error;
static int g_refused;

static struct {
    int active;
    int matched;
    int b_request;
    int w_value;
    int w_index;
    int direction_in;
    enum tb_action action;
    int delay_ms;
} g_rule;

static struct tb_control_request g_control_log[kMaxControlLog];
static int g_control_logged;

static int g_pause_bulk = -1; /* the kind of the next submission to pause; -1: none */
static int g_paused;
static int g_resume;

static int g_reap_limit = 25;       /* reaps one event pass makes per file (linux_usbfs.c's loop makes 26) */
static int g_bulk_urb_bytes;        /* the URB model: a bulk completion takes one reap per this many bytes; 0: one */
static int g_urb_interleave;        /* the URB model hands back one URB of each completed transfer in turn */
static int g_delay_after_cancel_ms; /* armed by the next bulk cancel: the next event pass waits this long first */
static int g_delay_armed;

static int g_hold_back_passes; /* event passes left that reap nothing */
static int g_hold_back_ms;     /* and hold their thread this long first */
static int g_fail_pass_error;  /* the next event pass fails with this, reaping nothing; 0: none */
static int g_passes_under_way; /* event passes running now */
static int g_stop_reaping;     /* the passes under way reap nothing more */
static struct tb_bulk_op g_ops[TB_MAX_BULK_OPS];
static int g_ops_count;

static int g_pause_retire; /* the next retirement pauses inside the backend */
static int g_retire_paused;
static int g_retire_resume;

static pthread_t g_thread;
static int g_thread_running;
static int g_thread_quit;

static long long
now_ms(void) {
    return (long long)dsd_realtime_mono_ms();
}

/* ---- models ---- */

struct tb_model_info {
    uint16_t vid;
    uint16_t pid;
    const char* strings[3]; /* manufacturer, product, serial */
};

static const struct tb_model_info kModels[TB_MODEL_COUNT] = {
    [TB_RTL2832U] = {0x0bda, 0x2838, {"Realtek", "RTL2838UHIDIR", "00000001"}},
    /* libairspy reads a 26-character serial: "AIRSPY SN:" and 16 hex digits */
    [TB_AIRSPY] = {0x1d50, 0x60a1, {"Airspy", "AIRSPY", "AIRSPY SN:0000000012345678"}},
};

static void
fill_device(struct libusb_device* dev, enum tb_model model) {
    struct tb_device_priv* dpriv = usbi_get_device_priv(dev);
    struct libusb_device_descriptor* dd = &dev->device_descriptor;

    dpriv->model = model;
    dev->bus_number = 1;
    dev->device_address = (uint8_t)(2 + (int)model);
    DSD_MEMSET(dd, 0, sizeof(*dd));
    dd->bLength = LIBUSB_DT_DEVICE_SIZE;
    dd->bDescriptorType = LIBUSB_DT_DEVICE;
    dd->bcdUSB = 0x0200;
    dd->bMaxPacketSize0 = 64;
    dd->idVendor = kModels[model].vid;
    dd->idProduct = kModels[model].pid;
    dd->iManufacturer = 1;
    dd->iProduct = 2;
    dd->iSerialNumber = 3;
    dd->bNumConfigurations = 1;
}

/* The model's default answer: string descriptors, and every vendor request in full. */
static int
default_control(enum tb_model model, const struct tb_control_request* rq, unsigned char* data) {
    if (rq->bm_request_type == LIBUSB_ENDPOINT_IN && rq->b_request == LIBUSB_REQUEST_GET_DESCRIPTOR
        && (rq->w_value >> 8) == LIBUSB_DT_STRING) {
        unsigned char desc[2 + 2 * 64];
        size_t len;
        const unsigned index = rq->w_value & 0xffu;
        if (index == 0) {
            desc[2] = 0x09; /* US English */
            desc[3] = 0x04;
            len = 4;
        } else if (index <= 3) {
            const char* text = kModels[model].strings[index - 1];
            len = 2;
            for (; *text && len + 2 <= sizeof(desc); ++text) {
                desc[len++] = (unsigned char)*text;
                desc[len++] = 0;
            }
        } else {
            return TB_STALLED;
        }
        desc[0] = (unsigned char)len;
        desc[1] = LIBUSB_DT_STRING;
        if (len > rq->w_length) {
            len = rq->w_length;
        }
        DSD_MEMCPY(data, desc, len);
        return (int)len;
    }
    if (rq->bm_request_type & LIBUSB_ENDPOINT_IN) {
        DSD_MEMSET(data, 0, rq->w_length);
    }
    return rq->w_length;
}

/* ---- files ---- */

static struct tb_file*
file_by_id_locked(intptr_t id) {
    for (int i = 0; i < kMaxFiles; ++i) {
        if (g_files[i] && g_files[i]->id == id) {
            return g_files[i];
        }
    }
    return NULL;
}

static struct tb_file*
file_new_locked(enum tb_model model) {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return NULL;
    }
    (void)fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
    (void)fcntl(pipefd[1], F_SETFL, O_NONBLOCK);
    (void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
    struct tb_file* file = calloc(1, sizeof(*file));
    if (!file) {
        (void)close(pipefd[0]);
        (void)close(pipefd[1]);
        return NULL;
    }
    file->id = g_next_file_id++;
    file->model = model;
    file->pipe_r = pipefd[0];
    file->pipe_w = pipefd[1];
    list_init(&file->pending);
    list_init(&file->completed);
    for (int i = 0; i < kMaxFiles; ++i) {
        if (!g_files[i]) {
            g_files[i] = file;
            return file;
        }
    }
    (void)close(pipefd[0]);
    (void)close(pipefd[1]);
    free(file);
    return NULL;
}

static void
file_put_locked(struct tb_file* file) {
    if (--file->refs > 0) {
        return;
    }
    for (int i = 0; i < kMaxFiles; ++i) {
        if (g_files[i] == file) {
            g_files[i] = NULL;
        }
    }
    /* Closing the descriptor ends every transfer still on it, as usbfs kills them on release. */
    while (!list_empty(&file->pending)) {
        struct tb_transfer_priv* tpriv = list_first_entry(&file->pending, struct tb_transfer_priv, node);
        list_del(&tpriv->node);
        tpriv->state = TB_IDLE;
    }
    while (!list_empty(&file->completed)) {
        struct tb_transfer_priv* tpriv = list_first_entry(&file->completed, struct tb_transfer_priv, node);
        list_del(&tpriv->node);
        tpriv->state = TB_IDLE;
    }
    (void)close(file->pipe_r);
    (void)close(file->pipe_w);
    free(file);
}

/* A pending transfer completes: onto the file's completion queue, which makes the pipe readable. The device thread
 * empties the pipe again once the queue is empty, so a reap (under libusb's locks) never reads it. */
static void
complete_locked(struct tb_transfer_priv* tpriv) {
    static const unsigned char kByte = 1;
    list_del(&tpriv->node);
    list_add_tail(&tpriv->node, &tpriv->file->completed);
    tpriv->state = TB_DONE;
    tpriv->held = 0;
    tpriv->due_ms = 0;
    if (!tpriv->file->signalled) {
        tpriv->file->signalled = 1;
        if (write(tpriv->file->pipe_w, &kByte, 1) != 1) {
            abort();
        }
    }
}

/* With the file's queue empty, takes its pipe's byte back, outside the lock (a completion that comes meanwhile writes
 * a byte of its own). */
static void
drain_file_locked(struct tb_file* file) {
    unsigned char byte;
    if (!file->signalled || !list_empty(&file->completed)) {
        return;
    }
    file->signalled = 0;
    file->refs++;
    pthread_mutex_unlock(&g_mu);
    if (read(file->pipe_r, &byte, 1) != 1) {
        abort();
    }
    pthread_mutex_lock(&g_mu);
    file_put_locked(file);
}

static void
record_op_locked(enum tb_bulk_op_kind kind) {
    if (g_ops_count < TB_MAX_BULK_OPS) {
        g_ops[g_ops_count].kind = kind;
        g_ops[g_ops_count].ms = now_ms();
        g_ops_count++;
    }
}

static void
lose_locked(struct tb_transfer_priv* tpriv) {
    list_del(&tpriv->node);
    list_init(&tpriv->node);
    tpriv->state = TB_LOST;
    g_counts.lost++;
}

/* ---- the device thread ---- */

static void*
device_main(void* arg) {
    (void)arg;
    pthread_mutex_lock(&g_mu);
    while (!g_thread_quit) {
        const long long now = now_ms();
        for (int i = 0; i < kMaxFiles; ++i) {
            struct tb_file* file = g_files[i];
            if (!file) {
                continue;
            }
            drain_file_locked(file);
            if (g_files[i] != file) {
                continue;
            }
            /* At most one transfer per file per tick, so a streaming device paces itself. */
            struct tb_transfer_priv* tpriv;
            struct tb_transfer_priv* next;
            list_for_each_entry_safe(tpriv, next, &file->pending, node, struct tb_transfer_priv) {
                if (tpriv->state != TB_PENDING || tpriv->held || tpriv->due_ms == 0 || tpriv->due_ms > now) {
                    continue;
                }
                if (tpriv->bulk && !tpriv->ignore_cancel) {
                    if (!g_streaming) {
                        continue;
                    }
                    g_bulk_completions++;
                    if (g_fail_bulk_reap) {
                        g_fail_bulk_reap = 0;
                        tpriv->fail_reap = 1;
                    }
                }
                complete_locked(tpriv);
                break;
            }
        }
        pthread_mutex_unlock(&g_mu);
        dsd_sleep_us(1000);
        pthread_mutex_lock(&g_mu);
    }
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

void
tb_start(void) {
    pthread_mutex_lock(&g_mu);
    g_thread_quit = 0;
    pthread_mutex_unlock(&g_mu);
    if (pthread_create(&g_thread, NULL, device_main, NULL) != 0) {
        abort();
    }
    g_thread_running = 1;
}

void
tb_stop(void) {
    if (!g_thread_running) {
        return;
    }
    pthread_mutex_lock(&g_mu);
    g_thread_quit = 1;
    pthread_mutex_unlock(&g_mu);
    (void)pthread_join(g_thread, NULL);
    g_thread_running = 0;
}

void
tb_reset(void) {
    pthread_mutex_lock(&g_mu);
    DSD_MEMSET(&g_counts, 0, sizeof(g_counts));
    g_streaming = 1;
    g_lose_bulk_cancels = 0;
    g_hold_bulk_cancels = 0;
    g_fail_bulk_reap = 0;
    g_bulk_completions = 0;
    g_refuse_after = 0;
    g_refuse_error = 0;
    g_refused = 0;
    DSD_MEMSET(&g_rule, 0, sizeof(g_rule));
    g_control_logged = 0;
    g_pause_bulk = -1;
    g_paused = 0;
    g_resume = 0;
    g_pause_retire = 0;
    g_retire_paused = 0;
    g_retire_resume = 0;
    g_reap_limit = 25;
    g_bulk_urb_bytes = 0;
    g_urb_interleave = 0;
    g_delay_after_cancel_ms = 0;
    g_delay_armed = 0;
    g_hold_back_passes = 0;
    g_hold_back_ms = 0;
    g_fail_pass_error = 0;
    g_stop_reaping = 0;
    g_ops_count = 0;
    pthread_mutex_unlock(&g_mu);
}

struct tb_counts
tb_get_counts(void) {
    pthread_mutex_lock(&g_mu);
    const struct tb_counts counts = g_counts;
    pthread_mutex_unlock(&g_mu);
    return counts;
}

void
tb_set_control_handler(enum tb_model model, tb_control_handler handler) {
    pthread_mutex_lock(&g_mu);
    g_handlers[model] = handler;
    pthread_mutex_unlock(&g_mu);
}

void
tb_set_bulk_streaming(int streaming) {
    pthread_mutex_lock(&g_mu);
    g_streaming = streaming;
    pthread_mutex_unlock(&g_mu);
}

void
tb_lose_next_bulk_cancels(int n) {
    pthread_mutex_lock(&g_mu);
    g_lose_bulk_cancels = n;
    pthread_mutex_unlock(&g_mu);
}

void
tb_hold_next_bulk_cancels(int n) {
    pthread_mutex_lock(&g_mu);
    g_hold_bulk_cancels = n;
    pthread_mutex_unlock(&g_mu);
}

void
tb_fail_next_bulk_reap(void) {
    pthread_mutex_lock(&g_mu);
    g_fail_bulk_reap = 1;
    pthread_mutex_unlock(&g_mu);
}

void
tb_refuse_bulk_submits_after(int completions, int libusb_error) {
    pthread_mutex_lock(&g_mu);
    g_refuse_after = g_bulk_completions + completions;
    g_refuse_error = libusb_error;
    pthread_mutex_unlock(&g_mu);
}

void
tb_allow_bulk_submits(void) {
    pthread_mutex_lock(&g_mu);
    g_refuse_after = 0;
    pthread_mutex_unlock(&g_mu);
}

int
tb_refused_bulk_submits(void) {
    pthread_mutex_lock(&g_mu);
    const int refused = g_refused;
    pthread_mutex_unlock(&g_mu);
    return refused;
}

void
tb_control_rule(int b_request, int w_value, int w_index, int direction_in, enum tb_action action, int delay_ms) {
    pthread_mutex_lock(&g_mu);
    g_rule.active = 1;
    g_rule.matched = 0;
    g_rule.b_request = b_request;
    g_rule.w_value = w_value;
    g_rule.w_index = w_index;
    g_rule.direction_in = direction_in;
    g_rule.action = action;
    g_rule.delay_ms = delay_ms;
    pthread_mutex_unlock(&g_mu);
}

int
tb_control_rule_matched(void) {
    pthread_mutex_lock(&g_mu);
    const int matched = g_rule.matched;
    pthread_mutex_unlock(&g_mu);
    return matched;
}

static int
request_matches(const struct tb_control_request* rq, int b_request, int w_value, int w_index, int direction_in) {
    return (b_request < 0 || rq->b_request == b_request) && (w_value < 0 || rq->w_value == w_value)
           && (w_index < 0 || rq->w_index == w_index)
           && (direction_in < 0 || ((rq->bm_request_type & LIBUSB_ENDPOINT_IN) != 0) == (direction_in != 0));
}

int
tb_control_count(int b_request, int w_value, int w_index, int direction_in) {
    int count = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_control_logged && i < kMaxControlLog; ++i) {
        count += request_matches(&g_control_log[i], b_request, w_value, w_index, direction_in);
    }
    pthread_mutex_unlock(&g_mu);
    return count;
}

void
tb_release_held(void) {
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < kMaxFiles; ++i) {
        struct tb_file* file = g_files[i];
        if (!file) {
            continue;
        }
        struct tb_transfer_priv* tpriv;
        struct tb_transfer_priv* next;
        list_for_each_entry_safe(tpriv, next, &file->pending, node, struct tb_transfer_priv) {
            if (tpriv->held) {
                complete_locked(tpriv);
            }
        }
    }
    pthread_mutex_unlock(&g_mu);
}

int
tb_complete_one_bulk(void) {
    return tb_complete_one_bulk_as(LIBUSB_TRANSFER_COMPLETED);
}

int
tb_complete_one_bulk_as(enum libusb_transfer_status status) {
    int done = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < kMaxFiles && !done; ++i) {
        struct tb_file* file = g_files[i];
        if (!file) {
            continue;
        }
        struct tb_transfer_priv* tpriv;
        list_for_each_entry(tpriv, &file->pending, node, struct tb_transfer_priv) {
            if (tpriv->bulk && tpriv->state == TB_PENDING && !tpriv->held && !tpriv->ignore_cancel) {
                if (g_fail_bulk_reap) {
                    g_fail_bulk_reap = 0;
                    tpriv->fail_reap = 1;
                }
                tpriv->status = status;
                if (status != LIBUSB_TRANSFER_COMPLETED) {
                    tpriv->length = 0;
                }
                complete_locked(tpriv);
                done = 1;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_mu);
    return done;
}

int
tb_bulk_waiting(void) {
    int waiting = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < kMaxFiles; ++i) {
        struct tb_file* file = g_files[i];
        if (!file) {
            continue;
        }
        struct tb_transfer_priv* tpriv;
        list_for_each_entry(tpriv, &file->pending, node, struct tb_transfer_priv) {
            waiting += tpriv->bulk && tpriv->state == TB_PENDING && !tpriv->held && !tpriv->ignore_cancel;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return waiting;
}

int
tb_held_count(void) {
    int held = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < kMaxFiles; ++i) {
        struct tb_file* file = g_files[i];
        if (!file) {
            continue;
        }
        struct tb_transfer_priv* tpriv;
        list_for_each_entry(tpriv, &file->pending, node, struct tb_transfer_priv) { held += tpriv->held; }
    }
    pthread_mutex_unlock(&g_mu);
    return held;
}

void
tb_pause_next_submit(int bulk) {
    pthread_mutex_lock(&g_mu);
    g_pause_bulk = bulk;
    g_paused = 0;
    g_resume = 0;
    pthread_mutex_unlock(&g_mu);
}

int
tb_wait_submit_paused(int timeout_ms) {
    const long long deadline = now_ms() + timeout_ms;
    pthread_mutex_lock(&g_mu);
    while (!g_paused && now_ms() < deadline) {
        pthread_mutex_unlock(&g_mu);
        dsd_sleep_us(500);
        pthread_mutex_lock(&g_mu);
    }
    const int paused = g_paused;
    pthread_mutex_unlock(&g_mu);
    return paused;
}

void
tb_resume_submit(void) {
    pthread_mutex_lock(&g_mu);
    g_resume = 1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

void
tb_set_reap_limit(int per_pass) {
    pthread_mutex_lock(&g_mu);
    g_reap_limit = per_pass > 0 ? per_pass : 1;
    pthread_mutex_unlock(&g_mu);
}

void
tb_set_bulk_urb_bytes(int bytes) {
    pthread_mutex_lock(&g_mu);
    g_bulk_urb_bytes = bytes > 0 ? bytes : 0;
    pthread_mutex_unlock(&g_mu);
}

void
tb_set_urb_interleave(int interleave) {
    pthread_mutex_lock(&g_mu);
    g_urb_interleave = interleave != 0;
    pthread_mutex_unlock(&g_mu);
}

void
tb_delay_events_after_next_bulk_cancel(int ms) {
    pthread_mutex_lock(&g_mu);
    g_delay_after_cancel_ms = ms;
    g_delay_armed = 0;
    pthread_mutex_unlock(&g_mu);
}

void
tb_hold_back_next_passes(int n, int hold_ms) {
    pthread_mutex_lock(&g_mu);
    g_hold_back_passes = n > 0 ? n : 0;
    g_hold_back_ms = hold_ms > 0 ? hold_ms : 0;
    pthread_mutex_unlock(&g_mu);
}

void
tb_fail_next_event_pass(int libusb_error) {
    pthread_mutex_lock(&g_mu);
    g_fail_pass_error = libusb_error;
    pthread_mutex_unlock(&g_mu);
}

int
tb_passes_under_way(void) {
    pthread_mutex_lock(&g_mu);
    const int passes = g_passes_under_way;
    pthread_mutex_unlock(&g_mu);
    return passes;
}

int
tb_stop_reaping_this_pass(void) {
    pthread_mutex_lock(&g_mu);
    const int under_way = g_passes_under_way > 0;
    g_stop_reaping = under_way;
    pthread_mutex_unlock(&g_mu);
    return under_way;
}

static int
stop_reaping(void) {
    pthread_mutex_lock(&g_mu);
    const int stop = g_stop_reaping;
    pthread_mutex_unlock(&g_mu);
    return stop;
}

void
tb_clear_bulk_ops(void) {
    pthread_mutex_lock(&g_mu);
    g_ops_count = 0;
    pthread_mutex_unlock(&g_mu);
}

int
tb_get_bulk_ops(struct tb_bulk_op* out, int max) {
    pthread_mutex_lock(&g_mu);
    const int count = g_ops_count;
    for (int i = 0; i < count && i < max; ++i) {
        out[i] = g_ops[i];
    }
    pthread_mutex_unlock(&g_mu);
    return count;
}

void
tb_mark_detached(libusb_device_handle* handle) {
    usbi_atomic_store(&libusb_get_device(handle)->attached, 0);
}

void
tb_pause_next_retire(void) {
    pthread_mutex_lock(&g_mu);
    g_pause_retire = 1;
    g_retire_paused = 0;
    g_retire_resume = 0;
    pthread_mutex_unlock(&g_mu);
}

int
tb_wait_retire_paused(int timeout_ms) {
    const long long deadline = now_ms() + timeout_ms;
    pthread_mutex_lock(&g_mu);
    while (!g_retire_paused && now_ms() < deadline) {
        pthread_mutex_unlock(&g_mu);
        dsd_sleep_us(500);
        pthread_mutex_lock(&g_mu);
    }
    const int paused = g_retire_paused;
    pthread_mutex_unlock(&g_mu);
    return paused;
}

void
tb_resume_retire(void) {
    pthread_mutex_lock(&g_mu);
    g_retire_resume = 1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

intptr_t
tb_last_file(enum tb_model model) {
    pthread_mutex_lock(&g_mu);
    const intptr_t id = g_last_file[model];
    pthread_mutex_unlock(&g_mu);
    return id;
}

intptr_t
tb_open_file(enum tb_model model) {
    pthread_mutex_lock(&g_mu);
    struct tb_file* file = file_new_locked(model);
    intptr_t id = -1;
    if (file) {
        file->refs = 1; /* the test's own, never dropped */
        id = file->id;
    }
    pthread_mutex_unlock(&g_mu);
    return id;
}

int
tb_file_completed(intptr_t file_id) {
    int completed = 0;
    pthread_mutex_lock(&g_mu);
    struct tb_file* file = file_by_id_locked(file_id);
    if (file) {
        struct tb_transfer_priv* tpriv;
        list_for_each_entry(tpriv, &file->completed, node, struct tb_transfer_priv) { completed++; }
    }
    pthread_mutex_unlock(&g_mu);
    return completed;
}

/* ---- the backend ---- */

static int
op_init(struct libusb_context* ctx) {
    (void)ctx;
    return LIBUSB_SUCCESS;
}

static int
op_set_option(struct libusb_context* ctx, enum libusb_option option, va_list args) {
    (void)ctx;
    (void)option;
    (void)args;
    return LIBUSB_SUCCESS;
}

/* Every model, attached: on the context's device list while referenced (a list, an open handle), as libusb's core
 * expects of a backend without hotplug support. */
static int
op_get_device_list(struct libusb_context* ctx, struct discovered_devs** discdevs) {
    for (int model = 0; model < TB_MODEL_COUNT; ++model) {
        const unsigned long session_id = (unsigned long)model + 1;
        struct libusb_device* dev = usbi_get_device_by_session_id(ctx, session_id);
        if (!dev) {
            dev = usbi_alloc_device(ctx, session_id);
            if (!dev) {
                return LIBUSB_ERROR_NO_MEM;
            }
            fill_device(dev, (enum tb_model)model);
            if (usbi_sanitize_device(dev) != 0) {
                libusb_unref_device(dev);
                return LIBUSB_ERROR_IO;
            }
            usbi_attach_device(dev);
        }
        struct discovered_devs* appended = discovered_devs_append(*discdevs, dev);
        libusb_unref_device(dev);
        if (!appended) {
            *discdevs = NULL;
            return LIBUSB_ERROR_NO_MEM;
        }
        *discdevs = appended;
    }
    return LIBUSB_SUCCESS;
}

static int
attach_handle(struct libusb_device_handle* handle, struct tb_file* file) {
    struct tb_handle_priv* hpriv = usbi_get_device_handle_priv(handle);
    hpriv->file = file;
    hpriv->source_removed = 0;
    return usbi_add_event_source(HANDLE_CTX(handle), file->pipe_r, POLLIN);
}

static int
op_open(struct libusb_device_handle* handle) {
    const struct tb_device_priv* dpriv = usbi_get_device_priv(handle->dev);
    pthread_mutex_lock(&g_mu);
    struct tb_file* file = file_new_locked(dpriv->model);
    if (file) {
        file->refs = 1;
        g_last_file[dpriv->model] = file->id;
        g_counts.opens++;
    }
    pthread_mutex_unlock(&g_mu);
    if (!file) {
        return LIBUSB_ERROR_NO_MEM;
    }
    const int r = attach_handle(handle, file);
    if (r != 0) {
        pthread_mutex_lock(&g_mu);
        file_put_locked(file);
        pthread_mutex_unlock(&g_mu);
    }
    return r;
}

/* A file the test opened (tb_open_file(), tb_last_file()), wrapped as libusb_wrap_sys_device() wraps a descriptor:
 * a device of its own that the handle owns, on a file the handles share. */
static int
op_wrap_sys_device(struct libusb_context* ctx, struct libusb_device_handle* handle, intptr_t sys_dev) {
    pthread_mutex_lock(&g_mu);
    struct tb_file* file = file_by_id_locked(sys_dev);
    if (file) {
        file->refs++;
        g_counts.wraps++;
    }
    pthread_mutex_unlock(&g_mu);
    if (!file) {
        return LIBUSB_ERROR_NOT_FOUND;
    }
    struct libusb_device* dev = usbi_alloc_device(ctx, 0);
    if (!dev) {
        pthread_mutex_lock(&g_mu);
        file_put_locked(file);
        pthread_mutex_unlock(&g_mu);
        return LIBUSB_ERROR_NO_MEM;
    }
    fill_device(dev, file->model);
    usbi_attach_device(dev);
    handle->dev = dev;
    const int r = attach_handle(handle, file);
    if (r != 0) {
        handle->dev = NULL;
        libusb_unref_device(dev);
        pthread_mutex_lock(&g_mu);
        file_put_locked(file);
        pthread_mutex_unlock(&g_mu);
    }
    return r;
}

static void
remove_source(struct libusb_device_handle* handle) {
    struct tb_handle_priv* hpriv = usbi_get_device_handle_priv(handle);
    if (!hpriv->source_removed) {
        usbi_remove_event_source(HANDLE_CTX(handle), hpriv->file->pipe_r);
        hpriv->source_removed = 1;
    }
}

static void
op_close(struct libusb_device_handle* handle) {
    struct tb_handle_priv* hpriv = usbi_get_device_handle_priv(handle);
    remove_source(handle);
    pthread_mutex_lock(&g_mu);
    g_counts.closes++;
    file_put_locked(hpriv->file);
    hpriv->file = NULL;
    pthread_mutex_unlock(&g_mu);
}

/* As linux_usbfs.c does: the descriptor stays (the handle is never closed), but no thread of this context polls or
 * reaps on it again. A retirement the case asked to pause waits here first, with libusb's event handling lock held. */
static void
op_retire_device_handle(struct libusb_device_handle* handle) {
    pthread_mutex_lock(&g_mu);
    g_counts.retires++;
    if (g_pause_retire) {
        g_pause_retire = 0;
        g_retire_paused = 1;
        while (!g_retire_resume) {
            pthread_cond_wait(&g_cv, &g_mu);
        }
        g_retire_paused = 0;
    }
    pthread_mutex_unlock(&g_mu);
    remove_source(handle);
}

static int
op_get_active_config_descriptor(struct libusb_device* dev, void* buffer, size_t len) {
    (void)dev;
    (void)buffer;
    (void)len;
    return LIBUSB_ERROR_NOT_FOUND;
}

static int
op_get_config_descriptor(struct libusb_device* dev, uint8_t config_index, void* buffer, size_t len) {
    (void)dev;
    (void)config_index;
    (void)buffer;
    (void)len;
    return LIBUSB_ERROR_NOT_FOUND;
}

static int
op_get_configuration(struct libusb_device_handle* handle, uint8_t* config) {
    (void)handle;
    *config = 1;
    return LIBUSB_SUCCESS;
}

static int
count_op(int* counter) {
    pthread_mutex_lock(&g_mu);
    (*counter)++;
    pthread_mutex_unlock(&g_mu);
    return LIBUSB_SUCCESS;
}

static int
op_set_configuration(struct libusb_device_handle* handle, int config) {
    (void)handle;
    (void)config;
    return count_op(&g_counts.set_configs);
}

static int
op_claim_interface(struct libusb_device_handle* handle, uint8_t interface_number) {
    (void)handle;
    (void)interface_number;
    return count_op(&g_counts.claims);
}

static int
op_release_interface(struct libusb_device_handle* handle, uint8_t interface_number) {
    (void)handle;
    (void)interface_number;
    return count_op(&g_counts.releases);
}

static int
op_set_interface_altsetting(struct libusb_device_handle* handle, uint8_t interface_number, uint8_t altsetting) {
    (void)handle;
    (void)interface_number;
    (void)altsetting;
    return count_op(&g_counts.alt_settings);
}

static int
op_clear_halt(struct libusb_device_handle* handle, unsigned char endpoint) {
    (void)handle;
    (void)endpoint;
    return count_op(&g_counts.clear_halts);
}

static int
op_reset_device(struct libusb_device_handle* handle) {
    (void)handle;
    return count_op(&g_counts.resets);
}

static int
op_kernel_driver_active(struct libusb_device_handle* handle, uint8_t interface_number) {
    (void)handle;
    (void)interface_number;
    (void)count_op(&g_counts.kernel_driver_calls);
    return 0;
}

static int
op_detach_kernel_driver(struct libusb_device_handle* handle, uint8_t interface_number) {
    (void)handle;
    (void)interface_number;
    return count_op(&g_counts.kernel_driver_calls);
}

static int
op_attach_kernel_driver(struct libusb_device_handle* handle, uint8_t interface_number) {
    (void)handle;
    (void)interface_number;
    return count_op(&g_counts.kernel_driver_calls);
}

/* A submission the case asked to pause waits here, under libusb's lock on the transfer. */
static void
maybe_pause_locked(int bulk) {
    if (g_pause_bulk != bulk) {
        return;
    }
    g_pause_bulk = -1;
    g_paused = 1;
    while (!g_resume) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    g_paused = 0;
}

static int
submit_control_locked(struct libusb_transfer* transfer, struct tb_transfer_priv* tpriv) {
    struct libusb_control_setup* setup = (struct libusb_control_setup*)(void*)transfer->buffer;
    struct tb_control_request rq;
    rq.bm_request_type = setup->bmRequestType;
    rq.b_request = setup->bRequest;
    rq.w_value = libusb_le16_to_cpu(setup->wValue);
    rq.w_index = libusb_le16_to_cpu(setup->wIndex);
    rq.w_length = libusb_le16_to_cpu(setup->wLength);
    g_counts.control_submits++;
    if (g_control_logged < kMaxControlLog) {
        g_control_log[g_control_logged] = rq;
    }
    g_control_logged++;

    enum tb_action action = TB_COMPLETE;
    int delay_ms = 0;
    if (g_rule.active && request_matches(&rq, g_rule.b_request, g_rule.w_value, g_rule.w_index, g_rule.direction_in)) {
        g_rule.active = 0;
        g_rule.matched = 1;
        action = g_rule.action;
        delay_ms = g_rule.delay_ms;
    }

    unsigned char* data = transfer->buffer + LIBUSB_CONTROL_SETUP_SIZE;
    const enum tb_model model = tpriv->file->model;
    int r = g_handlers[model] ? g_handlers[model](&rq, data) : TB_UNHANDLED;
    if (r == TB_UNHANDLED) {
        r = default_control(model, &rq, data);
    }
    if (r > (int)rq.w_length) {
        r = rq.w_length;
    }
    tpriv->status = r < 0 || action == TB_STALL ? LIBUSB_TRANSFER_STALL : LIBUSB_TRANSFER_COMPLETED;
    tpriv->length = r < 0 || action == TB_STALL ? 0 : r;

    switch (action) {
        case TB_LOSE: lose_locked(tpriv); break;
        case TB_HOLD:
            tpriv->held = 1;
            tpriv->ignore_cancel = 1;
            break;
        case TB_DELAY:
            tpriv->ignore_cancel = 1;
            tpriv->due_ms = now_ms() + delay_ms;
            break;
        case TB_COMPLETE:
        case TB_STALL:
        default: complete_locked(tpriv); break;
    }
    return LIBUSB_SUCCESS;
}

static int
op_submit_transfer(struct usbi_transfer* itransfer) {
    struct libusb_transfer* transfer = USBI_TRANSFER_TO_LIBUSB_TRANSFER(itransfer);
    struct tb_transfer_priv* tpriv = usbi_get_transfer_priv(itransfer);
    struct tb_handle_priv* hpriv = usbi_get_device_handle_priv(transfer->dev_handle);
    /* an interrupt transfer goes through the bulk model */
    const int bulk = transfer->type == LIBUSB_TRANSFER_TYPE_BULK || transfer->type == LIBUSB_TRANSFER_TYPE_INTERRUPT;
    int r = LIBUSB_SUCCESS;

    if (!bulk && transfer->type != LIBUSB_TRANSFER_TYPE_CONTROL) {
        return LIBUSB_ERROR_NOT_SUPPORTED;
    }

    pthread_mutex_lock(&g_mu);
    maybe_pause_locked(bulk);
    DSD_MEMSET(tpriv, 0, sizeof(*tpriv));
    tpriv->file = hpriv->file;
    tpriv->bulk = bulk;
    tpriv->state = TB_PENDING;
    list_add_tail(&tpriv->node, &hpriv->file->pending);
    if (bulk) {
        g_counts.bulk_submits++;
        if (g_refuse_after > 0 && g_bulk_completions >= g_refuse_after) {
            list_del(&tpriv->node);
            tpriv->state = TB_IDLE;
            g_refused++;
            r = g_refuse_error;
            if (r == LIBUSB_ERROR_NO_DEVICE) {
                /* unplugged: nothing streams any more */
                g_streaming = 0;
            }
        } else {
            tpriv->status = LIBUSB_TRANSFER_COMPLETED;
            tpriv->length = transfer->length;
            tpriv->due_ms = now_ms() + 1;
        }
    } else {
        r = submit_control_locked(transfer, tpriv);
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

static int
op_cancel_transfer(struct usbi_transfer* itransfer) {
    struct tb_transfer_priv* tpriv = usbi_get_transfer_priv(itransfer);
    int r = LIBUSB_SUCCESS;

    pthread_mutex_lock(&g_mu);
    g_counts.cancels++;
    if (tpriv->bulk) {
        record_op_locked(TB_OP_CANCEL);
    }
    switch (tpriv->state) {
        case TB_PENDING:
            if (tpriv->bulk && g_delay_after_cancel_ms > 0 && !g_delay_armed) {
                g_delay_armed = 1;
            }
            if (tpriv->ignore_cancel) {
                break;
            }
            if (tpriv->bulk && g_lose_bulk_cancels > 0) {
                g_lose_bulk_cancels--;
                lose_locked(tpriv);
                break;
            }
            if (tpriv->bulk && g_hold_bulk_cancels > 0) {
                g_hold_bulk_cancels--;
                tpriv->held = 1;
                tpriv->ignore_cancel = 1;
                tpriv->status = LIBUSB_TRANSFER_CANCELLED;
                tpriv->length = 0;
                break;
            }
            tpriv->status = LIBUSB_TRANSFER_CANCELLED;
            tpriv->length = 0;
            complete_locked(tpriv);
            break;
        case TB_DONE:
        case TB_LOST:
            /* usbfs finds no URB to unlink, and libusb waits for the reap. */
            break;
        case TB_IDLE:
        default: r = LIBUSB_ERROR_NOT_FOUND; break;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

static void
op_clear_transfer_priv(struct usbi_transfer* itransfer) {
    (void)itransfer;
}

/* One completed transfer of the file back to libusb: 1 when there is none, LIBUSB_ERROR_IO for a reap that failed. */
static int
reap_one(struct tb_file* file) {
    pthread_mutex_lock(&g_mu);
    if (list_empty(&file->completed)) {
        pthread_mutex_unlock(&g_mu);
        return 1;
    }
    struct tb_transfer_priv* tpriv = list_first_entry(&file->completed, struct tb_transfer_priv, node);
    if (tpriv->bulk && g_bulk_urb_bytes > 0 && !tpriv->fail_reap) {
        /* The URB model: one reap per URB of the transfer, completed or cancelled, and the transfer completes with
         * its last one. */
        const int length = USBI_TRANSFER_TO_LIBUSB_TRANSFER(TRANSFER_PRIV_TO_USBI_TRANSFER(tpriv))->length;
        const int urbs = length > g_bulk_urb_bytes ? (length + g_bulk_urb_bytes - 1) / g_bulk_urb_bytes : 1;
        if (++tpriv->urbs_reaped < urbs) {
            if (g_urb_interleave) {
                /* the next reap takes a URB of the next transfer */
                list_del(&tpriv->node);
                list_add_tail(&tpriv->node, &file->completed);
            }
            pthread_mutex_unlock(&g_mu);
            return 0;
        }
    }
    tpriv->urbs_reaped = 0;
    list_del(&tpriv->node);
    list_init(&tpriv->node);
    const int failed = tpriv->fail_reap;
    if (failed) {
        /* The completion was consumed and its copy out failed: the transfer never comes back. */
        tpriv->state = TB_LOST;
        g_counts.lost++;
        g_counts.failed_reap++;
    } else {
        tpriv->state = TB_IDLE;
        g_counts.reaped++;
        if (tpriv->bulk) {
            record_op_locked(TB_OP_REAP);
        }
    }
    const enum libusb_transfer_status status = tpriv->status;
    const int length = tpriv->length;
    pthread_mutex_unlock(&g_mu);
    if (failed) {
        return LIBUSB_ERROR_IO;
    }

    struct usbi_transfer* itransfer = TRANSFER_PRIV_TO_USBI_TRANSFER(tpriv);
    const struct libusb_transfer* transfer = USBI_TRANSFER_TO_LIBUSB_TRANSFER(itransfer);
    if (transfer->dev_handle && usbi_handle_retired(transfer->dev_handle)) {
        /* As linux_usbfs.c does with a URB of a retired handle reaped through another handle on the same file: the
         * transfer is never completed, and nothing of its handle is touched. */
        pthread_mutex_lock(&g_mu);
        g_counts.dropped++;
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    usbi_mutex_lock(&itransfer->lock);
    itransfer->transferred += length;
    if (itransfer->state_flags & USBI_TRANSFER_CANCELLING) {
        usbi_mutex_unlock(&itransfer->lock);
        return usbi_handle_transfer_cancellation(itransfer);
    }
    usbi_mutex_unlock(&itransfer->lock);
    return usbi_handle_transfer_completion(itransfer, status);
}

static int
handle_events_pass(struct libusb_context* ctx, void* event_data, unsigned int count, unsigned int num_ready) {
    struct pollfd* fds = event_data;
    int r = LIBUSB_SUCCESS;

    pthread_mutex_lock(&g_mu);
    const int reap_limit = g_reap_limit;
    int delay_ms = 0;
    if (g_delay_armed) {
        /* this pass's thread is held (descheduled, say) before it reaps */
        delay_ms = g_delay_after_cancel_ms;
        g_delay_armed = 0;
        g_delay_after_cancel_ms = 0;
    }
    const int fail_error = g_fail_pass_error;
    g_fail_pass_error = 0;
    const int hold_back = fail_error == 0 && g_hold_back_passes > 0;
    if (hold_back) {
        g_hold_back_passes--;
        delay_ms += g_hold_back_ms;
    }
    pthread_mutex_unlock(&g_mu);
    if (fail_error != 0) {
        /* the queue stays as it is, for the next pass */
        return fail_error;
    }
    if (delay_ms > 0) {
        dsd_sleep_us((uint64_t)delay_ms * 1000U);
    }
    if (hold_back) {
        /* this pass reaps nothing: what is ready waits for the next one */
        return LIBUSB_SUCCESS;
    }
    usbi_mutex_lock(&ctx->open_devs_lock);
    for (unsigned int n = 0; n < count && num_ready > 0 && r == LIBUSB_SUCCESS; ++n) {
        if (!fds[n].revents) {
            continue;
        }
        num_ready--;
        struct libusb_device_handle* handle;
        struct libusb_device_handle* found = NULL;
        for_each_open_device(ctx, handle) {
            const struct tb_handle_priv* hpriv = usbi_get_device_handle_priv(handle);
            if (hpriv->file && hpriv->file->pipe_r == fds[n].fd && !hpriv->source_removed) {
                found = handle;
                break;
            }
        }
        if (!found || usbi_handle_retired(found)) {
            continue;
        }
        const struct tb_handle_priv* hpriv = usbi_get_device_handle_priv(found);
        for (int reaps = 0; reaps < reap_limit && !usbi_handle_retired(found); ++reaps) {
            const int one = reap_one(hpriv->file);
            if (one == 1) {
                break;
            }
            if (one < 0) {
                r = one;
                break;
            }
            if (stop_reaping()) {
                break;
            }
        }
    }
    usbi_mutex_unlock(&ctx->open_devs_lock);
    return r;
}

/* An event pass, counted while it runs; tb_stop_reaping_this_pass() applies to the passes running when it is called. */
static int
op_handle_events(struct libusb_context* ctx, void* event_data, unsigned int count, unsigned int num_ready) {
    pthread_mutex_lock(&g_mu);
    g_passes_under_way++;
    pthread_mutex_unlock(&g_mu);
    const int r = handle_events_pass(ctx, event_data, count, num_ready);
    pthread_mutex_lock(&g_mu);
    if (--g_passes_under_way == 0) {
        g_stop_reaping = 0;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

const struct usbi_os_backend usbi_backend = {
    .name = "dsd-neo test backend",
    .caps = 0,
    .init = op_init,
    .set_option = op_set_option,
    .get_device_list = op_get_device_list,
    .wrap_sys_device = op_wrap_sys_device,
    .open = op_open,
    .close = op_close,
    .get_active_config_descriptor = op_get_active_config_descriptor,
    .get_config_descriptor = op_get_config_descriptor,
    .get_configuration = op_get_configuration,
    .set_configuration = op_set_configuration,
    .claim_interface = op_claim_interface,
    .release_interface = op_release_interface,
    .set_interface_altsetting = op_set_interface_altsetting,
    .clear_halt = op_clear_halt,
    .reset_device = op_reset_device,
    .kernel_driver_active = op_kernel_driver_active,
    .detach_kernel_driver = op_detach_kernel_driver,
    .attach_kernel_driver = op_attach_kernel_driver,
    .submit_transfer = op_submit_transfer,
    .cancel_transfer = op_cancel_transfer,
    .clear_transfer_priv = op_clear_transfer_priv,
    .handle_events = op_handle_events,
    .retire_device_handle = op_retire_device_handle,
    .context_priv_size = 0,
    .device_priv_size = sizeof(struct tb_device_priv),
    .device_handle_priv_size = sizeof(struct tb_handle_priv),
    .transfer_priv_size = sizeof(struct tb_transfer_priv),
};
