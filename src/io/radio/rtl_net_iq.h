// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The raw I/Q network input's ingest (`iqtcp:` / `iqudp:`, issue #743): the stream side of the socket reader.
 *
 * The socket reader (<dsd-neo/io/iq_net.h>) hands over converted samples and stream events on its own thread. This
 * part runs on that thread too: it publishes the input level of each received block, resamples the stream to the DSP
 * input rate the rate plan settled on, collects the result into whole blocks of dsd_iq_live_block_samples() and writes
 * each whole block to the input ring, dropping a block the ring cannot take whole (a gap mark only). A reconnect or a
 * resume after a stall starts the input over and runs the stream's boundary (the caller's callback); a datagram the
 * locked sender lost starts it over with a gap mark. Private to src/io/radio/: the device backend RTL_BACKEND_NET_IQ
 * owns one.
 */

#ifndef DSD_NEO_IO_RADIO_RTL_NET_IQ_H
#define DSD_NEO_IO_RADIO_RTL_NET_IQ_H

#include <atomic>
#include <dsd-neo/io/iq_net.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <stddef.h>
#include <stdint.h>
#include "dsd-neo/runtime/input_ring.h"

/* What a fixed live stream's reader thread writes through (issue #947): the raw I/Q stream's and the IF audio input's.
 * It resamples samples at the reader's rate to the DSP input rate the rate plan settled on, collects them into whole
 * blocks of dsd_iq_live_block_samples() and writes each whole block to the input ring, dropping a block the ring cannot
 * take whole (a gap mark only; a resampler behind it starts over at the gap). Every call but init and free runs on the
 * one reader thread, so it holds no lock; the counts are atomics a test reads. */
struct rtl_iq_ingest {
    struct input_ring_state* ring = nullptr;
    /* The block: chunk_pairs complex samples at the DSP input rate, filled to fill. */
    uint32_t chunk_pairs = 0U;
    float* chunk = nullptr;
    size_t fill = 0U;
    /* Made at init when the reader's rate is not the DSP input rate; NULL otherwise. */
    struct dsd_iq_resampler* resampler = nullptr;
    float* resampled = nullptr;
    size_t resampled_cap = 0U;
    /* Called after each block is written, or dropped on a full ring (may be NULL). */
    void (*on_written)(void* ctx) = nullptr;
    void (*on_dropped)(void* ctx) = nullptr;
    void* note_ctx = nullptr;
    std::atomic<uint64_t> blocks_written{0U};
    std::atomic<uint64_t> blocks_dropped{0U};
    std::atomic<uint64_t> input_restarts{0U};
    std::atomic<uint64_t> resampler_clears{0U};
    std::atomic<uint64_t> drop_clears{0U};
    std::atomic<uint64_t> resampler_errors{0U};
};

struct rtl_iq_ingest_config {
    struct input_ring_state* ring = nullptr;
    uint32_t source_rate_hz = 0U;    /* the reader's samples per second */
    uint32_t dsp_input_rate_hz = 0U; /* the rate the demodulator takes (the plan's DSP input rate) */
    uint32_t final_dsp_rate_hz = 0U; /* the final DSP rate whose band the resampler protects (0.45 of it) */
    const char* who = "";            /* names the input in the resampler's log ("I/Q stream") */
    const char* source_noun = "";    /* names its samples there ("stream") */
    void (*on_written)(void* ctx) = nullptr;
    void (*on_dropped)(void* ctx) = nullptr;
    void* note_ctx = nullptr;
};

/* Allocate the block and, at differing rates, the resampler. 0, or -1 (rtl_iq_ingest_free() still releases it). */
int rtl_iq_ingest_init(struct rtl_iq_ingest* g, const struct rtl_iq_ingest_config* cfg);
void rtl_iq_ingest_free(struct rtl_iq_ingest* g);
/* Add @p pairs complex samples at the reader's rate. */
void rtl_iq_ingest_push(struct rtl_iq_ingest* g, const float* iq, size_t pairs);
/* The samples after this point do not follow the ones before it: the partial block goes and the resampler starts
   over at the first sample after it. */
void rtl_iq_ingest_restart(struct rtl_iq_ingest* g);
/* Let the partial block go, the resampler's history kept. */
void rtl_iq_ingest_drop_partial(struct rtl_iq_ingest* g);
/* Whether the reader's samples are resampled, with the resampler's L/M and ratio error. 1 when they are. */
int rtl_iq_ingest_resample_info(const struct rtl_iq_ingest* g, int* out_l, int* out_m, double* out_ppm);

/* The stream's discontinuity boundary for a reconnect or a resume (@p reason: RTL_STREAM_GAP_REASON_NET_RECONNECT or
 * _NET_RESUME), run on the reader thread with no lock held, before the first sample after it is written. */
typedef void (*rtl_net_iq_boundary_fn)(const char* reason, void* ctx);

struct rtl_net_iq_config {
    dsd_iq_net_spec spec{};
    /* The rate the demodulator takes (the plan's DSP input rate) and the final DSP rate whose band the resampler
       protects (0.45 of it), as for a resampled replay. */
    uint32_t dsp_input_rate_hz = 0U;
    uint32_t final_dsp_rate_hz = 0U;
    rtl_net_iq_boundary_fn on_boundary = nullptr;
    void* boundary_ctx = nullptr;
};

/* Create the ingest and open the input on the calling thread (TCP connects, UDP binds). Logs why it failed and reports
 * it as an open's failure (dsd_input_failure_report_open()), unless a stop or exit cancelled the open, which reports
 * nothing; NULL then. An open that succeeds takes an earlier open's failure back (dsd_input_failure_open_succeeded()).
 * Allocates every buffer it uses. */
struct rtl_net_iq* rtl_net_iq_create(const struct rtl_net_iq_config* cfg, struct input_ring_state* ring);

/* Start the reader thread; 0, or -1 when it cannot start (or already ran). */
int rtl_net_iq_start(struct rtl_net_iq* n);

/* Stop the reader and join its thread: no callback runs after it returns. Idempotent. */
void rtl_net_iq_stop(struct rtl_net_iq* n);

/* Stop, close and free. NULL is a no-op. */
void rtl_net_iq_destroy(struct rtl_net_iq* n);

/* 1 while the stream delivers: connected (or a sender locked) and a whole block written since it came up or since the
 * last boundary; 0 while connecting, reconnecting, stalled or before the first block (dsd_iq_net_reader_available()). */
int rtl_net_iq_available(const struct rtl_net_iq* n);

/* The spec the input was opened with. */
const dsd_iq_net_spec* rtl_net_iq_spec(const struct rtl_net_iq* n);

/* Complex samples in one block written to the input ring (dsd_iq_live_block_samples() at the DSP input rate). */
uint32_t rtl_net_iq_block_samples(const struct rtl_net_iq* n);

/* Whether the stream is resampled to the DSP input rate, with the resampler's L/M and ratio error. 1 when it is. */
int rtl_net_iq_resample_info(const struct rtl_net_iq* n, int* out_l, int* out_m, double* out_ppm);

/* What the ingest did, for tests (counts since create). */
struct rtl_net_iq_state {
    uint64_t blocks_written = 0U;   /* whole blocks written to the input ring */
    uint64_t blocks_dropped = 0U;   /* whole blocks the full ring could not take (a gap mark each) */
    uint64_t boundaries = 0U;       /* reconnect or resume boundaries run */
    uint64_t known_losses = 0U;     /* locked-sender losses (gap marks) */
    uint64_t input_restarts = 0U;   /* partial blocks discarded with the resampler history cleared */
    uint64_t resampler_clears = 0U; /* ... of those, with a resampler to clear */
    uint64_t drop_clears = 0U;      /* dropped blocks behind a resampler, which started over at their gap mark */
    uint64_t samples_ingested = 0U; /* received samples whose callback returned; the counts above are read after it */
    uint64_t resampler_errors = 0U; /* resampler calls that failed (their slice lost); none with a sound design */
    int local_port = -1;          /* the socket's local port (a UDP spec on port 0 learns its port here), -1 for none */
    dsd_iq_net_counters reader{}; /* the socket reader's own counters */
};

void rtl_net_iq_get_state(const struct rtl_net_iq* n, struct rtl_net_iq_state* out);

/* A device whose samples come from @p cfg's raw I/Q stream (RTL_BACKEND_NET_IQ): a fixed source with no tuner, whose
 * tuner setters return DSD_ERR_NOT_SUPPORTED. The input opens here (rtl_net_iq_create()); NULL when it does not. */
struct rtl_device* rtl_device_create_net_iq(const struct rtl_net_iq_config* cfg, struct input_ring_state* input_ring);

/* The ingest of an RTL_BACKEND_NET_IQ device, NULL for any other (rtl_device.cpp). */
struct rtl_net_iq* rtl_device_net_iq(const struct rtl_device* dev);

/* Design the reader-side resampler an I/Q source needs from @p source_hz to the DSP input rate @p dsp_in_hz (issues
 * #701, #743): an I/Q replay's capture, a stream's samples. Its protected band is 0.45 of @p final_dsp_hz, the demod
 * rate before post_downsample; @p max_in complex samples go through per pass. 0 with *@p out made (NULL at equal
 * rates), or -1 with the reason logged under @p who ("IQ replay") naming the source as @p source_noun ("capture"). */
int rtl_iq_resampler_open(const char* who, const char* source_noun, uint32_t source_hz, uint32_t dsp_in_hz,
                          uint64_t final_dsp_hz, size_t max_in, struct dsd_iq_resampler** out);

#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
/* The clock the next ingest's reader runs stall detection and rate telemetry on (NULL: real time). */
void rtl_net_iq_test_set_clock(dsd_iq_net_clock_fn clock_ms, void* clock_ctx);
/* Called by the ingest with the input ring after it copied a block into its reservation and before it commits it, so a
   test can purge in that window (NULL: none). */
typedef void (*rtl_net_iq_test_commit_fn)(struct input_ring_state* ring, void* arg);
void rtl_net_iq_test_set_before_commit(rtl_net_iq_test_commit_fn fn, void* arg);
#endif

#endif /* DSD_NEO_IO_RADIO_RTL_NET_IQ_H */
