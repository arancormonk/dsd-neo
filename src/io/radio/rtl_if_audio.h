// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A receiver's IF output on a sound card input (`ifaudio:`, issue #947): the live reader.
 *
 * One reader thread owns the audio input and the real IF converter (<dsd-neo/dsp/real_if.h>). It opens the device at
 * 48 kHz, 16-bit stereo (one mono open when the stereo one fails), exactly the device named or the system default
 * input as it is at the open (dsd_audio_params::exact_device), and polls what the device holds without waiting
 * (dsd_audio_read_held(), recover 0), in waits of RTL_IF_AUDIO_POLL_MS that a stop ends. Each read's lanes are measured
 * for the input level (the channels the IF is read from, as a recording's are), converted to complex baseband at
 * 48 kHz and written through the ingest the raw I/Q stream uses (rtl_iq_ingest): resampled to the DSP input rate and
 * collected into whole blocks for the input ring.
 *
 * A read that fails closes the device, which reopens at once and then after the I/Q stream's backoff
 * (DSD_IQ_NET_BACKOFF_STEP_MS per failed attempt, at most DSD_IQ_NET_BACKOFF_MAX_MS). The device's loss count
 * (dsd_audio_input_loss_count()) is compared after every poll, one that read nothing included: a change drops what that
 * read returned and reopens the device too, since the audio before the count moved may hold a gap anywhere. Before the
 * first sample from a reopened device the partial block, the converter, the level and the resampler start over and
 * the stream's boundary runs (the caller's callback), so the decoder ends what it was assembling there.
 *
 * Stop: a stop never waits on a read. It waits for an open or a close in progress (a host call that cannot be bounded
 * on every backend: PortAudio's run under its own lock; a PulseAudio open bounds only its waits for the server, at 5 s
 * each, not the libpulse calls outside them, dsd_audio_open_input()), and a device that opened as the stop landed is
 * closed before the thread ends. Private to src/io/radio/: the device backend
 * RTL_BACKEND_IF_AUDIO owns one.
 */

#ifndef DSD_NEO_IO_RADIO_RTL_IF_AUDIO_H
#define DSD_NEO_IO_RADIO_RTL_IF_AUDIO_H

#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/real_if_settings.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/platform/audio.h>
#include <stddef.h>
#include <stdint.h>

#include "rtl_net_iq.h"

/* The rate the sound card is opened at (DSD_IF_AUDIO_RATE_HZ). */
#define RTL_IF_AUDIO_RATE_HZ     DSD_IF_AUDIO_RATE_HZ
/* The wait between polls of a device that held nothing, which a stop ends at once. */
#define RTL_IF_AUDIO_POLL_MS     5U
/* Frames one poll reads at most (about 85 ms at 48 kHz). */
#define RTL_IF_AUDIO_READ_FRAMES 4096U

struct rtl_if_audio_config {
    dsd_if_audio_spec spec{};
    dsd_real_if_settings if_settings{};
    /* The rate the demodulator takes (the plan's DSP input rate) and the final DSP rate, as for the I/Q stream. */
    uint32_t dsp_input_rate_hz = 0U;
    uint32_t final_dsp_rate_hz = 0U;
    /* The stream's boundary before the first sample of a reopened device (reason RTL_STREAM_GAP_REASON_NET_RECONNECT),
       on the reader thread with no lock held. */
    rtl_net_iq_boundary_fn on_boundary = nullptr;
    void* boundary_ctx = nullptr;
};

/* Build the converter and buffers, start the reader and wait for its first open: NULL, with the reason logged and
 * reported as an open's failure (dsd_input_failure_report_open()), when the device does not open or the IF settings
 * cannot be converted; a stop or exit that cancels the open reports nothing. An open that succeeds takes back a
 * failure an earlier open reported (dsd_input_failure_open_succeeded()), as an RTL-SDR's or Airspy's does, and never
 * one that is not an open's. The reader holds the open device and reads nothing until rtl_if_audio_start(). */
struct rtl_if_audio* rtl_if_audio_create(const struct rtl_if_audio_config* cfg, struct input_ring_state* ring);

/* Let the reader write to the input ring; 0, or -1 when it cannot (it ended, or started already). */
int rtl_if_audio_start(struct rtl_if_audio* a);

/* Latch the stop and join the reader: no callback runs after it returns, and the device is closed. Idempotent. */
void rtl_if_audio_stop(struct rtl_if_audio* a);

/* Stop, then free. NULL is a no-op. */
void rtl_if_audio_destroy(struct rtl_if_audio* a);

/* 1 while the device is open and a whole block was written since it opened; 0 otherwise. */
int rtl_if_audio_available(const struct rtl_if_audio* a);

/* The spec the input was opened with. */
const dsd_if_audio_spec* rtl_if_audio_spec(const struct rtl_if_audio* a);

/* Complex samples in one block written to the input ring. */
uint32_t rtl_if_audio_block_samples(const struct rtl_if_audio* a);

/* Whether the converter's 48 kHz output is resampled to the DSP input rate, with the resampler's L/M and ratio error. */
int rtl_if_audio_resample_info(const struct rtl_if_audio* a, int* out_l, int* out_m, double* out_ppm);

/* What the reader did, for tests (counts since create). */
struct rtl_if_audio_state {
    uint64_t opens = 0U;          /* opens that succeeded, the first included */
    uint64_t open_failures = 0U;  /* open attempts (stereo, then mono) that all failed */
    uint64_t mono_opens = 0U;     /* opens that fell back to one channel */
    uint64_t read_failures = 0U;  /* reads that failed */
    uint64_t losses = 0U;         /* loss-count changes seen */
    uint64_t reads_dropped = 0U;  /* reads whose frames a loss dropped */
    uint64_t boundaries = 0U;     /* boundaries run */
    uint64_t frames_read = 0U;    /* frames read and converted */
    uint64_t blocks_written = 0U; /* whole blocks written to the input ring */
    uint64_t blocks_dropped = 0U; /* whole blocks a full ring could not take */
    uint64_t converter_resets = 0U;
    uint64_t mono_notices = 0U;    /* one-channel notices said: at the start, and once on each recovery */
    uint64_t level_publishes = 0U; /* input levels published */
    double level_rms_dbfs = 0.0;   /* the last published level's RMS, peak and clipping */
    double level_peak_dbfs = 0.0;
    double level_clip_pct = 0.0;
    int channels = 0;     /* the open device's channels, 0 while none is open */
    int stop_latched = 0; /* 1 once a stop (or the process's exit) has latched */
};

void rtl_if_audio_get_state(const struct rtl_if_audio* a, struct rtl_if_audio_state* out);

/* The device backend RTL_BACKEND_IF_AUDIO (rtl_device.cpp): a fixed source with no tuner, whose tuner setters return
 * DSD_ERR_NOT_SUPPORTED. The device opens here (rtl_if_audio_create()); NULL when it does not. */
struct rtl_device* rtl_device_create_if_audio(const struct rtl_if_audio_config* cfg,
                                              struct input_ring_state* input_ring);

/* The reader of an RTL_BACKEND_IF_AUDIO device, NULL for any other (rtl_device.cpp). */
struct rtl_if_audio* rtl_device_if_audio(const struct rtl_device* dev);

/* The level of @p frames frames of two float lanes at @p raw (any alignment), measured on each lane the IF is read from
 * (@p lane, a dsd_real_if_lane), before they are mixed, as an IF recording's is (rtl_device.cpp; DSD_INPUT_LEVEL_SOURCE_
 * RECEIVER_IF). @p two_channels 0 reads one lane, which a one-channel source repeats in both. @p scratch holds frames
 * floats. 0, or -1 when nothing was measured. */
int rtl_real_if_level(const void* raw, size_t frames, int two_channels, int lane, float* scratch,
                      dsd_input_level_snapshot* out);

/* The platform audio input calls the reader makes; a test replaces them (rtl_if_audio_test_set_ops()). */
struct rtl_if_audio_ops {
    dsd_audio_stream* (*open_input)(const dsd_audio_params* params);
    int (*read_held)(dsd_audio_stream* stream, int16_t* buffer, size_t frames, int recover);
    int (*loss_count)(const dsd_audio_stream* stream, uint64_t* out);
    void (*close)(dsd_audio_stream* stream);
    const char* (*get_error)(void);
    /* The audio backend's start, on the thread that creates the reader, so the thread that ends the session's audio
       (dsd_audio_cleanup()) is the one that started it, never the reader; 0 when it started. NULL for none. */
    int (*init)(void);
    /* The reader thread's audio state for its life (dsd_thread_audio_enter(), dsd_thread_audio_leave()): entered
       before the first open, left after the last close. NULL for none. */
    int (*thread_enter)(void);
    void (*thread_leave)(int entered);
};

#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
/* The calls the next reader created makes (NULL: the platform's). */
void rtl_if_audio_test_set_ops(const struct rtl_if_audio_ops* ops);
/* The reopen backoff's waits, for tests: called on the reader thread with the wait the backoff asks for, in ms, before
   it waits; it returns the wait taken instead (a stop still ends it). Read by the next reader created, as the ops are;
   NULL (the default) takes the wait asked for. Set while no reader is created. */
typedef unsigned (*rtl_if_audio_backoff_fn)(unsigned requested_ms, void* ctx);
void rtl_if_audio_test_set_backoff(rtl_if_audio_backoff_fn fn, void* ctx);
#endif

#endif /* DSD_NEO_IO_RADIO_RTL_IF_AUDIO_H */
