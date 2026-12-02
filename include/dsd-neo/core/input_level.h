// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Advisory input-level health metrics and classification helpers.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_INPUT_LEVEL_H_
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_INPUT_LEVEL_H_

#include <dsd-neo/platform/platform.h>

#include <stddef.h>
#include <stdint.h>

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum DSD_ATTR_PACKED dsd_input_level_status {
    DSD_INPUT_LEVEL_UNKNOWN = 0,
    DSD_INPUT_LEVEL_OK = 1,
    DSD_INPUT_LEVEL_LOW = 2,
    DSD_INPUT_LEVEL_HOT = 3,
    DSD_INPUT_LEVEL_CLIPPING = 4,
} dsd_input_level_status;

typedef enum DSD_ATTR_PACKED dsd_input_level_source {
    DSD_INPUT_LEVEL_SOURCE_UNKNOWN = 0,
    DSD_INPUT_LEVEL_SOURCE_PCM = 1,
    DSD_INPUT_LEVEL_SOURCE_RTL_CU8 = 2,
    DSD_INPUT_LEVEL_SOURCE_RTL_TCP_CU8 = 3,
    DSD_INPUT_LEVEL_SOURCE_SOAPY_CS16 = 4,
    DSD_INPUT_LEVEL_SOURCE_SOAPY_CF32 = 5,
    DSD_INPUT_LEVEL_SOURCE_AIRSPY_CF32 = 6,
    /** Raw I/Q another program sends over the network (`iqtcp:` / `iqudp:`, issue #743): the sender's own samples. */
    DSD_INPUT_LEVEL_SOURCE_NET_IQ = 7,
} dsd_input_level_source;

/**
 * How the receiver's gain was controlled when a level was measured (issue #963): what says whether a HOT or CLIP
 * reading is a warning (dsd_input_level_warns()). The reading itself is classified from its numbers alone.
 */
typedef enum DSD_ATTR_PACKED dsd_input_level_gain_control {
    /** A fixed gain, or not known: the default, and every source that does not say. */
    DSD_INPUT_LEVEL_GAIN_FIXED = 0,
    /** The tuner's automatic gain. */
    DSD_INPUT_LEVEL_GAIN_TUNER_AUTO = 1,
    /** The RTL2832U digital AGC is in effect: it holds the samples near its target whatever the band carries. */
    DSD_INPUT_LEVEL_GAIN_DIGITAL_AGC = 2,
} dsd_input_level_gain_control;

typedef struct dsd_input_level_snapshot {
    dsd_input_level_status status;
    dsd_input_level_source source;
    /* 1 when an I/Q replay's reader measured it from the capture (issue #936): the level was set when the capture was
       recorded. It travels with the level, so a frontend names the recording in its advice for exactly the samples that
       came from one, whatever options snapshot it reads them with. 0 for a live receiver's and every other level. */
    uint8_t replay;
    /* How the gain was controlled when the level was measured (issue #963): an RTL-SDR's reader (USB or rtl_tcp) stamps
       what its controls last left in effect. GAIN_FIXED for a replay and every other source. */
    dsd_input_level_gain_control gain_control;
    /* The decoder's measurement of an audio input carries the input it measured (dsd_opts::pcm_input_generation when
       dsd_input_level_publish() took it), so a frontend that reads options and state from separate publications never
       shows one input's level for the next (issue #936). 0 for the stream's own levels. */
    uint32_t input_generation;
    double rms_dbfs;
    double peak_dbfs;
    double clip_pct;
    uint64_t sample_count;
    /* When the level was measured, on the real-time monotonic clock (dsd_realtime_mono_ms()): what says whether it is
       still the input's (dsd_input_level_is_stale()). The warning cooldown runs on decode time instead. */
    uint64_t updated_ms;
} dsd_input_level_snapshot;

/** @brief Real time after its measurement that a level stops describing the input (dsd_input_level_is_stale()). */
#define DSD_INPUT_LEVEL_STALE_MS 2000U

/**
 * @brief Exact integer moments for unsigned 8-bit interleaved I/Q bytes.
 *
 * CU8 level snapshots intentionally treat every I and Q byte as one sample.
 * Keeping the raw moments in integers lets capture paths collect them while
 * widening or copying data and defer floating-point normalization until a
 * complete source block is ready to publish.
 */
typedef struct dsd_input_level_cu8_moments {
    uint64_t count;
    uint64_t sum;
    uint64_t sum_sq;
    uint64_t clipped;
    uint8_t min_sample;
    uint8_t max_sample;
} dsd_input_level_cu8_moments;

/**
 * @brief Exact integer moments of 16-bit PCM samples, for a reader that measures samples as it reads them one at a time
 * (the EDACS analog call loop, which reads an input at another rate than the one it converts it to).
 *
 * dsd_input_level_pcm16_moments_add() takes each sample; dsd_input_level_metrics_from_pcm16_moments() gives the level
 * dsd_input_level_metrics_from_pcm_i16() gives for the same samples with step 1.
 */
typedef struct dsd_input_level_pcm16_moments {
    uint64_t count;
    int64_t sum;
    uint64_t sum_sq;
    uint64_t clipped;
    uint32_t peak_abs;
} dsd_input_level_pcm16_moments;

/** @brief Take one sample into @p moments: integer adds and compares, no floating point. */
static inline void
dsd_input_level_pcm16_moments_add(dsd_input_level_pcm16_moments* moments, int16_t sample) {
    const int32_t v = (int32_t)sample;
    const uint32_t a = (uint32_t)(v < 0 ? -v : v);
    moments->count++;
    moments->sum += v;
    moments->sum_sq += (uint64_t)((int64_t)v * (int64_t)v);
    if (a > moments->peak_abs) {
        moments->peak_abs = a;
    }
    if (sample <= INT16_MIN || sample >= INT16_MAX) {
        moments->clipped++;
    }
}

typedef enum DSD_ATTR_PACKED dsd_input_level_notify_mask {
    DSD_INPUT_LEVEL_NOTIFY_LOW = 1U << 0U,
    DSD_INPUT_LEVEL_NOTIFY_HOT = 1U << 1U,
    DSD_INPUT_LEVEL_NOTIFY_CLIPPING = 1U << 2U,
    DSD_INPUT_LEVEL_NOTIFY_ALL = DSD_INPUT_LEVEL_NOTIFY_LOW | DSD_INPUT_LEVEL_NOTIFY_HOT
        | DSD_INPUT_LEVEL_NOTIFY_CLIPPING,
    DSD_INPUT_LEVEL_NOTIFY_RF = DSD_INPUT_LEVEL_NOTIFY_HOT | DSD_INPUT_LEVEL_NOTIFY_CLIPPING,
} dsd_input_level_notify_mask;

const char* dsd_input_level_status_label(dsd_input_level_status status);
const char* dsd_input_level_display_label(dsd_input_level_source source);
int dsd_input_level_source_is_rf(dsd_input_level_source source);

void dsd_input_level_classify(dsd_input_level_snapshot* snapshot, double low_warn_db);

/**
 * @brief Whether @p snapshot no longer describes its input at real-time monotonic @p now_ms.
 *
 * Stale when there is no level (NULL, no samples) or it was measured more than DSD_INPUT_LEVEL_STALE_MS before
 * @p now_ms: a receiver that stopped delivering samples (a stalled USB dongle, an rtl_tcp server gone quiet) keeps its
 * last level, and nothing but its age tells it from one that is quiet. A stamp after @p now_ms (a reader whose clock
 * read came before the producer's) is fresh. Frontends show a stale or missing level as "No input"; warnings
 * require a fresh live measurement (dsd_input_level_publish()).
 */
int dsd_input_level_is_stale(const dsd_input_level_snapshot* snapshot, uint64_t now_ms);

int dsd_input_level_metrics_from_pcm_i16(const int16_t* samples, size_t count, size_t step,
                                         dsd_input_level_source source, dsd_input_level_snapshot* out);
int dsd_input_level_metrics_from_pcm_f32_i16_scale(const float* samples, size_t count, size_t step,
                                                   dsd_input_level_source source, dsd_input_level_snapshot* out);
void dsd_input_level_pcm16_moments_reset(dsd_input_level_pcm16_moments* moments);
/** @brief The level of the samples @p moments took (-1 when it took none). */
int dsd_input_level_metrics_from_pcm16_moments(const dsd_input_level_pcm16_moments* moments,
                                               dsd_input_level_source source, dsd_input_level_snapshot* out);
void dsd_input_level_cu8_moments_reset(dsd_input_level_cu8_moments* moments);
int dsd_input_level_cu8_moments_merge(dsd_input_level_cu8_moments* moments, const dsd_input_level_cu8_moments* add);
int dsd_input_level_cu8_moments_accumulate(dsd_input_level_cu8_moments* moments, const uint8_t* samples, size_t count);
int dsd_input_level_cu8_moments_finalize(const dsd_input_level_cu8_moments* moments, dsd_input_level_source source,
                                         dsd_input_level_snapshot* out);
int dsd_input_level_metrics_from_cu8_moments(const dsd_input_level_cu8_moments* moments, dsd_input_level_source source,
                                             dsd_input_level_snapshot* out);
int dsd_input_level_metrics_from_cu8(const uint8_t* samples, size_t count, dsd_input_level_source source,
                                     dsd_input_level_snapshot* out);
/** @brief The largest full scale a CS16 stream is read against: 16-bit samples, and SoapySDR's CS16 convention. */
#define DSD_INPUT_LEVEL_CS16_MAX_FULL_SCALE 32768

/**
 * @brief Level of interleaved CS16 I/Q read against @p full_scale (finite, in [1, DSD_INPUT_LEVEL_CS16_MAX_FULL_SCALE];
 * else -1).
 *
 * Samples scale by 1/@p full_scale, and a sample counts as clipped at or past 0.99 of it, whatever the driver's
 * converter step: the rails and the codes next to them of a 12-bit source (2048: |s| >= 2028), and of 12-bit samples
 * left aligned in 16 bits (32768: +32752 and -32760).
 */
int dsd_input_level_metrics_from_cs16(const int16_t* samples, size_t count, double full_scale,
                                      dsd_input_level_source source, dsd_input_level_snapshot* out);
int dsd_input_level_metrics_from_cf32(const float* samples, size_t count, dsd_input_level_source source,
                                      dsd_input_level_snapshot* out);
/**
 * @brief Whether @p snapshot's HOT or CLIP reading is a warning (issue #963); 0 for any other status and for NULL.
 *
 * HOT warns only under a fixed gain (DSD_INPUT_LEVEL_GAIN_FIXED): under either automatic gain the loop runs the level
 * to its target, and lowering the gain is not something the user can do. CLIP warns unless the RTL2832U digital AGC is
 * in effect (DSD_INPUT_LEVEL_GAIN_DIGITAL_AGC), where the clipped share follows the AGC's target and the signal's crest
 * factor. The status stays as measured; only the warning, its advice and its notification follow this.
 */
int dsd_input_level_warns(const dsd_input_level_snapshot* snapshot);
/**
 * @brief What to do about @p snapshot's level, or NULL for a status that needs nothing (OK, unknown) and for a HOT or
 * CLIP reading that is no warning (dsd_input_level_warns()).
 *
 * The one text the warning (dsd_input_level_format_advisory_for()) and the terminal's level row both show. An I/Q
 * replay (@p replay nonzero) says the level was fixed when the capture was recorded; a raw I/Q stream names the program
 * that sends it; another radio names its RF gain, and an audio input its volume.
 */
const char* dsd_input_level_advice(const dsd_input_level_snapshot* snapshot, int replay);
/** @brief dsd_input_level_format_advisory_for() for a live input (@p replay 0). */
int dsd_input_level_format_advisory(const dsd_input_level_snapshot* snapshot, char* out, size_t out_size);
/**
 * @brief The warning line for @p snapshot: its label, status and reading, then ": " and dsd_input_level_advice(); with
 * no advice (a status that needs none, or a reading that is no warning), the label, status and reading alone.
 */
int dsd_input_level_format_advisory_for(const dsd_input_level_snapshot* snapshot, int replay, char* out,
                                        size_t out_size);
/**
 * @brief Classify @p snapshot into @p state, and print and toast an advisory when @p notify_mask allows its status and,
 * for HOT and CLIP, the reading is a warning (dsd_input_level_warns(): issue #963). `state->input_level` keeps the
 * reading either way.
 *
 * A repeat of a warning waits out `opts->input_warn_cooldown_sec` of decode time, measured from the decode time of the
 * last one (`state->input_level_last_toast_time`), unless the status worsens. The decoder prints it, so a replay
 * prints it at the same capture time in every run. The toast stays up for real time (`state->ui_msg_expire`).
 *
 * A stale live RF level is replaced by a fresh producer measurement when available. Without one it is kept
 * but warns about nothing: it is the last level of a receiver that stopped. An I/Q replay in force
 * (dsd_opts_input_is_iq_replay()) warns as its capture says whatever the real-time age, so a replay that pauses still
 * prints the same warnings in every run.
 */
void dsd_input_level_publish(dsd_opts* opts, dsd_state* state, const dsd_input_level_snapshot* snapshot,
                             unsigned int notify_mask);

/**
 * @brief The PCM level squelch's power from an audio input's @p snapshot (`opts->rtl_pwr`), as
 * dsd_input_level_publish() sets it; nothing for another source or an empty snapshot. A block whose level is not
 * published (it may hold another stream's samples) still sets it, so the squelch judges that block on its own power.
 */
void dsd_input_level_note_power(dsd_opts* opts, const dsd_input_level_snapshot* snapshot);

/**
 * @brief On a radio input (`AUDIO_IN_RTL`), dsd_input_level_publish() the stream's current level, which warns about
 * HOT and CLIP only (DSD_INPUT_LEVEL_NOTIFY_RF); nothing on another input or before the stream measured a block.
 *
 * The one read, classify and publish step for an RF input. The symbol reader runs it every 64 symbols; a decode loop
 * that reads the stream itself and so never runs getSymbol() (the EDACS analog voice call) runs it once per triplet
 * of voice blocks it plays.
 */
void dsd_input_level_publish_radio(dsd_opts* opts, dsd_state* state);

/**
 * @brief Drop the decoder's level reading (`state->input_level`, status and source unknown, no samples) and its
 * warning's cooldown (`state->input_level_last_toast_*`): both describe the input that measured them.
 *
 * An input that replaces another runs it, so the terminal's level row shows no reading until the new input measures a
 * block, never the old input's, and the new input's first warning prints at once.
 */
void dsd_input_level_forget(dsd_state* state);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_INPUT_LEVEL_H_ */
