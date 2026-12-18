// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief RAII orchestrator for RTL-SDR stream lifecycle and control.
 *
 * Manages the global radio backend's start/stop, tuning, reads, and error
 * propagation behind the public context API.
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/io/rtl_stream.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"

extern "C" {
// Backend operations hidden from the installed context API.
int dsd_rtl_stream_open(dsd_opts* opts, const rtl_stream_start_gate* start_gate);
int dsd_rtl_stream_wait_ready(void);
int dsd_rtl_stream_read_ex(float* out, float* voice, uint8_t* flags, size_t count, dsd_opts* opts,
                           const dsd_opts* live_opts, const dsd_state* state, int wants);
uint32_t rtl_stream_output_generation(void);
int dsd_rtl_stream_tune(dsd_opts* opts, uint32_t frequency);
int dsd_rtl_stream_tune_tagged(dsd_opts* opts, uint32_t frequency, uint64_t request_id);
int dsd_rtl_stream_soft_stop(void);
void dsd_rtl_stream_register_requested_ppm_opts(dsd_opts* active_opts, dsd_opts* caller_opts);
void dsd_rtl_stream_unregister_requested_ppm_opts(dsd_opts* active_opts, dsd_opts* caller_opts);
}

namespace {
/**
 * @brief Allocate and duplicate a snapshot of @ref dsd_opts.
 *
 * @param src Source options pointer (may be NULL).
 * @return Newly allocated duplicate or NULL on allocation failure or NULL input.
 */
static dsd_opts*
copy_opts(const dsd_opts* src) {
    if (!src) {
        return nullptr;
    }
    dsd_opts* dst = static_cast<dsd_opts*>(malloc(sizeof(dsd_opts)));
    if (!dst) {
        return nullptr;
    }
    DSD_MEMCPY(dst, src, sizeof(dsd_opts));
    return dst;
}

/**
 * @brief Hand the caller the dongle a local RTL-SDR start opened (dsd_rtl_stream_open() selects it from the spec at
 *        every start): its index (where a serial was found, or 0 on an Android descriptor) and serial, and the spec
 *        when the open rewrote it (an index on a descriptor runs as 0), unless the caller's spec moved on since.
 */
static void
sync_local_rtl_selection(const dsd_opts* opened, dsd_opts* caller, const char* spec_before) {
    if (!dsd_opts_audio_in_dev_is_rtl_spec(opened->audio_in_dev)) {
        return;
    }
    caller->rtl_dev_index = opened->rtl_dev_index;
    DSD_SNPRINTF(caller->rtl_dev_serial, sizeof caller->rtl_dev_serial, "%s", opened->rtl_dev_serial);
    if (strcmp(opened->audio_in_dev, spec_before) != 0 && strcmp(caller->audio_in_dev, spec_before) == 0) {
        DSD_SNPRINTF(caller->audio_in_dev, sizeof caller->audio_in_dev, "%s", opened->audio_in_dev);
    }
}
} // namespace

RtlSdrOrchestrator::RtlSdrOrchestrator(dsd_opts& opts) : opts_(copy_opts(&opts)), caller_opts_(&opts), started_(false) {
    if (opts_) {
        dsd_rtl_stream_register_requested_ppm_opts(opts_, &opts);
    }
}

/**
 * @brief Destructor. Ensures stop() is called and frees internal options.
 */
RtlSdrOrchestrator::~RtlSdrOrchestrator() {
    stop();
    if (opts_) {
        dsd_rtl_stream_unregister_requested_ppm_opts(opts_, caller_opts_);
        // A whole copy of the caller's options: its API keys go with it.
        DSD_SECURE_ZERO(opts_, sizeof(dsd_opts));
        free(opts_);
        opts_ = nullptr;
    }
}

/**
 * @brief Initialize and start the stream threads and device async I/O.
 * @param start_gate The squelch gate this start opens on (NULL: the snapshot's own, run from the first block); this call's alone.
 * @return 0 on success, <0 on error.
 */
int
RtlSdrOrchestrator::start(const struct rtl_stream_start_gate* start_gate) {
    if (started_) {
        return 0;
    }
    if (!opts_) {
        return -1;
    }
    char spec_before[sizeof opts_->audio_in_dev];
    DSD_SNPRINTF(spec_before, sizeof spec_before, "%s", opts_->audio_in_dev);
    int r = dsd_rtl_stream_open(opts_, start_gate);
    if (r < 0) {
        return r;
    }
    if (caller_opts_ && dsd_opts_audio_in_dev_is_airspy_spec(opts_->audio_in_dev)) {
        caller_opts_->airspy_info = opts_->airspy_info;
    }
    if (caller_opts_) {
        sync_local_rtl_selection(opts_, caller_opts_, spec_before);
    }
    started_ = true;
    return 0;
}

/**
 * @brief Wait until the started receiver finished its set-up (issue #1023).
 * @return 0 ready, 1 the exit flag is raised (a stop), <0 the start failed on its reader or nothing started.
 */
int
RtlSdrOrchestrator::wait_ready() const {
    if (!started_) {
        return -1;
    }
    return dsd_rtl_stream_wait_ready();
}

/**
 * @brief Stop threads and cleanup resources. Safe to call multiple times.
 * @return 0 on success.
 */
int
RtlSdrOrchestrator::stop() {
    if (!started_) {
        return 0;
    }
    /*
     * Use the soft-stop path to avoid touching the global exitflag.
     * The ncurses menu restarts/destroys RTL streams as part of reconfiguring
     * device parameters (gain/bandwidth/etc). Calling the hard close would set
     * exitflag=1 and terminate the whole application when merely closing the
     * menu. The soft-stop mirrors cleanup (threads, rings, device) without
     * requesting process exit.
    */
    dsd_rtl_stream_soft_stop();
    started_ = false;
    return 0;
}

/**
 * @brief Tune to a new center frequency in Hz.
 * @param center_freq_hz Frequency in Hz.
 * @return 0 on success, <0 on error.
 */
int
RtlSdrOrchestrator::tune(uint32_t center_freq_hz) {
    if (!started_) {
        return -1;
    }
    if (!opts_) {
        return -2;
    }
    int rc = dsd_rtl_stream_tune(opts_, center_freq_hz);
    if (rc != 0) {
        return rc;
    }
    return 0;
}

int
RtlSdrOrchestrator::tune_tagged(uint32_t center_freq_hz, uint64_t request_id) {
    if (!started_) {
        return -1;
    }
    if (!opts_) {
        return -2;
    }
    if (request_id == 0U) {
        return RTL_STREAM_TUNE_FAILED;
    }
    return dsd_rtl_stream_tune_tagged(opts_, center_freq_hz, request_id);
}

/**
 * @brief Read up to count audio samples.
 * @param out Destination buffer.
 * @param count Max samples to read.
 * @param out_got [out] Number of samples read.
 * @return 0 on success, DSD_RTL_READ_YIELD while a live input with no stream gives way to a queued command, <0 on
 * error (e.g., shutdown).
 */
int
RtlSdrOrchestrator::read(float* out, size_t count, int& out_got) {
    return read(out, nullptr, count, out_got);
}

int
RtlSdrOrchestrator::read(float* out, uint8_t* flags, size_t count, int& out_got) {
    return read(out, flags, count, out_got, 0);
}

int
RtlSdrOrchestrator::read(float* out, uint8_t* flags, size_t count, int& out_got, int wants) {
    return read(out, nullptr, flags, count, out_got, wants);
}

int
RtlSdrOrchestrator::read(float* out, float* voice, uint8_t* flags, size_t count, int& out_got, int wants) {
    if (!started_) {
        return -1;
    }
    /* -1, not -2: that is DSD_RTL_READ_YIELD. */
    if (!opts_) {
        return -1;
    }
    const bool replay_active = opts_->iq_replay_active != 0;
    for (;;) {
        const uint32_t generation_before = rtl_stream_output_generation();
        /* The started copy carries the PPM mirrors; the caller's live options carry the receive mode in force. */
        int got = dsd_rtl_stream_read_ex(out, voice, flags, count, opts_, caller_opts_, nullptr, wants);
        /* A failure, or a live read with no stream (issue #518 D4): DSD_RTL_READ_YIELD, or DSD_RTL_READ_NO_STREAM to a
           reader that asked for it, carried as it is, never taken for the other; so is DSD_RTL_READ_IDLE (issue
           #834). */
        if (got < 0) {
            return got;
        }
        /* Replay RESET/rewind boundaries wait for the submitted demod
         * generation before advancing the timeline. The final pre-boundary
         * output batch is therefore valid even when the replay thread advances
         * the output generation immediately after the read. Retrying that
         * batch can starve forever on a short looping capture. Live retunes do
         * not have this ordering guarantee and must still reject a stale
         * handoff. */
        if (!replay_active && rtl_stream_output_generation() != generation_before) {
            continue;
        }
        out_got = got;
        return 0;
    }
}
