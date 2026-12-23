// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_PLATFORM_AUDIO_STREAM_INTERNAL_H
#define DSD_NEO_SRC_PLATFORM_AUDIO_STREAM_INTERNAL_H

#include <dsd-neo/core/safe_api.h> // IWYU pragma: keep -- the input carry's inline helpers copy with DSD_MEMCPY.
#include <dsd-neo/platform/audio_concealment.h>
#include <dsd-neo/platform/threading.h>

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#if defined(DSD_NEO_AUDIO_BACKEND_PULSE) || defined(DSD_NEO_AUDIO_BACKEND_PORTAUDIO)
#include "audio_output_recovery.h"
#endif

#if defined(DSD_NEO_AUDIO_BACKEND_PORTAUDIO)
#include <portaudio.h>
typedef PaStream dsd_audio_backend_handle;
#elif defined(DSD_NEO_AUDIO_BACKEND_AAUDIO)
#include <aaudio/AAudio.h>
typedef AAudioStream dsd_audio_backend_handle;
#elif !defined(DSD_NEO_AUDIO_BACKEND_PULSE)
typedef void dsd_audio_backend_handle;
#endif

/* The frames @p keep_ns of input lasts at @p rate, rounded up and at most @p limit: what an input discard keeps of the
   newest input (dsd_audio_discard_input()). Only @p limit, the frames the discard found held, bounds it (issue #834):
   no fixed time cuts it short. */
static inline uint64_t
audio_input_keep_frames(uint64_t keep_ns, int rate, uint64_t limit) {
    if (rate <= 0 || keep_ns == 0U) {
        return 0U;
    }
    const uint64_t per_s = (uint64_t)rate;
    const uint64_t whole_s = keep_ns / 1000000000ULL;
    if (whole_s >= limit / per_s + 1U) {
        return limit; /* whole_s * rate alone reaches past the limit */
    }
    const uint64_t frames =
        whole_s * per_s
        + ((keep_ns % 1000000000ULL) * per_s + 999999999ULL) / 1000000000ULL; /* no overflow: rate < 2^31 */
    return frames < limit ? frames : limit;
}

/* The frames an input discard keeps (dsd_audio_discard_input()): those captured from the mark @p marked_ns until
   @p now_ns, both on the monotonic clock, rounded up and at most @p limit. @p now_ns is read after the backend counted
   what it holds, so the audio captured while the caller waited before that count is kept too. A mark after @p now_ns
   keeps nothing. */
static inline uint64_t
audio_input_keep_since(uint64_t marked_ns, uint64_t now_ns, int rate, uint64_t limit) {
    return audio_input_keep_frames(now_ns > marked_ns ? now_ns - marked_ns : 0U, rate, limit);
}

/* The frames an input discard kept (dsd_audio_discard_input()), interleaved, which dsd_audio_read() returns before the
   device's, and the next one it returns. PulseAudio keeps the newest frames it read there (it reads all the client
   holds, and only the time since the mark says how much of it came after); PortAudio and AAudio the chunk a device
   overrun made them stop at, since it may hold audio captured after the mark. */
struct audio_input_carry {
    int16_t* frames;
    size_t len;
    size_t pos;
    /* PortAudio: frames the device was last counted holding (Pa_GetStreamReadAvailable()) that no read has taken since,
       so the held read (dsd_audio_read_held()) counts once per run of buffered frames. A blocking read and a discard
       take frames the count included, and clear it. */
    size_t device_counted;
    /* PortAudio: the reads that reported paInputOverflowed since the stream opened, a discard's included
       (dsd_audio_input_loss_count(), issue #947). Written and read by the thread that reads the stream. */
    uint64_t losses;
};

/* The frames the carry still holds. */
static inline size_t
audio_input_carry_left(const struct audio_input_carry* carry) {
    return carry != NULL && carry->pos < carry->len ? carry->len - carry->pos : 0U;
}

/* Up to @p frames of the carry's frames of @p channels, into @p buffer: the frames copied. */
static inline size_t
audio_input_carry_take(struct audio_input_carry* carry, int channels, int16_t* buffer, size_t frames) {
    size_t take = audio_input_carry_left(carry);
    if (take > frames) {
        take = frames;
    }
    if (take > 0U) {
        const size_t ch = (size_t)channels;
        DSD_MEMCPY(buffer, carry->frames + carry->pos * ch, take * ch * sizeof(int16_t));
        carry->pos += take;
    }
    return take;
}

/* Drop up to @p frames of the carry's oldest frames: the frames dropped. */
static inline size_t
audio_input_carry_drop(struct audio_input_carry* carry, size_t frames) {
    size_t drop = audio_input_carry_left(carry);
    if (drop > frames) {
        drop = frames;
    }
    if (carry != NULL) {
        carry->pos += drop;
    }
    return drop;
}

/* The buffer an input discard reads its chunks into, of @p frames frames of @p channels, allocated before it reads
   anything (issue #834): a chunk the discard cannot tell old from new is handed to the carry whole
   (audio_input_carry_adopt()), so nothing is allocated once the device gave the audio up. NULL when memory runs out:
   the discard then reads nothing, and every frame stays in the device. */
static inline int16_t*
audio_input_chunk_reserve(size_t frames, int channels) {
    const size_t samples = frames * (size_t)channels;
    return samples > 0U ? (int16_t*)malloc(samples * sizeof(int16_t)) : NULL;
}

/* The carry becomes @p frames frames held in @p owned (allocated, the carry frees it from then on), whatever it held. */
static inline void
audio_input_carry_adopt(struct audio_input_carry* carry, int16_t* owned, size_t frames) {
    free(carry->frames);
    carry->frames = owned;
    carry->len = owned != NULL ? frames : 0U;
    carry->pos = 0U;
}

/* Free the carry and what it holds. */
static inline void
audio_input_carry_free(struct audio_input_carry* carry) {
    if (carry != NULL) {
        free(carry->frames);
        free(carry);
    }
}

struct dsd_audio_stream {
#if defined(DSD_NEO_AUDIO_BACKEND_PULSE)
    struct pulse_playback* handle;
#else
    dsd_audio_backend_handle* handle;
#endif
    int is_input;
    int route_registered;
    int channels;
    int sample_rate;
    /* Input streams of PulseAudio, PortAudio and AAudio (NULL elsewhere): the frames an input discard kept because
       they may have been captured after its mark (dsd_audio_discard_input()), which dsd_audio_read() returns before
       the device's. Allocated with the stream. In the part every backend's layout shares, so a stream sized without
       the backend's own fields still holds it. */
    struct audio_input_carry* input_carry;
    /* PulseAudio input streams (NULL elsewhere): the record stream (audio_pulse_record.h), which reads what the client
       holds without waiting, since an input discard must never wait for the source. Output streams use `handle` (the
       playback device, audio_pulse_playback.h), inputs this. In the shared part for the same reason as
       `input_carry`. */
    struct pulse_record* record;

    /* Async output pump (playback streams only) */
    int use_async;
    int thread_started;
    dsd_thread_t thread;
    dsd_mutex_t mu;
    dsd_cond_t cv;
    int stop;
    int drain_requested;
    int drain_completed;
    int drain_failed;

    int16_t* ring;
    size_t ring_samples_capacity;
    size_t ring_samples_head;
    size_t ring_samples_tail;
    size_t ring_samples_count;

    int16_t* chunk;
    size_t chunk_frames;
    size_t chunk_samples;
    struct audio_conceal_state conceal;
    int conceal_inited;
    int conceal_has_good;

    uint64_t underruns;
    uint64_t drops;

#if defined(DSD_NEO_AUDIO_BACKEND_PULSE) || defined(DSD_NEO_AUDIO_BACKEND_PORTAUDIO)
    /* Output device recovery (audio_output_recovery.h): a device whose write failed is reopened behind the same
     * stream. `recovery` is read and written under `mu` in async mode and belongs to the writing thread in sync mode;
     * `recovery.down` alone says the device is down. `handle` in async mode: PulseAudio's pump shuts and opens the
     * device in it, and the handle itself lasts as long as the stream; PortAudio's pump only writes it while the
     * device is up, and while it is down the writer's thread, which opened it, closes and reopens it (the pump
     * touches no handle until `recovery.down` clears under `mu`). */
    dsd_audio_output_recovery recovery;
#endif

#if defined(DSD_NEO_AUDIO_BACKEND_PULSE)
    /* After a drain that ran out of time: the samples the device must take before another is waited for. Guarded as
     * `recovery` is. */
    uint64_t undrained_samples;
#endif

#if defined(DSD_NEO_AUDIO_BACKEND_PORTAUDIO)
    /* What the stream was opened with, for a reopen (PulseAudio's handle keeps its own). */
    char device_name[512];
    int has_device_name;
    char app_name[64];
#endif

#ifdef DSD_NEO_AUDIO_BACKEND_AAUDIO
    /* AAudio grants a rate/channel layout that need not match the requested one
     * (an 8 kHz open is refused outright on some devices), so the backend keeps
     * the device format alongside the logical one and converts on the way out. */
    int device_sample_rate;
    int device_channels;
    int needs_convert;
    uint32_t resample_step_q16;  /* source frames advanced per device frame */
    uint32_t resample_phase_q16; /* fractional source position carried between writes */
    int16_t resample_prev[2];    /* last source frame, for interpolation across writes */
    int resample_prev_valid;
    int16_t* convert_buf;
    size_t convert_buf_samples;
    /* Monotonic deadline (ns) before which no further open is attempted, so a
     * wedged or mid-transition audio device is not reopened once per buffer. Zero
     * means "retry on the next call". Wall-clock rather than a frame count: with no
     * device open the write path returns immediately, so a caller that is not
     * rate-limited by a real device would spend a frame-denominated budget in
     * milliseconds. */
    uint64_t reopen_not_before_ns;
    /* Failed device writes since a whole buffer last went through; the first one
     * recovers immediately, repeats back off. */
    int recovery_streak;
    /* Consecutive device writes that timed out with nothing taken. A stall is not
     * a broken device, so it costs the buffer rather than the stream until there
     * have been enough of them to mean the device really has stopped. */
    int write_timeouts;
    /* Successful device reopens, i.e. route changes survived. */
    int reopen_count;
    /* Input: a held read (dsd_audio_read_held()) met a route disconnect and left the old stream's teardown to the next
       recovery (a held read that may recover, or a blocking read), so a probe makes no synchronous device call. */
    int disconnect_owed;
    /* Frames accepted by the device across the stream's whole life; unlike
     * AAudioStream_getFramesWritten this survives a reopen. */
    uint64_t device_frames;
    /* Samples dropped by the device-write path. Kept apart from `drops` because
     * only the single writer (pump thread, or the caller in sync mode) touches
     * it, without holding the ring mutex. */
    uint64_t device_drops;
    /* Playback cushion built once, before the pump first feeds the device: it
     * withholds output until the ring holds this many samples so the device
     * starts with runway. Deliberately never rebuilt after a gap -- on a
     * real-time feed the decoder can only refill it in wall-clock time, during
     * which an already-low device runs dry and one gap becomes a self-sustaining
     * stutter. Past the initial fill the device buffer is the cushion. */
    size_t prime_samples;
    int priming;
    /* Samples handed to the backend by the decoder. Compared against
     * `device_frames` this separates "the decoder produced nothing" from "the
     * backend lost what it was given". */
    uint64_t in_samples;
    /* Subset of `underruns` where the ring held some audio but less than a whole
     * chunk, i.e. a real fragment of speech was padded with concealment rather
     * than the stream simply being idle. This is the one that sounds broken. */
    uint64_t underruns_partial;
    /* Subset of `underruns` synthesized while the decoder was still actively
     * producing, i.e. concealment landed in the middle of a call instead of
     * after it. This is the one that sounds broken; idle-time concealment is
     * just silence and is expected. */
    uint64_t underruns_midspeech;
    /* Consecutive wholly-synthesized chunks, i.e. how long the pump has been
     * padding a device the decoder has stopped feeding. Bounds how far past the
     * end of a transmission concealment is worth writing; see
     * DSD_AAUDIO_CONCEAL_MAX_MS. Reset by any chunk carrying real audio. */
    int conceal_run;
    /* When the decoder last handed over audio, for the check above. */
    uint64_t last_write_ns;
#endif
};

#endif /* DSD_NEO_SRC_PLATFORM_AUDIO_STREAM_INTERNAL_H */
