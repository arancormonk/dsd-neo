// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Analog receive tap: sub-audible front end, carrier hangover and tone publication.
 *
 * Issues #522 (CTCSS) and #523 (DCS). The pure core (front end, detectors, carrier) is the
 * first half of this file; the decoder-thread glue that owns DSD_STATE_EXT_DSP_ANALOG_RX,
 * dsd_state::analog_rx and the "Received tone:" log line is the second. See
 * analog_rx_internal.h for the signal path.
 */

#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/dsp/analog_audio.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/dsp/analog_sink.h>
#include <dsd-neo/dsp/firdes.h>
#include <dsd-neo/dsp/pcm_noise_squelch.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/rigctl_query_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include "analog_rx_internal.h"
#include "analog_tone_policy.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "pcm_input_staging.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Front-end design (issue #522): stage 2 keeps 0-DSD_ANALOG_RX_BAND_HZ with a 60 Hz Blackman
   transition, about 28 ms of delay at 2.4 kHz; stage 1 only has to stop what would fold into
   that band. */
static const double k_stage2_transition_hz = 60.0;

/* ------------------------------------------------------------------------------------------
 * Sub-audible front end
 * ---------------------------------------------------------------------------------------- */

void
dsd_analog_subaudible_fe_clear(dsd_analog_subaudible_fe* fe) {
    if (!fe) {
        return;
    }
    DSD_MEMSET(fe->hist1, 0, sizeof(fe->hist1));
    DSD_MEMSET(fe->hist2, 0, sizeof(fe->hist2));
    DSD_MEMSET(fe->wide_delay, 0, sizeof(fe->wide_delay));
    DSD_MEMSET(fe->full_delay, 0, sizeof(fe->full_delay));
    fe->pos1 = 0;
    fe->pos2 = 0;
    fe->wide_delay_pos = 0;
    fe->full_delay_pos = 0;
    fe->full_acc = 0.0;
    fe->phase = 0;
    fe->dc_x1 = 0.0;
    fe->dc_y1 = 0.0;
}

static int
fe_design_stage1(dsd_analog_subaudible_fe* fe) {
    if (fe->decim <= 1) {
        fe->n1 = 0;
        return 1;
    }
    /* Anything within DSD_ANALOG_RX_BAND_HZ of a multiple of the output rate folds into the
       band, so the stop band has to start by out_rate - DSD_ANALOG_RX_BAND_HZ while the pass
       band only reaches DSD_ANALOG_RX_BAND_HZ. firdes sizes a Blackman design from the
       requested transition assuming its full attenuation is reached there, but the window only
       gets there over about 1.65 times that width; asking for 0.6 of the gap puts the real
       -74 dB edge inside it. */
    const double transition = 0.6 * (fe->out_rate_hz - (2.0 * DSD_ANALOG_RX_BAND_HZ));
    fe->n1 = dsd_firdes_low_pass(1.0, (double)fe->in_rate_hz, fe->out_rate_hz / 2.0, transition, DSD_WIN_BLACKMAN,
                                 fe->taps1, DSD_ANALOG_RX_STAGE1_MAX_TAPS);
    return fe->n1 > 0;
}

int
dsd_analog_subaudible_fe_configure(dsd_analog_subaudible_fe* fe, int rate_hz) {
    if (!fe) {
        return 0;
    }
    DSD_MEMSET(fe, 0, sizeof(*fe));
    fe->in_rate_hz = rate_hz;
    if (rate_hz < DSD_ANALOG_RX_MIN_RATE_HZ || rate_hz > DSD_ANALOG_RX_MAX_RATE_HZ) {
        return 0;
    }
    fe->decim = rate_hz / DSD_ANALOG_RX_TARGET_RATE_HZ;
    fe->out_rate_hz = (double)rate_hz / (double)fe->decim;
    if (!fe_design_stage1(fe)) {
        return 0;
    }
    fe->n2 = dsd_firdes_low_pass(1.0, fe->out_rate_hz, DSD_ANALOG_RX_BAND_HZ, k_stage2_transition_hz, DSD_WIN_BLACKMAN,
                                 fe->taps2, DSD_ANALOG_RX_STAGE2_MAX_TAPS);
    if (fe->n2 <= 0) {
        return 0;
    }
    /* Stage 2 is linear phase, so its delay is exactly (n2 - 1) / 2 decimated samples. */
    fe->wide_delay_len = (fe->n2 - 1) / 2;
    /* The full stream also has stage 1's delay to make up: (n1 - 1) / 2 input samples, less
       the (decim - 1) / 2 by which the span an output averages already lags its newest sample. */
    int full_len = fe->wide_delay_len;
    if (fe->decim > 1) {
        full_len += (int)lround((double)(fe->n1 - fe->decim) / (2.0 * (double)fe->decim));
    }
    const int full_cap = (int)(sizeof(fe->full_delay) / sizeof(fe->full_delay[0]));
    if (full_len > full_cap) {
        full_len = full_cap;
    }
    fe->full_delay_len = full_len > 0 ? full_len : 0;
    fe->dc_alpha = exp(-2.0 * M_PI * DSD_ANALOG_RX_DC_CORNER_HZ / fe->out_rate_hz);
    dsd_analog_subaudible_fe_clear(fe);
    fe->active = 1;
    return 1;
}

/* Push into a doubled delay line and return the start of the newest n samples, oldest first.
   The Blackman designs are symmetric, so tap order against that run does not matter. */
static const float*
fe_push(float* hist, int n, int* pos, float x) {
    hist[*pos] = x;
    hist[*pos + n] = x;
    *pos = (*pos + 1) % n;
    return hist + *pos;
}

static float
fe_dot(const float* taps, const float* x, int n) {
    float acc = 0.0f;
    for (int k = 0; k < n; k++) {
        acc += taps[k] * x[k];
    }
    return acc;
}

/* Stage 1 at the input rate, evaluated only when a decimated output is due. */
static int
fe_stage1(dsd_analog_subaudible_fe* fe, float x, float* y) {
    if (fe->decim <= 1) {
        *y = x;
        return 1;
    }
    const float* run = fe_push(fe->hist1, fe->n1, &fe->pos1, x);
    if (++fe->phase < fe->decim) {
        return 0;
    }
    fe->phase = 0;
    *y = fe_dot(fe->taps1, run, fe->n1);
    return 1;
}

/* The value pushed @p len outputs ago on a delay line of that length (the value itself when
   the line is empty). */
static float
fe_delay(float* line, int len, int* pos, float x) {
    if (len <= 0) {
        return x;
    }
    const float delayed = line[*pos];
    line[*pos] = x;
    *pos = (*pos + 1) % len;
    return delayed;
}

int
dsd_analog_subaudible_fe_process(dsd_analog_subaudible_fe* fe, const float* in, int count, float* band, float* wide,
                                 float* full, int out_cap) {
    if (!fe || !fe->active || !in || !band || count <= 0) {
        return 0;
    }
    const double span = (fe->decim > 1) ? (double)fe->decim : 1.0;
    int produced = 0;
    for (int i = 0; i < count && produced < out_cap; i++) {
        fe->full_acc += (double)in[i] * (double)in[i];
        float y1 = 0.0f;
        if (!fe_stage1(fe, in[i], &y1)) {
            continue;
        }
        const float full_now = (float)(fe->full_acc / span);
        fe->full_acc = 0.0;
        const float* run = fe_push(fe->hist2, fe->n2, &fe->pos2, y1);
        const double y2 = (double)fe_dot(fe->taps2, run, fe->n2);
        const double y = y2 - fe->dc_x1 + (fe->dc_alpha * fe->dc_y1);
        fe->dc_x1 = y2;
        fe->dc_y1 = y;
        const float delayed_wide = fe_delay(fe->wide_delay, fe->wide_delay_len, &fe->wide_delay_pos, y1);
        const float delayed_full = fe_delay(fe->full_delay, fe->full_delay_len, &fe->full_delay_pos, full_now);
        if (wide) {
            wide[produced] = delayed_wide;
        }
        if (full) {
            full[produced] = delayed_full;
        }
        band[produced++] = (float)y;
    }
    return produced;
}

/* ------------------------------------------------------------------------------------------
 * Core: front end + detectors + carrier hangover
 * ---------------------------------------------------------------------------------------- */

/* The detectors the core runs, in the order their reports are merged. A detector is its ops
   and the core member holding its working state. A DCS lock outranks a CTCSS one: it needs a
   code's 23-bit word read twice in a row, far stronger evidence than a tone's correlation, so a
   CTCSS lock beside it is a voice's talk-off on a coded channel, or the code's own waveform read
   as a tone in noise before the code locked, and never hides the code. */
typedef struct {
    const dsd_analog_rx_detector_ops* ops;
    size_t ctx_offset;
} analog_rx_detector_slot;

static const analog_rx_detector_slot k_detectors[] = {
    {&dsd_analog_dcs_ops, offsetof(dsd_analog_rx_core, dcs)},
    {&dsd_analog_ctcss_ops, offsetof(dsd_analog_rx_core, ctcss)},
};

enum { ANALOG_RX_DETECTOR_COUNT = (int)(sizeof(k_detectors) / sizeof(k_detectors[0])) };

static void*
core_detector(dsd_analog_rx_core* core, int i) {
    return (char*)core + k_detectors[i].ctx_offset;
}

static const void*
core_detector_const(const dsd_analog_rx_core* core, int i) {
    return (const char*)core + k_detectors[i].ctx_offset;
}

void
dsd_analog_rx_core_init(dsd_analog_rx_core* core) {
    if (!core) {
        return;
    }
    DSD_MEMSET(core, 0, sizeof(*core));
}

void
dsd_analog_rx_core_reset(dsd_analog_rx_core* core) {
    if (!core) {
        return;
    }
    dsd_analog_subaudible_fe_clear(&core->fe);
    for (int i = 0; i < ANALOG_RX_DETECTOR_COUNT; i++) {
        k_detectors[i].ops->reset(core_detector(core, i));
    }
    core->carrier_open = 0;
    core->closed_samples = 0;
    core->lock_key = 0;
    core->resets++;
}

static void
core_configure(dsd_analog_rx_core* core, int rate_hz) {
    if (dsd_analog_subaudible_fe_configure(&core->fe, rate_hz)) {
        for (int i = 0; i < ANALOG_RX_DETECTOR_COUNT; i++) {
            k_detectors[i].ops->configure(core_detector(core, i), core->fe.out_rate_hz);
        }
    }
    core->carrier_open = 0;
    core->closed_samples = 0;
    core->lock_key = 0;
    core->resets++;
}

static double
core_mean_square(const float* block, int count) {
    double acc = 0.0;
    for (int i = 0; i < count; i++) {
        acc += (double)block[i] * (double)block[i];
    }
    return acc / (double)count;
}

static void
core_feed(dsd_analog_rx_core* core, const float* block, int count, int freeze) {
    /* Size each slice so its decimated output always fits the scratch buffer. */
    const int slice = (DSD_ANALOG_RX_SCRATCH - 1) * core->fe.decim;
    for (int start = 0; start < count; start += slice) {
        const int n = (count - start < slice) ? count - start : slice;
        const int produced = dsd_analog_subaudible_fe_process(
            &core->fe, block + start, n, core->scratch, core->scratch_wide, core->scratch_full, DSD_ANALOG_RX_SCRATCH);
        for (int i = 0; i < ANALOG_RX_DETECTOR_COUNT; i++) {
            k_detectors[i].ops->process(core_detector(core, i), core->scratch, core->scratch_wide, core->scratch_full,
                                        produced, freeze);
        }
    }
}

/* Carrier bookkeeping for one block; returns 1 when the block should reach the detectors. */
static int
core_update_carrier(dsd_analog_rx_core* core, int carrier_now, int count) {
    if (carrier_now) {
        core->closed_samples = 0;
        core->carrier_open = 1;
        return 1;
    }
    if (!core->carrier_open) {
        return 0;
    }
    core->closed_samples += count;
    const int64_t hangover = ((int64_t)core->fe.in_rate_hz * DSD_ANALOG_CARRIER_HANGOVER_MS) / 1000;
    if (core->closed_samples >= hangover) {
        dsd_analog_rx_core_reset(core);
        core->carrier_end_reset = core->resets;
        return 0;
    }
    return 1;
}

/* The carrier over one block, the front end first designed for @p rate_hz when that moved. Returns -1 when there is no
   rate to time the hangover by, else whether the block should reach the detectors (core_update_carrier()); @p
   out_carrier_now says whether the block itself read open. */
static int
core_track_carrier(dsd_analog_rx_core* core, const float* block, int count, int rate_hz, int squelch_open,
                   int* out_carrier_now) {
    *out_carrier_now = 0;
    core->carrier_now = 0;
    if (rate_hz != core->fe.in_rate_hz) {
        core_configure(core, rate_hz);
    }
    if (core->fe.in_rate_hz <= 0) {
        return -1;
    }
    /* The carrier is kept at every rate, one the front end cannot use included: the scanners hold an analog row on it
       (issue #526), whether or not the detectors can hear anything below the voice band there. */
    /* The floor stands against the level the monitor's filter gives: a de-emphasis changed on the running stream leaves
       the samples scaled (issue #1183), and silence scaled up is no carrier. */
    const double scale = core->level_scale > 0.0 ? core->level_scale : 1.0;
    *out_carrier_now =
        squelch_open == DSD_ANALOG_RX_SQUELCH_CARRIER
        || (squelch_open && core_mean_square(block, count) > DSD_ANALOG_RX_FLOOR_MEAN_SQUARE * scale * scale);
    core->carrier_now = *out_carrier_now;
    return core_update_carrier(core, *out_carrier_now, count);
}

/* Defined with the publication, which merges the reports the same way. */
static void core_merge_reports(const dsd_analog_rx_core* core, dsd_analog_rx_report* out);

/* One number for a lock, shared by the lock epoch and the "Received tone:" log key: a CTCSS tone's tenths of a hertz
   (1..9999), or ANALOG_RX_LOCK_DCS plus a DCS code, doubled, plus its polarity; ANALOG_RX_LOCK_NONE for any other
   kind. */
enum { ANALOG_RX_LOCK_NONE = 0, ANALOG_RX_LOCK_DCS = 10000 };

static int
analog_rx_lock_key(int kind, int ctcss_tenths_hz, int dcs_code, int dcs_inverted) {
    if (kind == DSD_ANALOG_TONE_KIND_DCS) {
        return ANALOG_RX_LOCK_DCS + (dcs_code * 2) + (dcs_inverted ? 1 : 0);
    }
    return kind == DSD_ANALOG_TONE_KIND_CTCSS ? ctcss_tenths_hz : ANALOG_RX_LOCK_NONE;
}

/* The lock the merged verdict names, as the publication would report it now (analog_rx_lock_key()), or
   ANALOG_RX_LOCK_NONE with no carrier, nothing locked, or a front end that hears nothing. */
static int
core_lock_key(const dsd_analog_rx_core* core) {
    if (!core->fe.active || !core->carrier_open) {
        return ANALOG_RX_LOCK_NONE;
    }
    dsd_analog_rx_report report;
    core_merge_reports(core, &report);
    if (report.state != DSD_ANALOG_TONE_STATE_LOCKED) {
        return ANALOG_RX_LOCK_NONE;
    }
    return analog_rx_lock_key(report.kind, report.ctcss_tenths_hz, report.dcs_code, report.dcs_inverted);
}

/* After each block the detectors heard: a lock the block before did not leave published starts a new lock epoch
   (issue #802), so a reader that polls the publication can tell one unbroken lock from a tone that was lost, or
   replaced, and came back between two of its reads. A reset clears the lock it compares against. */
static void
core_note_lock(dsd_analog_rx_core* core) {
    const int key = core_lock_key(core);
    if (key != ANALOG_RX_LOCK_NONE && key != core->lock_key) {
        core->lock_epoch++;
    }
    core->lock_key = key;
}

int
dsd_analog_rx_core_process(dsd_analog_rx_core* core, const float* block, int count, int rate_hz, int squelch_open) {
    if (!core || !block || count <= 0) {
        return 0;
    }
    int carrier_now = 0;
    const int feed = core_track_carrier(core, block, count, rate_hz, squelch_open, &carrier_now);
    if (feed < 0 || !core->fe.active) {
        return 0;
    }
    if (feed) {
        /* Inside the hangover the detectors keep time but may not change their verdict on
           these samples alone. */
        core_feed(core, block, count, !carrier_now);
        core_note_lock(core);
    }
    return 1;
}

void
dsd_analog_rx_core_track_carrier(dsd_analog_rx_core* core, const float* block, int count, int rate_hz,
                                 int squelch_open) {
    if (!core || !block || count <= 0) {
        return;
    }
    int carrier_now = 0;
    (void)core_track_carrier(core, block, count, rate_hz, squelch_open, &carrier_now);
}

/* One verdict from every detector's: the first locked detector in table order names the code
   or tone (a code outranks a tone, see k_detectors); otherwise the carrier is still being
   evaluated while any detector is, and carries no tone once every detector has said so. A
   candidate (only the DCS detector reports one) counts only while nothing is locked -- or only an
   off-value CTCSS tone (issue #643), on which the tone policy waits for its window to end, and
   which a code still being read must then be able to extend as it would with nothing locked. The
   DCS detector reports before the CTCSS one, so its candidate is known by then. */
static void
core_merge_reports(const dsd_analog_rx_core* core, dsd_analog_rx_report* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    out->state = DSD_ANALOG_TONE_STATE_NONE;
    out->kind = DSD_ANALOG_TONE_KIND_NONE;
    for (int i = 0; i < ANALOG_RX_DETECTOR_COUNT; i++) {
        dsd_analog_rx_report report;
        k_detectors[i].ops->report(core_detector_const(core, i), &report);
        if (report.state == DSD_ANALOG_TONE_STATE_LOCKED) {
            const int pending_code = report.off_value && out->candidate;
            *out = report;
            out->candidate = pending_code;
            return;
        }
        if (report.state == DSD_ANALOG_TONE_STATE_ACQUIRING) {
            out->state = DSD_ANALOG_TONE_STATE_ACQUIRING;
        }
        if (report.candidate) {
            out->candidate = 1;
        }
    }
}

void
dsd_analog_rx_core_publish(const dsd_analog_rx_core* core, dsd_analog_rx_publication* out) {
    if (!out) {
        return;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    out->tone_state = DSD_ANALOG_TONE_STATE_INACTIVE;
    out->gate = DSD_ANALOG_TONE_GATE_OFF;
    if (!core) {
        return;
    }
    out->generation = core->resets;
    out->lock_epoch = core->lock_epoch;
    out->carrier_open = core->carrier_open;
    if (!core->fe.active) {
        /* Designed for a rate the front end cannot use: detection is on but hears nothing,
           though the carrier is still kept. An unconfigured core (no block yet) is still
           INACTIVE. */
        if (core->fe.in_rate_hz != 0) {
            out->tone_state = DSD_ANALOG_TONE_STATE_UNAVAILABLE;
        }
        return;
    }
    if (!core->carrier_open) {
        out->tone_state = DSD_ANALOG_TONE_STATE_IDLE;
        return;
    }
    dsd_analog_rx_report report;
    core_merge_reports(core, &report);
    out->tone_state = report.state;
    out->tone_kind = report.kind;
    out->ctcss_tenths_hz = report.ctcss_tenths_hz;
    out->ctcss_off_value = report.kind == DSD_ANALOG_TONE_KIND_CTCSS ? report.off_value : 0;
    out->dcs_code = report.dcs_code;
    out->dcs_inverted = report.dcs_inverted;
    out->dcs_candidate = report.candidate;
}

/* ------------------------------------------------------------------------------------------
 * Decoder-thread glue
 * ---------------------------------------------------------------------------------------- */

/* Log key for "Received tone:" lines: nothing logged yet this reception, "none", or the lock's key
   (analog_rx_lock_key()), which is never ANALOG_RX_LOG_NONE. */
enum { ANALOG_RX_LOG_UNSET = -1, ANALOG_RX_LOG_NONE = ANALOG_RX_LOCK_NONE };

/* Room for either label. */
enum { ANALOG_RX_LABEL_SIZE = 24 };

_Static_assert((int)ANALOG_RX_LABEL_SIZE >= (int)DSD_CTCSS_LABEL_SIZE, "a CTCSS label fits");
_Static_assert((int)ANALOG_RX_LABEL_SIZE >= (int)DSD_DCS_LABEL_SIZE, "a DCS label fits");

/* Every boundary the tap resets at when it moves: the trunk-tuning generation, and on RTL input the stream generation
   and the analog receive profile the stream published (kind, width, channel filter on; all 0 on other inputs and while
   the stream runs no analog monitor). On other inputs, the passband the rigctl peer runs (issue #628): a width-only
   change there, a scan row's width edited live, is the peer's analog profile changing, which neither generation moves
   for. A passband the client cannot read just now (DSD_RIGCTL_PASSBAND_BUSY) leaves the last one read standing, and is
   never noted; one it no longer knows (DSD_RIGCTL_PASSBAND_UNKNOWN: a request's reply lost) is a change, as is one read
   where none was known (the peer's width first set). A new kind of boundary is added here and in
   analog_rx_generations_read() only. */
typedef struct {
    uint32_t rtl_generation;
    uint64_t tune_generation;
    int rtl_profile_kind;
    int rtl_profile_width_hz;
    int rtl_profile_lpf_on;
    int32_t peer_passband_hz;
} analog_rx_generations;

typedef struct {
    dsd_analog_rx_core core;
    /** The boundaries as the tap saw them at its last read. */
    analog_rx_generations noted;
    int log_key;              /**< ANALOG_RX_LOG_*, or the logged tone or code (see analog_rx_lock_key()) */
    uint32_t log_generation;  /**< the publication generation log_key belongs to */
    int unusable_rate_logged; /**< the unusable rate reported for the current stretch of such input; 0 = none */
    /** Input that may pause: the monotonic ms past which the next read arrives after a pause
        (published as dsd_analog_rx_publication::stale_after_ms); 0 = no read to measure from. */
    uint64_t stale_after_ms;
    /** Whether the input may pause (analog_rx_input_may_pause()), asked of the input type and the radio source the
        stream last started on (dsd_state::carrier_source_key) noted beside it, and asked again only when either moves:
        every stream start rewrites the source, a config apply that moves a replay onto a live radio included, so a
        read pays two compares for it. pause_input_type -1: not asked yet. */
    int input_may_pause;
    int pause_input_type;
    uint64_t pause_source_key;
    /** Samples of the monitor block the symbol path is assembling that the tap has read, or
        set aside at a reset or when detection started. */
    unsigned int block_taken;
    /** The input rate at the tap's last read, which the samples it has not read yet arrived
        at; 0 once a reset has set the rest of the monitor block aside, when nothing unread is
        left. */
    int read_rate_hz;
    /** 1 from a boundary until a read shows the input ran dry (analog_rx_backlog_skipped()). */
    int backlog_armed;
    int backlog_span_open;           /**< 1 once a read since the boundary started a measured span */
    uint64_t backlog_span_start_ms;  /**< monotonic ms at which the span being measured started */
    uint64_t backlog_span_us;        /**< input read in that span, in sample time */
    uint64_t backlog_span_played_ms; /**< of that span, the time the decoder spent playing monitor audio */
    uint64_t backlog_span_waited_ns; /**< of that span, the time the decoder spent inside the input read */
    uint64_t backlog_skipped_us;     /**< input skipped since the boundary, in sample time */
    int playback_open;               /**< 1 between dsd_analog_rx_playback_begin() and _end() */
    uint64_t playback_started_ms;    /**< monotonic ms at dsd_analog_rx_playback_begin() */
    int input_wait_open;             /**< 1 between dsd_analog_rx_input_wait_begin() and _end() */
    uint64_t input_wait_started_ns;  /**< monotonic ns at dsd_analog_rx_input_wait_begin() */
    /** 1 when the monitor block being assembled began before a retune, profile change or reset (issue #526). */
    int block_straddled;
    /** 1 while the tap runs the detectors (the FM monitor, dsd_analog_tone_detection_active()); 0 while it keeps only
        the carrier and the boundaries (the AM monitor, issue #524), when it publishes no tone. */
    int detecting;
    /** The configured tone policy's verdict on the reception (issue #527), run after every read the detectors take. */
    dsd_analog_tone_policy policy;
    /** The publication generation the policy's reception belongs to: a reset ends it. */
    uint32_t policy_generation;
    /** The verdict the "Tone filter:" log line last reported this reception; gate OFF for none. */
    dsd_analog_tone_policy policy_logged;
    /** Published as dsd_analog_rx_publication::gate_rejected_ended: the last reception ended rejected. */
    int rejected_ended;
    /** Every boundary the tap crossed (a reset, a generation move, a pause, a rate move, an FM/AM switch): the PCM
        noise squelch starts its windows over when it moves. */
    uint32_t boundaries;
    /** The boundary count at the last read the tap judged (neither dropped at a boundary nor skipped as backlog), and
        whether there was one: dsd_analog_rx_carrier_observed_now(). */
    uint32_t observed_boundaries;
    int observed;
    /** The PCM noise squelch (issue #628): whether it took the previous monitor sample, the boundary count and rates it
        last ran at, the rigctl passband it keys its reference on, whether the backlog skip holds it, and the state
        it last logged a notice for. */
    dsd_pcm_noise_squelch pcm_sq;
    int pcm_sq_running;
    uint32_t pcm_sq_boundaries;
    int pcm_sq_rate_hz;
    int pcm_sq_native_hz;
    int32_t pcm_sq_passband_hz;
    int pcm_sq_held;
    int pcm_sq_logged_state;
    int pcm_sq_logged_native_hz;
    /** The monitor block being assembled, as the NFM call takes it (issue #668): the first sample from which the tone
        gate in force has stayed OFF or ALLOWED, ANALOG_RX_NOT_ELIGIBLE while it does not pass, and whether a read
        starting there or later found the carrier itself (not only its hangover). block_carrier: whether any read of
        the block found the carrier itself, whatever the tone gate (issue #834: activity to a scan quiet check). */
    unsigned int block_eligible_from;
    int block_qualified;
    int block_carrier;
    /** Whether the per-sample squelch's gate was open at the last read's last sample (issue #668), a read the tap
        dropped or skipped included: a read that starts open after a read that ended closed opens the gate at its first
        sample. Closed at every reset (analog_rx_forget()). */
    int read_ended_open;
} analog_rx_session;

/* No sample of the monitor block is eligible: the tone gate in force does not pass (issue #668). */
#define ANALOG_RX_NOT_ELIGIBLE (~0U)

#ifdef DSD_NEO_TEST_HOOKS
static uint64_t (*g_analog_rx_test_clock)(void) = NULL;
static int (*g_analog_rx_test_gate)(int published) = NULL;

/* Test-hook entry point (declared in analog_rx_internal.h): replace the clock the stream-pause
   check and the backlog skip read, and with them dsd_analog_rx_clock_s() and dsd_analog_rx_stale_now();
   NULL restores the monotonic clock. */
void
dsd_analog_rx_test_set_clock(uint64_t (*now_ms)(void)) {
    g_analog_rx_test_clock = now_ms;
}

/* Test-hook entry point (declared in analog_rx_internal.h): replace each published verdict. */
void
dsd_analog_rx_test_set_gate(int (*gate)(int published)) {
    g_analog_rx_test_gate = gate;
}
#endif

static uint64_t
analog_rx_now_ms(void) {
#ifdef DSD_NEO_TEST_HOOKS
    if (g_analog_rx_test_clock) {
        return g_analog_rx_test_clock();
    }
#endif
    return dsd_realtime_mono_ms();
}

double
dsd_analog_rx_clock_s(void) {
#ifdef DSD_NEO_TEST_HOOKS
    if (g_analog_rx_test_clock) {
        return (double)g_analog_rx_test_clock() / 1000.0;
    }
#endif
    return dsd_realtime_mono_s();
}

int
dsd_analog_rx_stale_now(const dsd_state* state) {
    if (!state) {
        return 0;
    }
    const uint64_t stale_after_ms = state->analog_rx.stale_after_ms;
    return stale_after_ms != 0U && analog_rx_now_ms() > stale_after_ms;
}

/* The same clock in ns, for the input waits the backlog skip adds up: each is a single sample read, far below a ms. */
static uint64_t
analog_rx_now_ns(void) {
#ifdef DSD_NEO_TEST_HOOKS
    if (g_analog_rx_test_clock) {
        return g_analog_rx_test_clock() * 1000000U;
    }
#endif
    return dsd_realtime_mono_ns();
}

static analog_rx_session*
analog_rx_session_get(const dsd_state* state) {
    return DSD_STATE_EXT_GET_AS(analog_rx_session, state, DSD_STATE_EXT_DSP_ANALOG_RX);
}

/* The boundaries as they stand now. */
static void
analog_rx_generations_read(const dsd_opts* opts, analog_rx_generations* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    const int rtl = (opts && opts->audio_in_type == AUDIO_IN_RTL) ? 1 : 0;
    out->rtl_generation = rtl ? dsd_rtl_stream_metrics_hook_stream_generation() : 0U;
    out->tune_generation = dsd_trunk_tuning_generation();
    if (rtl) {
        (void)dsd_rtl_stream_metrics_hook_analog_profile(&out->rtl_profile_kind, &out->rtl_profile_width_hz,
                                                         &out->rtl_profile_lpf_on);
    }
    out->peer_passband_hz = rtl ? 0 : dsd_rigctl_query_hook_get_passband_hz(opts);
}

/* Whether the passband read @p now leaves the one @p noted standing: the same, or not read just now. */
static int
analog_rx_passband_holds(int32_t now, int32_t noted) {
    return now == noted || now == DSD_RIGCTL_PASSBAND_BUSY;
}

/* Whether the boundaries read @p now are still the ones @p noted. */
static int
analog_rx_generations_equal(const analog_rx_generations* now, const analog_rx_generations* noted) {
    return now->rtl_generation == noted->rtl_generation && now->tune_generation == noted->tune_generation
           && now->rtl_profile_kind == noted->rtl_profile_kind
           && now->rtl_profile_width_hz == noted->rtl_profile_width_hz
           && now->rtl_profile_lpf_on == noted->rtl_profile_lpf_on
           && analog_rx_passband_holds(now->peer_passband_hz, noted->peer_passband_hz);
}

static void
analog_rx_note_generations(const dsd_opts* opts, analog_rx_session* session) {
    analog_rx_generations_read(opts, &session->noted);
    if (session->noted.peer_passband_hz == DSD_RIGCTL_PASSBAND_BUSY) {
        /* Nothing read before it to stand: not known until it is read. */
        session->noted.peer_passband_hz = DSD_RIGCTL_PASSBAND_UNKNOWN;
    }
}

static int
analog_rx_rate_hz(const dsd_opts* opts) {
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        const unsigned int rtl_rate = dsd_rtl_stream_metrics_hook_output_rate_hz();
        if (rtl_rate > 0U) {
            return (int)rtl_rate;
        }
    }
    const int rate = dsd_opts_current_input_timing_rate(opts);
    return rate > 0 ? rate : 48000;
}

/* DSD_ANALOG_RX_TAP_READ_MS of input at @p rate_hz, rounded up as the symbol path sizes an RTL
   block; at least one sample. */
static unsigned int
analog_rx_read_samples(int rate_hz) {
    if (rate_hz <= 0) {
        return 1U;
    }
    const uint64_t samples = (((uint64_t)rate_hz * DSD_ANALOG_RX_TAP_READ_MS) + 999U) / 1000U;
    return samples > 0U ? (unsigned int)samples : 1U;
}

/* The monitor block starts under the tone gate in force now (issue #668): wholly eligible when it passes, else nothing
   is until a read publishes a verdict that does. No read has found the carrier in it yet. */
static void
analog_rx_block_eligibility_begin(const dsd_opts* opts, const dsd_state* state, analog_rx_session* session) {
    session->block_eligible_from =
        dsd_analog_tone_gate_passes(dsd_analog_tone_gate_in_force(opts, state)) ? 0U : ANALOG_RX_NOT_ELIGIBLE;
    session->block_qualified = 0;
    session->block_carrier = 0;
}

/* Whether the gate opens inside the read [@p start, @p end) of @p flags: a closed sample, or the last read's end
   (@p was_open 0), followed by an open one. */
static int
analog_rx_read_opens_gate(const dsd_opts* opts, const dsd_state* state, int was_open, const uint8_t* flags,
                          unsigned int start, unsigned int end) {
    for (unsigned int i = start; i < end; i++) {
        const int open = dsd_squelch_gate_open(opts, state, flags[i]);
        if (open && !was_open) {
            return 1;
        }
        was_open = open;
    }
    return 0;
}

/* Whether the read [@p start, @p end) found the carrier itself (B1, issue #668), noting where its gate ended. Under a
   per-sample squelch (@p flags) the read must end open or open the gate inside it. The squelch keeps its own 20 ms
   grid, which a monitor block need not share (44.1 kHz input, or 48 kHz audio input, whose noise squelch starts with
   the stream's second sample), so a read can carry an already open gate a few samples to its close: that is the
   carrier going, which leaves its hangover, not a carrier found. A carrier that opens inside the read counts, however
   soon the squelch closes again. The gate noted is the squelch's own at the read's last sample, a read the tap dropped
   at a boundary (retune, stream pause, rate move) or skipped as backlog included, so a drop never makes a closed gate
   of one the squelch kept open; where the squelch starts over on such a path its next flags are closed anyway. A tap
   that stopped running has forgotten the reception (analog_rx_forget()), and its gate stays closed. A read without
   per-sample flags has only its own decision (@p carrier_now). */
static int
analog_rx_read_found_carrier(const dsd_opts* opts, const dsd_state* state, analog_rx_session* session,
                             const uint8_t* flags, unsigned int start, unsigned int end, int carrier_now) {
    if (!flags || !dsd_squelch_dynamic_in_force(opts, state)) {
        session->read_ended_open = carrier_now;
        return carrier_now;
    }
    if (!dsd_analog_monitor_tap_active(opts)) {
        session->read_ended_open = 0;
        return 0;
    }
    const int was_open = session->read_ended_open;
    const int ends_open = dsd_squelch_gate_open(opts, state, flags[end - 1U]);
    session->read_ended_open = ends_open;
    return carrier_now && (ends_open || analog_rx_read_opens_gate(opts, state, was_open, flags, start, end));
}

/* A read of the monitor block from sample @p start to @p end has published its verdict (issue #668), which describes
   the read's samples: a verdict that does not pass makes nothing of the block eligible yet, and the first one that
   passes after it makes the block eligible from the read's start. A read that found the carrier itself
   (analog_rx_read_found_carrier(), @p flags NULL for none) while the block is eligible qualifies it; under any
   verdict it marks the block's carrier found (issue #834). */
static void
analog_rx_block_note_read(const dsd_opts* opts, const dsd_state* state, analog_rx_session* session, unsigned int start,
                          unsigned int end, const uint8_t* flags, int carrier_now) {
    const int found = analog_rx_read_found_carrier(opts, state, session, flags, start, end, carrier_now);
    session->block_carrier |= found;
    if (!dsd_analog_tone_gate_passes(dsd_analog_tone_gate_in_force(opts, state))) {
        session->block_eligible_from = ANALOG_RX_NOT_ELIGIBLE;
        session->block_qualified = 0;
        return;
    }
    if (session->block_eligible_from == ANALOG_RX_NOT_ELIGIBLE) {
        session->block_eligible_from = start;
        session->block_qualified = 0;
    }
    if (found) {
        session->block_qualified = 1;
    }
}

static analog_rx_session*
analog_rx_session_create(const dsd_opts* opts, dsd_state* state) {
    analog_rx_session* session = (analog_rx_session*)calloc(1, sizeof(*session));
    if (!session) {
        return NULL;
    }
    dsd_analog_rx_core_init(&session->core);
    /* Continue the published generation and lock epoch rather than restarting them, so a reader
       comparing either never sees one repeat. */
    session->core.resets = state->analog_rx.generation;
    session->core.lock_epoch = state->analog_rx.lock_epoch;
    session->log_key = ANALOG_RX_LOG_UNSET;
    session->log_generation = session->core.resets;
    session->read_rate_hz = analog_rx_rate_hz(opts);
    session->pause_input_type = -1;
    session->detecting = dsd_analog_tone_detection_active(opts);
    dsd_analog_tone_policy_init(&session->policy);
    dsd_analog_tone_policy_init(&session->policy_logged);
    session->policy_generation = session->core.resets;
    analog_rx_note_generations(opts, session);
    analog_rx_block_eligibility_begin(opts, state, session);
    if (dsd_state_ext_set(state, DSD_STATE_EXT_DSP_ANALOG_RX, session, free) != 0) {
        free(session);
        return NULL;
    }
    return session;
}

/* The log key of what @p pub reports, @p current while it is still being evaluated, or
   ANALOG_RX_LOG_UNSET when it reports no verdict (no carrier, or no detection at this rate). */
static int
analog_rx_log_key(const dsd_analog_rx_publication* pub, int current) {
    switch (pub->tone_state) {
        case DSD_ANALOG_TONE_STATE_LOCKED:
            if (pub->tone_kind == DSD_ANALOG_TONE_KIND_DCS || pub->tone_kind == DSD_ANALOG_TONE_KIND_CTCSS) {
                return analog_rx_lock_key(pub->tone_kind, pub->ctcss_tenths_hz, pub->dcs_code, pub->dcs_inverted);
            }
            return current;
        case DSD_ANALOG_TONE_STATE_NONE: return ANALOG_RX_LOG_NONE;
        case DSD_ANALOG_TONE_STATE_ACQUIRING: return current;
        default: return ANALOG_RX_LOG_UNSET;
    }
}

static void
analog_rx_log_change(analog_rx_session* session, const dsd_analog_rx_publication* pub) {
    if (pub->generation != session->log_generation) {
        /* Every reset moves the generation on -- a retune, a stream pause, the carrier
           hangover, a new input rate -- and starts a new reception, which reports its tone
           afresh, even the same tone. */
        session->log_generation = pub->generation;
        session->log_key = ANALOG_RX_LOG_UNSET;
    }
    const int key = analog_rx_log_key(pub, session->log_key);
    if (key == ANALOG_RX_LOG_UNSET || key == session->log_key) {
        return;
    }
    session->log_key = key;
    if (key == ANALOG_RX_LOG_NONE) {
        LOG_INFO("Received tone: none\n");
        return;
    }
    char label[ANALOG_RX_LABEL_SIZE];
    const int written = (key >= ANALOG_RX_LOCK_DCS)
                            ? dsd_dcs_format_label(pub->dcs_code, pub->dcs_inverted, label, sizeof(label))
                            : dsd_ctcss_format_label(key, label, sizeof(label));
    if (written > 0) {
        LOG_INFO("Received tone: %s\n", label);
    }
}

/* A verdict the policy has reached: ALLOWED or REJECTED. */
static int
analog_rx_policy_decided(int gate) {
    return gate == DSD_ANALOG_TONE_GATE_ALLOWED || gate == DSD_ANALOG_TONE_GATE_REJECTED;
}

/* The same verdict on the same value. */
static int
analog_rx_policy_same_verdict(const dsd_analog_tone_policy* a, const dsd_analog_tone_policy* b) {
    return a->gate == b->gate && a->no_tone == b->no_tone && a->value_kind == b->value_kind
           && a->value_ctcss == b->value_ctcss && a->value_dcs_code == b->value_dcs_code
           && a->value_dcs_inverted == b->value_dcs_inverted;
}

/* The "Tone filter:" line for the verdict the session's policy holds (issue #527): once per change of verdict or of the
   value that decided it, each reception and each policy afresh. A reception's opening check is not logged, only a check
   that follows a verdict of the same policy (an allowed tone that was lost). */
static void
analog_rx_policy_log(analog_rx_session* session) {
    const dsd_analog_tone_policy* now = &session->policy;
    dsd_analog_tone_policy* logged = &session->policy_logged;
    const int withdrawn = now->gate == DSD_ANALOG_TONE_GATE_PENDING && analog_rx_policy_decided(logged->gate);
    if ((!analog_rx_policy_decided(now->gate) && !withdrawn) || analog_rx_policy_same_verdict(now, logged)) {
        return;
    }
    *logged = *now;
    if (withdrawn) {
        LOG_INFO("Tone filter: pending (tone lost)\n");
        return;
    }
    char label[ANALOG_RX_LABEL_SIZE] = "no tone";
    if (now->value_kind == DSD_ANALOG_TONE_KIND_DCS) {
        (void)dsd_dcs_format_label(now->value_dcs_code, now->value_dcs_inverted, label, sizeof(label));
    } else if (now->value_kind == DSD_ANALOG_TONE_KIND_CTCSS) {
        (void)dsd_ctcss_format_label(now->value_ctcss, label, sizeof(label));
    }
    LOG_INFO("Tone filter: %s (%s)\n", now->gate == DSD_ANALOG_TONE_GATE_ALLOWED ? "allowed" : "rejected", label);
}

/* Run the configured tone policy (issue #527) over what the tap just published: @p samples of input at @p rate_hz,
   0 for a read the tap passed over. A reset (the generation moved) ends the reception the policy was judging. The AM
   monitor carries no tones, so no policy runs there. */
static void
analog_rx_policy_publish(const dsd_opts* opts, dsd_state* state, analog_rx_session* session, unsigned int samples,
                         int rate_hz) {
    const int changed =
        session->detecting
            ? dsd_analog_tone_policy_configure(&session->policy, opts->analog_tone_filter, &opts->analog_tone_set)
            : dsd_analog_tone_policy_configure(&session->policy, DSD_TONE_FILTER_OFF, NULL);
    const uint32_t generation = state->analog_rx.generation;
    if (session->policy_generation != generation) {
        /* A rejected reception its carrier ended -- the one reset since the policy last ran was the hangover's, or a
           pause's -- stays rejected for the scanners until the next carrier; any other reset forgets it. */
        session->rejected_ended = generation == session->policy_generation + 1U
                                  && generation == session->core.carrier_end_reset
                                  && session->policy.gate == DSD_ANALOG_TONE_GATE_REJECTED;
        session->policy_generation = generation;
        dsd_analog_tone_policy_reset(&session->policy);
        dsd_analog_tone_policy_init(&session->policy_logged);
    } else if (changed) {
        /* Another policy judges the reception afresh (a config load, a scan row's own coming on air): what the old one
           decided is no verdict of this one, so its check is not reported as a tone lost. */
        dsd_analog_tone_policy_init(&session->policy_logged);
    }
    if (changed || state->analog_rx.carrier_open) {
        session->rejected_ended = 0;
    }
    state->analog_rx.gate = dsd_analog_tone_policy_step(&session->policy, &state->analog_rx, samples, rate_hz);
#ifdef DSD_NEO_TEST_HOOKS
    if (g_analog_rx_test_gate) {
        state->analog_rx.gate = g_analog_rx_test_gate(state->analog_rx.gate);
    }
#endif
    state->analog_rx.gate_no_tone = session->policy.no_tone;
    state->analog_rx.gate_rejected_ended = session->rejected_ended;
    analog_rx_policy_log(session);
}

/* Publish where the core stands, with the boundaries the session has crossed: the core's publish clears the
   publication first, so every publish carries them again (issue #756). */
static void
analog_rx_publish_core(const analog_rx_session* session, dsd_state* state) {
    dsd_analog_rx_core_publish(&session->core, &state->analog_rx);
    state->analog_rx.boundaries = session->boundaries;
}

/* Publish where the core stands after a read of @p samples at @p rate_hz (0 for a read the tap passed over), and the
   tone policy's verdict on it. */
static void
analog_rx_publish(const dsd_opts* opts, dsd_state* state, analog_rx_session* session, unsigned int samples,
                  int rate_hz) {
    analog_rx_publish_core(session, state);
    state->analog_rx.stale_after_ms = session->stale_after_ms;
    if (!session->detecting) {
        /* The AM monitor (issue #524): the carrier and the generation only. No tone, and no word on whether the rate
           suits detection, which does not run there. */
        state->analog_rx.tone_state = DSD_ANALOG_TONE_STATE_INACTIVE;
        state->analog_rx.tone_kind = DSD_ANALOG_TONE_KIND_NONE;
        state->analog_rx.ctcss_tenths_hz = 0;
        state->analog_rx.ctcss_off_value = 0;
        state->analog_rx.dcs_code = 0;
        state->analog_rx.dcs_inverted = 0;
        state->analog_rx.dcs_candidate = 0;
        analog_rx_policy_publish(opts, state, session, samples, rate_hz);
        return;
    }
    analog_rx_log_change(session, &state->analog_rx);
    analog_rx_policy_publish(opts, state, session, samples, rate_hz);
}

/*
 * Inputs whose samples can stop arriving while the decoder waits for them. Files and Pulse
 * deliver continuously, and a closed squelch arrives as zeroed blocks, which the sample-time
 * hangover counts. But stdin, UDP and TCP producers may squelch by sending nothing (rtl_fm
 * without `-E pad`, a sender that stops), and a live radio stream stops when its source does
 * (an rtl_tcp server that went away, whose client then retries without end; a stalled device):
 * then no block arrives to count. IQ replay is a file, so a replay reads the same however
 * slowly it is read.
 */
static int
analog_rx_input_may_pause(const dsd_opts* opts) {
    switch (opts->audio_in_type) {
        case AUDIO_IN_STDIN:
        case AUDIO_IN_UDP:
        case AUDIO_IN_TCP: return 1;
        case AUDIO_IN_RTL: return !dsd_opts_input_is_iq_replay(opts);
        default: return 0;
    }
}

/* analog_rx_input_may_pause() as @p session last noted it, asked again when the input type or the stream's source has
   moved since. */
static int
analog_rx_input_may_pause_noted(const dsd_opts* opts, const dsd_state* state, analog_rx_session* session) {
    if ((int)opts->audio_in_type != session->pause_input_type
        || state->carrier_source_key != session->pause_source_key) {
        session->input_may_pause = analog_rx_input_may_pause(opts);
        session->pause_input_type = (int)opts->audio_in_type;
        session->pause_source_key = state->carrier_source_key;
    }
    return session->input_may_pause;
}

/*
 * On an input that may pause, each read sets a deadline: its arrival plus its own duration and
 * the hangover, and at least DSD_ANALOG_STREAM_PAUSE_MIN_MS. A read arriving past the previous
 * deadline follows a pause as long as a dropped carrier, and returns 1. The frontends read the
 * same deadline, so the row stops claiming a carrier while the input is quiet.
 */
static int
analog_rx_input_paused(const dsd_opts* opts, const dsd_state* state, analog_rx_session* session, unsigned int count,
                       int rate_hz) {
    if (!analog_rx_input_may_pause_noted(opts, state, session) || rate_hz <= 0) {
        session->stale_after_ms = 0;
        return 0;
    }
    const uint64_t now = analog_rx_now_ms();
    const int paused = session->stale_after_ms != 0U && now > session->stale_after_ms;
    uint64_t allowed = (((uint64_t)count * 1000U) / (uint64_t)rate_hz) + (uint64_t)DSD_ANALOG_CARRIER_HANGOVER_MS;
    if (allowed < (uint64_t)DSD_ANALOG_STREAM_PAUSE_MIN_MS) {
        allowed = (uint64_t)DSD_ANALOG_STREAM_PAUSE_MIN_MS;
    }
    session->stale_after_ms = now + allowed;
    return paused;
}

/*
 * Live inputs that can queue audio before the decoder reads it: the UDP ring, the TCP socket,
 * the Pulse record buffer and the stdin pipe. What they hold at a boundary arrived before it --
 * a rigctl retune holds the decoder while the old channel keeps arriving -- and the part of the
 * monitor block a reset sets aside is only what the symbol path had already taken. An
 * RTL-family stream clears its own output at a retune and moves its generation, and a file
 * queues no other channel.
 */
static int
analog_rx_input_queues(const dsd_opts* opts) {
    switch (opts->audio_in_type) {
        case AUDIO_IN_PULSE:
        case AUDIO_IN_STDIN:
        case AUDIO_IN_UDP:
        case AUDIO_IN_TCP: return 1;
        default: return 0;
    }
}

/* Skip what the input had queued at the boundary just crossed. */
static void
analog_rx_arm_backlog_skip(analog_rx_session* session) {
    session->backlog_armed = 1;
    session->backlog_span_open = 0;
    session->backlog_span_start_ms = 0U;
    session->backlog_span_us = 0U;
    session->backlog_span_played_ms = 0U;
    session->backlog_span_waited_ns = 0U;
    session->backlog_skipped_us = 0U;
    /* A read under way at the boundary -- a TCP reconnect, or the switch to Pulse at the end of a WAV file, resets
       inside it -- waited before the boundary. */
    session->input_wait_open = 0;
}

/* Start measuring a new span of the backlog skip at @p now_ms. */
static void
analog_rx_backlog_span_start(analog_rx_session* session, uint64_t now_ms) {
    session->backlog_span_open = 1;
    session->backlog_span_start_ms = now_ms;
    session->backlog_span_us = 0U;
    session->backlog_span_played_ms = 0U;
    session->backlog_span_waited_ns = 0U;
}

/* Of a span's input, the share (1/N) the decoder must have waited for inside the input read before the input counts
   as dry (analog_rx_backlog_skipped()). */
enum { ANALOG_RX_BACKLOG_DRY_WAIT_DIVISOR = 8 };

/*
 * After a boundary, on an input that queues, every read is skipped until one shows the input ran
 * dry: a span of at least DSD_ANALOG_RX_TAP_READ_MS of input that passes two tests. The decoder
 * drains a backlog far faster than real time, so the span must have taken at least half as long
 * to arrive, not counting the time the decoder spent playing monitor audio: synchronous playback
 * holds it for each block's playing time once the output buffer is full, and it then reads a
 * backlog at real-time pace without ever waiting for the input. Other stalls between two reads
 * pass that test too -- the raw WAV's sync to disk after every block (issue #576), running
 * commands, not being scheduled -- so the decoder must also have waited inside the input read
 * (dsd_analog_rx_input_wait_begin()) for at least 1/ANALOG_RX_BACKLOG_DRY_WAIT_DIVISOR of the
 * span, which a read of what the input already holds never does. The second test alone is not
 * enough either: a read the decoder is descheduled in, or spends its own time in, counts too,
 * while the input still holds the backlog; the first test rules that out unless the decoder was
 * also held up for half the span. On a live input stalls leave less to wait for, since what
 * arrived meanwhile is queued by the next read: with s ms of them per 20 ms read the decoder
 * waits about 20 - s ms, so the small share keeps a live input heard after two reads up to about
 * 17 ms of stalls per read. The first read after the boundary only starts the span, since it may
 * have waited in the input for any length of time (after a generation move that is the read the
 * move is seen on, dropped already), and the read that ends the waiting span is skipped too,
 * since it can still open with the backlog's last samples; the next read holds only audio that
 * arrived after the boundary. An input that never runs dry (stdin fed from a file) is heard
 * again after DSD_ANALOG_RX_BACKLOG_MAX_MS of it. Returns 1 when this read is skipped.
 */
static int
analog_rx_backlog_skipped(const dsd_opts* opts, analog_rx_session* session, unsigned int count, int rate_hz) {
    if (!session->backlog_armed) {
        return 0;
    }
    if (!analog_rx_input_queues(opts) || rate_hz <= 0) {
        session->backlog_armed = 0;
        return 0;
    }
    const uint64_t now = analog_rx_now_ms();
    const uint64_t read_us = ((uint64_t)count * 1000000U) / (uint64_t)rate_hz;
    session->backlog_skipped_us += read_us;
    if (!session->backlog_span_open) {
        analog_rx_backlog_span_start(session, now);
    } else {
        session->backlog_span_us += read_us;
        if (session->backlog_span_us >= (uint64_t)DSD_ANALOG_RX_TAP_READ_MS * 1000U) {
            const uint64_t elapsed_ms =
                now > session->backlog_span_start_ms ? now - session->backlog_span_start_ms : 0U;
            const uint64_t held_ms =
                elapsed_ms > session->backlog_span_played_ms ? elapsed_ms - session->backlog_span_played_ms : 0U;
            const int paced = 2U * held_ms * 1000U >= session->backlog_span_us;
            const int waited = (uint64_t)ANALOG_RX_BACKLOG_DRY_WAIT_DIVISOR * session->backlog_span_waited_ns
                               >= session->backlog_span_us * 1000U;
            if (paced && waited) {
                session->backlog_armed = 0;
            }
            analog_rx_backlog_span_start(session, now);
        }
    }
    if (session->backlog_skipped_us >= (uint64_t)DSD_ANALOG_RX_BACKLOG_MAX_MS * 1000U) {
        session->backlog_armed = 0;
    }
    return 1;
}

/*
 * The session for the tap that starts now. With no session there was nothing for a reset to
 * arm the backlog skip in, and one did happen when the publication's generation, which every
 * reset moves, is no longer 0: a retune, say, then the switch from a digital mode to the analog
 * monitor. What the input holds now may then be the old channel's, so the first reads skip it
 * as after a reset with the tap running. With no reset at all (the engine started on the
 * analog monitor) nothing is skipped, so stdin fed from a file is heard from its start.
 */
static analog_rx_session*
analog_rx_session_start(const dsd_opts* opts, dsd_state* state) {
    const int after_reset = state->analog_rx.generation != 0U;
    analog_rx_session* session = analog_rx_session_create(opts, state);
    if (session && after_reset) {
        analog_rx_arm_backlog_skip(session);
    }
    return session;
}

/* Publish a read the backlog skip passed over. The core is still designed for the read's rate,
   so the publication says at once whether detection can use it: IDLE meanwhile, or UNAVAILABLE. */
static void
analog_rx_publish_skipped(const dsd_opts* opts, dsd_state* state, analog_rx_session* session, int rate_hz) {
    if (session->core.fe.in_rate_hz != rate_hz) {
        core_configure(&session->core, rate_hz);
    }
    analog_rx_publish(opts, state, session, 0U, rate_hz);
}

/* A retune nobody told the tap about shows up as a generation change: the RTL stream's for
   a direct or UDP-driven retune, the trunk-tuning one for a hook-driven or rigctl retune. An
   analog profile the RTL stream applies to a running monitor without a family switch (a
   width-only change, the channel filter turning on or off) keeps the stream's generation and
   its output; it shows up as a change of the profile the stream publishes, which the demod
   thread updates as it applies the request. */
static int
analog_rx_generation_moved(const dsd_opts* opts, analog_rx_session* session) {
    analog_rx_generations now;
    analog_rx_generations_read(opts, &now);
    const int moved = !analog_rx_generations_equal(&now, &session->noted);
    if (now.peer_passband_hz == DSD_RIGCTL_PASSBAND_BUSY) {
        /* Not read just now: the last one read still stands. */
        now.peer_passband_hz = session->noted.peer_passband_hz;
    }
    session->noted = now;
    return moved;
}

static void
analog_rx_log_unusable_rate(analog_rx_session* session, int rate_hz) {
    if (session->unusable_rate_logged == rate_hz) {
        return;
    }
    session->unusable_rate_logged = rate_hz;
    if (rate_hz < DSD_ANALOG_RX_MIN_RATE_HZ) {
        LOG_WARN("Received tone detection inactive: %d Hz input is below %d Hz\n", rate_hz, DSD_ANALOG_RX_MIN_RATE_HZ);
    } else if (rate_hz > DSD_ANALOG_RX_MAX_RATE_HZ) {
        LOG_WARN("Received tone detection inactive: %d Hz input is above the %d Hz the front end supports\n", rate_hz,
                 DSD_ANALOG_RX_MAX_RATE_HZ);
    } else {
        LOG_WARN("Received tone detection inactive: no front-end filter design for a %d Hz input\n", rate_hz);
    }
}

/*
 * Whether the squelch is open over these samples (DSD_ANALOG_RX_SQUELCH_*). Under the auto squelch each sample carries
 * its gate (@p flags; NULL reads them all open): the read is open, as a carrier, when any of its samples is. RTL input
 * otherwise compares the receiver power, which the stream keeps current. PCM input has no receiver power:
 * dsd_input_level_publish() sets opts->rtl_pwr from the level of each whole monitor block once the block is complete,
 * which is after the tap has read most of it. So on PCM each read is judged on its own level, the same measurement and
 * the same dB-to-power step; for a read that is the whole block, exactly the value opts->rtl_pwr is about to hold.
 */
static int
analog_rx_squelch_open(const dsd_opts* opts, const dsd_state* state, const float* samples, const uint8_t* flags,
                       unsigned int count) {
    if (dsd_squelch_dynamic_in_force(opts, state)) {
        for (unsigned int i = 0; i < count; i++) {
            if (!flags || dsd_squelch_gate_open(opts, state, flags[i])) {
                return DSD_ANALOG_RX_SQUELCH_CARRIER;
            }
        }
        return DSD_ANALOG_RX_SQUELCH_CLOSED;
    }
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        return dsd_squelch_level_open(opts) ? DSD_ANALOG_RX_SQUELCH_OPEN : DSD_ANALOG_RX_SQUELCH_CLOSED;
    }
    dsd_input_level_snapshot level;
    if (dsd_input_level_metrics_from_pcm_f32_i16_scale(samples, count, 1U, DSD_INPUT_LEVEL_SOURCE_PCM, &level) != 0) {
        return dsd_squelch_level_open(opts) ? DSD_ANALOG_RX_SQUELCH_OPEN : DSD_ANALOG_RX_SQUELCH_CLOSED;
    }
    /* rms_dbfs never exceeds 0 dBFS, full scale, which is a mean power of 1. */
    const double power = (level.rms_dbfs < 0.0) ? dsd_squelch_level_from_sql(level.rms_dbfs) : 1.0;
    return power > dsd_squelch_level_in_force(opts) ? DSD_ANALOG_RX_SQUELCH_OPEN : DSD_ANALOG_RX_SQUELCH_CLOSED;
}

/* Forget the received tone: every detector's state and the publication. */
static void
analog_rx_forget(dsd_state* state) {
    analog_rx_session* session = analog_rx_session_get(state);
    if (!session) {
        const uint32_t generation = state->analog_rx.generation + 1U;
        const uint32_t lock_epoch = state->analog_rx.lock_epoch;
        DSD_MEMSET(&state->analog_rx, 0, sizeof(state->analog_rx));
        state->analog_rx.generation = generation;
        state->analog_rx.lock_epoch = lock_epoch;
        return;
    }
    dsd_analog_rx_core_reset(&session->core);
    session->stale_after_ms = 0;
    session->read_ended_open = 0;
    analog_rx_publish_core(session, state);
    /* Nothing has been processed since the reset, whatever the front end's design says; at an
       unusable rate the next read publishes UNAVAILABLE again. */
    state->analog_rx.tone_state = DSD_ANALOG_TONE_STATE_INACTIVE;
    /* The reception the tone policy judged is over too (issue #527): a list policy is back to checking, with no
       carrier yet, so nothing plays before the next read has judged the new channel. */
    session->policy_generation = state->analog_rx.generation;
    dsd_analog_tone_policy_reset(&session->policy);
    dsd_analog_tone_policy_init(&session->policy_logged);
    session->rejected_ended = 0;
    state->analog_rx.gate = session->detecting ? session->policy.gate : DSD_ANALOG_TONE_GATE_OFF;
}

void
dsd_analog_rx_reset(dsd_state* state) {
    if (!state) {
        return;
    }
    analog_rx_session* session = analog_rx_session_get(state);
    if (session) {
        /* The symbol path assembles the monitor block this tap reads sample by sample
           (dsd_state::analog_out_f, dsd_symbol.c), and what it holds now arrived before the
           boundary: at a low input rate, a block's worth of the old channel is enough to lock
           its tone again. The tap sets those samples aside rather than reading them; they stay
           in the block, which the raw WAV keeps as it is. With no session, the tap has not run
           since the engine started: the first read that creates one starts at the newest sample
           (dsd_analog_rx_tap_partial()) and, after this reset, arms the backlog skip
           (analog_rx_session_start()). */
        const int pending = state->analog_sample_counter;
        session->block_taken = pending > 0 ? (unsigned int)pending : 0U;
        /* The analog monitor's output drops that block rather than play them as the new reception's (issue #526);
           the -8 source monitor under digital decoding, which the tap does not run on, still plays it
           (dsd_analog_rx_block_straddles_boundary()). */
        if (pending > 0) {
            session->block_straddled = 1;
        }
        session->read_rate_hz = 0;
        /* Nor may what a live input still holds, which arrived before the boundary too. */
        analog_rx_arm_backlog_skip(session);
        session->boundaries++;
    }
    /* The monitor's audio chain starts over on the new reception too, whether or not this tap runs (issue #518), and
       so does the monitor's converter to the sink rate (issue #633). */
    dsd_analog_audio_note_reception(state);
    dsd_analog_sink_note_reception(state);
    analog_rx_forget(state);
}

/* Whether the input rate moved since the tap's last read, so that the samples in hand may
   have arrived at either rate; notes @p rate_hz as the rate of this read. */
static int
analog_rx_rate_moved(analog_rx_session* session, int rate_hz) {
    const int previous = session->read_rate_hz;
    session->read_rate_hz = rate_hz;
    return previous != 0 && previous != rate_hz;
}

/* The core's own resets act on the samples in hand: a retune nobody announced, an analog
   profile the RTL stream applied, an input that paused, or an input rate that moved. Each way
   these samples may straddle the boundary -- the first of them can have arrived before it, and
   after a rate change they are another signal at the new rate (1920 Hz at 48 kHz read as 2500 Hz
   input is a 100 Hz tone) -- so they are dropped, and the new reception starts with the next
   read. Returns 1 when that happened. */
static int
analog_rx_boundary_dropped(const dsd_opts* opts, dsd_state* state, analog_rx_session* session, unsigned int count,
                           int rate_hz) {
    const int moved = analog_rx_generation_moved(opts, session);
    const int paused = analog_rx_input_paused(opts, state, session, count, rate_hz);
    const int rate_moved = analog_rx_rate_moved(session, rate_hz);
    if (!moved && !paused && !rate_moved) {
        return 0;
    }
    session->boundaries++;
    if (rate_moved) {
        /* Designed for the new rate at once, so the publication says straight away whether
           detection can use it. */
        core_configure(&session->core, rate_hz);
    } else {
        dsd_analog_rx_core_reset(&session->core);
        if (!moved) {
            /* A pause alone is the carrier dropping (DSD_ANALOG_STREAM_PAUSE_MIN_MS): the reception ended there. */
            session->core.carrier_end_reset = session->core.resets;
        }
    }
    if (moved) {
        /* A retune starts the stream afresh: no deadline until it delivers again, and what the
           input had queued is the old channel's. This read, dropped here, starts the clock the
           skip measures the next ones against. The block around it holds both channels. */
        session->block_straddled = 1;
        session->stale_after_ms = 0;
        analog_rx_arm_backlog_skip(session);
        analog_rx_backlog_span_start(session, analog_rx_now_ms());
    }
    analog_rx_publish(opts, state, session, 0U, rate_hz);
    return 1;
}

/* Whether the tap runs the detectors on this read, noted in @p session: a switch between the FM and AM monitors starts
   the core over, so neither kind's reception inherits the other's carrier, nor the FM monitor a tone it locked before
   the AM one ran. */
static void
analog_rx_note_detecting(const dsd_opts* opts, analog_rx_session* session) {
    const int detecting = dsd_analog_tone_detection_active(opts);
    if (detecting != session->detecting) {
        session->detecting = detecting;
        dsd_analog_rx_core_reset(&session->core);
        session->boundaries++;
    }
}

/* Hand the tap @p count consecutive raw samples of the monitor block: the carrier and the boundaries on the analog
   monitor of either kind, and the detectors on the FM monitor. Returns 1 when the read found the carrier itself, not
   only its hangover; 0 for a read dropped at a boundary, skipped as backlog or not taken at all. */
static int
analog_rx_read(const dsd_opts* opts, dsd_state* state, const float* samples, const uint8_t* flags, unsigned int count) {
    /* The same question the scanners' carrier and the monitor output ask (runtime/analog_tones.h), and on the FM
       monitor every frontend's row, so the row is on screen exactly while the detectors listen. */
    if (!dsd_analog_monitor_tap_active(opts)) {
        /* Forget only: these samples go on to the voice filters and the monitor output as
           they are, and no tone policy judges them. */
        if (state->analog_rx.tone_state != DSD_ANALOG_TONE_STATE_INACTIVE || state->analog_rx.carrier_open
            || state->analog_rx.gate != DSD_ANALOG_TONE_GATE_OFF || state->analog_rx.gate_rejected_ended) {
            analog_rx_forget(state);
            state->analog_rx.gate = DSD_ANALOG_TONE_GATE_OFF;
            state->analog_rx.gate_no_tone = 0;
        }
        return 0;
    }
    analog_rx_session* session = analog_rx_session_get(state);
    const int rate_hz = analog_rx_rate_hz(opts);
    if (!session) {
        session = analog_rx_session_start(opts, state);
        if (!session) {
            return 0;
        }
    } else {
        analog_rx_note_detecting(opts, session);
        if (analog_rx_boundary_dropped(opts, state, session, count, rate_hz)) {
            return 0;
        }
    }
    if (analog_rx_backlog_skipped(opts, session, count, rate_hz)) {
        analog_rx_publish_skipped(opts, state, session, rate_hz);
        return 0;
    }
    const int squelch_open = analog_rx_squelch_open(opts, state, samples, flags, count);
    /* This read is of the channel the boundaries now name, whatever it finds there. */
    session->observed_boundaries = session->boundaries;
    session->observed = 1;
    /* The radio's own audio alone: a radio left running behind another input scales nothing read here. */
    session->core.level_scale =
        opts->audio_in_type == AUDIO_IN_RTL ? dsd_rtl_stream_metrics_hook_monitor_deemph_scale() : 1.0;
    if (!session->detecting) {
        dsd_analog_rx_core_track_carrier(&session->core, samples, (int)count, rate_hz, squelch_open);
    } else if (!dsd_analog_rx_core_process(&session->core, samples, (int)count, rate_hz, squelch_open)) {
        analog_rx_log_unusable_rate(session, rate_hz);
    } else {
        /* A usable block ends the stretch: going back to an unusable rate says so again. A
           reset does not, so a scan step or retune at an unchanged unusable rate stays quiet. */
        session->unusable_rate_logged = 0;
    }
    analog_rx_publish(opts, state, session, count, rate_hz);
    return session->core.carrier_now;
}

/* Where the tap's next read starts in a block now holding @p filled samples: after what it has
   read of this block, or at its start when the symbol path began a new block unannounced. */
static unsigned int
analog_rx_block_start(const analog_rx_session* session, unsigned int filled) {
    if (!session || session->block_taken > filled) {
        return 0U;
    }
    return session->block_taken;
}

void
dsd_analog_rx_tap_partial(const dsd_opts* opts, dsd_state* state, const float* block, unsigned int filled) {
    dsd_analog_rx_tap_partial_flags(opts, state, block, NULL, filled);
}

void
dsd_analog_rx_tap_partial_flags(const dsd_opts* opts, dsd_state* state, const float* block, const uint8_t* flags,
                                unsigned int filled) {
    if (!opts || !state || !block || filled == 0U) {
        return;
    }
    analog_rx_session* session = analog_rx_session_get(state);
    if (!session) {
        /* Nothing to catch up on until the tap runs; the first read creates the session. */
        if (!dsd_analog_monitor_tap_active(opts)) {
            return;
        }
        session = analog_rx_session_start(opts, state);
        if (!session) {
            return;
        }
        /* The tap starts listening with the sample just added. The ones before it in the
           block arrived while it was not, and perhaps before a boundary that had no session to
           set them aside (dsd_analog_rx_reset()): the first nfm row of a scan that began in a
           digital mode, on input no receive-family switch empties the block for. Nothing vouches
           for them, so the analog monitor's output drops the block too (issue #526). */
        session->block_taken = filled - 1U;
        if (filled > 1U) {
            session->block_straddled = 1;
        }
    }
    /* The quota follows the input rate as it is now, not as it was at the last read: after a
       drop in rate, the old rate's quota would hold the first read at the new one back for up
       to a whole block (384 ms from 48 kHz to 2500 Hz), with the old reception still shown. */
    const unsigned int start = analog_rx_block_start(session, filled);
    if (filled - start < analog_rx_read_samples(analog_rx_rate_hz(opts))) {
        return;
    }
    const int carrier_now = analog_rx_read(opts, state, block + start, flags ? flags + start : NULL, filled - start);
    session->block_taken = filled;
    analog_rx_block_note_read(opts, state, session, start, filled, flags, carrier_now);
}

void
dsd_analog_rx_tap(const dsd_opts* opts, dsd_state* state, const float* block, unsigned int count) {
    dsd_analog_rx_tap_flags(opts, state, block, NULL, count);
}

void
dsd_analog_rx_tap_flags(const dsd_opts* opts, dsd_state* state, const float* block, const uint8_t* flags,
                        unsigned int count) {
    if (!opts || !state || !block || count == 0U) {
        return;
    }
    analog_rx_session* session = analog_rx_session_get(state);
    const unsigned int start = analog_rx_block_start(session, count);
    if (session) {
        /* The symbol path starts a new block after this one. */
        session->block_taken = 0U;
    }
    if (start < count) {
        const int carrier_now = analog_rx_read(opts, state, block + start, flags ? flags + start : NULL, count - start);
        /* The read may have started the session. */
        session = analog_rx_session_get(state);
        if (session) {
            analog_rx_block_note_read(opts, state, session, start, count, flags, carrier_now);
        }
    }
}

void
dsd_analog_rx_block_begin(const dsd_opts* opts, const dsd_state* state) {
    analog_rx_session* session = (opts && state) ? analog_rx_session_get(state) : NULL;
    if (session) {
        analog_rx_block_eligibility_begin(opts, state, session);
    }
}

unsigned int
dsd_analog_rx_block_eligible_from(const dsd_opts* opts, const dsd_state* state, unsigned int count) {
    if (!dsd_analog_tone_gate_passes(dsd_analog_tone_gate_in_force(opts, state))) {
        return count;
    }
    const analog_rx_session* session = state ? analog_rx_session_get(state) : NULL;
    if (!session) {
        /* No read has published a verdict: the gate in force, which passes, holds for the whole block. */
        return 0U;
    }
    return session->block_eligible_from < count ? session->block_eligible_from : count;
}

int
dsd_analog_rx_block_qualified_carrier(const dsd_opts* opts, const dsd_state* state) {
    if (!dsd_analog_tone_gate_passes(dsd_analog_tone_gate_in_force(opts, state))) {
        return 0;
    }
    const analog_rx_session* session = state ? analog_rx_session_get(state) : NULL;
    return session && session->block_eligible_from != ANALOG_RX_NOT_ELIGIBLE && session->block_qualified;
}

int
dsd_analog_rx_block_found_carrier(const dsd_state* state) {
    const analog_rx_session* session = state ? analog_rx_session_get(state) : NULL;
    return session && session->block_carrier;
}

/* --------------------------------------------------------------------------------------------- the PCM noise squelch */

/* The source's own rate: what a staged input arrives at before the staging interpolates it to the monitor's rate. */
static int
pcm_squelch_native_rate(const dsd_opts* opts, int rate_hz) {
    if (dsd_pcm_input_uses_staged_resampler(opts) && opts->wav_sample_rate > 0) {
        return opts->wav_sample_rate;
    }
    return rate_hz;
}

static uint8_t
pcm_squelch_state_code(int pcm_state) {
    switch (pcm_state) {
        case DSD_PCM_NOISE_SQUELCH_LEARNING: return (uint8_t)DSD_SQUELCH_NOISE_STATE_LEARNING;
        case DSD_PCM_NOISE_SQUELCH_PROVISIONAL: return (uint8_t)DSD_SQUELCH_NOISE_STATE_PROVISIONAL;
        case DSD_PCM_NOISE_SQUELCH_KNOWN: return (uint8_t)DSD_SQUELCH_NOISE_STATE_KNOWN;
        case DSD_PCM_NOISE_SQUELCH_NO_BAND: return (uint8_t)DSD_SQUELCH_NOISE_STATE_NO_BAND;
        default: return (uint8_t)DSD_SQUELCH_NOISE_STATE_NO_ROOM;
    }
}

/* What the squelch knows, for the frontends and dsd_squelch_dynamic_in_force() (dsd_squelch_publish_status() leaves
   these to it while it is in force). */
static void
pcm_squelch_publish(dsd_state* state, int pcm_state, int gate_open, int measured, double quieting_db) {
    if (quieting_db > 200.0) {
        quieting_db = 200.0;
    } else if (quieting_db < -200.0) {
        quieting_db = -200.0;
    }
    state->squelch_auto_active = 1U;
    state->squelch_auto_state = 0U;
    state->squelch_auto_gate_open = gate_open ? 1U : 0U;
    state->squelch_auto_plan_valid = pcm_state != DSD_PCM_NOISE_SQUELCH_NO_ROOM ? 1U : 0U;
    state->squelch_auto_floor_cdb = 0;
    state->squelch_noise_active = 1U;
    state->squelch_noise_measured = measured ? 1U : 0U;
    state->squelch_noise_quieting_cdb = measured ? (int32_t)lround(100.0 * quieting_db) : 0;
    state->squelch_noise_state = pcm_squelch_state_code(pcm_state);
}

/* Say once why the squelch is off on this input: no room at its rate, or nothing above voice. */
static void
pcm_squelch_note_off(const dsd_opts* opts, analog_rx_session* session, int pcm_state) {
    if (pcm_state != DSD_PCM_NOISE_SQUELCH_NO_ROOM && pcm_state != DSD_PCM_NOISE_SQUELCH_NO_BAND) {
        session->pcm_sq_logged_state = 0;
        return;
    }
    if (session->pcm_sq_logged_state == pcm_state && session->pcm_sq_logged_native_hz == session->pcm_sq_native_hz) {
        return;
    }
    session->pcm_sq_logged_state = pcm_state;
    session->pcm_sq_logged_native_hz = session->pcm_sq_native_hz;
    const int scanning = opts->scanner_mode == 1 || opts->trunk_scan_enabled == 1;
    if (pcm_state == DSD_PCM_NOISE_SQUELCH_NO_ROOM) {
        LOG_INFO(
            "NOTICE: Noise squelch: a %d Hz input leaves no room above the voice band; the squelch is off on it.%s\n",
            session->pcm_sq_native_hz, scanning ? " Scan rows hold on noise until --scan-max-visit-ms." : "");
    } else {
        LOG_INFO("NOTICE: Noise squelch: nothing above the voice band on this input (its audio is low-passed); the "
                 "squelch is off. Feed it the discriminator or unfiltered FM audio, or use a level.%s\n",
                 scanning ? " Scan rows hold on noise until --scan-max-visit-ms." : "");
    }
}

/* The plan for the input's rates, the reference's source context and the threshold, as they stand for this sample; the
   windows start over when the squelch was off or the tap crossed a boundary. */
static void
pcm_squelch_configure(const dsd_opts* opts, analog_rx_session* session) {
    const int rate = analog_rx_rate_hz(opts);
    const int native = pcm_squelch_native_rate(opts, rate);
    int restart = !session->pcm_sq_running || session->pcm_sq_boundaries != session->boundaries;
    if (rate != session->pcm_sq_rate_hz || native != session->pcm_sq_native_hz) {
        dsd_pcm_noise_squelch_plan plan;
        (void)dsd_pcm_noise_squelch_plan_design(&plan, rate, native);
        dsd_pcm_noise_squelch_set_plan(&session->pcm_sq, &plan);
        session->pcm_sq_rate_hz = rate;
        session->pcm_sq_native_hz = native;
        restart = 1;
    }
    if (restart) {
        /* The passband the tap noted with its boundaries: a change of it is one (analog_rx_generations). */
        session->pcm_sq_passband_hz = session->noted.peer_passband_hz;
    }
    dsd_pcm_noise_squelch_key key;
    key.source = (opts->pcm_input_generation << 4) ^ (uint32_t)opts->audio_in_type;
    key.native_rate_hz = native;
    key.volume = opts->input_volume_multiplier;
    key.passband_hz = session->pcm_sq_passband_hz == DSD_RIGCTL_PASSBAND_UNKNOWN
                          ? DSD_PCM_NOISE_SQUELCH_PASSBAND_UNKNOWN
                          : session->pcm_sq_passband_hz;
    dsd_pcm_noise_squelch_set_key(&session->pcm_sq, &key);
    if (restart) {
        dsd_pcm_noise_squelch_restart(&session->pcm_sq);
    }
    dsd_pcm_noise_squelch_set_threshold(&session->pcm_sq, opts->rtl_squelch_margin_db);
    session->pcm_sq_boundaries = session->boundaries;
    session->pcm_sq_running = 1;
}

uint8_t
dsd_analog_rx_pcm_squelch_sample(const dsd_opts* opts, dsd_state* state, float sample) {
    if (!opts || !state) {
        return 0U;
    }
    analog_rx_session* session = analog_rx_session_get(state);
    if (!dsd_squelch_pcm_noise_in_force(opts)) {
        if (session) {
            session->pcm_sq_running = 0;
        }
        return 0U;
    }
    if (!session) {
        /* The tap creates the session at its read of this very sample (dsd_analog_rx_tap_partial_flags()), and the
           squelch starts with the next. Until then it is learning: closed. */
        pcm_squelch_publish(state, DSD_PCM_NOISE_SQUELCH_LEARNING, 0, 0, 0.0);
        return (uint8_t)DSD_SQUELCH_FLAG_CLOSED;
    }
    pcm_squelch_configure(opts, session);
    dsd_pcm_noise_squelch_status st;
    if (session->backlog_armed) {
        /* What a queued input held at the boundary is the old channel's: closed, and nothing learned from it. */
        session->pcm_sq_held = 1;
        dsd_pcm_noise_squelch_get_status(&session->pcm_sq, &st);
        pcm_squelch_publish(state, st.state, 0, 0, 0.0);
        return (uint8_t)DSD_SQUELCH_FLAG_CLOSED;
    }
    if (session->pcm_sq_held) {
        session->pcm_sq_held = 0;
        dsd_pcm_noise_squelch_restart(&session->pcm_sq);
    }
    uint8_t flag = 0U;
    dsd_pcm_noise_squelch_process(&session->pcm_sq, &sample, 1, &flag);
    dsd_pcm_noise_squelch_get_status(&session->pcm_sq, &st);
    pcm_squelch_publish(state, st.state, st.gate_open, st.available && st.quieting_valid, st.quieting_db);
    pcm_squelch_note_off(opts, session, st.state);
    return flag;
}

void
dsd_analog_rx_block_restart(const dsd_state* state) {
    analog_rx_session* session = state ? analog_rx_session_get(state) : NULL;
    if (session) {
        /* Whatever the tap had read, or set aside, of the emptied block is gone with it. */
        session->block_taken = 0U;
        session->block_straddled = 0;
    }
}

/* Whether the boundaries the tap noted at its last read still hold: analog_rx_generation_moved()'s comparison,
   without noting anything. */
static int
analog_rx_generations_current(const dsd_opts* opts, const analog_rx_session* session) {
    analog_rx_generations now;
    analog_rx_generations_read(opts, &now);
    return analog_rx_generations_equal(&now, &session->noted);
}

int
dsd_analog_rx_boundaries_current(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state) {
        return 0;
    }
    /* Not while a retune is unresolved: in flight, the front end still delivers the channel being left; failed after
       the scanner moved on, it delivers a channel other than the one the scanner shows. */
    if (dsd_trunk_tuning_pending_request() != 0U) {
        return 0;
    }
    const analog_rx_session* session = analog_rx_session_get(state);
    return session ? analog_rx_generations_current(opts, session) : 1;
}

int
dsd_analog_rx_carrier_open_now(const dsd_opts* opts, const dsd_state* state) {
    return opts && state && state->analog_rx.carrier_open && dsd_analog_rx_boundaries_current(opts, state);
}

int
dsd_analog_rx_carrier_observed_now(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || !dsd_analog_monitor_tap_active(opts) || dsd_trunk_tuning_pending_request() != 0U) {
        return 0;
    }
    const analog_rx_session* session = analog_rx_session_get(state);
    return session && session->observed && session->observed_boundaries == session->boundaries
           && analog_rx_generations_current(opts, session);
}

int
dsd_analog_rx_rejection_ended_now(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || !state->analog_rx.gate_rejected_ended || !dsd_analog_tone_detection_active(opts)
        || dsd_trunk_tuning_pending_request() != 0U) {
        return 0;
    }
    const analog_rx_session* session = analog_rx_session_get(state);
    return session ? analog_rx_generations_current(opts, session) : 1;
}

int
dsd_analog_rx_block_straddles_boundary(const dsd_opts* opts, const dsd_state* state) {
    /* Only the analog monitor, FM or AM, drops such a block; the flag outlives the tap until the block is emptied. */
    if (!state || !dsd_analog_monitor_tap_active(opts)) {
        return 0;
    }
    const analog_rx_session* session = analog_rx_session_get(state);
    if (!session) {
        return 0;
    }
    /* A boundary the tap has not read past yet -- one that landed after its last read of this block -- leaves the
       block the channel before it as well. */
    return session->block_straddled || !analog_rx_generations_current(opts, session);
}

void
dsd_analog_rx_playback_begin(const dsd_state* state) {
    analog_rx_session* session = state ? analog_rx_session_get(state) : NULL;
    if (!session || !session->backlog_armed) {
        return;
    }
    session->playback_open = 1;
    session->playback_started_ms = analog_rx_now_ms();
}

void
dsd_analog_rx_playback_end(const dsd_state* state) {
    analog_rx_session* session = state ? analog_rx_session_get(state) : NULL;
    if (!session || !session->playback_open) {
        return;
    }
    session->playback_open = 0;
    const uint64_t now = analog_rx_now_ms();
    if (session->backlog_armed && session->backlog_span_open && now > session->playback_started_ms) {
        session->backlog_span_played_ms += now - session->playback_started_ms;
    }
}

void
dsd_analog_rx_input_wait_begin(const dsd_state* state) {
    analog_rx_session* session = state ? analog_rx_session_get(state) : NULL;
    /* The clock is read only while a backlog skip measures a span: twice per input sample, for a few reads. */
    if (!session || !session->backlog_armed || !session->backlog_span_open) {
        return;
    }
    session->input_wait_open = 1;
    session->input_wait_started_ns = analog_rx_now_ns();
}

void
dsd_analog_rx_input_wait_end(const dsd_state* state) {
    analog_rx_session* session = state ? analog_rx_session_get(state) : NULL;
    if (!session || !session->input_wait_open) {
        return;
    }
    session->input_wait_open = 0;
    const uint64_t now = analog_rx_now_ns();
    if (session->backlog_armed && session->backlog_span_open && now > session->input_wait_started_ns) {
        session->backlog_span_waited_ns += now - session->input_wait_started_ns;
    }
}
