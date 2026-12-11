// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/input_level.h>

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/number_text.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <math.h>
#include <time.h>

enum {
    DSD_INPUT_LEVEL_TOAST_TTL_SEC = 4,
};

static const double DSD_INPUT_LEVEL_CLIP_PCT = 0.1;
static const double DSD_INPUT_LEVEL_HOT_PEAK_DBFS = -1.0;
static const double DSD_INPUT_LEVEL_SILENCE_FLOOR_DBFS = -120.0;
static const double DSD_INPUT_LEVEL_SILENCE_EPSILON_DB = 0.1;
/* A CS16 sample at or past this fraction of its full scale counts as clipped. */
static const double DSD_INPUT_LEVEL_CS16_CLIP_FRACTION = 0.99;

static double
input_level_pwr_to_db(double mean_power) {
    if (mean_power <= 0.0 || !isfinite(mean_power)) {
        return -120.0;
    }
    double db = 10.0 * log10(mean_power);
    if (db > 0.0) {
        db = 0.0;
    }
    if (db < -120.0) {
        db = -120.0;
    }
    return db;
}

static double
input_level_db_to_pwr(double db) {
    if (db >= 0.0) {
        return 1.0;
    }
    if (db < -200.0 || !isfinite(db)) {
        db = -200.0;
    }
    const double ln10_over_10 = 2.302585092994046 / 10.0;
    double pwr = exp(db * ln10_over_10);
    if (pwr < 0.0) {
        pwr = 0.0;
    }
    return pwr;
}

const char*
dsd_input_level_status_label(dsd_input_level_status status) {
    switch (status) {
        case DSD_INPUT_LEVEL_OK: return "OK";
        case DSD_INPUT_LEVEL_LOW: return "LOW";
        case DSD_INPUT_LEVEL_HOT: return "HOT";
        case DSD_INPUT_LEVEL_CLIPPING: return "CLIP";
        case DSD_INPUT_LEVEL_UNKNOWN:
        default: return "UNKNOWN";
    }
}

int
dsd_input_level_source_is_rf(dsd_input_level_source source) {
    switch (source) {
        case DSD_INPUT_LEVEL_SOURCE_RTL_CU8:
        case DSD_INPUT_LEVEL_SOURCE_RTL_TCP_CU8:
        case DSD_INPUT_LEVEL_SOURCE_SOAPY_CS16:
        case DSD_INPUT_LEVEL_SOURCE_AIRSPY_CF32:
        case DSD_INPUT_LEVEL_SOURCE_SOAPY_CF32:
        case DSD_INPUT_LEVEL_SOURCE_NET_IQ:
        case DSD_INPUT_LEVEL_SOURCE_RECEIVER_IF: return 1;
        case DSD_INPUT_LEVEL_SOURCE_PCM:
        case DSD_INPUT_LEVEL_SOURCE_UNKNOWN:
        default: return 0;
    }
}

const char*
dsd_input_level_display_label(dsd_input_level_source source) {
    return dsd_input_level_source_is_rf(source) ? "RF Level" : "Input Level";
}

static double
input_level_peak_to_dbfs(double peak) {
    if (peak <= 0.0 || !isfinite(peak)) {
        return -120.0;
    }
    double db = 20.0 * log10(peak);
    if (db > 0.0) {
        db = 0.0;
    }
    if (db < -120.0) {
        db = -120.0;
    }
    return db;
}

static double
input_level_safe_abs(double value) {
    if (!isfinite(value)) {
        return 1.0;
    }
    return fabs(value);
}

static void
input_level_fill(dsd_input_level_snapshot* out, dsd_input_level_source source, double mean_power, double peak,
                 uint64_t clipped, uint64_t count) {
    if (!out) {
        return;
    }
    out->status = DSD_INPUT_LEVEL_UNKNOWN;
    out->source = source;
    out->replay = 0U;
    out->digital_agc = 0U;
    out->input_generation = 0U;
    out->rms_dbfs = input_level_pwr_to_db(mean_power);
    out->peak_dbfs = input_level_peak_to_dbfs(peak);
    out->clip_pct = (count > 0U) ? ((double)clipped * 100.0 / (double)count) : 0.0;
    out->sample_count = count;
    out->updated_ms = dsd_realtime_mono_ms();
}

static int
input_level_count_valid(size_t count, size_t step) {
    return count > 0U && step > 0U;
}

void
dsd_input_level_classify(dsd_input_level_snapshot* snapshot, double low_warn_db) {
    if (!snapshot || snapshot->sample_count == 0U || snapshot->source == DSD_INPUT_LEVEL_SOURCE_UNKNOWN) {
        if (snapshot) {
            snapshot->status = DSD_INPUT_LEVEL_UNKNOWN;
        }
        return;
    }
    if (snapshot->clip_pct >= DSD_INPUT_LEVEL_CLIP_PCT) {
        snapshot->status = DSD_INPUT_LEVEL_CLIPPING;
        return;
    }
    if (snapshot->peak_dbfs >= DSD_INPUT_LEVEL_HOT_PEAK_DBFS) {
        snapshot->status = DSD_INPUT_LEVEL_HOT;
        return;
    }
    if (low_warn_db < 0.0 && snapshot->rms_dbfs <= low_warn_db) {
        snapshot->status = DSD_INPUT_LEVEL_LOW;
        return;
    }
    snapshot->status = DSD_INPUT_LEVEL_OK;
}

int
dsd_input_level_is_stale(const dsd_input_level_snapshot* snapshot, uint64_t now_ms) {
    if (!snapshot || snapshot->sample_count == 0U) {
        return 1;
    }
    return now_ms > snapshot->updated_ms && now_ms - snapshot->updated_ms > DSD_INPUT_LEVEL_STALE_MS;
}

int
dsd_input_level_metrics_from_pcm_i16(const int16_t* samples, size_t count, size_t step, dsd_input_level_source source,
                                     dsd_input_level_snapshot* out) {
    if (!out || !samples || !input_level_count_valid(count, step)) {
        return -1;
    }
    double p = 0.0;
    double t = 0.0;
    double peak = 0.0;
    uint64_t clipped = 0U;
    uint64_t used = 0U;
    const double scale = 1.0 / 32768.0;
    for (size_t i = 0U; i < count; i += step) {
        const int16_t sample = samples[i];
        const double s = (double)sample * scale;
        const double a = input_level_safe_abs(s);
        if (a > peak) {
            peak = a;
        }
        if (sample <= INT16_MIN || sample >= INT16_MAX) {
            clipped++;
        }
        t += s;
        p += s * s;
        used++;
    }
    double mean_power = 0.0;
    if (used > 0U) {
        mean_power = p - ((t * t) / (double)used);
        if (mean_power < 0.0) {
            mean_power = 0.0;
        }
        mean_power /= (double)used;
    }
    input_level_fill(out, source, mean_power, peak, clipped, used);
    return 0;
}

int
dsd_input_level_metrics_from_pcm_f32_i16_scale(const float* samples, size_t count, size_t step,
                                               dsd_input_level_source source, dsd_input_level_snapshot* out) {
    if (!out || !samples || !input_level_count_valid(count, step)) {
        return -1;
    }
    double p = 0.0;
    double t = 0.0;
    double peak = 0.0;
    uint64_t clipped = 0U;
    uint64_t used = 0U;
    const double scale = 1.0 / 32768.0;
    for (size_t i = 0U; i < count; i += step) {
        double raw = (double)samples[i];
        if (!isfinite(raw)) {
            raw = (raw < 0.0) ? -32768.0 : 32767.0;
        }
        const double s = raw * scale;
        const double a = input_level_safe_abs(s);
        if (a > peak) {
            peak = a;
        }
        if (raw <= -32768.0 || raw >= 32767.0) {
            clipped++;
        }
        t += s;
        p += s * s;
        used++;
    }
    double mean_power = 0.0;
    if (used > 0U) {
        mean_power = p - ((t * t) / (double)used);
        if (mean_power < 0.0) {
            mean_power = 0.0;
        }
        mean_power /= (double)used;
    }
    input_level_fill(out, source, mean_power, peak, clipped, used);
    return 0;
}

void
dsd_input_level_pcm16_moments_reset(dsd_input_level_pcm16_moments* moments) {
    if (moments) {
        DSD_MEMSET(moments, 0, sizeof(*moments));
    }
}

int
dsd_input_level_metrics_from_pcm16_moments(const dsd_input_level_pcm16_moments* moments, dsd_input_level_source source,
                                           dsd_input_level_snapshot* out) {
    if (!out || !moments || moments->count == 0U || moments->clipped > moments->count || moments->peak_abs > 32768U) {
        return -1;
    }
    const double scale = 1.0 / 32768.0;
    const double count = (double)moments->count;
    const double t = (double)moments->sum * scale;
    const double p = (double)moments->sum_sq * scale * scale;
    double mean_power = p - ((t * t) / count);
    if (mean_power < 0.0) {
        mean_power = 0.0;
    }
    mean_power /= count;
    input_level_fill(out, source, mean_power, (double)moments->peak_abs * scale, moments->clipped, moments->count);
    return 0;
}

static int
input_level_cu8_moments_valid(const dsd_input_level_cu8_moments* moments) {
    if (!moments || moments->count == 0U || moments->clipped > moments->count
        || moments->min_sample > moments->max_sample) {
        return 0;
    }
    if ((moments->count <= UINT64_MAX / 255U && moments->sum > moments->count * 255U)
        || (moments->count <= UINT64_MAX / 65025U && moments->sum_sq > moments->count * 65025U)) {
        return 0;
    }
    return 1;
}

int
dsd_input_level_cu8_moments_merge(dsd_input_level_cu8_moments* moments, const dsd_input_level_cu8_moments* add) {
    if (!moments || !input_level_cu8_moments_valid(add)) {
        return -1;
    }

    dsd_input_level_cu8_moments next = *moments;
    if (next.count == 0U) {
        next = *add;
    } else {
        if (!input_level_cu8_moments_valid(&next) || UINT64_MAX - next.count < add->count
            || UINT64_MAX - next.sum < add->sum || UINT64_MAX - next.sum_sq < add->sum_sq
            || UINT64_MAX - next.clipped < add->clipped) {
            return -1;
        }
        next.count += add->count;
        next.sum += add->sum;
        next.sum_sq += add->sum_sq;
        next.clipped += add->clipped;
        if (add->min_sample < next.min_sample) {
            next.min_sample = add->min_sample;
        }
        if (add->max_sample > next.max_sample) {
            next.max_sample = add->max_sample;
        }
    }
    *moments = next;
    return 0;
}

void
dsd_input_level_cu8_moments_reset(dsd_input_level_cu8_moments* moments) {
    if (!moments) {
        return;
    }
    moments->count = 0U;
    moments->sum = 0U;
    moments->sum_sq = 0U;
    moments->clipped = 0U;
    moments->min_sample = UINT8_MAX;
    moments->max_sample = 0U;
}

int
dsd_input_level_cu8_moments_accumulate(dsd_input_level_cu8_moments* moments, const uint8_t* samples, size_t count) {
    if (!moments || !samples || count == 0U || count > UINT64_MAX / 65025U) {
        return -1;
    }

    dsd_input_level_cu8_moments add;
    dsd_input_level_cu8_moments_reset(&add);
    add.count = (uint64_t)count;
    /* 65536 * 255^2 fits in 32 bits. Bounded integer reductions let baseline CPUs accumulate several samples per
       vector without widening every addition to 64 bits, while the public totals keep their full range. */
    for (size_t offset = 0U; offset < count;) {
        const size_t remaining = count - offset;
        const size_t take = remaining < 65536U ? remaining : 65536U;
        uint32_t sum = 0U, sum_sq = 0U, clipped = 0U;
        uint8_t low = UINT8_MAX, high = 0U;
        for (size_t i = 0U; i < take; i++) {
            const uint8_t sample = samples[offset + i];
            sum += sample;
            sum_sq += (uint32_t)sample * (uint32_t)sample;
            clipped += (sample <= 1U || sample >= 254U) ? 1U : 0U;
            if (sample < low) {
                low = sample;
            }
            if (sample > high) {
                high = sample;
            }
        }
        add.sum += sum;
        add.sum_sq += sum_sq;
        add.clipped += clipped;
        if (low < add.min_sample) {
            add.min_sample = low;
        }
        if (high > add.max_sample) {
            add.max_sample = high;
        }
        offset += take;
    }
    return dsd_input_level_cu8_moments_merge(moments, &add);
}

int
dsd_input_level_cu8_moments_finalize(const dsd_input_level_cu8_moments* moments, dsd_input_level_source source,
                                     dsd_input_level_snapshot* out) {
    if (!out || !input_level_cu8_moments_valid(moments)) {
        return -1;
    }

    const double count = (double)moments->count;
    const double mean = (double)moments->sum / count;
    double variance = (double)moments->sum_sq / count - mean * mean;
    if (variance < 0.0) {
        variance = 0.0;
    }
    const double full_scale = 127.5;
    const double low_peak = full_scale - (double)moments->min_sample;
    const double high_peak = (double)moments->max_sample - full_scale;
    const double peak = ((low_peak > high_peak) ? low_peak : high_peak) / full_scale;
    const double mean_power = variance / (full_scale * full_scale);
    input_level_fill(out, source, mean_power, peak, moments->clipped, moments->count);
    return 0;
}

int
dsd_input_level_metrics_from_cu8_moments(const dsd_input_level_cu8_moments* moments, dsd_input_level_source source,
                                         dsd_input_level_snapshot* out) {
    return dsd_input_level_cu8_moments_finalize(moments, source, out);
}

int
dsd_input_level_metrics_from_cu8(const uint8_t* samples, size_t count, dsd_input_level_source source,
                                 dsd_input_level_snapshot* out) {
    dsd_input_level_cu8_moments moments;
    dsd_input_level_cu8_moments_reset(&moments);
    if (!out || dsd_input_level_cu8_moments_accumulate(&moments, samples, count) != 0) {
        return -1;
    }
    return dsd_input_level_cu8_moments_finalize(&moments, source, out);
}

int
dsd_input_level_metrics_from_cs16(const int16_t* samples, size_t count, double full_scale,
                                  dsd_input_level_source source, dsd_input_level_snapshot* out) {
    if (!out || !samples || count == 0U || !isfinite(full_scale) || full_scale < 1.0
        || full_scale > (double)DSD_INPUT_LEVEL_CS16_MAX_FULL_SCALE) {
        return -1;
    }
    double p = 0.0;
    double t = 0.0;
    double peak = 0.0;
    uint64_t clipped = 0U;
    const double scale = 1.0 / full_scale;
    /* The first code at or past the clip fraction (2028 at 2048, 32441 at 32768): a sample is clear of it while
       -(c - 1) <= s <= c - 1, which is (unsigned)(s + c - 1) <= 2(c - 1), one compare per sample. */
    const uint32_t clip_code = (uint32_t)ceil(full_scale * DSD_INPUT_LEVEL_CS16_CLIP_FRACTION);
    const uint32_t clear_offset = clip_code - 1U;
    const uint32_t clear_span = 2U * clear_offset;
    for (size_t i = 0U; i < count; i++) {
        const int16_t sample = samples[i];
        const double s = (double)sample * scale;
        const double a = input_level_safe_abs(s);
        if (a > peak) {
            peak = a;
        }
        if ((uint32_t)(int32_t)sample + clear_offset > clear_span) {
            clipped++;
        }
        t += s;
        p += s * s;
    }
    double mean_power = p - ((t * t) / (double)count);
    if (mean_power < 0.0) {
        mean_power = 0.0;
    }
    mean_power /= (double)count;
    input_level_fill(out, source, mean_power, peak, clipped, (uint64_t)count);
    return 0;
}

int
dsd_input_level_metrics_from_cf32(const float* samples, size_t count, dsd_input_level_source source,
                                  dsd_input_level_snapshot* out) {
    if (!out || !samples || count == 0U) {
        return -1;
    }
    double p = 0.0;
    double t = 0.0;
    float peak = 0.0f;
    uint64_t clipped = 0U;
    for (size_t i = 0U; i < count; i++) {
        float s = samples[i];
        if (!isfinite(s)) {
            s = (s < 0.0f) ? -1.0f : 1.0f;
        }
        const float a = fabsf(s);
        if (a > peak) {
            peak = a;
        }
        /* 0.98f is the first float at or above 0.98; the comparison and peak need no promotion. Keep the sums
           in double and in sample order, so the published values remain bit-identical. */
        if (a >= 0.98f) {
            clipped++;
        }
        const double value = (double)s;
        t += value;
        p += value * value;
    }
    double mean_power = p - ((t * t) / (double)count);
    if (mean_power < 0.0) {
        mean_power = 0.0;
    }
    mean_power /= (double)count;
    input_level_fill(out, source, mean_power, peak, clipped, (uint64_t)count);
    return 0;
}

static unsigned int
input_level_notify_bit(dsd_input_level_status status) {
    switch (status) {
        case DSD_INPUT_LEVEL_LOW: return DSD_INPUT_LEVEL_NOTIFY_LOW;
        case DSD_INPUT_LEVEL_HOT: return DSD_INPUT_LEVEL_NOTIFY_HOT;
        case DSD_INPUT_LEVEL_CLIPPING: return DSD_INPUT_LEVEL_NOTIFY_CLIPPING;
        case DSD_INPUT_LEVEL_UNKNOWN:
        case DSD_INPUT_LEVEL_OK:
        default: return 0U;
    }
}

static int
input_level_status_notifies(dsd_input_level_status status) {
    return input_level_notify_bit(status) != 0U;
}

static int
input_level_status_severity(dsd_input_level_status status) {
    switch (status) {
        case DSD_INPUT_LEVEL_LOW: return 1;
        case DSD_INPUT_LEVEL_HOT: return 2;
        case DSD_INPUT_LEVEL_CLIPPING: return 3;
        case DSD_INPUT_LEVEL_UNKNOWN:
        case DSD_INPUT_LEVEL_OK:
        default: return 0;
    }
}

static int
input_level_m17_encoder_active(const dsd_opts* opts) {
    return opts && (opts->m17encoder == 1 || opts->m17encoderbrt == 1 || opts->m17encoderpkt == 1);
}

static int
input_level_is_digital_silence(const dsd_input_level_snapshot* snapshot) {
    return snapshot && snapshot->sample_count > 0U
           && snapshot->rms_dbfs <= DSD_INPUT_LEVEL_SILENCE_FLOOR_DBFS + DSD_INPUT_LEVEL_SILENCE_EPSILON_DB
           && snapshot->peak_dbfs <= DSD_INPUT_LEVEL_SILENCE_FLOOR_DBFS + DSD_INPUT_LEVEL_SILENCE_EPSILON_DB;
}

static int
input_level_should_suppress_tcp_pcm_toast(const dsd_opts* opts, const dsd_state* state,
                                          const dsd_input_level_snapshot* snapshot) {
    if (!opts || !state || !snapshot || opts->audio_in_type != AUDIO_IN_TCP
        || snapshot->source != DSD_INPUT_LEVEL_SOURCE_PCM || input_level_m17_encoder_active(opts)
        || !input_level_status_notifies(snapshot->status)) {
        return 0;
    }

    /* state->carrier can lag immediately after sync loss, so digital silence is also an idle signal. */
    return state->carrier == 0 || (snapshot->status == DSD_INPUT_LEVEL_LOW && input_level_is_digital_silence(snapshot));
}

int
dsd_input_level_warns(const dsd_input_level_snapshot* snapshot) {
    if (!snapshot) {
        return 0;
    }
    /* Issue #963: under the RTL2832U digital AGC the samples' level is the AGC's, not the band's: it holds them near
       its target whatever the band carries, so noise alone reaches full scale and a share of it clips. */
    switch (snapshot->status) {
        case DSD_INPUT_LEVEL_HOT:
        case DSD_INPUT_LEVEL_CLIPPING: return snapshot->digital_agc == 0U;
        case DSD_INPUT_LEVEL_UNKNOWN:
        case DSD_INPUT_LEVEL_OK:
        case DSD_INPUT_LEVEL_LOW:
        default: return 0;
    }
}

/* A receiver's IF output (issue #947): its level is the receiver's IF output level, set on the receiver, live or when a
   recording was made. */
static const char*
input_level_receiver_if_advice(int low, int replay) {
    if (replay) {
        return low ? "recorded too quietly; raise IF level next time" : "recorded too strong; lower IF level next time";
    }
    return low ? "raise the receiver's IF output level" : "lower the receiver's IF output level";
}

const char*
dsd_input_level_advice(const dsd_input_level_snapshot* snapshot, int replay) {
    if (!snapshot) {
        return NULL;
    }
    const int low = snapshot->status == DSD_INPUT_LEVEL_LOW;
    /* A HOT or CLIP reading the digital AGC set is no warning: nothing to do about it. */
    if (!low && !dsd_input_level_warns(snapshot)) {
        return NULL;
    }
    /* Short enough that the advisory line keeps to 80 columns (issue #743). */
    if (snapshot->source == DSD_INPUT_LEVEL_SOURCE_RECEIVER_IF) {
        return input_level_receiver_if_advice(low, replay);
    }
    if (replay) {
        /* The capture fixed the level when it was recorded: nothing here can change it (B8). */
        return low ? "recorded too quietly; use more gain next time" : "recorded too strong; use less gain next time";
    }
    if (snapshot->source == DSD_INPUT_LEVEL_SOURCE_NET_IQ) {
        /* The sending program sets the level of the samples it sends. */
        return low ? "raise the gain in the sending program" : "lower the gain in the sending program";
    }
    if (dsd_input_level_source_is_rf(snapshot->source)) {
        return low ? "raise RF gain if signal is present" : "lower RF gain or add filtering/attenuation";
    }
    return low ? "raise source/input volume if signal is present" : "lower source/input volume";
}

int
dsd_input_level_format_advisory(const dsd_input_level_snapshot* snapshot, char* out, size_t out_size) {
    return dsd_input_level_format_advisory_for(snapshot, 0, out, out_size);
}

/* The reading a warning line names for @p snapshot's status, with its leading space; "" for a status that has none. */
static void
input_level_reading_text(const dsd_input_level_snapshot* snapshot, char* out, size_t out_size) {
    char number[32];
    switch (snapshot->status) {
        case DSD_INPUT_LEVEL_LOW:
            (void)dsd_number_text(number, sizeof number, snapshot->rms_dbfs, 0, 1, 0);
            DSD_SNPRINTF(out, out_size, " %s dBFS", number);
            return;
        case DSD_INPUT_LEVEL_HOT:
            (void)dsd_number_text(number, sizeof number, snapshot->peak_dbfs, 0, 1, 0);
            DSD_SNPRINTF(out, out_size, " peak %s dBFS", number);
            return;
        case DSD_INPUT_LEVEL_CLIPPING: DSD_SNPRINTF(out, out_size, " %.1f%%", snapshot->clip_pct); return;
        case DSD_INPUT_LEVEL_UNKNOWN:
        case DSD_INPUT_LEVEL_OK:
        default: out[0] = '\0'; return;
    }
}

int
dsd_input_level_format_advisory_for(const dsd_input_level_snapshot* snapshot, int replay, char* out, size_t out_size) {
    if (!snapshot || !out || out_size == 0U) {
        return -1;
    }
    const char* label = dsd_input_level_display_label(snapshot->source);
    const char* status = dsd_input_level_status_label(snapshot->status);
    char reading[48];
    input_level_reading_text(snapshot, reading, sizeof reading);
    /* A reading with no advice (one the digital AGC set, issue #963) is named without the ": advice" part. */
    const char* advice = dsd_input_level_advice(snapshot, replay);
    DSD_SNPRINTF(out, out_size, "%s %s%s%s%s", label, status, reading, advice ? ": " : "", advice ? advice : "");
    return 0;
}

static int
input_level_should_notify(const dsd_opts* opts, const dsd_state* state, const dsd_input_level_snapshot* snapshot,
                          unsigned int notify_mask, time_t now) {
    if (!state || !snapshot) {
        return 0;
    }
    unsigned int bit = input_level_notify_bit(snapshot->status);
    /* LOW keeps its own rules; a HOT or CLIP reading notifies only when it is a warning (issue #963). */
    if (bit == 0U || (notify_mask & bit) == 0U
        || (snapshot->status != DSD_INPUT_LEVEL_LOW && !dsd_input_level_warns(snapshot))) {
        return 0;
    }
    int cooldown = opts ? opts->input_warn_cooldown_sec : 10;
    if (cooldown <= 0) {
        cooldown = 10;
    }
    if (state->input_level_last_toast_time == 0) {
        return 1;
    }
    const dsd_input_level_status last_status = state->input_level_last_toast_status;
    const dsd_input_level_source last_source = state->input_level_last_toast_source;
    if (!input_level_status_notifies(last_status) || last_source == DSD_INPUT_LEVEL_SOURCE_UNKNOWN) {
        return 1;
    }
    if ((last_status != snapshot->status || last_source != snapshot->source)
        && input_level_status_severity(snapshot->status) > input_level_status_severity(last_status)) {
        return 1;
    }
    return difftime(now, state->input_level_last_toast_time) >= (double)cooldown;
}

/* Whether the published @p next prints its warning at decode time @p decode_now. */
static int
input_level_publish_notifies(const dsd_opts* opts, const dsd_state* state, const dsd_input_level_snapshot* next,
                             unsigned int notify_mask, time_t decode_now) {
    if (input_level_should_suppress_tcp_pcm_toast(opts, state, next)
        || !input_level_should_notify(opts, state, next, notify_mask, decode_now)) {
        return 0;
    }
    /* A live receiver's level that real time has left behind is the last one of a receiver that stopped: no warning
       about it. A replay's levels keep their warnings, which follow the capture: one that pauses (a slow decoder, a
       jittered read) prints the same ones in every run. Read only when a warning would print. */
    return dsd_opts_input_is_iq_replay(opts) || !dsd_input_level_is_stale(next, dsd_realtime_mono_ms());
}

static void
input_level_refresh_live(const dsd_opts* opts, dsd_input_level_snapshot* next) {
    if (!opts || dsd_opts_input_is_iq_replay(opts) || !dsd_input_level_source_is_rf(next->source)) {
        return;
    }
    const uint64_t now_ms = dsd_realtime_mono_ms();
    if (dsd_input_level_is_stale(next, now_ms)) {
        /* Backlogged demodulation does not describe the receiver's current level. */
        dsd_input_level_snapshot live;
        if (dsd_rtl_stream_metrics_hook_input_level(&live) == 0 && dsd_input_level_source_is_rf(live.source)
            && !dsd_input_level_is_stale(&live, now_ms)) {
            *next = live;
        }
    }
}

void
dsd_input_level_note_power(dsd_opts* opts, const dsd_input_level_snapshot* snapshot) {
    if (opts && snapshot && snapshot->source == DSD_INPUT_LEVEL_SOURCE_PCM && snapshot->sample_count > 0U
        && snapshot->rms_dbfs > -200.0) {
        opts->rtl_pwr = input_level_db_to_pwr(snapshot->rms_dbfs);
    }
}

void
dsd_input_level_publish(dsd_opts* opts, dsd_state* state, const dsd_input_level_snapshot* snapshot,
                        unsigned int notify_mask) {
    if (!snapshot) {
        return;
    }

    dsd_input_level_snapshot next = *snapshot;
    input_level_refresh_live(opts, &next);
    double low_warn_db = opts ? opts->input_warn_db : -40.0;
    dsd_input_level_classify(&next, low_warn_db);

    dsd_input_level_note_power(opts, &next);
    if (!state) {
        return;
    }

    /* Whether the warning prints is a decode decision: the decoder prints it, among its own lines, so its cooldown
       runs on decode time, against the decode time of the last warning. A replay then prints it at the same capture
       time in every run, however fast it runs; live, decode time is the system's. The snapshot's `updated_ms` stays
       the real time it was measured at, and the toast stays up for real time (ui_msg_expire below). */
    const time_t decode_now = dsd_decode_time();
    const int notify = input_level_publish_notifies(opts, state, &next, notify_mask, decode_now);
    if (opts && next.source == DSD_INPUT_LEVEL_SOURCE_PCM) {
        next.input_generation = opts->pcm_input_generation;
    }
    state->input_level = next;
    if (!notify) {
        return;
    }

    char msg[sizeof(state->ui_msg)];
    if (dsd_input_level_format_advisory_for(&next, dsd_opts_input_is_iq_replay(opts), msg, sizeof(msg)) != 0) {
        return;
    }
    LOG_WARN("WARNING: %s\n", msg);
    DSD_SNPRINTF(state->ui_msg, sizeof(state->ui_msg), "%s", msg);
    dsd_state_toast_publish(state, dsd_realtime_time() + DSD_INPUT_LEVEL_TOAST_TTL_SEC);
    state->input_level_last_toast_time = decode_now;
    state->input_level_last_toast_status = next.status;
    state->input_level_last_toast_source = next.source;
    if (opts) {
        opts->last_input_warn_time = decode_now;
    }
}

void
dsd_input_level_publish_radio(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || opts->audio_in_type != AUDIO_IN_RTL) {
        return;
    }
    dsd_input_level_snapshot snapshot;
    if (dsd_rtl_stream_metrics_hook_input_level(&snapshot) == 0 && snapshot.sample_count > 0U) {
        dsd_input_level_publish(opts, state, &snapshot, DSD_INPUT_LEVEL_NOTIFY_RF);
    }
}

void
dsd_input_level_forget(dsd_state* state) {
    if (!state) {
        return;
    }
    DSD_MEMSET(&state->input_level, 0, sizeof(state->input_level));
    state->input_level_last_toast_time = 0;
    state->input_level_last_toast_status = DSD_INPUT_LEVEL_UNKNOWN;
    state->input_level_last_toast_source = DSD_INPUT_LEVEL_SOURCE_UNKNOWN;
}
