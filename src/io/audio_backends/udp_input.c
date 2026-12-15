// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* UDP PCM16LE input backend */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/io/udp_input.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/input_backlog.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <errno.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <arpa/inet.h>
#include <netinet/in.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/socket.h>
#endif
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#ifdef DSD_NEO_TEST_HOOKS
#include <dsd-neo/platform/timing.h>
#include "udp_input_test_support.h"
#endif

/** @brief Simple single-producer/single-consumer ring for PCM16 samples. */
typedef struct udp_input_ring {
    int16_t* buf;
    size_t cap; // in samples
    size_t head;
    size_t tail;
    /* Samples written so far, a backlog mark's count (issue #834): written under m, read by a mark on any thread. Those
       taken out, read or dropped, are written less those the ring holds. */
    dsd_atomic_u64 written;
    dsd_mutex_t m;
    dsd_cond_t cv;
} udp_input_ring;

/** @brief UDP input backend state shared across the reader thread and callers. */
typedef struct udp_input_ctx {
    dsd_socket_t sockfd;
    atomic_int running;
    udp_input_ring ring;
    dsd_thread_t th;
    int sample_rate;
    /* Counted by the receive thread and copied into the options by the decoder thread (udp_input_mirror_counters()).
       Never counted in the options themselves: the decoder copies them whole for every UI snapshot while this thread
       runs. */
    dsd_atomic_u64 packets;
    dsd_atomic_u64 bytes;
    dsd_atomic_u64 drops;
    /* One datagram's bytes, used only under ring.m: by the receive thread and by a backlog mark, which both move what
       the socket holds into the ring (udp_input_take_queued_locked()). */
    uint8_t* rx_buf;
    /* The most the socket's receive buffer holds (SO_RCVBUF as the system reports it): a backlog mark's drain budget
       (udp_input_arrived()). */
    uint64_t rcvbuf_bytes;
    /* Samples read since the counters were last copied into the options; the decoder thread's only. */
    unsigned int reads_unmirrored;
} udp_input_ctx;

/* The most samples read between two copies of the counters, when the ring never empties: about 21 ms at 48 kHz. */
#define UDP_INPUT_MIRROR_READS    1024U

/* The largest datagram a read takes. */
#define UDP_INPUT_DATAGRAM_MAX    65536U
/* The datagrams the receive thread moves into the ring per hold of the ring's lock: between two batches the decoder's
   reads, a stop and a backlog mark take the lock, however fast a sender keeps the socket readable. */
#define UDP_INPUT_RX_BATCH        64U
/* The receive buffer a backlog mark assumes when the system does not report its size: twice the 4 MiB asked for, as
   Linux reports a granted size. */
#define UDP_INPUT_RCVBUF_FALLBACK (8U * 1024U * 1024U)

/**
 * @brief Initialize the sample ring with the requested capacity.
 * @param r Ring to initialize.
 * @param cap_samples Capacity in samples (allocates backing buffer).
 */
static void
ring_init(udp_input_ring* r, size_t cap_samples) {
    r->buf = (int16_t*)malloc(cap_samples * sizeof(int16_t));
    r->cap = (r->buf ? cap_samples : 0);
    r->head = r->tail = 0;
    dsd_atomic_u64_init(&r->written, 0U);
    dsd_mutex_init(&r->m);
    /* Waited on to monotonic deadlines (udp_input_read_sample_wait()): a wall clock set back never stretches a wait. */
    dsd_cond_init_monotonic(&r->cv);
}

/**
 * @brief Destroy the ring buffer and free resources.
 * @param r Ring to destroy.
 */
static void
ring_destroy(udp_input_ring* r) {
    free(r->buf);
    r->buf = NULL;
    r->cap = r->head = r->tail = 0;
    dsd_mutex_destroy(&r->m);
    dsd_cond_destroy(&r->cv);
}

/**
 * @brief Return number of samples currently buffered.
 * @param r Ring to query.
 */
static size_t
ring_used(const udp_input_ring* r) {
    return (r->head + r->cap - r->tail) % r->cap;
}

/**
 * @brief Return remaining free slots in the ring.
 * @param r Ring to query.
 */
static size_t
ring_free_space(const udp_input_ring* r) {
    return r->cap - 1 - ring_used(r);
}

/**
 * @brief Write as many samples as will fit into the ring.
 *
 * Drops trailing samples when the ring is full.
 *
 * @param r Ring to write into.
 * @param data Source samples.
 * @param count Number of samples to attempt to write.
 * @return Number of samples actually written.
 */
static size_t
ring_write(udp_input_ring* r, const int16_t* data, size_t count) {
    size_t w = 0;
    while (w < count && ring_free_space(r) > 0) {
        r->buf[r->head] = data[w++];
        r->head = (r->head + 1) % r->cap;
    }
    dsd_atomic_u64_store_relaxed(&r->written, dsd_atomic_u64_load_relaxed(&r->written) + (uint64_t)w);
    return w;
}

/** @brief Wake any thread blocked on the ring condition variable. */
static void
ring_signal(udp_input_ring* r) {
    dsd_mutex_lock(&r->m);
    dsd_cond_signal(&r->cv);
    dsd_mutex_unlock(&r->m);
}

/**
 * @brief Copy the receive thread's counters into the options the UI reads.
 *
 * The decoder thread only: it owns the options, and publishes their snapshots.
 *
 * @param opts Decoder options receiving the counts.
 * @param ctx UDP input whose counts they are.
 */
static void
udp_input_mirror_counters(dsd_opts* opts, const udp_input_ctx* ctx) {
    opts->udp_in_packets = (unsigned long long)dsd_atomic_u64_load_relaxed(&ctx->packets);
    opts->udp_in_bytes = (unsigned long long)dsd_atomic_u64_load_relaxed(&ctx->bytes);
    opts->udp_in_drops = (unsigned long long)dsd_atomic_u64_load_relaxed(&ctx->drops);
}

#ifdef DSD_NEO_TEST_HOOKS
/* While set, every socket read takes a datagram of silence: a sender that never lets the socket go quiet. */
static atomic_int s_udp_test_endless_socket;

void
udp_input_test_endless_socket(int endless) {
    atomic_store(&s_udp_test_endless_socket, endless ? 1 : 0);
}
#endif

#ifdef DSD_NEO_TEST_HOOKS
/* The one-sample datagrams the test queued that no read took yet, and the ones taken. */
static atomic_int s_udp_test_queued;
static atomic_int s_udp_test_queued_taken;

void
udp_input_test_queue_datagrams(int count) {
    atomic_store(&s_udp_test_queued_taken, 0);
    atomic_store(&s_udp_test_queued, count);
}
#endif

#ifdef DSD_NEO_TEST_HOOKS
/* The next socket read waits this long first (milliseconds): a thread descheduled in the middle of a drain. */
static atomic_int s_udp_test_stall_ms;

void
udp_input_test_stall_next_read(unsigned int ms) {
    atomic_store(&s_udp_test_stall_ms, (int)ms);
}
#endif

/* One datagram from the socket into ctx->rx_buf, without waiting: its size, or what dsd_socket_recv() returned. */
static int
udp_input_recv(udp_input_ctx* ctx) {
#ifdef DSD_NEO_TEST_HOOKS
    const int stall_ms = atomic_exchange(&s_udp_test_stall_ms, 0);
    if (stall_ms > 0) {
        dsd_sleep_ms((unsigned int)stall_ms);
    }
    if (atomic_load(&s_udp_test_endless_socket)) {
        DSD_MEMSET(ctx->rx_buf, 0, 64U);
        return 64;
    }
    if (atomic_load(&s_udp_test_queued) > 0) {
        atomic_fetch_sub(&s_udp_test_queued, 1);
        const int value = atomic_fetch_add(&s_udp_test_queued_taken, 1) + 1;
        ctx->rx_buf[0] = (uint8_t)(value & 0xFF);
        ctx->rx_buf[1] = (uint8_t)((value >> 8) & 0xFF);
        return 2;
    }
#endif
    return dsd_socket_recv(ctx->sockfd, ctx->rx_buf, UDP_INPUT_DATAGRAM_MAX, 0);
}

/* What the last socket read said: a datagram, nothing left to read, or a fatal error. */
enum { UDP_TAKE_DATAGRAM = 0, UDP_TAKE_EMPTY = 1, UDP_TAKE_FATAL = 2 };

/* One datagram from the socket (non-blocking) into the ring, widened from PCM16LE, the samples that do not fit counted
   as drops. Under ring.m. @p charged (optional) grows by the datagram's size and a byte: no more than any system
   charges a queued datagram against its socket's receive buffer. */
static int
udp_input_take_one_locked(udp_input_ctx* ctx, uint64_t* charged) {
    const int n = udp_input_recv(ctx);
    if (n < 0) {
        const int err = dsd_socket_get_error();
#if DSD_PLATFORM_WIN_NATIVE
        if (err == WSAEINTR) {
            return UDP_TAKE_DATAGRAM; /* read again */
        }
        return (err == WSAEWOULDBLOCK || err == WSAETIMEDOUT) ? UDP_TAKE_EMPTY : UDP_TAKE_FATAL;
#else
        if (err == EINTR) {
            return UDP_TAKE_DATAGRAM; /* read again */
        }
        return (err == EAGAIN || (EWOULDBLOCK != EAGAIN && err == EWOULDBLOCK)) ? UDP_TAKE_EMPTY : UDP_TAKE_FATAL;
#endif
    }
    if (charged) {
        *charged += (uint64_t)n + 1U;
    }
    if (n == 0) {
        return UDP_TAKE_DATAGRAM; /* an empty datagram: nothing to write */
    }
    (void)dsd_atomic_u64_fetch_add_relaxed(&ctx->packets, 1U);
    (void)dsd_atomic_u64_fetch_add_relaxed(&ctx->bytes, (uint64_t)n);
    // Must be even number of bytes for int16 samples
    const size_t nsamp = (size_t)(n / 2);
    if (nsamp == 0) {
        return UDP_TAKE_DATAGRAM;
    }
    const int16_t* s = (const int16_t*)ctx->rx_buf; // assumes little-endian input
    const size_t wrote = ring_write(&ctx->ring, s, nsamp);
    if (wrote < nsamp) {
        (void)dsd_atomic_u64_fetch_add_relaxed(&ctx->drops, (uint64_t)(nsamp - wrote));
    }
    return UDP_TAKE_DATAGRAM;
}

/* What the socket holds now, into the ring, without waiting, at most @p max datagrams (issue #834). Under ring.m, so a
   datagram is counted (ring.written) as it leaves the socket, never in between: a backlog mark that takes the lock sees
   each one either still in the socket, which it takes itself, or in the ring. UDP_TAKE_EMPTY once the socket held no
   more, UDP_TAKE_FATAL when it failed for good, UDP_TAKE_DATAGRAM when @p max were taken and it may hold more.
   @p charged as udp_input_take_one_locked(). */
static int
udp_input_take_queued_locked(udp_input_ctx* ctx, unsigned int max, uint64_t* charged) {
    for (unsigned int taken = 0U; taken < max; taken++) {
        const int result = udp_input_take_one_locked(ctx, charged);
        if (result != UDP_TAKE_DATAGRAM) {
            return result;
        }
    }
    return UDP_TAKE_DATAGRAM;
}

#ifdef DSD_NEO_TEST_HOOKS
/* While set, the receive thread takes nothing from the socket: a thread descheduled with datagrams queued. */
static atomic_int s_udp_test_hold_receive;

void
udp_input_test_hold_receive(int hold) {
    atomic_store(&s_udp_test_hold_receive, hold ? 1 : 0);
}
#endif

/**
 * @brief Background UDP receive thread that widens PCM16LE datagrams.
 *
 * Waits for the socket to become readable, then moves what it holds into the ring under the ring's lock
 * (udp_input_take_queued_locked()), counting drops on overflow, a batch at a time (UDP_INPUT_RX_BATCH): the lock is let
 * go between batches, so a sender that keeps the socket readable never keeps the decoder, a stop or a backlog mark from
 * it. It never touches the decoder's options.
 *
 * @param arg Pointer to the owning `udp_input_ctx`.
 * @return NULL on exit.
 */
static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    udp_rx_thread(void* arg) {
    udp_input_ctx* ctx = (udp_input_ctx*)arg;
    while (atomic_load(&ctx->running)) {
#ifdef DSD_NEO_TEST_HOOKS
        if (atomic_load(&s_udp_test_hold_receive)) {
            dsd_sleep_ms(1);
            continue;
        }
#endif
        /* A short wait, so the thread notices a stop request. */
        const int ready = dsd_socket_wait(ctx->sockfd, DSD_SOCKET_WAIT_READ, 200U);
        if (ready < 0) {
            break; // fatal error -> stop
        }
        if (ready == 0) {
            continue;
        }
        dsd_mutex_lock(&ctx->ring.m);
        const int taken = udp_input_take_queued_locked(ctx, UDP_INPUT_RX_BATCH, NULL);
        dsd_cond_signal(&ctx->ring.cv);
        dsd_mutex_unlock(&ctx->ring.m);
        if (taken == UDP_TAKE_FATAL) {
            break;
        }
    }
    DSD_THREAD_RETURN;
}

/* The address to bind on @p port: 0.0.0.0 is any address, an empty or NULL @p bindaddr loopback, anything else a
   numeric address. A port htons() would narrow is refused here, before the binds that take no lookup to refuse it
   (issue #743 B15). */
static int
udp_input_bind_address(const char* bindaddr, int port, struct sockaddr_in* addr) {
    if (port < 0 || port > 65535) {
        DSD_DIAG_FPRINTF(stderr, "Invalid UDP input port %d\n", port);
        return -1;
    }
    DSD_MEMSET(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons((uint16_t)port);
    if (!bindaddr || bindaddr[0] == '\0') {
        addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return 0;
    }
    if (strcmp(bindaddr, "0.0.0.0") == 0) {
        addr->sin_addr.s_addr = htonl(INADDR_ANY);
        return 0;
    }
    if (dsd_socket_resolve(bindaddr, port, addr) != 0) {
        DSD_DIAG_FPRINTF(stderr, "Invalid UDP bind address: %s\n", bindaddr);
        return -1;
    }
    return 0;
}

/* The ring's count for a backlog mark (<dsd-neo/platform/input_backlog.h>), issue #834: what the socket holds now is
   moved into the ring first, under the ring's lock (udp_input_take_queued_locked()), so the count covers all the input
   that reached this host before the mark, a datagram the receive thread is moving at that moment included, whether the
   thread was descheduled or not. The drain is bounded: datagrams leave the socket oldest first, and the socket held no
   more than its receive buffer at the mark, so once the datagrams taken are charged past that size every one queued at
   the mark is in the ring, and what a sender queued since is newer and goes too (a cutoff past the mark, never before
   it). The bound is that work, never time: a drain held up (its thread descheduled before or between batches) still
   takes every datagram queued at the mark before it returns, so the count it returns is always complete. */
static uint64_t
udp_input_arrived(const void* queue) {
    udp_input_ctx* ctx = (udp_input_ctx*)queue; /* the queue attached, which the count may move input into */
    uint64_t charged = 0U;
    dsd_mutex_lock(&ctx->ring.m);
    while (charged <= ctx->rcvbuf_bytes) {
        if (udp_input_take_queued_locked(ctx, UDP_INPUT_RX_BATCH, &charged) != UDP_TAKE_DATAGRAM) {
            break;
        }
    }
    const uint64_t written = dsd_atomic_u64_load_relaxed(&ctx->ring.written);
    dsd_cond_signal(&ctx->ring.cv);
    dsd_mutex_unlock(&ctx->ring.m);
    return written;
}

#ifdef DSD_NEO_TEST_HOOKS
static int s_udp_test_thread_starts_to_fail;

void
udp_input_test_fail_thread_starts(int count) {
    s_udp_test_thread_starts_to_fail = count;
}
#endif

/* Start the receive thread: 0, or the error that kept it from starting. */
static int
udp_input_start_thread(udp_input_ctx* ctx) {
#ifdef DSD_NEO_TEST_HOOKS
    if (s_udp_test_thread_starts_to_fail > 0) {
        s_udp_test_thread_starts_to_fail--;
        return EAGAIN;
    }
#endif
    return dsd_thread_create(&ctx->th, udp_rx_thread, ctx);
}

/**
 * @brief Start UDP input thread and ring.
 *
 * Creates the UDP socket, configures timeouts/buffers, spawns the reader
 * thread, and installs the context into `opts->udp_in_ctx`.
 *
 * @param opts Decoder options receiving backend context and counters.
 * @param bindaddr Address to bind (IPv4/IPv6 string).
 * @param port UDP port number.
 * @param samplerate Expected sample rate (Hz) used for ring sizing.
 * @return 0 on success; negative on error.
 */
int
udp_input_start(dsd_opts* opts, const char* bindaddr, int port, int samplerate) {
    if (!opts) {
        return -1;
    }
    if (opts->udp_in_ctx) {
        return 0; // already started
    }

    struct sockaddr_in addr;
    if (udp_input_bind_address(bindaddr, port, &addr) != 0) {
        return -1;
    }
    dsd_socket_t sockfd = dsd_socket_create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sockfd == DSD_INVALID_SOCKET) {
        DSD_DIAG_FPRINTF(stderr, "Error creating UDP input socket\n");
        return -1;
    }

    // Increase OS receive buffer if possible
    int rcvbuf = 4 * 1024 * 1024;
    (void)dsd_socket_setsockopt(sockfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    /* What the system granted: a backlog mark drains no more than the socket can hold (udp_input_arrived()). */
    int granted = 0;
    int granted_len = (int)sizeof granted;
    const uint64_t rcvbuf_bytes =
        dsd_socket_getsockopt(sockfd, SOL_SOCKET, SO_RCVBUF, &granted, &granted_len) == 0 && granted > 0
            ? (uint64_t)granted
            : (uint64_t)UDP_INPUT_RCVBUF_FALLBACK;

    /* Reads never wait: the receive thread waits for readiness (with a short timeout, so it notices stop requests), and
       a backlog mark takes what the socket holds without waiting (udp_input_arrived()). */
    if (dsd_socket_set_nonblocking(sockfd, 1) != 0) {
        DSD_DIAG_FPRINTF(stderr, "Failed to make the UDP input socket non-blocking\n");
        dsd_socket_close(sockfd);
        return -1;
    }

    if (dsd_socket_bind(sockfd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        DSD_DIAG_FPRINTF(stderr, "Failed to bind UDP %s:%d\n", bindaddr ? bindaddr : "127.0.0.1", port);
        dsd_socket_close(sockfd);
        return -1;
    }

    udp_input_ctx* ctx = (udp_input_ctx*)calloc(1, sizeof(udp_input_ctx));
    if (!ctx) {
        dsd_socket_close(sockfd);
        return -1;
    }
    ctx->sockfd = sockfd;
    ctx->rcvbuf_bytes = rcvbuf_bytes;
    atomic_store(&ctx->running, 1);
    ctx->sample_rate = samplerate;
    /* Counting on from the options' counts, so a restarted input keeps the totals it showed. */
    dsd_atomic_u64_init(&ctx->packets, (uint64_t)opts->udp_in_packets);
    dsd_atomic_u64_init(&ctx->bytes, (uint64_t)opts->udp_in_bytes);
    dsd_atomic_u64_init(&ctx->drops, (uint64_t)opts->udp_in_drops);

    // Ring capacity: ~500ms at samplerate
    size_t cap = (size_t)(samplerate / 2);
    if (cap < 48000) {
        cap = 48000; // minimum
    }
    ring_init(&ctx->ring, cap);
    ctx->rx_buf = (uint8_t*)malloc(UDP_INPUT_DATAGRAM_MAX);
    if (ctx->ring.cap == 0 || !ctx->rx_buf) {
        ring_destroy(&ctx->ring);
        free(ctx->rx_buf);
        dsd_socket_close(sockfd);
        free(ctx);
        return -1;
    }

    opts->udp_in_ctx = ctx;
    opts->udp_in_sockfd = sockfd;
    /* The input the decoder reads from now on: a rigctl retune's drop is measured on its ring. */
    dsd_input_backlog_attach(ctx, udp_input_arrived);
    int rc = udp_input_start_thread(ctx);
    if (rc != 0) {
        /* The input did not start: the input it was to replace (a switch keeps it running) is measured again. */
        dsd_input_backlog_attach_failed(ctx);
        ring_destroy(&ctx->ring);
        free(ctx->rx_buf);
        dsd_socket_close(sockfd);
        free(ctx);
        opts->udp_in_ctx = NULL;
        opts->udp_in_sockfd = DSD_INVALID_SOCKET;
        return -1;
    }
    dsd_opts_reset_pcm_input_state(opts);
    return 0;
}

/**
 * @brief Stop UDP input backend and reclaim resources.
 * @param opts Decoder options containing the UDP context.
 */
void
udp_input_stop(dsd_opts* opts) {
    if (!opts || !opts->udp_in_ctx) {
        return;
    }
    udp_input_ctx* ctx = (udp_input_ctx*)opts->udp_in_ctx;
    dsd_input_backlog_detach(ctx);
    dsd_socket_t sockfd = ctx->sockfd;
    atomic_store(&ctx->running, 0);
    // wake any blocked reader
    ring_signal(&ctx->ring);
    dsd_thread_join(ctx->th);
    /* The receive thread is gone: the last counts it made are final. */
    udp_input_mirror_counters(opts, ctx);
    if (sockfd != DSD_INVALID_SOCKET) {
        dsd_socket_close(sockfd);
        ctx->sockfd = DSD_INVALID_SOCKET;
    }
    ring_destroy(&ctx->ring);
    free(ctx->rx_buf);
    free(ctx);
    opts->udp_in_ctx = NULL;
    opts->udp_in_sockfd = DSD_INVALID_SOCKET;
}

/**
 * @brief Read a single sample from the UDP ring.
 *
 * Blocks (with a short timed wait) until a real sample is available or the
 * decoder is shutting down. This avoids inserting synthetic samples, which
 * skews symbol timing and breaks demod/framesync.
 *
 * @param opts Decoder options containing UDP context.
 * @param out [out] Receives one PCM16 sample.
 * @return 1 on success, 0 on shutdown.
 */
int
udp_input_read_sample(dsd_opts* opts, int16_t* out) {
    // Block until we have a real sample (do not synthesize silence; it breaks symbol timing).
    for (;;) {
        const int got = udp_input_read_sample_wait(opts, out, 100U);
        if (got >= 0) {
            return got;
        }
    }
}

long
udp_input_discard_through(dsd_opts* opts, const dsd_input_cut* cut) {
    if (!opts || !opts->udp_in_ctx || !dsd_input_backlog_cut_applies(cut, opts->udp_in_ctx)) {
        return DSD_INPUT_DISCARD_NOT_APPLICABLE;
    }
    udp_input_ctx* ctx = (udp_input_ctx*)opts->udp_in_ctx;
    dsd_mutex_lock(&ctx->ring.m);
    const size_t used = ring_used(&ctx->ring);
    /* The samples read or dropped so far are those written less those the ring still holds. */
    const uint64_t gone = dsd_atomic_u64_load_relaxed(&ctx->ring.written) - (uint64_t)used;
    if (cut->arrived < gone) {
        dsd_mutex_unlock(&ctx->ring.m);
        return DSD_INPUT_DISCARD_READ_PAST;
    }
    const uint64_t owed = cut->arrived - gone;
    const size_t dropped = owed < (uint64_t)used ? (size_t)owed : used;
    ctx->ring.tail = (ctx->ring.tail + dropped) % ctx->ring.cap;
    dsd_mutex_unlock(&ctx->ring.m);
    return (long)dropped;
}

/**
 * @brief Read one sample from the UDP ring, waiting at most @p timeout_ms for one.
 *
 * One timed wait on an empty ring, so a caller can do something else while the input is silent (the decoder applies
 * queued commands; issue #634). A spurious wakeup can end the wait early, as a timeout.
 *
 * @param opts Decoder options containing UDP context; their packet, byte and drop counts are brought up to date once per
 *             block: when a read empties the ring, every UDP_INPUT_MIRROR_READS samples, or when none arrive in time.
 * @param out [out] Receives one PCM16 sample.
 * @param timeout_ms Longest wait for a sample.
 * @return 1 with a sample, 0 on shutdown or a stopped input, -1 when none arrived in time.
 */
int
udp_input_read_sample_wait(dsd_opts* opts, int16_t* out, unsigned int timeout_ms) {
    if (!opts || !opts->udp_in_ctx || !out) {
        return 0;
    }
    udp_input_ctx* ctx = (udp_input_ctx*)opts->udp_in_ctx;
    if (!atomic_load(&ctx->running)) {
        udp_input_mirror_counters(opts, ctx);
        return 0;
    }
    dsd_mutex_lock(&ctx->ring.m);
    if (ring_used(&ctx->ring) == 0) {
        if (dsd_exitflag_load() || !atomic_load(&ctx->running)) {
            dsd_mutex_unlock(&ctx->ring.m);
            udp_input_mirror_counters(opts, ctx);
            return 0;
        }
        /* A zero-time probe of an empty ring is answered at once; a wait ends at its monotonic deadline. */
        if (timeout_ms > 0U) {
            (void)dsd_cond_timedwait_monotonic(&ctx->ring.cv, &ctx->ring.m,
                                               dsd_realtime_mono_ns() + (uint64_t)timeout_ms * 1000000ULL);
        }
        if (ring_used(&ctx->ring) == 0) {
            const int stopped = dsd_exitflag_load() || !atomic_load(&ctx->running);
            dsd_mutex_unlock(&ctx->ring.m);
            udp_input_mirror_counters(opts, ctx);
            return stopped ? 0 : -1;
        }
    }
    *out = ctx->ring.buf[ctx->ring.tail];
    ctx->ring.tail = (ctx->ring.tail + 1) % ctx->ring.cap;
    const int drained = ctx->ring.head == ctx->ring.tail;
    dsd_mutex_unlock(&ctx->ring.m);
    /* The counts the UI shows, on the decoder's thread, once per block the reader drains rather than per sample, and at
       least every UDP_INPUT_MIRROR_READS samples while a sender keeps the ring filled. */
    if (drained || ++ctx->reads_unmirrored >= UDP_INPUT_MIRROR_READS) {
        ctx->reads_unmirrored = 0U;
        udp_input_mirror_counters(opts, ctx);
    }
    return 1;
}
