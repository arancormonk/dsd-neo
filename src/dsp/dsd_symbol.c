// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * Copyright (C) 2010 DSD Author
 * GPG Key ID: 0x3F1D7FD0 (74EF 430D F7F2 0A48 FCE6  F630 FAA2 635D 3F1D 7FD0)
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND ISC DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS.  IN NO EVENT SHALL ISC BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_activity.h>
#include <dsd-neo/core/audio_sink.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/analog_audio.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/dsp/analog_sink.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/fsk_modem.h>
#include <dsd-neo/dsp/sps_filters.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/dsp/symbol_levels.h>
#include <dsd-neo/dsp/symbol_timing_debug.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/input_backlog.h>
#include <dsd-neo/platform/input_backlog_opening.h>
#include <dsd-neo/platform/pcm_stream.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/net_audio_input_hooks.h>
#include <dsd-neo/runtime/shutdown.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/dibit.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/dsp/unflushed_retune.h"
#include "dsd-neo/platform/sockets.h"
#include "frame_sync_internal.h"
#include "frame_sync_unflushed.h"
#include "pcm_input_staging.h"
#include "symbol_anchor_internal.h"

#ifdef USE_RADIO
#include <dsd-neo/runtime/rtl_stream_io_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#endif
#include <fcntl.h> // IWYU pragma: keep

#ifdef DSD_NEO_TEST_HOOKS
#include "symbol_test_support.h"
#endif

#ifdef DSD_NEO_TEST_HOOKS
// Test-hook entry points are intentionally externally visible to focused fixtures.
// NOLINTBEGIN(misc-use-internal-linkage)
void dsd_symbol_test_select_window(int rf_mod, int synctype, int lastsynctype, int freeze_window, int* l_edge,
                                   int* r_edge);
int dsd_symbol_test_adjust_timing_index(int samples_per_symbol, int symbol_center, int rf_mod, int jitter,
                                        int have_sync, int symbol_span, int start_i, int* jitter_after);
float dsd_symbol_test_apply_matched_filter(const dsd_opts* opts, const dsd_state* state, float sample,
                                           int rtl_symbol_rate_output, int cqpsk_symbol_rate);
unsigned int dsd_symbol_test_convert_analog_block_to_i16(const float* input, short* output, unsigned int count);
#ifdef USE_RADIO
int dsd_symbol_test_rtl_cache_and_center_contract(int out_values[10]);
int dsd_symbol_test_rtl_flush_epochs(unsigned int out_epochs[3]);
int dsd_symbol_test_auto_center_step_direction(int e_ema, int deadband, int* run_dir, int* run_len, int* dir_out);
#endif
// NOLINTEND(misc-use-internal-linkage)
#endif

static inline short
float_to_int16_clip(float v) {
    if (v > 32767.0f) {
        return 32767;
    }
    if (v < -32768.0f) {
        return -32768;
    }
    return (short)lrintf(v);
}

static inline void
symbol_write_wav_short_block(SNDFILE* file, const short* samples, sf_count_t sample_count, const char* context) {
    if (file == NULL || samples == NULL || sample_count <= 0) {
        return;
    }
    sf_count_t written = sf_write_short(file, samples, sample_count);
    if (written != sample_count) {
        LOG_WARN("%s: wrote %lld/%lld samples to WAV output\n", context, (long long)written, (long long)sample_count);
    }
}

static int16_t
read_le_i16(const unsigned char* in) {
    uint16_t u = (uint16_t)in[0] | ((uint16_t)in[1] << 8);
    return (int16_t)u;
}

static uint32_t
read_le_u32(const unsigned char* in) {
    return (uint32_t)in[0] | ((uint32_t)in[1] << 8) | ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
}

#ifdef DSD_NEO_TEST_HOOKS
/* The seek the probe's rewind makes, fseek() unless a test set a double. */
static int (*s_replay_probe_seek)(FILE* file, long offset, int whence) = NULL;

void
dsd_symbol_test_set_replay_probe_seek(int (*seek)(FILE* file, long offset, int whence)) {
    s_replay_probe_seek = seek;
}
#endif

static int
symbol_replay_probe_seek(FILE* file, long offset) {
#ifdef DSD_NEO_TEST_HOOKS
    if (s_replay_probe_seek != NULL) {
        return s_replay_probe_seek(file, offset, SEEK_SET);
    }
#endif
    return fseek(file, offset, SEEK_SET);
}

/* The header read: the bytes read, and in *read_error the stream's error (an errno value), 0 when it has none. */
static size_t
symbol_replay_probe_read(FILE* file, unsigned char* header, size_t size, int* read_error) {
    errno = 0;
    const size_t got = fread(header, 1, size, file);
    *read_error = ferror(file) ? (errno != 0 ? errno : EIO) : 0;
    return got;
}

/* Back to where a headerless capture's first dibit is: 0, or an errno value. */
static int
symbol_replay_probe_rewind(FILE* file, long pos) {
    errno = 0;
    if (symbol_replay_probe_seek(file, pos >= 0 ? pos : 0L) != 0) {
        return errno != 0 ? errno : EIO;
    }
    return 0;
}

/*
 * What the open symbol capture holds, read once per opened stream (dsd_state::symbol_replay_header_checked, which the
 * opens clear): a soft capture is left at its first record, a headerless (legacy) one where it was. -1 for a
 * recognized header the reader cannot use, and for a stream that failed, with its errno value in *io_error: a header
 * read that failed, or a headerless capture that could not be put back at its first dibit, which would drop its first
 * 16 dibits. A file shorter than a header that ends without an error is headerless.
 */
static int
probe_symbol_replay_format(dsd_opts* opts, dsd_state* state, int* io_error) {
    *io_error = 0;
    if (state->symbol_replay_header_checked) {
        return state->symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_UNKNOWN ? -1 : 0;
    }

    state->symbol_replay_header_checked = 1;
    state->symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_UNKNOWN;
    state->symbol_replay_has_soft = 0;

    const long pos = ftell(opts->symbolfile);
    unsigned char header[DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE];
    int read_error = 0;
    const size_t got = symbol_replay_probe_read(opts->symbolfile, header, sizeof(header), &read_error);
    if (read_error != 0) {
        *io_error = read_error;
        return -1;
    }
    if (got >= 8U && memcmp(header, DSD_SYMBOL_CAPTURE_SOFT_MAGIC, 8) == 0) {
        if (got == sizeof(header) && header[8] == 2 && header[9] == DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE) {
            state->symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_SOFT;
            return 0;
        }
        return -1;
    }

    const int rewind_error = symbol_replay_probe_rewind(opts->symbolfile, pos);
    if (rewind_error != 0) {
        *io_error = rewind_error;
        return -1;
    }
    state->symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_LEGACY;
    return 0;
}

int
dsd_symbol_replay_check_header(dsd_opts* opts, dsd_state* state) {
    if (opts == NULL || state == NULL || opts->symbolfile == NULL) {
        return -1;
    }
    int io_error = 0;
    if (probe_symbol_replay_format(opts, state, &io_error) == 0) {
        return 0;
    }
    /* Logged as errors: the terminal UI, which hides stderr while it runs, keeps them and shows them once it closes (a
       capture an input switch installed is refused while it runs). */
    if (io_error != 0) {
        LOG_ERROR("Error reading symbol capture %s: %s\n", opts->audio_in_dev, strerror(io_error));
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, io_error);
    } else {
        LOG_ERROR("Unsupported symbol capture header in %s\n", opts->audio_in_dev);
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, EINVAL);
    }
    (void)fclose(opts->symbolfile);
    opts->symbolfile = NULL;
    return -1;
}

/*
 * A float read from a symbol file is external data, so the reader checks it on the bits it read, before they become a
 * float: the global fast-math option folds isfinite() and x != x to constants. A symbol enters only when its magnitude
 * after the reader's scaling is below 2^31, so it is finite and every integer conversion of it downstream is defined
 * ((int)lrintf(symbol) in get_dibit_and_analog_signal(); lrintf()'s long is 32 bits on Windows). Real symbols sit
 * orders of magnitude below either bound, so only an Inf, a NaN or an absurdly large value fails.
 */
#define SYMBOL_FILE_MAGNITUDE_MASK  0x7FFFFFFFu
/* A soft record holds the decoder's own symbol: below 2^31. */
#define SYMBOL_FILE_SOFT_LIMIT_BITS 0x4F000000u
/* A float symbol file is scaled by at most SYMBOL_FILE_FLT_SCALE on the way in: below 2^17, as 2^17 * 10000 is below
 * 2^31. */
#define SYMBOL_FILE_FLT_LIMIT_BITS  0x48000000u

/* A float symbol file holds symbols at their nominal levels, outer +-3 and inner +-1; a TETRA one holds those an I/Q
 * input's CQPSK demodulator recovered. The slicers that track the symbol levels read them in the sample domain of PCM
 * input, 10000 times larger. TETRA's frame-sync slicer has fixed thresholds in the symbol domain (0 and +-2,
 * frame_sync_slice_cqpsk_dibit()), where the RTL front end's symbols and a soft capture's are too, so a TETRA session
 * reads a float symbol file's symbols as they are: scaled, both inner levels would slice as outer ones and no training
 * sequence would match. */
#define SYMBOL_FILE_FLT_SCALE       10000.0f

static float
symbol_file_flt_scale(const dsd_opts* opts) {
    return opts->frame_tetra == 1 ? 1.0f : SYMBOL_FILE_FLT_SCALE;
}

static int
symbol_file_bits_in_range(uint32_t bits, uint32_t limit_bits) {
    return (bits & SYMBOL_FILE_MAGNITUDE_MASK) < limit_bits;
}

static int
read_soft_symbol_record(dsd_opts* opts, dsd_state* state, float* symbol_out) {
    unsigned char record[DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE];
    if (opts == NULL || state == NULL || opts->symbolfile == NULL || symbol_out == NULL) {
        return 0;
    }
    if (fread(record, 1, sizeof(record), opts->symbolfile) != sizeof(record)) {
        return 0;
    }

    state->symbolc = record[0] & 3;
    state->symbol_replay_soft.reliability = record[1];
    state->symbol_replay_soft.llr[0] = read_le_i16(record + 2);
    state->symbol_replay_soft.llr[1] = read_le_i16(record + 4);
    uint32_t raw_symbol = read_le_u32(record + 6);
    if (symbol_file_bits_in_range(raw_symbol, SYMBOL_FILE_SOFT_LIMIT_BITS)) {
        DSD_MEMCPY(symbol_out, &raw_symbol, sizeof(raw_symbol));
        state->symbol_replay_symbol_unusable = 0;
    } else {
        /* The record's dibit and soft metrics still decide it. The amplitude carries no information: it enters as 0,
           and is marked so that two-level reliability gives the bit no confidence, as 0 alone does only when the
           thresholds centre on it. */
        *symbol_out = 0.0f;
        state->symbol_replay_symbol_unusable = 1;
    }
    state->symbol_replay_soft_symbol = *symbol_out;
    state->symbol_replay_has_soft = 1;
    state->symbol_replay_soft_records++;
    return 1;
}

static int
dsd_pcm_input_take_staged_tail_sample(dsd_opts* opts, float* sample_out, int begin_tail) {
    if (!opts || !sample_out) {
        return 0;
    }
    if (begin_tail && !dsd_pcm_input_begin_resampler_tail(opts)) {
        return 0;
    }
    if (!dsd_pcm_input_stage_resampler_tail(opts) || opts->input_upsample_pos >= opts->input_upsample_len) {
        return 0;
    }

    *sample_out = opts->input_upsample_buf[opts->input_upsample_pos++];
    return 1;
}

/*
 * Centralized window selection helpers per modulation. These encapsulate
 * left/right offsets used during symbol decision and allow a single point for
 * future tuning. When freeze_window is enabled (env/config), defaults are used
 * and any per-protocol dynamic tweaks are disabled for A/B comparisons.
 */
static inline void
select_window_c4fm(const dsd_state* state, int* l_edge, int* r_edge, int freeze_window) {
    int l = 2;
    int r = 2;
    if (!freeze_window) {
        if (DSD_SYNC_IS_YSF(state->synctype) || DSD_SYNC_IS_DMR_BS(state->lastsynctype)
            || state->lastsynctype == DSD_SYNC_DMR_MS_VOICE || state->lastsynctype == DSD_SYNC_DMR_MS_DATA) {
            l = 1; // YSF, DMR, some NXDN cases
        } else {
            l = 2; // P25 and NXDN96 prefer wider left window
        }
    }
    *l_edge = l;
    *r_edge = r;
}

static inline void
select_window_qpsk(int* l_edge, int* r_edge, int freeze_window) {
    (void)freeze_window; /* no dynamic tweaks for QPSK at present */
    *l_edge = 1;         // pick i == center-1
    *r_edge = 2;         // pick i == center+2
}

static inline void
select_window_gfsk(int* l_edge, int* r_edge, int freeze_window) {
    (void)freeze_window; /* no dynamic tweaks for GFSK at present */
    *l_edge = 1;         // pick i == center-1
    *r_edge = 1;         // pick i == center+1
}

#ifdef USE_RADIO
static inline void
clamp_symbol_center_to_margin(int* center, int samples_per_symbol) {
    int min_c = 1;
    int max_c = samples_per_symbol - 2;
    if (*center < min_c) {
        *center = min_c;
    }
    if (*center > max_c) {
        *center = max_c;
    }
}

#endif

typedef struct {
    float sample;
    /* The sample's auto squelch flag (DSD_SQUELCH_FLAG_CLOSED; 0 open), as the RTL stream read it with the sample. */
    uint8_t sample_flag;
    float sum;
    int count;
    int symbol_span;
    int l_edge_pre;
    int r_edge_pre;
    /* DSD_NEO_DEBUG_SYMBOL_TIMING, read once per symbol rather than per sample. */
    int timing_level;
    /* Samples this symbol has actually taken, which is not the span index: the
       timing nudge moves that index and a stream flush restarts it. */
    int timing_samples;
    /* The matched filter this sample goes through, a dsd_sps_filter_kind,
       decided once per sample by the seam so the switch and the filtering agree. */
    int matched_filter_kind;
    /* Set when the sample came back out of the seam's raw history rather than
       from the input: it is already recorded there and already captured. */
    int sample_replayed;
    unsigned int analog_out_cap;
    /* A frame-sync hunt read (getSymbol() without sync): only it may leave a silent input's wait for a queued command,
       or for the input that ended (issue #634). Frame decoding reads on. */
    int hunting;
#ifdef USE_RADIO
    int rtl_output_kind;
    int rtl_direct_output;
    int rtl_symbol_rate_output;
    int rtl_fsk_discriminator_output;
    int rtl_profile_changed;
    /* Set when the cache handed back a discontinuity: the samples already taken
       for this symbol came off a stream that is gone. */
    int rtl_span_restart;
    int rtl_channel_profile;
    int rtl_symbol_rate_hz;
    int rtl_symbol_levels;
    uint32_t rtl_stream_generation;
    /* The stream generation the sample in hand came off, read with it (issue #633): the analog block's rate check
       needs it per sample, since the generation above is refreshed once a symbol. */
    uint32_t rtl_sample_generation;
    int cqpsk_symbol_rate;
    /* On the monitor output, the monitor the front end publishes it runs: an analog kind (dsd_analog_demod), or
       SYMBOL_MONITOR_OFF_PROFILE or SYMBOL_MONITOR_UNKNOWN (symbol_refresh_rtl_profile()). */
    int rtl_monitor_kind;
#endif
    /* The sync anchor, once a protocol has named a sync word (symbol_anchor.c); NULL until then. */
    dsd_symbol_anchor* anchor;
    /* The move the anchor made at this symbol's start: a seam later in the same symbol that discards the anchor's
       samples (symbol_sync_matched_filter_seam()) discards the move measured on them too. A move measured on the raw
       history the seam keeps (dsd_symbol_anchor_slip_from_raw()) holds across it, and is not counted here. */
    int anchor_applied;
    /* Whether this symbol's samples are recorded at all: for the timing trace or for the anchor. One test a sample,
       the one the trace alone used to cost. */
    int recording;
    /* The anchor records a word the hunt reads (dsd_symbol_arm_hunt_sync_anchor()): no crossing slip this symbol. */
    int anchor_holds_grid;
    /* The PCM input generation the sync anchor's state was gathered on (dsd_opts::pcm_input_generation): the one the
       symbol clock last saw, until a sample of this symbol shows another (symbol_pcm_input_changed()). */
    uint32_t pcm_generation;
    /* The anchor move taken at this symbol's start, raw-history ones included: the samples it was measured for. */
    int anchor_taken;
    /* The anchor whose bound move (the NXDN48 word's, measured on the raw history) this symbol took, while the move
       stands: the grid gives it back inside this symbol when the stream it was measured on changes, or a filter switch
       the seam could not cover discards the content position (issue #1055). NULL otherwise. */
    dsd_symbol_anchor* bound_anchor;
    /* Whether the last filter switch in this symbol kept the grid's content position (symbol_sync_matched_filter_seam()). */
    int seam_content_kept;
} symbol_work_ctx;

#ifdef USE_RADIO
/* What symbol_work_ctx::rtl_monitor_kind holds when the front end publishes no analog kind. */
enum {
    /* Nothing published tells: a direct output, a front end off the analog family, or no front-end hooks at all. */
    SYMBOL_MONITOR_UNKNOWN = -1,
    /* The analog family on a profile other than its monitor: a digital decode's, before its family switch. */
    SYMBOL_MONITOR_OFF_PROFILE = -2,
};
#endif

static inline void
symbol_work_ctx_init(symbol_work_ctx* work, const dsd_state* state) {
    if (!work) {
        return;
    }
    *work = (symbol_work_ctx){0};
    work->symbol_span = 1;
    work->timing_level = dsd_symbol_timing_debug_level();
#ifdef USE_RADIO
    work->rtl_symbol_levels = 4;
    /* Not 0, which is DSD_ANALOG_DEMOD_FM: only an RTL input's refresh classifies the monitor output. */
    work->rtl_monitor_kind = SYMBOL_MONITOR_UNKNOWN;
#endif
    if (!state) {
        return;
    }
    work->analog_out_cap = (unsigned int)(sizeof(state->analog_out) / sizeof(state->analog_out[0]));
}

/* One more symbol on the clock DMR measures superframes on (dsd_state::symbol_clock, issue #729). An input switch
   (or reopened file) moves dsd_opts::pcm_input_generation; the epoch follows it here, for one compare a symbol. The
   RTL readers bump it where they meet a stream flush, the engine on a scan target change, and DMR compares the carrier
   count itself. */
static inline void
symbol_clock_tick(const dsd_opts* opts, dsd_state* state) {
    if (opts->pcm_input_generation != state->symbol_clock_input) {
        state->symbol_clock_input = opts->pcm_input_generation;
        dsd_state_begin_symbol_epoch(state);
    }
    state->symbol_clock++;
}

/* No have_sync term: the frame is exactly the window a timing question needs to see,
   and gating it out is what made this trace useless to #404. lastsynctype still gates
   it, so the pre-first-sync noise hunt stays quiet. */
static inline int
symbol_timing_debug_enabled(const dsd_state* state, int timing_level) {
    return timing_level >= DSD_NEO_SYMBOL_TIMING_TRACE && state->lastsynctype != DSD_SYNC_NONE;
}

static inline void
symbol_timing_debug_char(const dsd_state* state, int timing_level, char c) {
    if (symbol_timing_debug_enabled(state, timing_level)) {
        DSD_FPRINTF(stderr, "%c", c);
    }
}

/* M17 gets the receive half of its own root-raised-cosine pulse after an M17 sync, as every other
 * mode gets its filter. It was taken out once (#399): -fz switched the filters off, AUTO left this
 * one on, and a filter switching on from a cold history put its group delay on the very payload
 * the sync introduced, which cost the LSF its CRC and the stream its LICH. The seam below now
 * primes a filter with the history it missed and pays off that delay at every switch (#444), and
 * without its matched filter an ideal M17 signal needed about 6 dB more S/N than DMR or P25
 * Phase 1 (#834). */
static inline dsd_sps_filter_kind
symbol_matched_filter_kind(const dsd_opts* opts, const dsd_state* state, int rtl_symbol_rate_output,
                           int cqpsk_symbol_rate) {
    if (!opts->use_cosine_filter || rtl_symbol_rate_output || cqpsk_symbol_rate) {
        return DSD_SPS_FILTER_NONE;
    }
    if (DSD_SYNC_IS_DMR_BS(state->lastsynctype) || DSD_SYNC_IS_DMR_MS(state->lastsynctype)
        || DSD_SYNC_IS_YSF(state->lastsynctype)) {
        /* DMR and YSF both send root-raised-cosine pulses of roll-off 0.2 at 4800 symbol/s. */
        return DSD_SPS_FILTER_DMR;
    }
    if (DSD_SYNC_IS_P25P1(state->lastsynctype)) {
        return DSD_SPS_FILTER_P25;
    }
    if (DSD_SYNC_IS_M17(state->lastsynctype)) {
        return DSD_SPS_FILTER_M17;
    }
    if (DSD_SYNC_IS_DPMR(state->lastsynctype)) {
        if (opts->frame_dpmr == 1) {
            return DSD_SPS_FILTER_DPMR;
        }
        return DSD_SPS_FILTER_NONE;
    }
    if (DSD_SYNC_IS_NXDN(state->lastsynctype)) {
        /* NXDN48 and NXDN96 share one receive pulse in symbols (NXDN TS 1-A 3.5), so one kind at either rate. */
        const dsd_nxdn_variant variant = dsd_frame_sync_active_nxdn_variant(opts, state);
        if (variant == DSD_NXDN_VARIANT_48) {
            return DSD_SPS_FILTER_NXDN;
        }
        if (variant != DSD_NXDN_VARIANT_96) {
            return DSD_SPS_FILTER_NONE;
        }
        if (state->samplesPerSymbol == 8) {
            return DSD_SPS_FILTER_NONE;
        }
        return DSD_SPS_FILTER_NXDN;
    }
    return DSD_SPS_FILTER_NONE;
}

/* The raw history the seam works from: samples the grid consumed, newest last. */
static inline void
seam_note_raw(dsd_matched_filter_seam* seam, float sample) {
    seam->raw[seam->raw_head] = sample;
    seam->raw_head = (seam->raw_head + 1) % DSD_MATCHED_FILTER_HISTORY;
    if (seam->raw_count < DSD_MATCHED_FILTER_HISTORY) {
        seam->raw_count++;
    }
    if (seam->raw_since_change < DSD_MATCHED_FILTER_HISTORY) {
        seam->raw_since_change++;
    }
}

/* The sample recorded @p back samples ago; 1 is the newest. */
static inline float
seam_raw_at(const dsd_matched_filter_seam* seam, int back) {
    int idx = seam->raw_head - back;
    while (idx < 0) {
        idx += DSD_MATCHED_FILTER_HISTORY;
    }
    return seam->raw[idx];
}

#ifdef USE_RADIO
/* Across a stream discontinuity: the history describes a transmission that is
   gone, and nothing from it is owed back. Only the radio stream has seams. */
static inline void
seam_forget(dsd_matched_filter_seam* seam) {
    DSD_MEMSET(seam->raw, 0, sizeof(seam->raw));
    seam->raw_head = 0;
    seam->raw_count = 0;
    seam->replay = 0;
}
#endif

/* Hand @p kind the newest history it can use, leaving out the newest @p skip
   samples, so its first real output is computed from signal rather than from
   whatever the previous transmission left in it. */
static void
seam_prime(const dsd_matched_filter_seam* seam, dsd_sps_filter_kind kind, int sps, int skip, int delay) {
    if (kind == DSD_SPS_FILTER_NONE) {
        return;
    }
    const int taps = 2 * delay + 1;
    int n = seam->raw_count - skip;
    if (n > taps) {
        n = taps;
    }
    for (int back = skip + n; back > skip; back--) {
        dsd_sps_filter_prime(kind, seam_raw_at(seam, back), sps);
    }
}

/*
 * The samples M17's switch-on moves the grid by, on top of the delay it owes. The grid's phase is the hunt's, set by
 * zero crossings on the unfiltered stream; on M17's preamble, whose crossings fall on a sample when the clocks line
 * up, the loop's dead band leaves the sampling instant up to two samples off the symbols' centres. The raw stream reads
 * through that, the matched filter's narrower eye does not: two samples off it closes, and the LSF behind the
 * switch lost its CRC on clean signal. The preamble's last symbols and the sync word were recorded for this
 * (frame_sync_try_m17_lsf_or_bert()), and are measured here, before the switch discards them; the seam then takes the
 * move with the samples it owes, so the first symbol behind the sync word is read at the corrected phase (issue #834).
 * The hunt need not have run unfiltered: under AUTO the preamble passes NXDN96's sync and runs behind DMR's filter. A
 * filter switch discards the recording, so what is measured was all read through one filter, a symmetric one, whose
 * crossings sit where the signal's do, and the seam keeps the content position across the switch. The move adds to
 * the change in delay, so a negative one hands samples back even where the delays match (DMR's filter and M17's).
 */
static int
seam_switch_on_move(const dsd_state* state, dsd_sps_filter_kind kind) {
    if (kind != DSD_SPS_FILTER_M17) {
        return 0;
    }
    return dsd_symbol_anchor_take_switch_offset(state);
}

void
dsd_symbol_matched_filter_reset(dsd_state* state) {
    if (!state) {
        return;
    }
    DSD_MEMSET(&state->matched_filter, 0, sizeof(state->matched_filter));
}

#ifdef DSD_NEO_TEST_HOOKS
float
dsd_symbol_test_apply_matched_filter(const dsd_opts* opts, const dsd_state* state, float sample,
                                     int rtl_symbol_rate_output, int cqpsk_symbol_rate) {
    const dsd_sps_filter_kind kind = symbol_matched_filter_kind(opts, state, rtl_symbol_rate_output, cqpsk_symbol_rate);
    return dsd_sps_filter_apply(kind, sample, state->samplesPerSymbol);
}
#endif

static inline float
symbol_apply_sync_clip(const dsd_state* state, int have_sync, float sample) {
    if (have_sync == 1 && state->rf_mod == 0) {
        if (sample > state->max) {
            return state->max;
        }
        if (sample < state->min) {
            return state->min;
        }
    }
    return sample;
}

static inline void
symbol_jitter_above_center(dsd_state* state, int timing_level, int i, float sample) {
    if (sample > (state->maxref * 1.25f)) {
        if ((state->jitter < 0) && (state->rf_mod == 1)) {
            state->jitter = i;
        }
        symbol_timing_debug_char(state, timing_level, 'O');
        return;
    }
    symbol_timing_debug_char(state, timing_level, '+');
    if ((state->jitter < 0) && (state->lastsample < state->center) && (state->rf_mod != 1)) {
        state->jitter = i;
    }
}

static inline void
symbol_jitter_below_center(dsd_state* state, int timing_level, int i, float sample) {
    if (sample < (state->minref * 1.25f)) {
        if ((state->jitter < 0) && (state->rf_mod == 1)) {
            state->jitter = i;
        }
        symbol_timing_debug_char(state, timing_level, 'X');
        return;
    }
    symbol_timing_debug_char(state, timing_level, '-');
    if ((state->jitter < 0) && (state->lastsample > state->center) && (state->rf_mod != 1)) {
        state->jitter = i;
    }
}

static inline void
symbol_update_jitter(dsd_state* state, int timing_level, int i, float sample) {
    if (sample > state->center) {
        symbol_jitter_above_center(state, timing_level, i, sample);
    } else {
        symbol_jitter_below_center(state, timing_level, i, sample);
    }
}

static inline void
symbol_accumulate_add(symbol_work_ctx* work, float sample) {
    work->sum += sample;
    work->count++;
}

/*
 * The 2400 sym/s grid rules (NXDN48, dPMR): the averaging window and the slip bands below. They were measured at
 * 20 samples per symbol, a 2400 sym/s stream at 48 kHz, and are written in twentieths of a symbol so a 2400 sym/s
 * stream at another whole-sample span (30 at 72 kHz, 15 at 36 kHz, 40 at 96 kHz) gets the same rule. At 20 samples
 * per symbol the arithmetic is exactly the original 7..13 window and 7..10 / 11..14 bands. The window is the samples
 * whose instants fall in 7/20..13/20 of a symbol. A crossing index J says the crossing came after sample J - 1 and by
 * sample J, so a band takes the indices whose such interval lies in it: 6/20..10/20 and 10/20..14/20. Taking J's own
 * instant instead parked the grid half a sample of 40 later than at 20 (the first index under 7/20 is 13, 6.5/20),
 * and a 96 kHz dPMR stream lost 2 of its 29 headers at every timing phase.
 *
 * They follow the active symbol rate above 10 samples per symbol. At 10 and below the 4800 sym/s rules are already
 * tuned for that span (a 2400 sym/s stream at 24 kHz is the same geometry as 4800 sym/s at 48 kHz), so those spans
 * keep them. 20 samples per symbol keeps the rule whatever the symbol rate, as before: a 4800 sym/s stream at 96 kHz
 * measured better with it than with the GFSK rule (DMR 4 vs 7 errors, YSF 1 vs 3 on 2x renders of the fixtures).
 */
static inline int
symbol_uses_2400_grid(const dsd_state* state) {
    const int sps = state->samplesPerSymbol;
    if (sps == 20) {
        return 1;
    }
    return sps > 10 && dsd_frame_sync_active_profile_symbol_rate_hz(state) == 2400;
}

static inline int
symbol_accumulate_nxdn_window(const dsd_state* state, int i) {
    const int sps = state->samplesPerSymbol;
    return symbol_uses_2400_grid(state) && 20 * i >= 7 * sps && 20 * i <= 13 * sps;
}

#ifdef USE_RADIO
static inline int
symbol_accumulate_symbol_rate_override(const dsd_state* state, const symbol_work_ctx* work) {
    (void)state;
    return work->rtl_symbol_rate_output || work->cqpsk_symbol_rate;
}
#endif

static inline int
symbol_accumulate_sps5_window(const dsd_state* state, int i) {
    return state->samplesPerSymbol == 5 && i == 2;
}

static inline int
symbol_accumulate_c4fm_window(const dsd_state* state, const symbol_work_ctx* work, int i) {
    return i >= state->symbolCenter - work->l_edge_pre && i <= state->symbolCenter + work->r_edge_pre;
}

static inline int
symbol_accumulate_other_window(const dsd_state* state, const symbol_work_ctx* work, int i) {
    if (state->rf_mod == 2 && state->samplesPerSymbol <= 4) {
        return i == state->symbolCenter;
    }
    return i == state->symbolCenter - work->l_edge_pre || i == state->symbolCenter + work->r_edge_pre;
}

static inline void
symbol_accumulate_sample(const dsd_state* state, symbol_work_ctx* work, int i, float sample) {
    if (symbol_accumulate_nxdn_window(state, i)) {
        symbol_accumulate_add(work, sample);
    }
#ifdef USE_RADIO
    if (symbol_accumulate_symbol_rate_override(state, work)) {
        symbol_accumulate_add(work, sample);
        return;
    }
#endif
    if (symbol_accumulate_sps5_window(state, i)) {
        symbol_accumulate_add(work, sample);
        return;
    }
    if (state->rf_mod == 0) {
        if (symbol_accumulate_c4fm_window(state, work, i)) {
            symbol_accumulate_add(work, sample);
        }
        return;
    }
    if (symbol_accumulate_other_window(state, work, i)) {
        symbol_accumulate_add(work, sample);
    }
}

/*
 * The bands below decide which way the open-loop FSK grid slips, from the index
 * of the first centre crossing the previous symbol produced. It is a bang-bang
 * loop driven by one unfiltered sample index, with no averaging and no
 * confidence, and issue #444 documents what that costs: which crossing happens
 * to reach it moves decode quality on a real call by 3x.
 *
 * Everything about that is true and the constants still stand, because they were
 * measured. Five ways of making the loop more careful were A/B'd against this
 * code on two real NXDN48 captures (tools/replay_ab.sh, 12 rotated repeats each,
 * errors per decoded voice frame, paired per repeat):
 *
 *   requiring 2 agreeing crossings before slipping   +0.94 +/- 0.21, lost sync
 *   requiring 3                                      +2.18 +/- 0.60, lost sync
 *   freezing the grid once a call is up              +4.43 +/- 0.68, lost sync
 *   acting only on symbols that crossed exactly once +1.17 +/- 0.11, lost sync
 *   widening these bands to cover the whole symbol   +1.39 +/- 0.18
 *
 * All five are worse, none is within noise, and a control of the unmodified code
 * against itself came in at -0.07 +/- 0.08. The first four also decoded ~10 fewer
 * voice frames per run, which is the mechanism: between frames this is the only
 * thing tracking the sampling instant, so a grid it stops correcting drifts until
 * the next sync word is missed and the call ends early. Widening the bands keeps
 * sync and degrades quality instead, so the dead zone is not slack either.
 *
 * The loop is therefore at a local optimum, and the cheap directions #444 lists
 * are spent. Making it better means replacing it with a real timing loop -- a
 * measured phase error through a loop filter, as op25_gardner_cc() already gives
 * the CQPSK path -- not making this one more cautious. Anything tried here needs
 * measuring the same way, on a real capture: none of these variants is visible in
 * the iq-decode suite, which they all pass.
 */
static inline void
symbol_adjust_timing_nxdn(const dsd_state* state, int* i) {
    /* Crossing index J: the crossing came after sample J - 1 and by sample J. The bands compare the endpoint J: back
       when it lies in (6/20, 10/20] of a symbol, forward in (10/20, 14/20], so 7..10 and 11..14 at 20 samples per
       symbol. Where the edges fall on whole samples (20, 30, 40 and 60) that is the same as taking J when its whole
       interval lies in the band; at an odd span an interval across an edge goes with its endpoint (at 15, index 5,
       (4, 5], slips back, and index 8, (7, 8], forward). Reading such an interval as across the edge was measured
       worse: taking whole intervals at the outer edges was no better on two real NXDN48 captures at 36 kHz and lost 2
       of a synthetic dPMR stream's 29 headers at every timing phase, and leaving the middle edge's straddler still
       too parked the grid with its crossings mid-symbol (FRAME_SYNC_NXDN_FSK_PHASE failed 10 cases). */
    const int sps = state->samplesPerSymbol;
    const int jitter20 = 20 * state->jitter;
    if (jitter20 > 6 * sps && jitter20 <= 10 * sps) {
        (*i)--;
    } else if (jitter20 > 10 * sps && jitter20 <= 14 * sps) {
        (*i)++;
    }
}

static inline void
symbol_adjust_timing_qpsk(const dsd_state* state, int* i) {
    if ((state->jitter >= 0) && (state->jitter < state->symbolCenter)) {
        (*i)++;
    } else if ((state->jitter > state->symbolCenter) && (state->jitter < 10)) {
        (*i)--;
    }
}

static inline void
symbol_adjust_timing_gfsk(const dsd_state* state, int* i) {
    if ((state->jitter >= state->symbolCenter - 1) && (state->jitter <= state->symbolCenter)) {
        (*i)--;
    } else if ((state->jitter >= state->symbolCenter + 1) && (state->jitter <= state->symbolCenter + 2)) {
        (*i)++;
    }
}

static inline void
symbol_adjust_timing_c4fm(const dsd_state* state, int* i) {
    if ((state->jitter > 0) && (state->jitter <= state->symbolCenter)) {
        (*i)--;
    } else if ((state->jitter > state->symbolCenter) && (state->jitter < state->samplesPerSymbol)) {
        (*i)++;
    }
}

static inline void
symbol_adjust_timing_index(dsd_state* state, int have_sync, int symbol_span, int* i) {
    if (symbol_span <= 1 || *i != 0) {
        return;
    }
    /* Inside a frame nothing acts on a crossing. The first one the frame records is still pending when the next
       hunt starts and moves the grid on its first symbol: it was measured against the thresholds the warm start
       set, which are the ones still in force, so it is not the stale crossing #404 removed, only a frame old.
       Dropping it instead was measured worse on a real NXDN capture under -fa (issue #729), so it stays. */
    if (have_sync != 0) {
        return;
    }
    if (state->jitter < 0) {
        return;
    }
    if (symbol_uses_2400_grid(state)) {
        symbol_adjust_timing_nxdn(state, i);
    } else if (state->rf_mod == 1) {
        symbol_adjust_timing_qpsk(state, i);
    } else if (state->rf_mod == 2) {
        symbol_adjust_timing_gfsk(state, i);
    } else if (state->rf_mod == 0) {
        symbol_adjust_timing_c4fm(state, i);
    }
    state->jitter = -1;
}

#ifdef DSD_NEO_TEST_HOOKS
void
dsd_symbol_test_select_window(int rf_mod, int synctype, int lastsynctype, int freeze_window, int* l_edge, int* r_edge) {
    if (!l_edge || !r_edge) {
        return;
    }
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    state.rf_mod = rf_mod;
    state.synctype = synctype;
    state.lastsynctype = lastsynctype;
    if (rf_mod == 0) {
        select_window_c4fm(&state, l_edge, r_edge, freeze_window);
    } else if (rf_mod == 1) {
        select_window_qpsk(l_edge, r_edge, freeze_window);
    } else {
        select_window_gfsk(l_edge, r_edge, freeze_window);
    }
}

int
dsd_symbol_test_adjust_timing_index(int samples_per_symbol, int symbol_center, int rf_mod, int jitter, int have_sync,
                                    int symbol_span, int start_i, int* jitter_after) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    dsd_state_set_symbol_span(&state, samples_per_symbol, symbol_center);
    state.rf_mod = rf_mod;
    state.jitter = jitter;
    int i = start_i;
    symbol_adjust_timing_index(&state, have_sync, symbol_span, &i);
    if (jitter_after) {
        *jitter_after = state.jitter;
    }
    return i;
}

int
dsd_symbol_test_2400_grid(dsd_state* state, int samples_per_symbol, int symbol_rate_hz, int jitter, int index,
                          int* in_window) {
    if (!state) {
        return 0;
    }
    dsd_state_set_symbol_timing(state, samples_per_symbol, dsd_opts_symbol_center(samples_per_symbol), symbol_rate_hz);
    state->rf_mod = 2;
    state->sps_hunt_idx =
        symbol_rate_hz == 2400 ? DSD_FRAME_SYNC_SPS_PROFILE_2400_4 : DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    state->jitter = jitter;
    if (in_window) {
        *in_window = symbol_accumulate_nxdn_window(state, index);
    }
    int i = 0;
    symbol_adjust_timing_index(state, 0, samples_per_symbol, &i);
    return i;
}

#endif

#ifdef USE_RADIO
/*
 * Nudge symbolCenter by ±1 based on a smoothed TED residual when available.
 * Guards against oscillation using a small deadband and a cooldown period.
 *
 * Safety gates:
 *  - Only when using RTL input (audio_in_type == AUDIO_IN_RTL)
 *  - Only when not currently synchronized (have_sync == 0)
 *  - Only for C4FM path (rf_mod == 0) to avoid QPSK perturbations
 */
static inline int
maybe_auto_center_allowed(const dsd_opts* opts, const dsd_state* state, int have_sync) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int freeze_window = (cfg && cfg->window_freeze_is_set) ? (cfg->window_freeze != 0) : 0;
    if (freeze_window) {
        return 0; // explicit freeze requested
    }
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return 0; // only when using RTL stream/demod pipeline
    }
    if (have_sync != 0) {
        return 0;
    }
    if (state->rf_mod != 0) {
        return 0; // limit to C4FM for now; avoid QPSK
    }
    return 1;
}

static inline int
maybe_auto_center_step_direction(int e_ema, int deadband, int* run_dir, int* run_len, int* dir_out) {
    int dir = 0;
    if (e_ema > deadband) {
        dir = +1; /* sample was early; center → right */
    } else if (e_ema < -deadband) {
        dir = -1; /* sample was late; center → left */
    } else {
        *run_dir = 0;
        *run_len = 0;
        return 0;
    }
    if (dir == *run_dir) {
        (*run_len)++;
    } else {
        *run_dir = dir;
        *run_len = 1;
    }
    *dir_out = dir;
    return 1;
}

static inline void
maybe_auto_center(const dsd_opts* opts, dsd_state* state, int have_sync) {
    if (!maybe_auto_center_allowed(opts, state, have_sync)) {
        return;
    }
    /* Cooldown to avoid rapid flips */
    static int cooldown = 0;
    if (cooldown > 0) {
        cooldown--;
        return;
    }
    /* Read smoothed CQPSK timing residual in Q14 units (0 when unavailable). */
    int e_ema = dsd_rtl_stream_metrics_hook_cqpsk_timing_bias();
    if (e_ema == 0) {
        return;
    }
    /* Small deadband and persistence guard.
     * Q14 scaling: 1024 ~= 0.0625 normalized residual. */
    const int deadband = 1024;
    static int run_dir = 0; /* -1, 0, +1 */
    static int run_len = 0;
    int dir = 0;
    if (!maybe_auto_center_step_direction(e_ema, deadband, &run_dir, &run_len, &dir)) {
        return;
    }
    /* Require brief persistence before nudging center. */
    if (run_len >= 6) {
        int c = state->symbolCenter + dir;
        /* Keep a reasonable margin within [0..samplesPerSymbol-1] */
        clamp_symbol_center_to_margin(&c, state->samplesPerSymbol);
        dsd_state_set_symbol_center(state, c);
        cooldown = 12; /* short cooldown after each nudge */
        run_len = 0;
    }
}
#endif

#ifdef USE_RADIO
/* The rate the symbol timing is in as far as the RTL output rescale knows: the output rate it last rescaled to, or
   the rate an input switch to the radio found it in (dsd_symbol_note_timing_rate()). 0 before either, when the timing
   is taken to be in 48 kHz units. Decoder thread only. */
static unsigned int g_rtl_timing_rate_hz = 0U;

/*
 * When using the RTL pipeline without resampling to 48 kHz, adjust
 * samplesPerSymbol and symbolCenter proportional to the current output rate
 * to preserve decoder timing windows. Runs cheaply with a rate-change guard.
 */
static inline void
maybe_adjust_sps_for_output_rate(const dsd_opts* opts, dsd_state* state) {
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return; /* only for RTL input */
    }
    unsigned int Fs = 0;
    if (state->rtl_ctx) {
        Fs = dsd_rtl_stream_metrics_hook_output_rate_hz();
    }
    if (Fs == 0 || Fs == g_rtl_timing_rate_hz) {
        return;
    }
    dsd_audio_rescale_symbol_timing(state, g_rtl_timing_rate_hz != 0 ? (int)g_rtl_timing_rate_hz : 48000, (int)Fs);
    g_rtl_timing_rate_hz = Fs;
}
#endif

void
dsd_symbol_note_timing_rate(int rate_hz) {
#ifdef USE_RADIO
    g_rtl_timing_rate_hz = rate_hz > 0 ? (unsigned int)rate_hz : 0U;
#else
    (void)rate_hz;
#endif
}

void
dsd_symbol_follow_stream_rate(dsd_state* state, int rate_hz) {
    if (!state || rate_hz <= 0) {
        return;
    }
    dsd_state_rescale_symbol_timing(state, dsd_state_symbol_timing_rate(state), rate_hz);
    dsd_symbol_note_timing_rate(rate_hz);
}

#ifdef USE_RADIO
enum {
    RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR_LOCAL = 1,
    RTL_STREAM_OUTPUT_SYMBOL_CQPSK_LOCAL = 2,
};

enum {
    RTL_SYMBOL_CACHE_EMPTY = 0,
    RTL_SYMBOL_CACHE_READY = 1,
    /* The cache dropped what it held: the stream or its profile changed under it. */
    RTL_SYMBOL_CACHE_RETRY = 2,
    /* The cache holds an I/Q replay's first batch after a change, labelled with what it ran on, which the caller's
       work context has yet to follow (rtl_symbol_cache_fill_replay_batch()). */
    RTL_SYMBOL_CACHE_REFRESH = 3,
    /* A gap in the stream stands before the cached samples (issue #518 D5): they are kept, and handed out once the
       engine has consumed the gap (symbol_rtl_stream_gap()). */
    RTL_SYMBOL_CACHE_GAP = 4,
    /* The cache is empty and the refill's live read gave way to a queued command while the device has no stream
       (issue #518 D4, DSD_RTL_READ_YIELD): no failure (symbol_rtl_read_yielded()). */
    RTL_SYMBOL_CACHE_YIELD = 5,
    /* The cache is empty and the refill's live read, a hunt's, found nothing for its bound (issue #834,
       DSD_RTL_READ_IDLE): no failure (symbol_rtl_read_idle_leaves()). */
    RTL_SYMBOL_CACHE_IDLE = 6,
    /* The cache is empty and the refill's live read, a hunt's, found the output empty and came back before waiting
       (DSD_RTL_READ_EMPTY): the hunt services a P25 watchdog beat, then reads again to wait (symbol_rtl_read_waits()). */
    RTL_SYMBOL_CACHE_WAITS = 7,
};

static inline int
rtl_direct_output_active(int output_kind) {
    return output_kind == RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR_LOCAL
           || output_kind == RTL_STREAM_OUTPUT_SYMBOL_CQPSK_LOCAL;
}

static inline int
rtl_symbol_rate_output_active(int output_kind) {
    return output_kind == RTL_STREAM_OUTPUT_SYMBOL_CQPSK_LOCAL;
}

static inline int
rtl_fsk_discriminator_output_active(int output_kind) {
    return output_kind == RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR_LOCAL;
}

/* The profile labels the symbol cache compares, from what the front end publishes: a direct output's channel profile,
   symbol rate and levels (2, or 4 for anything else), and none for the monitor output. */
static inline void
rtl_symbol_profile_labels(int direct, int* channel_profile, int* symbol_rate_hz, int* levels) {
    if (!direct) {
        *channel_profile = 0;
        *symbol_rate_hz = 0;
        *levels = 4;
        return;
    }
    if (*levels != 2) {
        *levels = 4;
    }
}

static inline int
rtl_symbol_current_profile(int* output_kind, int* channel_profile, int* symbol_rate_hz, int* levels,
                           uint32_t* generation) {
    int current_output_kind = dsd_rtl_stream_metrics_hook_output_kind();
    if (output_kind) {
        *output_kind = current_output_kind;
    }
    if (generation) {
        *generation = dsd_rtl_stream_metrics_hook_stream_generation();
    }
    const int direct = rtl_direct_output_active(current_output_kind);
    int current_symbol_rate_hz = 0;
    int current_levels = 4;
    int current_channel_profile = 0;
    if (direct) {
        (void)dsd_rtl_stream_metrics_hook_symbol_profile(&current_symbol_rate_hz, &current_levels,
                                                         &current_channel_profile);
    }
    rtl_symbol_profile_labels(direct, &current_channel_profile, &current_symbol_rate_hz, &current_levels);
    if (channel_profile) {
        *channel_profile = current_channel_profile;
    }
    if (symbol_rate_hz) {
        *symbol_rate_hz = current_symbol_rate_hz;
    }
    if (levels) {
        *levels = current_levels;
    }
    return direct;
}

static inline void
apply_rtl_symbol_thresholds(dsd_state* state, int levels) {
    if (!state) {
        return;
    }
    state->center = 0.0f;
    if (levels == 2) {
        state->min = -1.0f;
        state->max = 1.0f;
        state->lmid = -0.5f;
        state->umid = 0.5f;
        state->minref = -0.8f;
        state->maxref = 0.8f;
    } else {
        state->min = -3.0f;
        state->max = 3.0f;
        state->lmid = -2.0f;
        state->umid = 2.0f;
        state->minref = -2.4f;
        state->maxref = 2.4f;
    }
}

static inline void
rtl_symbol_cache_publish_pending(dsd_state* state) {
    if (!state) {
        return;
    }
    int pending = 0;
    if (state->rtl_symbol_cache_pos < state->rtl_symbol_cache_len) {
        pending = state->rtl_symbol_cache_len - state->rtl_symbol_cache_pos;
    }
    int delta = pending - state->rtl_symbol_cache_published_pending;
    if (delta != 0) {
        dsd_rtl_stream_metrics_hook_symbol_cache_pending_delta(delta);
        state->rtl_symbol_cache_published_pending = pending;
    }
}

static inline void
rtl_symbol_cache_reset_pending(dsd_state* state) {
    if (!state) {
        return;
    }
    state->rtl_symbol_cache_pos = 0;
    state->rtl_symbol_cache_len = 0;
    rtl_symbol_cache_publish_pending(state);
}

/* No media span and no capture centre: the cached samples came from a live read, which carries neither. */
static inline void
rtl_symbol_cache_clear_media(dsd_state* state) {
    state->rtl_symbol_cache_media_start_ns = 0U;
    state->rtl_symbol_cache_media_duration_ns = 0U;
    state->rtl_symbol_cache_media_count = 0U;
    state->rtl_symbol_cache_media_first_index = 0U;
    state->rtl_symbol_cache_center_hz = 0U;
}

/* An I/Q replay's sample reaches symbol processing at its own capture time (issue #572): the decode clock's media time
   moves to it as the cache hands it out, so a decision the decoder takes on it reads the same time whatever batch it
   came in. A live sample carries no span and moves nothing. */
static inline void
rtl_symbol_cache_run_media_to(const dsd_state* state, int pos) {
    if (state->rtl_symbol_cache_media_count == 0U || pos < 0) {
        return;
    }
    dsd_decode_clock_set_media_ns(dsd_decode_clock_batch_media_ns(
        state->rtl_symbol_cache_media_start_ns, state->rtl_symbol_cache_media_duration_ns,
        state->rtl_symbol_cache_media_count, state->rtl_symbol_cache_media_first_index + (uint32_t)pos));
}

static inline int
rtl_symbol_cache_pop(dsd_state* state, uint32_t generation, float* sample_out) {
    if (!state || !sample_out || state->rtl_symbol_cache_pos >= state->rtl_symbol_cache_len) {
        return RTL_SYMBOL_CACHE_EMPTY;
    }
    if (dsd_rtl_stream_metrics_hook_stream_generation() != generation) {
        rtl_symbol_cache_reset_pending(state);
        return RTL_SYMBOL_CACHE_RETRY;
    }
    /* A fill carrying a newer boundary must announce it before handing out its first sample. */
    if (state->rtl_symbol_cache_boundary_seq != state->rtl_stream_gap_seq) {
        /* A direct analog reader can consume a gap without changing the stream generation. Its acknowledgment makes
           an older symbol cache stale; it must never lower the consumed count or replay that gap. Check that only
           when the counts differ, so ordinary cached samples need one boundary comparison. */
        if (state->rtl_symbol_cache_boundary_seq < state->rtl_stream_gap_seq) {
            rtl_symbol_cache_reset_pending(state);
            return RTL_SYMBOL_CACHE_RETRY;
        }
        return RTL_SYMBOL_CACHE_GAP;
    }
    const int pos = state->rtl_symbol_cache_pos++;
    float sample = state->rtl_symbol_cache[pos];
    rtl_symbol_cache_publish_pending(state);
    if (dsd_rtl_stream_metrics_hook_stream_generation() != generation) {
        rtl_symbol_cache_reset_pending(state);
        return RTL_SYMBOL_CACHE_RETRY;
    }
    rtl_symbol_cache_run_media_to(state, pos);
    *sample_out = sample;
    return RTL_SYMBOL_CACHE_READY;
}

static inline int
rtl_symbol_cache_profile(dsd_state* state, int output_kind, int channel_profile, int symbol_rate_hz, int levels,
                         uint32_t generation) {
    if (!state) {
        return 0;
    }
    if (state->rtl_symbol_cache_output_kind != output_kind || state->rtl_symbol_cache_channel_profile != channel_profile
        || state->rtl_symbol_cache_symbol_rate_hz != symbol_rate_hz || state->rtl_symbol_cache_levels != levels
        || state->rtl_symbol_cache_generation != generation) {
        rtl_symbol_cache_reset_pending(state);
        /* The samples cached for the old stream or profile are dropped: symbols are no measure across the seam, also
           when a flush lands between reads and this refresh, ahead of any take, is the first to meet it (issue #729). */
        dsd_state_begin_symbol_epoch(state);
        state->rtl_symbol_cache_output_kind = output_kind;
        state->rtl_symbol_cache_channel_profile = channel_profile;
        state->rtl_symbol_cache_symbol_rate_hz = symbol_rate_hz;
        state->rtl_symbol_cache_levels = levels;
        state->rtl_symbol_cache_generation = generation;
        return 1;
    }
    return 0;
}

static inline void
rtl_symbol_cache_clear(dsd_state* state) {
    if (!state) {
        return;
    }
    rtl_symbol_cache_reset_pending(state);
    state->rtl_symbol_cache_output_kind = 0;
    state->rtl_symbol_cache_channel_profile = 0;
    state->rtl_symbol_cache_symbol_rate_hz = 0;
    state->rtl_symbol_cache_levels = 0;
    state->rtl_symbol_cache_generation = 0;
    rtl_symbol_cache_clear_media(state);
}

#ifdef DSD_NEO_TEST_HOOKS
int
dsd_symbol_test_auto_center_step_direction(int e_ema, int deadband, int* run_dir, int* run_len, int* dir_out) {
    if (!run_dir || !run_len || !dir_out) {
        return 0;
    }
    return maybe_auto_center_step_direction(e_ema, deadband, run_dir, run_len, dir_out);
}

int
dsd_symbol_test_rtl_cache_and_center_contract(int out_values[10]) {
    if (!out_values) {
        return 0;
    }

    int center = -5;
    clamp_symbol_center_to_margin(&center, 10);
    out_values[0] = center;
    center = 99;
    clamp_symbol_center_to_margin(&center, 10);
    out_values[1] = center;

    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    out_values[2] = rtl_symbol_cache_profile(&state, RTL_STREAM_OUTPUT_SYMBOL_CQPSK_LOCAL, 3, 4800, 4, 0U);
    out_values[3] = rtl_symbol_cache_profile(&state, RTL_STREAM_OUTPUT_SYMBOL_CQPSK_LOCAL, 3, 4800, 4, 0U);
    out_values[4] = state.rtl_symbol_cache_output_kind;
    out_values[5] = state.rtl_symbol_cache_symbol_rate_hz;

    state.rtl_symbol_cache[0] = 1.25f;
    state.rtl_symbol_cache[1] = -2.5f;
    state.rtl_symbol_cache_len = 2;
    state.rtl_symbol_cache_pos = 0;
    state.rtl_symbol_cache_generation = 0U;
    float sample = 0.0f;
    out_values[6] = rtl_symbol_cache_pop(&state, 0U, &sample);
    out_values[7] = (int)lrintf(sample * 100.0f);
    out_values[8] = state.rtl_symbol_cache_pos;
    rtl_symbol_cache_clear(&state);
    out_values[9] = state.rtl_symbol_cache_len + state.rtl_symbol_cache_output_kind + state.rtl_symbol_cache_levels;
    return 10;
}

/* The symbol clock epoch across RTL cache profile refreshes: a first profile, the same again, and a new stream
   generation under it. */
int
dsd_symbol_test_rtl_flush_epochs(unsigned int out_epochs[3]) {
    if (!out_epochs) {
        return 0;
    }
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    (void)rtl_symbol_cache_profile(&state, RTL_STREAM_OUTPUT_SYMBOL_CQPSK_LOCAL, 3, 4800, 4, 7U);
    out_epochs[0] = state.symbol_clock_epoch;
    (void)rtl_symbol_cache_profile(&state, RTL_STREAM_OUTPUT_SYMBOL_CQPSK_LOCAL, 3, 4800, 4, 7U);
    out_epochs[1] = state.symbol_clock_epoch;
    (void)rtl_symbol_cache_profile(&state, RTL_STREAM_OUTPUT_SYMBOL_CQPSK_LOCAL, 3, 4800, 4, 8U);
    out_epochs[2] = state.symbol_clock_epoch;
    return 3;
}
#endif

/*
 * An I/Q replay's read hands out samples of one demod block's batch, published with the stream generation and the
 * profile the block ran on (dsd_rtl_stream_metrics_hook_replay_batch()). The decoder paces the demod, so a RESET, a
 * profile the SPS hunt asked for and a CQPSK toggle all land while the decoder waits in that read, and the first batch
 * after each always carries labels the caller has not seen. Labelled with what the caller saw before the read, it would
 * be dropped every time: at once for a new generation, at the next refresh for a new profile. It is the new stream's
 * first output, not an old one, so the cache keeps it under the batch's own labels and asks the caller to follow them
 * before the first sample is taken (RTL_SYMBOL_CACHE_REFRESH). A batch the stream has moved on from since it was
 * published (a flush the decoder asked for) is still dropped: the pop checks the batch's generation, and the caller's
 * refresh drops a cache whose labels the stream no longer carries. The batch's media span goes with its samples, so
 * each one the cache hands out runs the decode clock to its own capture time (rtl_symbol_cache_pop()), and so does the
 * centre it was captured on, which the reader notes with each sample (dsd_opts_note_iq_replay_center(), issue #575; a
 * live fill holds none).
 *
 * A batch of the monitor output is dropped, as a live read's is: that output is read one sample at a time outside the
 * cache, and the refresh tells a move off a direct output by the kind the cache still holds.
 */
static int
rtl_symbol_cache_fill_replay_batch(dsd_state* state, int got, const dsd_rtl_stream_replay_batch* batch, int output_kind,
                                   int channel_profile, int symbol_rate_hz, int levels, uint32_t* generation,
                                   uint32_t read_generation, float* sample_out) {
    const int direct = rtl_direct_output_active(batch->output_kind);
    if (!direct) {
        if (generation) {
            *generation = batch->generation;
        }
        rtl_symbol_cache_reset_pending(state);
        return RTL_SYMBOL_CACHE_RETRY;
    }
    int batch_channel_profile = batch->channel_profile;
    int batch_symbol_rate_hz = batch->symbol_rate_hz;
    int batch_levels = batch->levels;
    rtl_symbol_profile_labels(direct, &batch_channel_profile, &batch_symbol_rate_hz, &batch_levels);

    state->rtl_symbol_cache_len = got;
    state->rtl_symbol_cache_pos = 0;
    state->rtl_symbol_cache_output_kind = batch->output_kind;
    state->rtl_symbol_cache_channel_profile = batch_channel_profile;
    state->rtl_symbol_cache_symbol_rate_hz = batch_symbol_rate_hz;
    state->rtl_symbol_cache_levels = batch_levels;
    state->rtl_symbol_cache_generation = batch->generation;
    state->rtl_symbol_cache_media_start_ns = batch->media_start_ns;
    state->rtl_symbol_cache_media_duration_ns = batch->media_duration_ns;
    state->rtl_symbol_cache_media_count = batch->output_count;
    state->rtl_symbol_cache_media_first_index = batch->first_index;
    state->rtl_symbol_cache_center_hz = batch->center_frequency_hz;
    /* A gap the capture recorded before this batch reaches the decoder at its first sample: the samples the cache
       handed out before it were all of earlier batches. */
    state->rtl_symbol_cache_boundary_seq = batch->boundary_seq;
    rtl_symbol_cache_publish_pending(state);
    if (batch->generation != read_generation || batch->output_kind != output_kind
        || batch_channel_profile != channel_profile || batch_symbol_rate_hz != symbol_rate_hz
        || batch_levels != levels) {
        return RTL_SYMBOL_CACHE_REFRESH;
    }
    return rtl_symbol_cache_pop(state, batch->generation, sample_out);
}

/* What an empty refill read (@p read_rc) reports: a yield, a hunt read's idle bound, else nothing read. */
static inline int
rtl_symbol_cache_empty_status(int read_rc) {
    if (read_rc == DSD_RTL_READ_YIELD) {
        return RTL_SYMBOL_CACHE_YIELD;
    }
    if (read_rc == DSD_RTL_READ_EMPTY) {
        return RTL_SYMBOL_CACHE_WAITS;
    }
    return read_rc == DSD_RTL_READ_IDLE ? RTL_SYMBOL_CACHE_IDLE : RTL_SYMBOL_CACHE_EMPTY;
}

/* The refill's read. A hunt's (@p wants DSD_RTL_READ_WANT_IDLE_BOUND, issue #834) may come back DSD_RTL_READ_IDLE;
   any other reads as it always has. */
static inline int
rtl_symbol_cache_read(dsd_state* state, int wants, int* got) {
    if (wants != 0) {
        return dsd_rtl_stream_io_hook_read_ex2(state, state->rtl_symbol_cache, NULL, DSD_RTL_SYMBOL_CACHE_CAP, got,
                                               wants);
    }
    return dsd_rtl_stream_io_hook_read(state, state->rtl_symbol_cache, DSD_RTL_SYMBOL_CACHE_CAP, got);
}

static int
rtl_symbol_cache_refill(dsd_state* state, int output_kind, int channel_profile, int symbol_rate_hz, int levels,
                        uint32_t* generation, uint32_t expected_generation, float* sample_out, int wants) {
    int got = 0;
    uint32_t read_generation = generation ? *generation : expected_generation;
    const int read_rc = rtl_symbol_cache_read(state, wants, &got);
    if (read_rc < 0 || got <= 0) {
        rtl_symbol_cache_reset_pending(state);
        return rtl_symbol_cache_empty_status(read_rc);
    }
    if (got > DSD_RTL_SYMBOL_CACHE_CAP) {
        got = DSD_RTL_SYMBOL_CACHE_CAP;
    }

    dsd_rtl_stream_replay_batch batch;
    if (dsd_rtl_stream_metrics_hook_replay_batch(&batch) == 1) {
        return rtl_symbol_cache_fill_replay_batch(state, got, &batch, output_kind, channel_profile, symbol_rate_hz,
                                                  levels, generation, read_generation, sample_out);
    }

    /* A live read carries no labels. A generation that moved while it waited may have flushed what it returned, so the
       batch is dropped; a profile that moved is only seen at the next refresh, which drops the rest. The stream's
       discontinuity count is read after the read: the stream moves it before any sample past a gap can be read, so a
       read that returned one sees it moved, and the gap is raised before any of the read's samples is handed out. */
    state->rtl_symbol_cache_boundary_seq = dsd_rtl_stream_metrics_hook_discontinuity_seq();
    uint32_t fill_generation = dsd_rtl_stream_metrics_hook_stream_generation();
    if (fill_generation != read_generation) {
        if (generation) {
            *generation = fill_generation;
        }
        rtl_symbol_cache_reset_pending(state);
        return RTL_SYMBOL_CACHE_RETRY;
    }

    state->rtl_symbol_cache_len = got;
    state->rtl_symbol_cache_pos = 0;
    state->rtl_symbol_cache_output_kind = output_kind;
    state->rtl_symbol_cache_channel_profile = channel_profile;
    state->rtl_symbol_cache_symbol_rate_hz = symbol_rate_hz;
    state->rtl_symbol_cache_levels = levels;
    state->rtl_symbol_cache_generation = generation ? *generation : fill_generation;
    rtl_symbol_cache_clear_media(state);
    rtl_symbol_cache_publish_pending(state);
    return rtl_symbol_cache_pop(state, read_generation, sample_out);
}

/* @p wants: what a refill's live read asks for (DSD_RTL_READ_WANT_IDLE_BOUND for a hunt read, issue #834; else 0). */
static int
rtl_symbol_cache_take(dsd_state* state, int output_kind, int channel_profile, int symbol_rate_hz, int levels,
                      uint32_t* generation, float* sample_out, int wants) {
    if (!state || !sample_out) {
        return RTL_SYMBOL_CACHE_EMPTY;
    }

    uint32_t current_generation = dsd_rtl_stream_metrics_hook_stream_generation();
    if (generation && current_generation != *generation) {
        *generation = current_generation;
        rtl_symbol_cache_reset_pending(state);
        return RTL_SYMBOL_CACHE_RETRY;
    }
    uint32_t expected_generation = generation ? *generation : current_generation;
    int pop_status = rtl_symbol_cache_pop(state, expected_generation, sample_out);
    if (pop_status != RTL_SYMBOL_CACHE_EMPTY) {
        return pop_status;
    }

    return rtl_symbol_cache_refill(state, output_kind, channel_profile, symbol_rate_hz, levels, generation,
                                   expected_generation, sample_out, wants);
}
#endif

static inline short
symbol_scale_pcm_i16(short s, int input_volume_multiplier) {
    if (input_volume_multiplier > 1) {
        int v = (int)s * input_volume_multiplier;
        if (v > 32767) {
            v = 32767;
        } else if (v < -32768) {
            v = -32768;
        }
        return (short)v;
    }
    return s;
}

static inline unsigned int
symbol_analog_block_size(const dsd_opts* opts, const dsd_state* state, unsigned int analog_out_cap) {
    unsigned int analog_block = analog_out_cap;
    if (opts->audio_in_type == AUDIO_IN_RTL) {
#ifdef USE_RADIO
        unsigned int Fs = 0;
        if (state->rtl_ctx) {
            Fs = dsd_rtl_stream_metrics_hook_output_rate_hz();
        }
        if (Fs > 0) {
            analog_block = (unsigned int)(((uint64_t)Fs * 20 + 999) / 1000);
            if (analog_block < 320) {
                analog_block = 320;
            } else if (analog_block > 4000) {
                analog_block = 4000;
            }
            if (analog_block > analog_out_cap) {
                analog_block = analog_out_cap;
            }
        }
#endif
    }
    /* Never past the buffers the block fills (analog_out_f, analog_out_flags), whatever capacity the caller passed. */
    const unsigned int buffer_cap =
        (unsigned int)(sizeof(state->analog_out_flags) / sizeof(state->analog_out_flags[0]));
    if (analog_block > buffer_cap) {
        analog_block = buffer_cap;
    }
    return analog_block;
}

/* The block in int16, each sample scaled by @p gain (dsd_analog_sink_write()'s gain); analog_out_f is left as it is. A
   gain of 1.0 leaves every sample exactly as it was. */
static inline void
symbol_convert_analog_block_to_i16(dsd_state* state, unsigned int analog_block, double gain) {
    for (unsigned int i = 0; i < analog_block; i++) {
        state->analog_out[i] = float_to_int16_clip((float)(gain * (double)state->analog_out_f[i]));
    }
}

#ifdef DSD_NEO_TEST_HOOKS
unsigned int
dsd_symbol_test_convert_analog_block_to_i16(const float* input, short* output, unsigned int count) {
    if (!input || !output) {
        return 0U;
    }
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    unsigned int cap = (unsigned int)(sizeof(state.analog_out_f) / sizeof(state.analog_out_f[0]));
    unsigned int n = count < cap ? count : cap;
    for (unsigned int i = 0; i < n; i++) {
        state.analog_out_f[i] = input[i];
    }
    symbol_convert_analog_block_to_i16(&state, n, 1.0);
    for (unsigned int i = 0; i < n; i++) {
        output[i] = state.analog_out[i];
    }
    return n;
}
#endif

/* The audio input's level from the monitor block, all of it. A block that may hold samples of the stream before an
   input switch or reconnect (analog_block_streams_mixed: it spans the change, or is the first to begin after it)
   publishes no level and no warning: its level would be partly the old input's, which the switch dropped with its
   warning's cooldown (dsd_input_level_forget()). It still sets the level squelch's power, which judges this block
   (symbol_unsynced_audio_allowed()). */
static inline void
symbol_update_unsynced_input_power(dsd_opts* opts, dsd_state* state, unsigned int analog_block) {
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        return;
    }
    dsd_input_level_snapshot snapshot;
    if (dsd_input_level_metrics_from_pcm_f32_i16_scale(state->analog_out_f, analog_block, 1U,
                                                       DSD_INPUT_LEVEL_SOURCE_PCM, &snapshot)
        != 0) {
        return;
    }
    if (state->analog_block_streams_mixed) {
        dsd_input_level_note_power(opts, &snapshot);
    } else {
        dsd_input_level_publish(opts, state, &snapshot, DSD_INPUT_LEVEL_NOTIFY_ALL);
    }
}

#ifdef DSD_NEO_TEST_HOOKS
static void (*g_symbol_test_raw_wav_sync)(void) = NULL;

void
dsd_symbol_test_set_raw_wav_sync(void (*sync)(void)) {
    g_symbol_test_raw_wav_sync = sync;
}
#endif

/* Sync the unsynced raw WAV to disk after a block. */
static inline void
symbol_sync_unsynced_raw_wav(SNDFILE* wav) {
#ifdef DSD_NEO_TEST_HOOKS
    if (g_symbol_test_raw_wav_sync) {
        g_symbol_test_raw_wav_sync();
        return;
    }
#endif
    sf_write_sync(wav);
}

/* The rate the block runs at, as received-tone detection reads it. */
static inline int
symbol_analog_audio_rate_hz(const dsd_opts* opts) {
#ifdef USE_RADIO
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        const unsigned int rtl_rate = dsd_rtl_stream_metrics_hook_output_rate_hz();
        if (rtl_rate > 0U) {
            return (int)rtl_rate;
        }
    }
#endif
    const int rate = dsd_opts_current_input_timing_rate(opts);
    return rate > 0 ? rate : 48000;
}

/* The rate the finished analog block ran at, or 0 when it mixes samples collected at two rates: a rate change that
   landed while it filled, which announces no reception boundary (issue #633). Such a block neither plays nor goes to
   the -6 WAV: at either rate, part of it would play at the wrong speed. */
static inline int
symbol_analog_block_rate_hz(const dsd_opts* opts, const dsd_state* state) {
    const int rate_hz = symbol_analog_audio_rate_hz(opts);
    if (state->analog_block_mixed != 0 || (state->analog_block_rate_hz > 0 && state->analog_block_rate_hz != rate_hz)) {
        return 0;
    }
    return rate_hz;
}

/* dsd_state::analog_block_streams_mixed: the block is the first to begin after a stream change, or the change landed
   inside it. Either publishes no level. */
enum { SYMBOL_BLOCK_AFTER_STREAM_CHANGE = 1U, SYMBOL_BLOCK_STREAM_CHANGED = 2U };

/* A block starts filling: the rate it runs at and what that rate is keyed on (issue #633), the reception the audio
   chain notes for it (dsd_analog_audio_block_begin()), and the analog sinks' gap bookkeeping. @p rtl_generation is the
   RTL stream generation of the samples (0 off RTL input). */
static inline void
symbol_analog_block_begin(const dsd_opts* opts, dsd_state* state, uint32_t rtl_generation) {
    /* The first block to begin after a new stream started (its generation moved since the last block's sample, or
       inside the block before: SYMBOL_BLOCK_STREAM_CHANGED) may hold what the old one left: a TCP reconnect hands back
       the old connection's resampler tail under the new generation, a few dozen samples. It publishes no level, as the
       block the change landed in does not (symbol_analog_block_track_rate()). */
    const int block_seen = state->analog_block_rate_hz > 0; /* 0 until the run's first block begins */
    state->analog_block_streams_mixed = block_seen
                                                && (state->analog_block_streams_mixed == SYMBOL_BLOCK_STREAM_CHANGED
                                                    || opts->pcm_input_generation != state->analog_block_pcm_gen
                                                    || rtl_generation != state->analog_block_rtl_gen)
                                            ? SYMBOL_BLOCK_AFTER_STREAM_CHANGE
                                            : 0U;
    state->analog_block_rate_hz = symbol_analog_audio_rate_hz(opts);
    state->analog_block_rate_gen = opts->input_rate_generation;
    state->analog_block_pcm_gen = opts->pcm_input_generation;
    state->analog_block_rtl_gen = rtl_generation;
    state->analog_block_mixed = 0;
    dsd_analog_audio_block_begin(opts, state, DSD_ANALOG_AUDIO_CHAIN_MONITOR);
    dsd_analog_sink_block_begin(state);
    dsd_analog_rx_block_begin(opts, state);
}

/* Every collected sample: whether the input rate may have moved since the block's last sample (a PCM rate commit, a new
   PCM input stream, or a new RTL stream generation). Only then is the rate read, and a sample at another rate than the
   block's marks it mixed. A provisional rate a transaction restored before this sample was read never does. */
static inline void
symbol_analog_block_track_rate(const dsd_opts* opts, dsd_state* state, uint32_t rtl_generation) {
    if (opts->input_rate_generation == state->analog_block_rate_gen
        && opts->pcm_input_generation == state->analog_block_pcm_gen && rtl_generation == state->analog_block_rtl_gen) {
        return;
    }
    if (symbol_analog_audio_rate_hz(opts) != state->analog_block_rate_hz) {
        state->analog_block_mixed = 1;
    }
    if (opts->pcm_input_generation != state->analog_block_pcm_gen || rtl_generation != state->analog_block_rtl_gen) {
        state->analog_block_streams_mixed = SYMBOL_BLOCK_STREAM_CHANGED;
    }
    state->analog_block_rate_gen = opts->input_rate_generation;
    state->analog_block_pcm_gen = opts->pcm_input_generation;
    state->analog_block_rtl_gen = rtl_generation;
}

/* What the block's samples are, for the audio chain's gain that takes the reference signal to the reference level and
   the -6 raw WAV's int16 scale (issue #643): on an RTL input, the FSK discriminator output when the symbol cache holds
   that kind (the -8 source monitor under digital decoding; symbol_refresh_rtl_profile() empties the block when the
   output moves), else monitor audio; PCM otherwise. */
static inline dsd_analog_audio_source
symbol_analog_audio_source(const dsd_opts* opts, const dsd_state* state) {
#ifdef USE_RADIO
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        return state->rtl_symbol_cache_output_kind == RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR_LOCAL
                   ? DSD_ANALOG_AUDIO_SOURCE_RTL_FSK
                   : DSD_ANALOG_AUDIO_SOURCE_RTL_MONITOR;
    }
#else
    (void)opts;
    (void)state;
#endif
    return DSD_ANALOG_AUDIO_SOURCE_PCM16;
}

/* The -6 raw WAV as an analog sink. */
typedef struct {
    SNDFILE* wav;
} symbol_raw_wav_sink;

static void
symbol_raw_wav_sink_write(const void* ctx, const short* samples, size_t count) {
    const symbol_raw_wav_sink* sink = (const symbol_raw_wav_sink*)ctx;
    symbol_write_wav_short_block(sink->wav, samples, (sf_count_t)count, "symbol raw WAV");
}

/* The -6 raw WAV gets each block at the analog sink rate (issue #633): as it is when the block already runs at that
   rate, converted otherwise, and not at all when the block mixes two rates (@p block_hz 0). It is written at int16
   scale (issue #643): RTL monitor audio, at the monitor's 1/pi output scale, is scaled to the level a PCM input at the
   reference has, less what the stream scaled it by since its de-emphasis changed (issue #1183), and the FSK
   discriminator output and PCM input are written as they are. The block itself is not
   touched: received-tone detection and the monitor read it after. */
static inline void
symbol_write_raw_wav_block(const dsd_opts* opts, dsd_state* state, unsigned int count, int block_hz) {
    if (block_hz <= 0) {
        dsd_analog_sink_break(state);
        return;
    }
    const int sink_hz = dsd_opts_analog_sink_rate_hz(opts);
    const symbol_raw_wav_sink sink = {opts->wav_out_raw};
    const dsd_analog_audio_source source = symbol_analog_audio_source(opts, state);
    double gain = dsd_analog_audio_int16_scale(source);
#ifdef USE_RADIO
    if (source == DSD_ANALOG_AUDIO_SOURCE_RTL_MONITOR) {
        gain /= dsd_rtl_stream_metrics_hook_monitor_deemph_scale();
    }
#endif
    if (block_hz == sink_hz
        || dsd_analog_sink_write(opts, state, DSD_ANALOG_SINK_RAW_WAV, state->analog_out_f, count, gain, block_hz,
                                 sink_hz, symbol_raw_wav_sink_write, &sink)
               == DSD_ANALOG_SINK_NATIVE) {
        symbol_convert_analog_block_to_i16(state, count, gain);
        symbol_write_wav_short_block(opts->wav_out_raw, state->analog_out, count, "symbol raw WAV");
    }
}

/* -6 records the input in every mode: NXDN, dPMR and M17 noise is held back downstream by their CRC confirmation
   gates, not by leaving it out of the recording. */
static inline void
symbol_write_unsynced_raw_wav(dsd_opts* opts, dsd_state* state, unsigned int analog_block, int block_hz) {
    if (opts->wav_out_raw != NULL) {
        symbol_write_raw_wav_block(opts, state, analog_block, block_hz);
        symbol_sync_unsynced_raw_wav(opts->wav_out_raw);
    }
}

/* The monitor gate: the squelch open over the block, the monitor on, no digital carrier flagged and audio out on.
 * Nothing plays while a retune is unresolved (dsd_trunk_tuning_pending_request()): in flight, when the front end still
 * delivers the channel being left, or failed after the scanner had moved on, when it delivers a channel other than the
 * one the scanner shows, until a later retune lands or the scan ends -- the same gate that holds back digital frames.
 * Nor, on the analog monitor of either kind, from a block that began before a retune or reset, or before the tap
 * started, or that a boundary the tap has not read past yet leaves the old channel's (issues #524, #526). Nor while
 * the tone policy is still checking the reception or has rejected it (issue #527): this is the one sink point, so the
 * local stream and the UDP analog socket mute together; the -6 raw WAV, written above, is not gated. */
static inline int
symbol_unsynced_audio_allowed(const dsd_opts* opts, const dsd_state* state) {
    /* Under the auto squelch the level gate is off and each sample carries its own gate (symbol_apply_sink_gate()). */
    if (!dsd_squelch_level_open(opts) || opts->monitor_input_audio != 1 || state->carrier != 0
        || opts->audio_out != 1) {
        return 0;
    }
    return dsd_trunk_tuning_pending_request() == 0U && !dsd_analog_rx_block_straddles_boundary(opts, state)
           && dsd_analog_tone_gate_passes(dsd_analog_tone_gate_in_force(opts, state));
}

typedef struct {
    const dsd_opts* opts;
    dsd_state* state;
    /* Nonzero only while the audible-audio stamp is armed and the block is analog reception an output takes
       (symbol_write_unsynced_audio(), issue #574): each write that hands the output samples notes the stamp. */
    int stamp;
} symbol_monitor_sink;

/* The monitor sink: the local raw stream, the UDP analog socket, or in the analog-only modes the -o - descriptor
   (dsd_audio_sink_monitor_takes_fd(), issue #659). The audible-audio stamp is noted here, where samples reach the
   output, so a block the converter mutes (a rate it cannot take, no memory for it) notes nothing. */
static void
symbol_monitor_sink_write(const void* ctx, const short* samples, size_t count) {
    const symbol_monitor_sink* sink = (const symbol_monitor_sink*)ctx;
    if (sink->stamp && count > 0U) {
        dsd_audio_activity_note();
    }
    if (sink->opts->audio_out_type == 0) {
        (void)dsd_audio_sink_write_device(DSD_AUDIO_SINK_RAW, sink->opts->audio_raw_out, samples, count);
    }
    if (sink->opts->audio_out_type == 8) {
        dsd_udp_audio_hook_blast_analog(sink->opts, sink->state, count * sizeof(short), samples);
    }
    if (dsd_audio_sink_monitor_takes_fd(sink->opts)) {
        (void)dsd_audio_sink_write_fd(sink->opts->audio_out_fd, samples, count * sizeof(short), sizeof(short));
    }
}

static inline int symbol_unsynced_carrier_active(const dsd_opts* opts, const dsd_state* state);

/* Whether the block the monitor sink is about to play is analog reception the app plays (issue #574): the FM or AM
   monitor's, not the -8 source monitor's during digital decoding, on the carrier the tap holds open with the tone
   policy passing it (symbol_unsynced_carrier_active()), and under the auto squelch with at least one sample its own
   gate hears, so the fade-out the sink writes after the gate closes is not. Provenance, never level: an unmodulated
   carrier counts. Asked only while the audible-audio stamp is armed. */
static int
symbol_unsynced_block_audible(const dsd_opts* opts, const dsd_state* state, unsigned int analog_block) {
    if (!dsd_analog_monitor_tap_active(opts) || !symbol_unsynced_carrier_active(opts, state)) {
        return 0;
    }
    if (!dsd_squelch_flags_in_force(opts, state)) {
        return 1;
    }
    for (unsigned int i = 0; i < analog_block; i++) {
        if (dsd_squelch_gate_open(opts, state, state->analog_out_flags[i])) {
            return 1;
        }
    }
    return 0;
}

/* The block goes to the monitor sink at the analog sink rate (issue #633): as it is when it already runs at that rate,
   converted otherwise. */
static inline void
symbol_write_unsynced_audio(const dsd_opts* opts, dsd_state* state, unsigned int analog_block, int block_hz) {
    /* The stamp follows the shared output rule, which for the monitor is the sink below: it feeds the raw fd only in
       the analog-only modes. The sink notes it when it writes samples (symbol_monitor_sink_write()). */
    const int takes_fd = dsd_audio_sink_monitor_takes_fd(opts);
    const int stamp = dsd_audio_activity_armed() && dsd_audio_activity_output_plays(opts, opts->audio_raw_out, takes_fd)
                      && symbol_unsynced_block_audible(opts, state, analog_block);
    const symbol_monitor_sink sink = {opts, state, stamp};
    const int sink_hz = dsd_opts_analog_sink_rate_hz(opts);
    const int has_sink = (opts->audio_out_type == 0 && opts->audio_raw_out) || opts->audio_out_type == 8 || takes_fd;
    /* Synchronous playback can hold the decoder for the block's playing time; that is not
       time spent waiting for input, which received-tone detection measures (issue #522). */
    dsd_analog_rx_playback_begin(state);
    if (!has_sink || block_hz == sink_hz
        || dsd_analog_sink_write(opts, state, DSD_ANALOG_SINK_MONITOR, state->analog_out_f, analog_block, 1.0, block_hz,
                                 sink_hz, symbol_monitor_sink_write, &sink)
               == DSD_ANALOG_SINK_NATIVE) {
        symbol_convert_analog_block_to_i16(state, analog_block, 1.0);
        symbol_monitor_sink_write(&sink, state->analog_out, analog_block);
    }
    dsd_analog_rx_playback_end(state);
}

/* Whether the block is carrier activity for the scanner's hold. The analog monitor's carrier, FM or AM (issue #524),
 * is the receive tap's (squelch open above its level floor, through its 200 ms hangover, at every input rate, dropped
 * at every retune and while one is unresolved), whether or not the block is played: -o null and a muted UI hold the
 * row too (issue #526). Under the tone policy (issue #527) only traffic it passes is activity
 * (dsd_analog_tone_gate_passes()): a rejected carrier never holds the row, and one still being checked stamps nothing
 * either, so a check its carrier ends before a verdict leaves no hangtime tail behind it (the -Y scanner holds the row
 * by the verdict alone while the check runs, and while allowed traffic is on air, since this stamp comes only as a
 * block ends and a verdict can pass the traffic part-way through one). The -8 source monitor under digital decoding
 * keeps its old rule, the carrier it plays, which is none while a retune is unresolved. Either way the channel a
 * retune leaves, or one a failed retune left the receiver on, never holds the row the scanner shows: its hangtime runs
 * out and the scanner tunes on. */
static inline int
symbol_unsynced_carrier_active(const dsd_opts* opts, const dsd_state* state) {
    if (opts->monitor_input_audio != 1 || state->carrier != 0) {
        return 0;
    }
    if (dsd_analog_monitor_tap_active(opts)) {
        return dsd_analog_rx_carrier_open_now(opts, state)
               && dsd_analog_tone_gate_passes(dsd_analog_tone_gate_in_force(opts, state));
    }
    return opts->audio_out == 1 && dsd_squelch_level_open(opts) && dsd_trunk_tuning_pending_request() == 0U;
}

/* Stamp carrier activity: the -Y hangtime anchor, unless the scan has yet to enter its first row
   (dsd_state::scan_y_opening_stay, issue #1195), and, off a tuned trunked voice channel, the voice anchor. */
static inline void
symbol_stamp_unsynced_carrier(const dsd_opts* opts, dsd_state* state) {
    if (!symbol_unsynced_carrier_active(opts, state)) {
        return;
    }
    if (opts->trunk_enable != 1 && !state->scan_y_opening_stay) {
        state->last_cc_sync_time = dsd_decode_time();
        state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    }
    if (!(opts->trunk_enable == 1 && opts->trunk_is_tuned == 1)) {
        state->last_vc_sync_time = dsd_decode_time();
        state->last_vc_sync_time_m = dsd_decode_now_mono_s();
    }
}

static inline void
symbol_output_unsynced_analog(const dsd_opts* opts, dsd_state* state, unsigned int analog_block, int allowed,
                              int block_hz) {
    if (allowed) {
        symbol_write_unsynced_audio(opts, state, analog_block, block_hz);
    }
    symbol_stamp_unsynced_carrier(opts, state);
}

/* Whether sample @p i of the block is one the AGC may learn from (issue #518): past the block's ineligible @p prefix
   (issue #668), the block qualified reception (@p learn, symbol_finalize_unsynced_analog_block()), and under the auto
   or PCM noise squelch the sample's own gate open. */
static inline int
symbol_sample_learns(const dsd_opts* opts, const dsd_state* state, unsigned int i, int learn, unsigned int prefix,
                     int per_sample) {
    return i >= prefix && learn && (!per_sample || dsd_squelch_gate_open(opts, state, state->analog_out_flags[i]));
}

/* The monitor's voice band-pass, legacy filters and gain stage (dsd_analog_audio_process_runs_f()), once over the
   block, each sample with its learn flag (symbol_sample_learns()): the AGC learns from exactly the qualified reception,
   whether or not it plays or records, holds over the rest and rolls back at a close. The filters run over every
   sample, so they hold no stale history when the block plays. The block's ineligible @p prefix, which the tone policy
   had not passed yet (issue #668), never learns. A block that straddles a retune or reset, which never plays, is
   partly the old channel's: the chain drops it rather than filter it into the state the next channel starts from, and
   starts over with the next block (it also starts over at a new stream or tuning generation by itself, which covers the
   -8 source monitor, where no tap tracks the boundary). */
static void
symbol_run_unsynced_chain(const dsd_opts* opts, dsd_state* state, unsigned int analog_block, int learn, int discard,
                          unsigned int prefix, int per_sample) {
    const dsd_analog_audio_source source = symbol_analog_audio_source(opts, state);
    const int rate_hz = symbol_analog_audio_rate_hz(opts);
    if (discard) {
        (void)dsd_analog_audio_process_f(opts, state, DSD_ANALOG_AUDIO_CHAIN_MONITOR, state->analog_out_f, analog_block,
                                         source, rate_hz, DSD_ANALOG_AUDIO_DISCARD);
        return;
    }
    uint8_t learns[sizeof(state->analog_out_flags) / sizeof(state->analog_out_flags[0])] = {0};
    const unsigned int n = analog_block < (unsigned int)sizeof learns ? analog_block : (unsigned int)sizeof learns;
    for (unsigned int i = 0; i < n; i++) {
        learns[i] = (uint8_t)symbol_sample_learns(opts, state, i, learn, prefix, per_sample);
    }
    (void)dsd_analog_audio_process_runs_f(opts, state, DSD_ANALOG_AUDIO_CHAIN_MONITOR, state->analog_out_f, n, source,
                                          rate_hz, 0U, learns);
}

/* Whether sample @p i of the block plays under the auto squelch: past the block's ineligible @p prefix (issue #668),
   the block's gate and the sample's own. */
static inline int
symbol_sample_heard(const dsd_opts* opts, const dsd_state* state, unsigned int i, int allowed, unsigned int prefix) {
    return i >= prefix && allowed && dsd_squelch_gate_open(opts, state, state->analog_out_flags[i]);
}

/* The sink gate's ramp-in up to 1 (5 ms at the block rate), per sample. */
static float
symbol_sink_ramp_step(const dsd_opts* opts) {
    return (float)(1.0 / ((double)symbol_analog_audio_rate_hz(opts) * 0.005));
}

/* The monitor sink under the auto squelch: after every filter, each sample's gain ramps toward 1 while it is heard and
   toward 0 while not (5 ms up, 10 ms down, in samples), so a closed stretch is exact silence and no edge clicks. The
   block's ineligible @p prefix (issue #668), already silence, is the block gate's: the samples after it ramp in from
   silence. @p ramp_end is how far a ramp-in carried from the block before ran on into this one
   (dsd_analog_call_block::ramp_end). Returns 1 when any sample of the block is heard at all, which the block is written
   for. */
static int
symbol_apply_sink_gate(const dsd_opts* opts, dsd_state* state, unsigned int analog_block, int allowed,
                       unsigned int prefix, size_t* ramp_end) {
    *ramp_end = 0U;
    if (!allowed) {
        /* The block gate rejected the whole block (a muted output, digital sync, a retune still landing, the tone
           policy): none of it plays, not even a fade, as under a level squelch, and the next open sample ramps in. */
        state->analog_sink_gain = 0.0f;
        return 0;
    }
    const float up = symbol_sink_ramp_step(opts);
    const float down = (float)(1.0 / ((double)symbol_analog_audio_rate_hz(opts) * 0.010));
    float gain = prefix > 0U ? 0.0f : state->analog_sink_gain;
    int carried = gain > 0.0f && gain < 1.0f;
    int any = 0;
    for (unsigned int i = prefix; i < analog_block; i++) {
        const int heard = symbol_sample_heard(opts, state, i, allowed, prefix);
        if (heard) {
            gain = fminf(1.0f, gain + up);
        } else {
            gain = fmaxf(0.0f, gain - down);
        }
        state->analog_out_f[i] *= gain;
        any |= gain > 0.0f;
        if (carried) {
            *ramp_end = heard ? i + 1U : i;
            carried = heard && gain < 1.0f;
        }
    }
    state->analog_sink_gain = gain;
    return any;
}

/* The speaker's fade-in after blocks processed only for the per-transmission recording (@p processing without
   @p allowed): the recording heard them at the sink gate's gain, so the speaker, shut meanwhile, ramps in on its own
   over the gate's 5 ms when it opens. A block neither plays nor records leaves the ramp to the sink gate, which starts
   over from silence itself. Runs after the recording has the block. */
static void
symbol_apply_speaker_ramp(const dsd_opts* opts, dsd_state* state, unsigned int analog_block, int allowed,
                          int processing) {
    if (!allowed) {
        state->analog_speaker_ramp = processing ? 1U : 0U;
        state->analog_speaker_gain = 0.0f;
        return;
    }
    if (!state->analog_speaker_ramp) {
        return;
    }
    const float up = (float)(1.0 / ((double)symbol_analog_audio_rate_hz(opts) * 0.005));
    float gain = state->analog_speaker_gain;
    for (unsigned int i = 0; i < analog_block; i++) {
        gain = fminf(1.0f, gain + up);
        state->analog_out_f[i] *= gain;
    }
    state->analog_speaker_gain = gain;
    state->analog_speaker_ramp = gain < 1.0f ? 1U : 0U;
}

static inline void
symbol_reset_analog_buffers(dsd_state* state) {
    DSD_MEMSET(state->analog_out_f, 0, sizeof(state->analog_out_f));
    DSD_MEMSET(state->analog_out, 0, sizeof(state->analog_out));
    DSD_MEMSET(state->analog_out_flags, 0, sizeof(state->analog_out_flags));
    state->analog_sample_counter = 0;
    /* The next block starts at its first sample for received-tone detection too (issue #522), also when this drops
       one part-way through: dsd_symbol_analog_block_reset() and a receive-family switch landing. */
    dsd_analog_rx_block_restart(state);
}

void
dsd_symbol_analog_block_reset(dsd_state* state) {
    if (!state) {
        return;
    }
    symbol_reset_analog_buffers(state);
    /* The part-collected block is dropped: the analog sinks start over (issue #633). */
    dsd_analog_sink_break(state);
}

#ifdef USE_RADIO
/* Drop a part-collected analog block: the samples after it do not follow on from it. Only the radio stream paths
   (USE_RADIO) drop one. */
static inline void
symbol_drop_analog_block(dsd_state* state) {
    if (state->analog_sample_counter > 0) {
        symbol_reset_analog_buffers(state);
        dsd_analog_sink_break(state);
    }
}
#endif

/* Before a sample joins the analog block: a block starting notes what it begins under (symbol_analog_block_begin()), a
   block filling checks the sample's rate against its own (symbol_analog_block_track_rate()). */
static inline void
symbol_analog_block_collect(const dsd_opts* opts, dsd_state* state, uint32_t rtl_generation) {
    if (state->analog_sample_counter == 0) {
        symbol_analog_block_begin(opts, state, rtl_generation);
    } else {
        symbol_analog_block_track_rate(opts, state, rtl_generation);
    }
}

/* What the block is to the engine's analog call (DSD_ANALOG_CALL_*, issue #756): @p reception as it stands, and of the
   rest a block the call cannot span (one dropped at a boundary, trunking, digital sync, no monitor tap, a channel the
   tap has not read yet, a rejected tone) from one it may hold through (the carrier closed, or its tone still checked).
   A tone still checked under an open carrier is PENDING, which a reception not yet a call counts as its lead-in (issue
   #667). Only a block that is no reception pays for the checks, the boundaries' read last. */
static int
symbol_analog_call_input(const dsd_opts* opts, const dsd_state* state, int discard, int reception) {
    if (reception) {
        return DSD_ANALOG_CALL_RECEPTION;
    }
    if (discard || opts->trunk_enable != 0 || state->carrier != 0 || !dsd_analog_monitor_tap_active(opts)) {
        return DSD_ANALOG_CALL_BREAK;
    }
    const int gate = dsd_analog_tone_gate_in_force(opts, state);
    if (gate == DSD_ANALOG_TONE_GATE_REJECTED || !dsd_analog_rx_boundaries_current(opts, state)) {
        return DSD_ANALOG_CALL_BREAK;
    }
    if (gate == DSD_ANALOG_TONE_GATE_PENDING && dsd_trunk_tuning_pending_request() == 0U
        && dsd_analog_rx_carrier_open_now(opts, state)) {
        return DSD_ANALOG_CALL_PENDING;
    }
    return DSD_ANALOG_CALL_HOLDABLE;
}

/* Whether the block is the analog call's reception, as the per-call recording writes it: on the analog monitor (FM or
   AM, issue #667 D8), no trunking, digital carrier or retune unresolved, the tap's carrier open now (its hangover
   included) and the tone policy passing it. */
static inline int
symbol_unsynced_reception(const dsd_opts* opts, const dsd_state* state, int discard) {
    return !discard && dsd_analog_monitor_tap_active(opts) && opts->trunk_enable == 0 && state->carrier == 0
           && dsd_trunk_tuning_pending_request() == 0U && dsd_analog_rx_carrier_open_now(opts, state)
           && dsd_analog_tone_gate_passes(dsd_analog_tone_gate_in_force(opts, state));
}

/* What the finalize step decided for the block. */
typedef struct {
    int block_hz;
    int allowed;
    int discard;
    int processing;
    /* The block is qualified reception the AGC may learn from (issue #518): the gate's terms that judge the reception,
       not its output (the monitor switch, audio out, mute and -P left out), so what a recording or the speaker gets
       does not depend on them. */
    int learn;
    /* The block's first samples the tone policy had not passed yet (issue #668), which neither play nor teach the
       gain stage: 0 unless the block ends under a passing gate after a verdict that did not pass part-way through it. */
    unsigned int prefix;
} symbol_analog_block_plan;

/* The ineligible start of a block that ends under a passing tone gate (issue #668): its samples before the read whose
   verdict passed it. A block that ends under a gate that does not pass neither plays nor records at all, and one the
   chain drops starts nothing. With one tap read per block, as at 48 kHz, it is always 0. */
static inline unsigned int
symbol_ineligible_prefix(const dsd_opts* opts, const dsd_state* state, unsigned int eligible_from, int discard) {
    if (discard || eligible_from == 0U || !dsd_analog_tone_gate_passes(dsd_analog_tone_gate_in_force(opts, state))) {
        return 0U;
    }
    return eligible_from;
}

/* The ineligible prefix is silence before any sink, the NFM call's included. */
static inline void
symbol_silence_ineligible_prefix(dsd_state* state, unsigned int prefix) {
    if (prefix > 0U) {
        DSD_MEMSET(state->analog_out_f, 0, (size_t)prefix * sizeof(state->analog_out_f[0]));
    }
}

/* Whether the NFM call wants each block before the sink gate too: -P records with a pre-roll (issue #668) on the FM
   monitor, no trunking, as the engine's ring follows. An AM call has no pre-roll: its level squelch opens without the
   noise squelch's delay (issue #667). */
static inline int
symbol_call_wants_heard(const dsd_opts* opts) {
    return opts->dmr_stereo_wav && opts->analog_record_preroll_ms > 0 && opts->trunk_enable == 0
           && dsd_analog_tone_detection_active(opts);
}

/* The flags path (the auto squelch, or the PCM noise squelch): the chain per run, the sink gate per sample, then the
   NFM call, the speaker's own ramp and the monitor sink. */
static void
symbol_finish_flagged_block(dsd_opts* opts, dsd_state* state, unsigned int analog_block,
                            const symbol_analog_block_plan* plan, dsd_analog_call_block* call) {
    symbol_run_unsynced_chain(opts, state, analog_block, plan->learn, plan->discard, plan->prefix, 1);
    if (plan->discard) {
        state->analog_sink_gain = 0.0f;
    }
    symbol_silence_ineligible_prefix(state, plan->prefix);
    if (symbol_call_wants_heard(opts)) {
        DSD_MEMCPY(state->analog_heard_f, state->analog_out_f, (size_t)analog_block * sizeof(state->analog_out_f[0]));
        call->heard = state->analog_heard_f;
    }
    const int heard =
        symbol_apply_sink_gate(opts, state, analog_block, plan->processing, plan->prefix, &call->ramp_end);
    /* The level path's ramp is its own: it does not run on into a level block after a squelch change. */
    state->analog_level_ramp = 0U;
    dsd_frame_sync_hook_analog_call_block(opts, state, call);
    symbol_apply_speaker_ramp(opts, state, analog_block, plan->allowed, plan->processing);
    symbol_output_unsynced_analog(opts, state, analog_block, heard && plan->allowed, plan->block_hz);
}

/* Whether the level path ramps the block in (issue #668): a block that plays or records, after a tone verdict part-way
   through it or one before it whose ramp has not reached full level yet. */
static inline int
symbol_level_ramp_runs(const dsd_state* state, const symbol_analog_block_plan* plan) {
    return plan->processing && !plan->discard && (plan->prefix > 0U || state->analog_level_ramp);
}

/* The level path's ramp-in after a block's ineligible start (issue #668): the samples after it ramp up from silence
   over the sink gate's 5 ms, as under the auto squelch, so the speaker and a recording that goes on through the block
   do not step from silence to full level; a ramp still running at the block's end runs on into the next. A block that
   neither plays nor records, or is dropped, ends it. Returns how far a ramp the block before began ran on into this one
   (dsd_analog_call_block::ramp_end). */
static size_t
symbol_apply_level_ramp(const dsd_opts* opts, dsd_state* state, unsigned int analog_block,
                        const symbol_analog_block_plan* plan) {
    if (!symbol_level_ramp_runs(state, plan)) {
        state->analog_level_ramp = 0U;
        return 0U;
    }
    if (plan->prefix > 0U) {
        state->analog_level_gain = 0.0f;
    }
    const float up = symbol_sink_ramp_step(opts);
    float gain = state->analog_level_gain;
    unsigned int i = plan->prefix;
    for (; i < analog_block && gain < 1.0f; i++) {
        gain = fminf(1.0f, gain + up);
        state->analog_out_f[i] *= gain;
    }
    state->analog_level_gain = gain;
    state->analog_level_ramp = gain < 1.0f ? 1U : 0U;
    return plan->prefix > 0U ? 0U : i;
}

/* The level path: the chain over the block, its ramp-in after a tone verdict inside it, then the NFM call and the
   monitor sink. No sink gate runs, so the block before it is the block itself, unless the ramp runs: then a copy from
   before the ramp. */
static void
symbol_finish_level_block(dsd_opts* opts, dsd_state* state, unsigned int analog_block,
                          const symbol_analog_block_plan* plan, dsd_analog_call_block* call) {
    symbol_run_unsynced_chain(opts, state, analog_block, plan->learn, plan->discard, plan->prefix, 0);
    symbol_silence_ineligible_prefix(state, plan->prefix);
    if (symbol_call_wants_heard(opts)) {
        call->heard = state->analog_out_f;
        if (symbol_level_ramp_runs(state, plan)) {
            DSD_MEMCPY(state->analog_heard_f, state->analog_out_f,
                       (size_t)analog_block * sizeof(state->analog_out_f[0]));
            call->heard = state->analog_heard_f;
        }
    }
    call->ramp_end = symbol_apply_level_ramp(opts, state, analog_block, plan);
    dsd_frame_sync_hook_analog_call_block(opts, state, call);
    symbol_output_unsynced_analog(opts, state, analog_block, plan->allowed, plan->block_hz);
}

/* Whether the block is qualified reception the AGC may learn from (issue #518, plan.learn): it runs at one rate and
   does not straddle a boundary, the squelch is open over it (each sample's own gate joins it under the auto or PCM
   noise squelch), no digital carrier is flagged, no retune is unresolved, and the tone policy passes it. The monitor
   switch, audio out, a mute and -P are output choices and stay out of it. */
static inline int
symbol_unsynced_block_learns(const dsd_opts* opts, const dsd_state* state, const symbol_analog_block_plan* plan) {
    return plan->block_hz > 0 && !plan->discard && dsd_squelch_level_open(opts) && state->carrier == 0
           && dsd_trunk_tuning_pending_request() == 0U
           && dsd_analog_tone_gate_passes(dsd_analog_tone_gate_in_force(opts, state));
}

static inline void
symbol_finalize_unsynced_analog_block(dsd_opts* opts, dsd_state* state, unsigned int analog_block) {
    symbol_analog_block_plan plan;
    /* 0 for a block that mixes two rates (issue #633): dropped as a block that straddles a boundary is. */
    plan.block_hz = symbol_analog_block_rate_hz(opts, state);
    /* The block's end in wall time, which the NFM recording is stamped from (issue #668): read before any file I/O
       here, since the raw WAV's write and sync to disk can hold the decoder. Only while -P records. */
    const double wall_end_s = opts->dmr_stereo_wav ? dsd_decode_now_realtime_s() : 0.0;
    symbol_update_unsynced_input_power(opts, state, analog_block);
    symbol_write_unsynced_raw_wav(opts, state, analog_block, plan.block_hz);
    /* Received-tone detection (issue #522) reads the rest of the block here, while it is still
       raw: the voice band-pass below runs in place and takes every CTCSS tone 40 dB down (and a
       DCS signal about 32 dB). It only reads, so the audio that follows is unchanged. */
    dsd_analog_rx_tap_flags(opts, state, state->analog_out_f, state->analog_out_flags, analog_block);
    /* One gate decision for the block, taken after the tap and before the gain stage. While the
       flags carry the gate (dsd_squelch_flags_in_force()) each sample's own gate joins it. */
    plan.allowed = plan.block_hz > 0 && symbol_unsynced_audio_allowed(opts, state);
    plan.discard = plan.block_hz <= 0 || dsd_analog_rx_block_straddles_boundary(opts, state);
    if (plan.block_hz <= 0) {
        dsd_analog_sink_break(state);
    }
    const int reception = symbol_unsynced_reception(opts, state, plan.discard);
    plan.processing = plan.allowed || (reception && opts->dmr_stereo_wav);
    plan.learn = symbol_unsynced_block_learns(opts, state, &plan);
    /* The tone policy's verdict as each read of the block published it (issue #668): the samples before the one that
       passed it are cut from what plays and records, at read precision, and neither play nor teach the gain stage. */
    const unsigned int eligible_from = dsd_analog_rx_block_eligible_from(opts, state, analog_block);
    plan.prefix = symbol_ineligible_prefix(opts, state, eligible_from, plan.discard);
    dsd_analog_call_block call = {
        .samples = state->analog_out_f,
        .heard = NULL,
        .count = analog_block,
        .sample_rate = plan.block_hz,
        .input = symbol_analog_call_input(opts, state, plan.discard, reception),
        .eligible_from = eligible_from,
        .ramp_end = 0U,
        .qualified_carrier = dsd_analog_rx_block_qualified_carrier(opts, state),
        .found_carrier = dsd_analog_rx_block_found_carrier(state),
        .wall_end_s = wall_end_s,
    };
    if (dsd_squelch_flags_in_force(opts, state)) {
        symbol_finish_flagged_block(opts, state, analog_block, &plan, &call);
    } else {
        symbol_finish_level_block(opts, state, analog_block, &plan, &call);
    }
    symbol_reset_analog_buffers(state);
}

#ifdef DSD_NEO_TEST_HOOKS
unsigned int
dsd_symbol_test_finalize_unsynced_analog_block(dsd_opts* opts, dsd_state* state, const float* input,
                                               unsigned int count) {
    if (!opts || !state || !input) {
        return 0U;
    }
    const unsigned int cap = (unsigned int)(sizeof(state->analog_out_f) / sizeof(state->analog_out_f[0]));
    const unsigned int n = count < cap ? count : cap;
    symbol_analog_block_begin(opts, state, 0U);
    for (unsigned int i = 0; i < n; i++) {
        state->analog_out_f[i] = input[i];
    }
    state->analog_sample_counter = (int)n;
    symbol_finalize_unsynced_analog_block(opts, state, n);
    return n;
}

unsigned int
dsd_symbol_test_finalize_unsynced_analog_block_flags(dsd_opts* opts, dsd_state* state, const float* input,
                                                     const uint8_t* flags, unsigned int count) {
    if (!opts || !state || !input || !flags) {
        return 0U;
    }
    const unsigned int cap = (unsigned int)(sizeof(state->analog_out_flags) / sizeof(state->analog_out_flags[0]));
    const unsigned int n = count < cap ? count : cap;
    symbol_analog_block_begin(opts, state, 0U);
    for (unsigned int i = 0; i < n; i++) {
        state->analog_out_f[i] = input[i];
        state->analog_out_flags[i] = flags[i];
    }
    state->analog_sample_counter = (int)n;
    symbol_finalize_unsynced_analog_block(opts, state, n);
    return n;
}
#endif

static inline void
symbol_process_unsynced_analog(dsd_opts* opts, dsd_state* state, unsigned int analog_out_cap, float sample,
                               uint8_t flag) {
    unsigned int analog_block = symbol_analog_block_size(opts, state, analog_out_cap);
    if (analog_block == 0) {
        return;
    }
    if ((unsigned int)state->analog_sample_counter >= analog_block) {
        state->analog_sample_counter = (int)analog_block - 1;
    }
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        /* Audio input carries no flags of its own: the PCM noise squelch's, where it runs (issue #628). */
        flag = dsd_analog_rx_pcm_squelch_sample(opts, state, sample);
    }
    state->analog_out_flags[state->analog_sample_counter] = flag;
    state->analog_out_f[state->analog_sample_counter++] = sample;
    /* Received-tone detection (issue #522) reads the raw block as it fills, so its verdicts keep
       pace with the input however long the block is: 960 samples are 384 ms at 2500 Hz. Every
       sample is offered, the one that completes the block too, so detection that starts on
       that sample hears only it and not the block that began before it. */
    dsd_analog_rx_tap_partial_flags(opts, state, state->analog_out_f, state->analog_out_flags,
                                    (unsigned int)state->analog_sample_counter);
    if ((unsigned int)state->analog_sample_counter == analog_block) {
        symbol_finalize_unsynced_analog_block(opts, state, analog_block);
    }
}

#ifdef DSD_NEO_TEST_HOOKS
void
dsd_symbol_test_push_unsynced_analog_sample(dsd_opts* opts, dsd_state* state, float sample) {
    if (!opts || !state) {
        return;
    }
    const unsigned int cap = (unsigned int)(sizeof(state->analog_out) / sizeof(state->analog_out[0]));
    symbol_analog_block_collect(opts, state, 0U);
    symbol_process_unsynced_analog(opts, state, cap, sample, 0U);
}

void
dsd_symbol_test_push_unsynced_analog_sample_flag(dsd_opts* opts, dsd_state* state, float sample, uint8_t flag) {
    if (!opts || !state) {
        return;
    }
    const unsigned int cap = (unsigned int)(sizeof(state->analog_out) / sizeof(state->analog_out[0]));
    symbol_analog_block_collect(opts, state, 0U);
    symbol_process_unsynced_analog(opts, state, cap, sample, flag);
}

void
dsd_symbol_test_push_unsynced_analog_sample_rtl(dsd_opts* opts, dsd_state* state, float sample,
                                                uint32_t rtl_generation) {
    if (!opts || !state) {
        return;
    }
    const unsigned int cap = (unsigned int)(sizeof(state->analog_out) / sizeof(state->analog_out[0]));
    symbol_analog_block_collect(opts, state, rtl_generation);
    symbol_process_unsynced_analog(opts, state, cap, sample, 0U);
}
#endif

static inline void
symbol_process_synced_analog(dsd_opts* opts, dsd_state* state, unsigned int analog_out_cap, float sample) {
    int analog_max_index = (int)analog_out_cap - 1;
    if (state->analog_sample_counter > analog_max_index) {
        state->analog_sample_counter = analog_max_index;
    }
    state->analog_out_f[state->analog_sample_counter++] = sample;
    if ((unsigned int)state->analog_sample_counter == analog_out_cap) {
        if (opts->wav_out_raw != NULL) {
            symbol_write_raw_wav_block(opts, state, analog_out_cap, symbol_analog_block_rate_hz(opts, state));
            sf_write_sync(opts->wav_out_raw);
        }
        symbol_reset_analog_buffers(state);
    }
}

static inline void
symbol_process_analog_capture(dsd_opts* opts, dsd_state* state, const symbol_work_ctx* work, int have_sync) {
#ifdef USE_RADIO
    /* Samples that are not collected leave a hole in a part-collected block: it is dropped, and the analog sinks start
       over (issue #633), as at a receive-family switch (symbol_refresh_rtl_profile()). */
    if (work->rtl_symbol_rate_output) {
        symbol_drop_analog_block(state);
        return;
    }
    /* The analog family's block is monitor audio. Between a switch into that family and the demod thread applying it
       at its next block boundary, the front end still delivers the digital family's discriminator output: that is
       not collected, or the block would play it as monitor audio (the switch ends it at the boundary, see
       symbol_refresh_rtl_profile()). */
    if (work->rtl_direct_output && dsd_opts_is_analog_family(opts)) {
        symbol_drop_analog_block(state);
        return;
    }
    /* Nor, on the monitor output, while the front end runs a monitor other than the one the decoder is configured for:
       the other analog kind's (a switch between FM and AM, issue #582), or none (the analog family on a typed digital
       scan row's channel, which a -Y leave back to Analog or AM puts the monitor back from). The decoder commits such
       a change at once; the front end follows at the demod thread's next block boundary, clearing the output ring and
       publishing its new monitor before that monitor's first sample. Until then the decoder reads another profile's
       audio, a whole block of it when it has a backlog to catch up on, and a block with no boundary in it is one the
       received-tone tap cannot mute (dsd_analog_rx_block_straddles_boundary()). A block part-collected from it is
       dropped too, whichever path changed the decoder. A digital decoder on the monitor output collects what it reads,
       as the -8 source monitor always has. */
    if (!work->rtl_direct_output && work->rtl_monitor_kind != SYMBOL_MONITOR_UNKNOWN && dsd_opts_is_analog_family(opts)
        && work->rtl_monitor_kind != opts->analog_demod) {
        symbol_drop_analog_block(state);
        return;
    }
    const uint32_t rtl_generation = opts->audio_in_type == AUDIO_IN_RTL ? work->rtl_sample_generation : 0U;
#else
    const uint32_t rtl_generation = 0U;
#endif
    /* A block that starts filling notes the reception it begins in for the audio chain, so a block that runs across a
       retune is told from one wholly after it (dsd_analog_audio_process_f()), and the rate it runs at (issue #633). */
    symbol_analog_block_collect(opts, state, rtl_generation);
    float sample = work->sample;
#ifdef USE_RADIO
    /* The FSK discriminator output is not clipped (fsk_modem.h): noise reaches several times the PCM range. The block
       is audio, int16 in the -6 raw WAV, so it takes those samples saturated there, as EDACS's analog voice does. */
    if (work->rtl_fsk_discriminator_output) {
        sample = fminf(fmaxf(sample, -32768.0f), 32767.0f);
    }
#endif
    if (have_sync == 0) {
        symbol_process_unsynced_analog(opts, state, work->analog_out_cap, sample, work->sample_flag);
    } else if (have_sync == 1) {
        symbol_process_synced_analog(opts, state, work->analog_out_cap, sample);
    }
}

static inline void
symbol_close_audio_in_file(dsd_opts* opts) {
    if (opts == NULL || opts->audio_in_file == NULL) {
        return;
    }
    sf_close(opts->audio_in_file);
    opts->audio_in_file = NULL;
}

static inline int
symbol_stop_after_shutdown(float* sample_out) {
    if (dsd_exitflag_load() != 1) {
        return 0;
    }
    if (sample_out != NULL) {
        *sample_out = 0.0f;
    }
    return 1;
}

enum { SYMBOL_INPUT_WAIT_SLICE_MS = 100 };

/* A hunt read got no input for its bound (issue #834): a silent PCM input for a stream pause, a live RTL read that came
   back DSD_RTL_READ_IDLE, an idle analog monitor. Under a scan (trunk scan or -Y owns the tuner) the pass ends as a
   dead-air pass does, with the scan-idle interruption, which does not stand: the hunt returns no sync and the engine
   loop runs its tick and noCarrier(), which decide what the scan does. Returns 1 when it raised it. Asked only once a
   read came back empty, so a stream that delivers costs nothing. */
static int
symbol_hunt_idle_ends_pass(const dsd_opts* opts, dsd_state* state) {
    if (!dsd_frame_sync_hook_scan_owns_hunt(opts, state)) {
        return 0;
    }
    dsd_state_raise_input_interrupt(state, DSD_INTERRUPT_SCAN_IDLE);
    return 1;
}

/* The file or TCP input ended, and the session goes on with the Pulse input (issue #634). That switch replaces the input
   under the decoder, so it is the engine's to make between frames, under the tick guard (dsd_engine_input_fallback()):
   the frame being decoded finishes on silence, and a frame-sync hunt read leaves the hunt for it at once. */
static int
symbol_input_ended(dsd_state* state, const symbol_work_ctx* work, float* sample_out) {
    state->input_fallback_pending = 1;
    *sample_out = 0.0f;
    if (work->hunting) {
        state->input_interrupted = 1;
        return 0;
    }
    return 1;
}

/* A bounded PCM read: 1 with a sample, 0 when the input ended, -1 when none came within the timeout. */
typedef int (*symbol_pcm_read_wait_fn)(dsd_opts* opts, int16_t* out, unsigned int timeout_ms);

static int symbol_wait_pcm_sample(dsd_opts* opts, dsd_state* state, const symbol_work_ctx* work, int16_t* out,
                                  symbol_pcm_read_wait_fn read_wait);

/* A PCM sample as the decoder takes it: scaled by the input volume, then through the staged resampler when the input
   rate needs it. */
static inline void
symbol_take_pcm_sample(dsd_opts* opts, int16_t s, float* sample_out) {
    *sample_out = (float)symbol_scale_pcm_i16(s, opts->input_volume_multiplier);
    if (dsd_pcm_input_uses_staged_resampler(opts)) {
        dsd_pcm_input_stage_resample(opts, *sample_out);
        *sample_out = opts->input_upsample_buf[opts->input_upsample_pos++];
    }
}

static int
symbol_stdin_read_wait(dsd_opts* opts, int16_t* out, unsigned int timeout_ms) {
    return dsd_pcm_stream_read_wait(opts->audio_in_stdin, out, timeout_ms);
}

/* stdin waits in bounded slices as UDP does (issue #667 D12): a source that stops sending (rtl_fm -l while squelched
   writes nothing) leaves the hunt for the engine's tick, which ends a stalled analog call on time. */
static inline int
symbol_read_sample_stdin(dsd_opts* opts, dsd_state* state, float* sample_out, const symbol_work_ctx* work) {
    if (symbol_stop_after_shutdown(sample_out)) {
        return 0;
    }
    if (opts->audio_in_stdin == NULL) {
        dsd_request_shutdown(opts, state);
        return 0;
    }

    int16_t s = 0;
    const int got = symbol_wait_pcm_sample(opts, state, work, &s, symbol_stdin_read_wait);
    *sample_out = 0.0f;
    if (got < 0) {
        return 0;
    }
    if (got == 0) {
        if (dsd_pcm_input_take_staged_tail_sample(opts, sample_out, 1)) {
            return 1;
        }
        dsd_pcm_stream_close(opts->audio_in_stdin);
        opts->audio_in_stdin = NULL;
        dsd_request_shutdown(opts, state);
        return 0;
    }
    symbol_take_pcm_sample(opts, s, sample_out);
    return 1;
}

static inline int
symbol_read_sample_wav(dsd_opts* opts, dsd_state* state, float* sample_out, const symbol_work_ctx* work) {
    if (symbol_stop_after_shutdown(sample_out)) {
        return 0;
    }
    if (opts->audio_in_file == NULL) {
        if (state->input_fallback_pending) {
            return symbol_input_ended(state, work, sample_out);
        }
        dsd_request_shutdown(opts, state);
        return 0;
    }

    short s = 0;
    sf_count_t result = sf_read_short(opts->audio_in_file, &s, 1);
    s = symbol_scale_pcm_i16(s, opts->input_volume_multiplier);
    *sample_out = (float)s;
    if (result == 0) {
        if (dsd_pcm_input_take_staged_tail_sample(opts, sample_out, 1)) {
            return 1;
        }
        symbol_close_audio_in_file(opts);
        DSD_FPRINTF(stderr, "\nEnd of %s\n", opts->audio_in_dev);
        /* Deliberately still the frontend kind, not dsd_telemetry_is_active(): the
         * question here is whether an interactive terminal session is driving this
         * process and would expect to keep going on live input after the file runs
         * out, not whether anything is consuming telemetry. A GUI or embedding host
         * gets the headless answer -- end of input ends the run -- and re-runs the
         * engine itself when it wants another source. */
        if (opts->audio_out_type == 0 && dsd_opts_frontend_active(opts)) {
            return symbol_input_ended(state, work, sample_out);
        }
        dsd_request_shutdown(opts, state);
        return 0;
    }
    if (dsd_pcm_input_uses_staged_resampler(opts)) {
        dsd_pcm_input_stage_resample(opts, *sample_out);
        *sample_out = opts->input_upsample_buf[opts->input_upsample_pos++];
    }
    return 1;
}

#ifdef USE_RADIO
static inline void
symbol_maybe_publish_rtl_input_level(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || opts->audio_in_type != AUDIO_IN_RTL) {
        return;
    }
    if ((state->symbolcnt & 0x3FU) != 0) {
        return;
    }
    dsd_input_level_publish_radio(opts, state);
}

/* The monitor the front end publishes it runs (symbol_work_ctx::rtl_monitor_kind), read on the monitor output once per
   getSymbol(). The demod thread clears the output ring before it publishes a new monitor, so no sample of the old one
   is read under the new answer. A sample of the new one read under the old answer (the switch landing part-way
   through a symbol) is only dropped. */
static inline int
rtl_symbol_monitor_kind(void) {
    int kind = 0;
    if (dsd_rtl_stream_metrics_hook_analog_profile(&kind, NULL, NULL) == 1) {
        return kind;
    }
    return dsd_rtl_stream_metrics_hook_analog_family_active() ? SYMBOL_MONITOR_OFF_PROFILE : SYMBOL_MONITOR_UNKNOWN;
}

static inline int
symbol_refresh_rtl_profile(dsd_state* state, symbol_work_ctx* work) {
    if (!work) {
        return 0;
    }
    /* The output the previous refresh saw: the cache keeps a direct output's kind, and is cleared to 0 on the monitor
       output (and before the first refresh). */
    const int was_direct = (state && state->rtl_symbol_cache_output_kind != 0) ? 1 : 0;
    work->rtl_direct_output =
        rtl_symbol_current_profile(&work->rtl_output_kind, &work->rtl_channel_profile, &work->rtl_symbol_rate_hz,
                                   &work->rtl_symbol_levels, &work->rtl_stream_generation);
    work->rtl_symbol_rate_output =
        (work->rtl_direct_output && rtl_symbol_rate_output_active(work->rtl_output_kind)) ? 1 : 0;
    work->rtl_fsk_discriminator_output =
        (work->rtl_direct_output && rtl_fsk_discriminator_output_active(work->rtl_output_kind)) ? 1 : 0;
    if (work->rtl_direct_output) {
        work->rtl_profile_changed |=
            rtl_symbol_cache_profile(state, work->rtl_output_kind, work->rtl_channel_profile, work->rtl_symbol_rate_hz,
                                     work->rtl_symbol_levels, work->rtl_stream_generation);
        work->rtl_monitor_kind = SYMBOL_MONITOR_UNKNOWN;
    } else {
        rtl_symbol_cache_clear(state);
        work->rtl_monitor_kind = rtl_symbol_monitor_kind();
    }
    if (state && work->rtl_direct_output != was_direct) {
        /* The front end moved between the monitor output and a direct (digital) one: a receive-family switch landed.
           Whatever the analog block part-collected came off the old output, so the next block starts with the new
           one's samples. (A stream's first direct read lands here too, with nothing collected yet.) The analog sinks
           start over too (issue #633). */
        symbol_reset_analog_buffers(state);
        dsd_analog_sink_break(state);
    }
    return work->rtl_direct_output;
}

static inline int
symbol_rtl_fsk_output_rate_hz(const dsd_opts* opts) {
    unsigned int output_rate = dsd_rtl_stream_metrics_hook_output_rate_hz();
    int output_rate_hz = output_rate > 0U ? (int)output_rate : dsd_opts_current_input_timing_rate(opts);
    return output_rate_hz > 0 ? output_rate_hz : 48000;
}

static inline int
symbol_rtl_fsk_symbol_rate_hz(const symbol_work_ctx* work) {
    return work->rtl_symbol_rate_hz > 0 ? work->rtl_symbol_rate_hz : 4800;
}

/* A new FSK discriminator stream's slicer levels, which hold until a sync word sets the protocol's own: the outer level
   at the discriminator's reference deviation (6 kHz on its fixed scale, fsk_modem.h), above any FSK protocol's peaks on
   this path, the inner/outer boundaries at two thirds of it and the references at four fifths. The hunt's timing loop
   takes no zero crossing whose sample lies above the outer level (symbol_jitter_above_center()): started at 3 kHz, a
   P25 call at 10 dB S/N lost its first HDU and LDU1 to crossings that noise had lifted past it. */
#define SYMBOL_RTL_FSK_START_OUTER_HZ DSD_FSK_DISCRIMINATOR_REFERENCE_HZ

static inline void
symbol_reset_rtl_fsk_discriminator_slicer(dsd_state* state) {
    if (!state) {
        return;
    }

    const float outer = SYMBOL_RTL_FSK_START_OUTER_HZ * DSD_FSK_DISCRIMINATOR_COUNTS_PER_HZ;
    state->center = 0.0f;
    state->min = -outer;
    state->max = outer;
    state->lmid = -outer * (2.0f / 3.0f);
    state->umid = outer * (2.0f / 3.0f);
    state->minref = -outer * 0.8f;
    state->maxref = outer * 0.8f;
    int minmax_cap = (int)(sizeof(state->minbuf) / sizeof(state->minbuf[0]));
    for (int i = 0; i < minmax_cap; i++) {
        state->minbuf[i] = state->min;
        state->maxbuf[i] = state->max;
    }
    state->midx = 0;
    dsd_state_invalidate_minmax_sums(state);
}

static inline int
symbol_reset_rtl_fsk_timing_if_needed(dsd_state* state, int output_rate_hz, int symbol_rate_hz,
                                      const symbol_work_ctx* work) {
    if (state->rtl_fsk_sps_num == output_rate_hz && state->rtl_fsk_sps_den == symbol_rate_hz
        && !work->rtl_profile_changed) {
        return 0;
    }
    state->rtl_fsk_sps_num = output_rate_hz;
    state->rtl_fsk_sps_den = symbol_rate_hz;
    state->rtl_fsk_sps_accum = 0;
    state->jitter = -1;
    dsd_symbol_timing_trace_reset(state);
    dsd_symbol_anchor_reset(state);
    symbol_reset_rtl_fsk_discriminator_slicer(state);
    return 1;
}

static inline int
symbol_rtl_fsk_whole_sps(int output_rate_hz, int symbol_rate_hz, int* rem_out) {
    int whole = output_rate_hz / symbol_rate_hz;
    int rem = output_rate_hz % symbol_rate_hz;
    if (whole < 2) {
        whole = 2;
        rem = 0;
    }
    if (whole > 64) {
        whole = 64;
        rem = 0;
    }
    *rem_out = rem;
    return whole;
}

static inline int
symbol_rtl_fsk_next_sps(dsd_state* state, int output_rate_hz, int symbol_rate_hz) {
    int rem = 0;
    int sps = symbol_rtl_fsk_whole_sps(output_rate_hz, symbol_rate_hz, &rem);
    if (rem <= 0 || state->rtl_fsk_sps_den <= 0) {
        return sps;
    }

    int accum = state->rtl_fsk_sps_accum + rem;
    if (accum >= state->rtl_fsk_sps_den) {
        sps++;
        accum -= state->rtl_fsk_sps_den;
    }
    state->rtl_fsk_sps_accum = accum;
    return sps > 64 ? 64 : sps;
}

static inline void
symbol_apply_rtl_fsk_discriminator_timing(const dsd_opts* opts, dsd_state* state, const symbol_work_ctx* work) {
    if (!opts || !state || !work) {
        return;
    }
    int output_rate_hz = symbol_rtl_fsk_output_rate_hz(opts);
    /* The SPS hunt's profile, not the front end's published rate. A hunt step only
     * queues its RTL profile request for the demod thread to apply between input
     * blocks, so the published rate lags by at least a block, live and in an I/Q
     * replay alike. Slicing on the lagging rate put the timing back on the old
     * profile after every hunt step, which frame_sync_ensure_enabled_sps_profile()
     * then read as "the hunt is on the old profile", cancelling the step and pinning
     * AUTO to 4800/4. */
    int symbol_rate_hz = dsd_frame_sync_active_profile_symbol_rate_hz(state);
    if (symbol_rate_hz <= 0) {
        symbol_rate_hz = symbol_rtl_fsk_symbol_rate_hz(work);
    }
    (void)symbol_reset_rtl_fsk_timing_if_needed(state, output_rate_hz, symbol_rate_hz, work);

    /* A span, not a timing: the recorded symbol rate stays the session's nominal one. Read once: it steps an
       accumulator. */
    const int span = symbol_rtl_fsk_next_sps(state, output_rate_hz, symbol_rate_hz);
    dsd_state_set_symbol_span(state, span, dsd_opts_symbol_center(span));
}

/* The refresh a cache take that is not READY asks for: after a RETRY, which dropped the cache, or a REFRESH, which kept
   an I/Q replay's first batch after a change. The work context follows the stream either way. A REFRESH's cache already
   carries the stream's labels, so the refresh finds no change in it to report; the change is reported all the same,
   and the timing and slicer then reset exactly as after a RETRY. */
static inline void
symbol_refresh_rtl_profile_after_take(dsd_state* state, symbol_work_ctx* work, int cache_status) {
    (void)symbol_refresh_rtl_profile(state, work);
    if (cache_status == RTL_SYMBOL_CACHE_REFRESH) {
        work->rtl_profile_changed = 1;
    }
}

/* An RTL read that returned nothing. Outside a Signal search the stream ended. A search visit bounds the read instead
   (an output that delivers nothing for 100 ms fails it), so there it is an interruption: every RTL output's reader
   leaves the frame on erasures (getSymbol()) and the engine loop services the visit's deadlines and commands. */
static inline void
symbol_rtl_read_failed(dsd_opts* opts, dsd_state* state) {
    if (dsd_signal_search_is_running(state)) {
        dsd_state_raise_input_interrupt(state, DSD_INTERRUPT_SEARCH);
    } else {
        dsd_request_shutdown(opts, state);
    }
}

/* A live read found nothing and gave way to a queued command, the device having no stream at all (issue #518 D4: a USB
   stall recovery runs, or rtl_tcp is not connected; DSD_RTL_READ_YIELD). Not a failure, and nothing of the stream is
   lost: the decoder raises the yield interruption, which stands for every symbol read until the engine loop consumes
   it and applies the command, and the frame being decoded finishes on erasures, as a Signal search leaves one. */
static inline void
symbol_rtl_read_yielded(dsd_state* state) {
    dsd_state_raise_input_interrupt(state, DSD_INTERRUPT_YIELD);
    state->symbol_replay_symbol_unusable = 1;
}

/* A hunt read the live stream bounded (DSD_RTL_READ_IDLE, issue #834): the stream delivered nothing for 100 ms, though
   it still runs. A queued command or a frontend publication a P25 watchdog tick put off takes the decoder back, with no
   reason of its own, as a silent PCM read gives way to one: the engine loop applies it and the next pass hunts on.
   Under a scan the pass ends (symbol_hunt_idle_ends_pass()). Else nothing waits on the decoder, and the read reads
   again. Returns 1 when the read leaves. Nothing of the stream is lost either way: the read found no samples. */
static int
symbol_rtl_read_idle_leaves(dsd_opts* opts, dsd_state* state) {
    /* A queued command or a put-off publication first, with a P25 watchdog beat left asked for, so no tune starts on a
       receiver the command replaces. Else the beat's tick runs here, as in a PCM read that waits; one that moved the
       chain ends the read at once (frame_sync_watchdog_tick.c). */
    if (dsd_runtime_controls_pending() || dsd_runtime_publish_pending()
        || frame_sync_service_p25_watchdog(opts, state) == FRAME_SYNC_WD_MOVED) {
        state->input_interrupted = 1;
        return 1;
    }
    return symbol_hunt_idle_ends_pass(opts, state);
}

/* An idle analog monitor's empty read (success, 0 samples): it leaves the read without a reason of its own, so the
   engine loop can expire a stalled call, and, in a hunt under a scan, ends the pass as any idle hunt read does (issue
   #834), so the engine loop also runs noCarrier() for the scan. */
static inline void
symbol_rtl_monitor_idle(const dsd_opts* opts, dsd_state* state, const symbol_work_ctx* work) {
    if (!work->hunting || !symbol_hunt_idle_ends_pass(opts, state)) {
        state->input_interrupted = 1;
    }
}

/* What the decoder's live reads ask for: for a hunt read the idle bound (issue #834) and, first, an empty output at
   once (symbol_rtl_read_waits()); nothing for a frame read, which waits for its samples. */
static inline int
symbol_rtl_read_wants(const symbol_work_ctx* work) {
    return work->hunting ? DSD_RTL_READ_WANT_IDLE_BOUND | DSD_RTL_READ_WANT_EMPTY_RETURN : 0;
}

/* A hunt read whose live read found the output empty, before it waits on the stream: a P25 watchdog beat's tick runs
   here, as before a PCM read's wait, however short the waits a slow stream makes; one that moved the chain ends the
   read at once (frame_sync_watchdog_tick.c). Returns 1 when the read leaves; else @p wants loses the empty return, so
   the read that follows waits. A buffered sample never reaches this. */
static int
symbol_rtl_read_waits(dsd_opts* opts, dsd_state* state, int* wants) {
    *wants &= ~DSD_RTL_READ_WANT_EMPTY_RETURN;
    /* A beat standing behind queued work moved nothing, and the read waits on: to the idle bound, where it gives way to
       the work (symbol_rtl_read_idle_leaves()), or to its sample, as with no beat. */
    if (frame_sync_service_p25_watchdog(opts, state) == FRAME_SYNC_WD_MOVED) {
        state->input_interrupted = 1;
        return 1;
    }
    return 0;
}

/* A hunt refill that brought no samples because the stream had none: an empty output, before the read waits
   (symbol_rtl_read_waits()), or the idle bound (symbol_rtl_read_idle_leaves()). 0 for any other status, 1 when the
   read goes on to read again, -1 when it leaves. */
static int
symbol_rtl_cache_waited(dsd_opts* opts, dsd_state* state, int cache_status, int* wants) {
    if (cache_status == RTL_SYMBOL_CACHE_WAITS) {
        return symbol_rtl_read_waits(opts, state, wants) ? -1 : 1;
    }
    if (cache_status == RTL_SYMBOL_CACHE_IDLE) {
        return symbol_rtl_read_idle_leaves(opts, state) ? -1 : 1;
    }
    return 0;
}

/* One live read of one sample for the one-sample reader, with the stream generation before it in @p read_generation.
   A hunt read that the stream bounded reads again unless it leaves (symbol_rtl_read_idle_leaves()). Returns the read's
   result: DSD_RTL_READ_IDLE only when the read left. */
static int
symbol_rtl_read_sample(dsd_opts* opts, dsd_state* state, float* sample_out, symbol_work_ctx* work,
                       uint32_t* read_generation, int* got) {
    int wants = symbol_rtl_read_wants(work);
    for (;;) {
        *read_generation = dsd_rtl_stream_metrics_hook_stream_generation();
        *got = 0;
        if (!work->hunting) {
            return dsd_rtl_stream_io_hook_read_ex(state, sample_out, &work->sample_flag, 1, got);
        }
        const int read_rc = dsd_rtl_stream_io_hook_read_ex2(state, sample_out, &work->sample_flag, 1, got, wants);
        if (read_rc == DSD_RTL_READ_EMPTY) {
            if (symbol_rtl_read_waits(opts, state, &wants)) {
                return DSD_RTL_READ_IDLE;
            }
            continue;
        }
        if (read_rc != DSD_RTL_READ_IDLE || symbol_rtl_read_idle_leaves(opts, state)) {
            return read_rc;
        }
    }
}

/* The samples a read returned come after a gap in the stream (issue #518 D5: a USB recovery, an rtl_tcp reconnect, or
   one an I/Q replay's capture recorded), whose discontinuity count is @p gap_seq. The decoder takes the count up and
   raises the stream-gap interruption, which stands for every symbol read until the engine loop consumes it and resets
   the decoding the gap cut (DSD_CARRIER_BOUNDARY_STREAM_GAP): the frame being decoded finishes on erasures, as a
   Signal search leaves one. The samples are kept, to be read once it is consumed; the analog block part-collected
   before the gap is dropped, since they do not follow on from it. */
static inline void
symbol_rtl_stream_gap(dsd_state* state, uint64_t gap_seq) {
    state->rtl_stream_gap_seq = gap_seq;
    dsd_state_raise_input_interrupt(state, DSD_INTERRUPT_STREAM_GAP);
    state->symbol_replay_symbol_unusable = 1;
    symbol_drop_analog_block(state);
}

/* Whether the sample a read that began under @p read_generation returned, which found the stream's count moved, lies
   past the gap. An I/Q replay's batch label places it there already (dsd_rtl_stream_metrics_hook_read_discontinuity_seq()
   reports the batch's count). A live stream's gap clears the output, moving the generation, before it moves the count,
   so a live sample is known past the gap only when its read began under the generation still current; one read before
   the clear, whose count check came after the gap was noted, is not. A read that waited through the clear loses its
   first sample past the gap with it, which the decoder, reset at the gap, does not miss. Returns 1 with the generation
   to hold the sample under in @p out_generation: a live sample's own, as validated here (a generation that moves after
   this check, a queued retune or another reconnect, must find the sample stale), a replay's the one current now. */
static int
symbol_rtl_read_past_gap(uint32_t read_generation, uint32_t* out_generation) {
    dsd_rtl_stream_replay_batch batch;
    if (dsd_rtl_stream_metrics_hook_replay_batch(&batch) == 1) {
        *out_generation = dsd_rtl_stream_metrics_hook_stream_generation();
        return 1;
    }
    if (read_generation != dsd_rtl_stream_metrics_hook_stream_generation()) {
        return 0;
    }
    *out_generation = read_generation;
    return 1;
}

/* One sample of the stream for the one-sample reader: the sample a read past a gap held back, once the gap is
   consumed and while the stream it came off still runs, else a read. The stream's discontinuity count is checked
   after every read, so the read that returns the first sample past a gap raises the gap and holds the sample back.
   A live gap can also complete between a read and that check (a recovery or reconnect finishing meanwhile); the
   read's sample then came off the stream before the gap and is dropped, not held (symbol_rtl_read_past_gap()).
   Returns 1 with a sample and the stream generation it belongs to in @p out_generation (a held sample's, as validated
   at its hand-out; a read's, the one current after it, as before), 0 with none. */
static int
symbol_rtl_read_one(dsd_opts* opts, dsd_state* state, float* sample_out, symbol_work_ctx* work,
                    uint32_t* out_generation) {
    if (state->rtl_gap_held) {
        state->rtl_gap_held = 0U;
        if (state->rtl_gap_held_generation == dsd_rtl_stream_metrics_hook_stream_generation()) {
            *sample_out = state->rtl_gap_held_sample;
            work->sample_flag = state->rtl_gap_held_flag;
            *out_generation = state->rtl_gap_held_generation;
            return 1;
        }
    }
    /* The generation before the read: a live sample past a gap is held only while it has not moved since. */
    uint32_t read_generation = 0U;
    int got = 0;
    const int read_rc = symbol_rtl_read_sample(opts, state, sample_out, work, &read_generation, &got);
    if (read_rc == DSD_RTL_READ_YIELD) {
        symbol_rtl_read_yielded(state);
        return 0;
    }
    if (read_rc == DSD_RTL_READ_IDLE) {
        return 0;
    }
    if (read_rc == 0 && got == 0 && dsd_analog_monitor_tap_active(opts)) {
        symbol_rtl_monitor_idle(opts, state, work);
        return 0;
    }
    if (read_rc < 0 || got != 1) {
        symbol_rtl_read_failed(opts, state);
        return 0;
    }
    const uint64_t gap_seq = dsd_rtl_stream_metrics_hook_read_discontinuity_seq(state->rtl_stream_gap_seq);
    if (gap_seq != state->rtl_stream_gap_seq) {
        uint32_t held_generation = 0U;
        if (symbol_rtl_read_past_gap(read_generation, &held_generation)) {
            state->rtl_gap_held = 1U;
            state->rtl_gap_held_sample = *sample_out;
            state->rtl_gap_held_flag = work->sample_flag;
            state->rtl_gap_held_generation = held_generation;
        }
        symbol_rtl_stream_gap(state, gap_seq);
        return 0;
    }
    *out_generation = dsd_rtl_stream_metrics_hook_stream_generation();
    return 1;
}

/* The I/Q replay centre the sample was captured on (issue #575): only a new one goes to the hook, so a sample on the
   centre already held costs one compare and no call. */
static inline void
symbol_note_replay_center(dsd_opts* opts, dsd_state* state, uint32_t center_hz) {
    if (dsd_opts_iq_replay_center_is_new(opts, center_hz)) {
        dsd_frame_sync_note_replay_center(opts, state, center_hz);
    }
}

static inline int
symbol_read_cached_rtl_sample(dsd_opts* opts, dsd_state* state, float* sample_out, symbol_work_ctx* work) {
    int wants = symbol_rtl_read_wants(work);
    for (;;) {
        int cache_status =
            rtl_symbol_cache_take(state, work->rtl_output_kind, work->rtl_channel_profile, work->rtl_symbol_rate_hz,
                                  work->rtl_symbol_levels, &work->rtl_stream_generation, sample_out, wants);
        if (cache_status == RTL_SYMBOL_CACHE_READY) {
            return 1;
        }
        const int waited = symbol_rtl_cache_waited(opts, state, cache_status, &wants);
        if (waited != 0) {
            if (waited < 0) {
                return 0;
            }
            continue;
        }
        if (cache_status == RTL_SYMBOL_CACHE_GAP) {
            symbol_rtl_stream_gap(state, state->rtl_symbol_cache_boundary_seq);
            return 0;
        }
        if (cache_status == RTL_SYMBOL_CACHE_YIELD) {
            symbol_rtl_read_yielded(state);
            return 0;
        }
        if (cache_status != RTL_SYMBOL_CACHE_RETRY && cache_status != RTL_SYMBOL_CACHE_REFRESH) {
            symbol_rtl_read_failed(opts, state);
            return 0;
        }
        work->rtl_span_restart = 1;
        dsd_state_begin_symbol_epoch(state); /* the stream flushed: symbols are no measure across it */
        symbol_refresh_rtl_profile_after_take(state, work, cache_status);
        if (!work->rtl_fsk_discriminator_output) {
            return 0;
        }
        if (work->rtl_profile_changed || state->samplesPerSymbol <= 1) {
            symbol_apply_rtl_fsk_discriminator_timing(opts, state, work);
        }
    }
}

static inline int
symbol_read_sample_rtl(dsd_opts* opts, dsd_state* state, float* sample_out, symbol_work_ctx* work) {
    if (!state->rtl_ctx) {
        dsd_request_shutdown(opts, state);
        return 0;
    }
    if (work->rtl_fsk_discriminator_output) {
        if (!symbol_read_cached_rtl_sample(opts, state, sample_out, work)) {
            return 0;
        }
        /* The cache checks each sample's batch against this generation. */
        work->rtl_sample_generation = work->rtl_stream_generation;
        opts->rtl_pwr = dsd_rtl_stream_io_hook_return_pwr(state);
        symbol_note_replay_center(opts, state, state->rtl_symbol_cache_center_hz);
        return 1;
    }
    if (!symbol_rtl_read_one(opts, state, sample_out, work, &work->rtl_sample_generation)) {
        return 0;
    }
    /* An I/Q replay's sample runs the decode clock to its capture time (issue #572) and notes the centre it was captured
       on (issue #575). */
    uint32_t replay_center_hz = 0U;
    (void)dsd_rtl_stream_metrics_hook_replay_advance_decode_clock(&replay_center_hz);
    symbol_note_replay_center(opts, state, replay_center_hz);
    opts->rtl_pwr = dsd_rtl_stream_io_hook_return_pwr(state);
    if (!work->rtl_symbol_rate_output && !work->cqpsk_symbol_rate && !work->rtl_fsk_discriminator_output) {
        *sample_out *= opts->rtl_volume_multiplier;
    }
    return 1;
}
#endif

/* The TCP reconnect gives up a backoff or a connect attempt for shutdown, and, in a frame-sync hunt, for a queued
   command (issue #634): the stream ended when its read failed, so the hunt loses nothing of it. */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    int moved;            /* a P25 tick in one of the reconnect's waits moved the chain */
    int connecting;       /* the connect is under way: its socket exists, and the server may already send on it */
    int moved_in_connect; /* a tick moved the chain while the connect was under way */
    int gave_up;          /* a cancel check answered that the reconnect gives up */
} symbol_tcp_reconnect_ctx;

static int
symbol_tcp_reconnect_cancelled_decoding(void* context) {
    symbol_tcp_reconnect_ctx* ctx = context;
    const int cancelled = dsd_exitflag_load() == 1;
    if (ctx != NULL && cancelled) {
        ctx->gave_up = 1;
    }
    return cancelled;
}

/* What a hunt's reconnect leaves for: a queued command, or a save another program held up. A publication that was put
   off waits for the server's return, or for a P25 beat (below). */
static int
symbol_reconnect_has_work(void) {
    return dsd_runtime_controls_pending() || (dsd_runtime_publish_pending() & DSD_RUNTIME_PENDING_SAVE) != 0;
}

/* A hunt's reconnect gives way to shutdown and to such work, checked first so that neither starts a tune on a
   receiver being stopped or replaced: a P25 watchdog beat then stays asked for, for the next service point. Else it
   services the beat in its backoff and connect waits (frame_sync_watchdog_tick.c), and gives way as well when the
   service defers the beat to queued work this check does not see (a put-off publication). A tick that moved the chain
   does not cancel the reconnect: the server's return has nothing to do with the receiver's tune, and a reconnect that
   started over at every move would never reach its connect while the receiver kept moving. The move is noted, and the
   read hands back before the new connection's first sample (symbol_tcp_reconnect_read()). */
static int
symbol_tcp_reconnect_cancelled_hunting(void* context) {
    symbol_tcp_reconnect_ctx* ctx = context;
    if (dsd_exitflag_load() == 1 || symbol_reconnect_has_work()) {
        if (ctx != NULL) {
            ctx->gave_up = 1;
        }
        return 1;
    }
    if (ctx == NULL) {
        return 0;
    }
    const int serviced = frame_sync_service_p25_watchdog(ctx->opts, ctx->state);
    if (serviced == FRAME_SYNC_WD_DEFERRED) {
        ctx->gave_up = 1;
        return 1;
    }
    if (serviced == FRAME_SYNC_WD_MOVED) {
        ctx->moved = 1;
        ctx->moved_in_connect |= ctx->connecting;
    }
    return 0;
}

/* A tick that retuned while the connect was under way ran before the reconnect knew the socket, so its mark measured
   no input, though the server may have accepted the connection and queued the old channel's audio on it by then. Once
   the connection is opening (dsd_input_backlog_opening()), the retune is marked again on it and held as a watchdog
   post is (dsd_frame_sync_note_off_thread_unflushed_retune()): what the connection holds now is dropped before its
   first sample is read, and what reaches it after is kept. The fail-closed side: audio of the new channel that reached
   the connection between the retune and this mark (the rest of one connect wait, which ends once the socket is
   writable) is dropped with it. */
static void
symbol_tcp_mark_connect_retune(const symbol_tcp_reconnect_ctx* context) {
    if (!context->moved_in_connect) {
        return;
    }
    dsd_input_cut cut;
    dsd_input_backlog_mark(&cut);
    dsd_frame_sync_note_off_thread_unflushed_retune(&cut);
}

/* Wait out the reconnect backoff in slices, to one deadline on the real-time clock that counts the cancel checks' own
   time too (a hunt's check services a P25 tick, which can wait on a rigctl reply). Returns 1 when the reconnect was
   cancelled meanwhile. */
static int
symbol_tcp_backoff(int backoff_ms, dsd_socket_cancel_fn cancelled, void* context) {
    const uint64_t deadline_ms = dsd_realtime_mono_ms() + (uint64_t)(backoff_ms > 0 ? backoff_ms : 0);
    for (;;) {
        if (cancelled(context)) {
            return 1;
        }
        const uint64_t now_ms = dsd_realtime_mono_ms();
        if (now_ms >= deadline_ms) {
            return 0;
        }
        const uint64_t left = deadline_ms - now_ms;
        dsd_sleep_ms((unsigned int)(left < SYMBOL_INPUT_WAIT_SLICE_MS ? left : SYMBOL_INPUT_WAIT_SLICE_MS));
        /* Expired: no further check runs, so no tick starts past the deadline. */
        if (dsd_realtime_mono_ms() >= deadline_ms) {
            return 0;
        }
    }
}

/* A cancelled reconnect: shutdown, or a hunt read that leaves for a queued command with the TCP input still
   disconnected, which the next read tries to reconnect again. */
static int
symbol_tcp_reconnect_gave_up(dsd_opts* opts, dsd_state* state) {
    if (dsd_exitflag_load() == 1) {
        dsd_request_shutdown(opts, state);
        return 0;
    }
    state->input_interrupted = 1;
    return 0;
}

static void
symbol_tcp_close(dsd_opts* opts) {
    if (opts->tcp_in_ctx) {
        dsd_net_audio_input_hook_tcp_close(opts->tcp_in_ctx);
        opts->tcp_in_ctx = NULL;
    }
    if (opts->tcp_sockfd != DSD_INVALID_SOCKET) {
        dsd_socket_close(opts->tcp_sockfd);
        opts->tcp_sockfd = DSD_INVALID_SOCKET;
    }
}

/* Reconnect the TCP input after its read failed. Returns 1 when it reconnected, 0 when it did not (the read that
   follows finds no stream), and -1 when it was cancelled (symbol_tcp_reconnect_gave_up()). An M17-only session
   (dsd_m17_only_session()) keeps trying until it reconnects or is cancelled. */
static int
symbol_tcp_reconnect(dsd_opts* opts, dsd_state* state, dsd_socket_cancel_fn cancelled,
                     symbol_tcp_reconnect_ctx* context) {
    for (;;) {
        if (dsd_exitflag_load() == 1) {
            return -1;
        }
        int backoff_ms = 300;
        const dsdneoRuntimeConfig* cfg_retry = dsd_neo_get_config();
        if (!cfg_retry) {
            dsd_neo_config_init();
            cfg_retry = dsd_neo_get_config();
        }
        if (cfg_retry && cfg_retry->tcpin_backoff_ms_is_set) {
            backoff_ms = cfg_retry->tcpin_backoff_ms;
        }
        DSD_FPRINTF(stderr, "\nConnection to TCP Server Interrupted. Trying again in %d ms.\n", backoff_ms);
        /* The stream ended, and whatever a reconnect brings may be another source: a new
           reception (issue #522). The default backoff is shorter than a pause the received-tone
           tap would notice, so the old tone would otherwise carry over onto the new connection. */
        dsd_analog_rx_reset(state);
        symbol_tcp_close(opts);
        if (symbol_tcp_backoff(backoff_ms, cancelled, context)) {
            return -1;
        }

        /* The address the connection was made to: a reconnect looks nothing up (issue #634). */
        context->connecting = 1;
        opts->tcp_sockfd =
            dsd_net_audio_input_hook_tcp_connect(opts->tcp_hostname, opts->tcp_portno, 0, cancelled, context);
        context->connecting = 0;
        if (opts->tcp_sockfd != DSD_INVALID_SOCKET) {
            /* The new connection exists: a watchdog retune marked from now on may find the old channel's audio on it,
               and is measured on it, its reader going on from that count; one marked during the backoff measured no
               input and is not this one's drop (issue #834). */
            dsd_input_backlog_opening(opts->tcp_sockfd, dsd_pcm_stream_socket_arrived);
            symbol_tcp_mark_connect_retune(context);
            opts->tcp_in_ctx = dsd_net_audio_input_hook_tcp_open(opts->tcp_sockfd, opts->wav_sample_rate);
            if (opts->tcp_in_ctx == NULL) {
                DSD_DIAG_FPRINTF(stderr, "Error, couldn't Reconnect to TCP audio input\n");
                /* No input took the opening's posts: they are not the drop of whatever opens next. */
                dsd_frame_sync_forget_unflushed_retunes();
                return 0;
            }
            /* A new stream, whatever the old one's resampler tail still returns first (issue #628). A watchdog retune
               posted before it existed is not its drop; one posted since it was opened is (issue #834). */
            dsd_opts_note_pcm_stream(opts);
            dsd_frame_sync_forget_unflushed_retunes();
            LOG_INFO("TCP Socket Reconnected Successfully.\n");
            return 1;
        }
        LOG_ERROR("TCP Socket Connection Error.\n");
        /* A connect a queued command cancelled lost no server: the read gives way to the command first. Told from the
           checks' own answers and from shutdown, never by another check, which would service a beat (a tick, and a
           rigctl round trip) after the connect's deadline. */
        if (context->gave_up || dsd_exitflag_load() == 1
            || (cancelled == symbol_tcp_reconnect_cancelled_hunting && symbol_reconnect_has_work())) {
            return -1;
        }
        if (!dsd_m17_only_session(opts)) {
            return 0;
        }
    }
}

static int
symbol_tcp_read_wait(dsd_opts* opts, int16_t* out, unsigned int timeout_ms) {
    return dsd_net_audio_input_hook_tcp_read_sample_wait(opts->tcp_in_ctx, out, timeout_ms);
}

/* The TCP connection ended (a real close or socket error, never a quiet sender: issue #667 B7). Reconnect and read the
   new connection's first sample into @p s. Returns 1 with it, 0 with @p sample_out set when the read is done (the
   staged tail's sample, a cancelled reconnect, a lost input, a wait the new connection gave up), and sets @p done. */
static int
symbol_tcp_reconnect_read(dsd_opts* opts, dsd_state* state, float* sample_out, const symbol_work_ctx* work, int16_t* s,
                          int* done) {
    *done = 1;
    if (state->input_fallback_pending) {
        return symbol_input_ended(state, work, sample_out);
    }
    const dsd_socket_cancel_fn cancelled =
        work->hunting ? symbol_tcp_reconnect_cancelled_hunting : symbol_tcp_reconnect_cancelled_decoding;
    symbol_tcp_reconnect_ctx context = {opts, state, 0, 0, 0, 0};
    const int reconnected = symbol_tcp_reconnect(opts, state, cancelled, &context);
    /* A P25 tick moved the chain while the reconnect waited: the old connection's staged tail and resampler history
       are a carrier the receiver left, and go whatever the reconnect's outcome. */
    if (context.moved) {
        dsd_opts_reset_pcm_input_state(opts);
    }
    if (reconnected < 0) {
        return symbol_tcp_reconnect_gave_up(opts, state);
    }
    if (dsd_pcm_input_take_staged_tail_sample(opts, sample_out, 1)) {
        return 1;
    }
    if (reconnected) {
        dsd_opts_reset_pcm_input_state(opts);
        /* A retune the watchdog posted once the new connection existed is its drop (the post was measured on it when
           it opened): taken before its first sample is read, not at the next symbol. */
        frame_sync_take_unflushed_retunes(opts, state);
        if (state->input_drop_pending) {
            dsd_symbol_apply_input_drop(opts, state);
        }
        if (context.moved) {
            /* The new connection's samples are the next hunt's, which takes the tuning generation and the decode time
               after the tune, as any hand-back does. */
            state->input_interrupted = 1;
            return 0;
        }
    }
    /* The new connection is waited on as any other: one that stays quiet, or sends a part of a sample, leaves the
       hunt for the engine's tick, which ends the reception the reconnect cut (dsd_engine_analog_call_due()). */
    const int got = symbol_wait_pcm_sample(opts, state, work, s, symbol_tcp_read_wait);
    if (got < 0) {
        return 0;
    }
    if (got == 0) {
        symbol_tcp_close(opts);
        DSD_DIAG_FPRINTF(stderr, "Connection to TCP Server Disconnected.\n");
        return symbol_input_ended(state, work, sample_out);
    }
    *done = 0;
    return 1;
}

static int
symbol_read_sample_tcp(dsd_opts* opts, dsd_state* state, float* sample_out, const symbol_work_ctx* work) {
    int16_t s = 0;
    const int got = symbol_wait_pcm_sample(opts, state, work, &s, symbol_tcp_read_wait);
    *sample_out = 0.0f;
    if (got < 0) {
        return 0;
    }
    if (got == 0) {
        int done = 0;
        const int taken = symbol_tcp_reconnect_read(opts, state, sample_out, work, &s, &done);
        if (done) {
            return taken;
        }
    }
    /* The first sample of a new connection is scaled like every other (issue #667 B5). */
    symbol_take_pcm_sample(opts, s, sample_out);
    return 1;
}

/* Wait for the next sample of a PCM input that may go quiet: UDP, TCP or stdin (issue #667 D12), each read through its
   bounded read (@p read_wait) in slices of SYMBOL_INPUT_WAIT_SLICE_MS. A frame-sync hunt read leaves the wait for a
   queued command (issue #634), for decoder-thread timers that are due (a startup control-channel hunt or DMR recovery,
   issue #703; an analog call past its stale deadline, or one a reset ended, issue #667), or for a frontend publication
   a P25 watchdog tick put off (dsd_runtime_publish_pending()), and under a scan for the scan's own service (issue #834,
   symbol_hunt_idle_ends_pass()), but only once the input has been silent for a stream pause, as long as the analog
   receiver takes for a boundary (DSD_ANALOG_STREAM_PAUSE_MIN_MS): the partial symbol and sync history it gives up then
   belong to a paused stream, and a shorter gap never costs a sync. The silence is counted from the first wait that came
   back empty, with nothing credited for that wait, which may have ended early. Frame decoding waits on for its samples.
   Shutdown ends the wait. Returns 1 with a sample, 0 when the input stopped, and -1 when the read left with none
   (state->input_interrupted: no reason of its own for a command, a publication or a timer, DSD_INTERRUPT_SCAN_IDLE for
   a scan). */
static int
symbol_wait_pcm_sample(dsd_opts* opts, dsd_state* state, const symbol_work_ctx* work, int16_t* out,
                       symbol_pcm_read_wait_fn read_wait) {
    /* A hunt read takes a sample already buffered at once; only one that has to wait on its transport goes on below, to
       service a P25 watchdog beat first. Frame decoding services none, so it goes straight to its bounded wait. */
    if (work->hunting) {
        const int buffered = read_wait(opts, out, 0U);
        if (buffered >= 0) {
            return buffered;
        }
    }
    uint64_t silent_since_ms = 0U;
    int silent = 0;
    for (;;) {
        /* A P25 watchdog beat's tick runs before each wait of a hunt read, however slowly the sender trickles; one that
           moved the chain ends the read at once with no sample (frame_sync_watchdog_tick.c). A beat behind queued work
           moved nothing: the read keeps its partial symbol, and gives way to the work at the stream pause below. */
        if (work->hunting && frame_sync_service_p25_watchdog(opts, state) == FRAME_SYNC_WD_MOVED) {
            state->input_interrupted = 1;
            return -1;
        }
        const int got = read_wait(opts, out, SYMBOL_INPUT_WAIT_SLICE_MS);
        if (got >= 0) {
            return got;
        }
        if (dsd_exitflag_load() == 1) {
            return -1;
        }
        if (!work->hunting) {
            continue;
        }
        const uint64_t now_ms = dsd_realtime_mono_ms();
        if (!silent) {
            silent = 1;
            silent_since_ms = now_ms;
            continue;
        }
        if (now_ms - silent_since_ms < DSD_ANALOG_STREAM_PAUSE_MIN_MS) {
            continue;
        }
        if (dsd_runtime_controls_pending() || dsd_runtime_publish_pending()
            || dsd_frame_sync_hook_decoder_ticks_due(opts, state)) {
            state->input_interrupted = 1;
            return -1;
        }
        if (symbol_hunt_idle_ends_pass(opts, state)) {
            return -1;
        }
    }
}

/* A sound card's sample within @p timeout_ms (0: only one it holds now), polled in short sleeps against a real-time
   deadline: dsd_audio_read_held() never waits, so a source that stops delivering (a suspended device, AAudio's capture
   timeout) holds the read no longer than the wait. 1 with the sample, -1 with none yet. A failed read is a silent
   sample, as dsd_audio_read()'s always was. The deadline is taken at the first miss of a read that waits, so a sample
   the card holds costs no clock read. */
enum { SYMBOL_AUDIO_POLL_MS = 2 };

static int
symbol_audio_read_wait(dsd_opts* opts, int16_t* out, unsigned int timeout_ms) {
    uint64_t deadline_ms = 0U; /* none yet; never 0 once taken, as timeout_ms is not */
    for (;;) {
        /* Only a read that waits may bring back a lost device (AAudio's reopen after a route change): the probe never
           does, and the waiting read comes after the hunt serviced what waits on it. */
        const int got = dsd_audio_read_held(opts->audio_in_stream, out, 1U, timeout_ms > 0U);
        if (got != 0) {
            if (got < 0) {
                *out = 0;
            }
            return 1;
        }
        if (timeout_ms == 0U) {
            return -1;
        }
        const uint64_t now_ms = dsd_realtime_mono_ms();
        if (deadline_ms == 0U) {
            deadline_ms = now_ms + timeout_ms;
        } else if (now_ms >= deadline_ms) {
            return -1;
        }
        dsd_sleep_ms(SYMBOL_AUDIO_POLL_MS);
    }
}

/* A sound card's sample. A hunt read takes what the device holds at once and, when it holds nothing, waits in bounded
   slices as a network input's read does (symbol_wait_pcm_sample()), servicing a P25 watchdog beat first and giving way
   as the hunt's other reads do, so a stalled source cannot hold the decoder. Frame decoding waits for its samples. */
static int
symbol_read_sample_pulse(dsd_opts* opts, dsd_state* state, float* sample_out, const symbol_work_ctx* work) {
    short s = 0;
    if (opts->audio_in_stream) {
        if (work->hunting) {
            if (symbol_wait_pcm_sample(opts, state, work, (int16_t*)&s, symbol_audio_read_wait) < 0) {
                *sample_out = 0.0f;
                return 0;
            }
        } else {
            (void)dsd_audio_read(opts->audio_in_stream, &s, 1);
        }
    }
    s = symbol_scale_pcm_i16(s, opts->input_volume_multiplier);
    *sample_out = (float)s;
    return 1;
}

static inline int
symbol_read_sample_udp(dsd_opts* opts, dsd_state* state, float* sample_out, const symbol_work_ctx* work) {
    short s = 0;
    const int got =
        symbol_wait_pcm_sample(opts, state, work, (int16_t*)&s, dsd_net_audio_input_hook_udp_read_sample_wait);
    if (got < 0) {
        *sample_out = 0.0f;
        return 0;
    }
    if (got == 0) {
        if (dsd_pcm_input_take_staged_tail_sample(opts, sample_out, 1)) {
            return 1;
        }
        dsd_request_shutdown(opts, state);
        return 0;
    }
    *sample_out = (float)s;
    if (opts->input_volume_multiplier > 1) {
        int v = (int)s * opts->input_volume_multiplier;
        if (v > 32767) {
            v = 32767;
        } else if (v < -32768) {
            v = -32768;
        }
        *sample_out = (float)v;
    }
    if (dsd_pcm_input_uses_staged_resampler(opts)) {
        dsd_pcm_input_stage_resample(opts, *sample_out);
        *sample_out = opts->input_upsample_buf[opts->input_upsample_pos++];
    }
    return 1;
}

/* The next sample from the input itself. */
static int
symbol_read_live_sample(dsd_opts* opts, dsd_state* state, symbol_work_ctx* work) {
    work->sample_flag = 0U;
    if (opts->audio_in_type == AUDIO_IN_PULSE) {
        return symbol_read_sample_pulse(opts, state, &work->sample, work);
    }
    if (opts->audio_in_type == AUDIO_IN_STDIN) {
        return symbol_read_sample_stdin(opts, state, &work->sample, work);
    }
    if (opts->audio_in_type == AUDIO_IN_WAV) {
        return symbol_read_sample_wav(opts, state, &work->sample, work);
    }
#ifdef USE_RADIO
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        return symbol_read_sample_rtl(opts, state, &work->sample, work);
    }
#endif
    if (opts->audio_in_type == AUDIO_IN_TCP) {
        return symbol_read_sample_tcp(opts, state, &work->sample, work);
    }
    if (opts->audio_in_type == AUDIO_IN_UDP) {
        return symbol_read_sample_udp(opts, state, &work->sample, work);
    }
    return 1;
}

static int
symbol_take_sample(dsd_opts* opts, dsd_state* state, symbol_work_ctx* work) {
    if (symbol_stop_after_shutdown(&work->sample)) {
        return 0;
    }
    /* Samples a matched-filter switch handed back are read again, oldest first,
       before live input resumes. */
    dsd_matched_filter_seam* seam = &state->matched_filter;
    if (seam->replay > 0) {
        work->sample = seam_raw_at(seam, seam->replay);
        seam->replay--;
        work->sample_replayed = 1;
        if (seam->replay == 0) {
            seam->steady_clock = state->symbol_clock;
        }
        return 1;
    }
    work->sample_replayed = 0;
    if (dsd_pcm_input_uses_staged_resampler(opts) && opts->input_upsample_pos < opts->input_upsample_len) {
        work->sample = opts->input_upsample_buf[opts->input_upsample_pos++];
        return 1;
    }
    if (dsd_pcm_input_take_staged_tail_sample(opts, &work->sample, 0)) {
        return 1;
    }
    /* A queued input's backlog comes back from the read at once; only a read that has to wait for the input shows it
       ran dry to the received-tone backlog skip after a boundary (issue #576). */
    dsd_analog_rx_input_wait_begin(state);
    const int taken = symbol_read_live_sample(opts, state, work);
    dsd_analog_rx_input_wait_end(state);
    return taken;
}

#ifdef USE_RADIO
static inline void
symbol_init_rtl_profile(const dsd_opts* opts, dsd_state* state, symbol_work_ctx* work) {
    (void)opts;
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        (void)symbol_refresh_rtl_profile(state, work);
    }
}

static int
symbol_try_rtl_symbol_rate_fast_path(dsd_opts* opts, dsd_state* state, symbol_work_ctx* work) {
    if (!work->rtl_symbol_rate_output) {
        return 0;
    }
    if (!state->rtl_ctx) {
        dsd_request_shutdown(opts, state);
        return -1;
    }

    dsd_state_set_symbol_span(state, 1, 0);
    state->jitter = -1;

    int wants = symbol_rtl_read_wants(work);
    for (;;) {
        apply_rtl_symbol_thresholds(state, work->rtl_symbol_levels);
        int cache_status =
            rtl_symbol_cache_take(state, work->rtl_output_kind, work->rtl_channel_profile, work->rtl_symbol_rate_hz,
                                  work->rtl_symbol_levels, &work->rtl_stream_generation, &work->sample, wants);
        if (cache_status == RTL_SYMBOL_CACHE_READY) {
            break;
        }
        const int waited = symbol_rtl_cache_waited(opts, state, cache_status, &wants);
        if (waited != 0) {
            if (waited < 0) {
                return -1;
            }
            continue;
        }
        if (cache_status == RTL_SYMBOL_CACHE_GAP) {
            symbol_rtl_stream_gap(state, state->rtl_symbol_cache_boundary_seq);
            return -1;
        }
        if (cache_status == RTL_SYMBOL_CACHE_YIELD) {
            symbol_rtl_read_yielded(state);
            return -1;
        }
        if (cache_status != RTL_SYMBOL_CACHE_RETRY && cache_status != RTL_SYMBOL_CACHE_REFRESH) {
            symbol_rtl_read_failed(opts, state);
            return -1;
        }

        dsd_state_begin_symbol_epoch(state); /* the stream flushed: symbols are no measure across it */
        symbol_refresh_rtl_profile_after_take(state, work, cache_status);
        if (!work->rtl_symbol_rate_output) {
            break;
        }
    }

    if (!work->rtl_symbol_rate_output) {
        return 0;
    }
    opts->rtl_pwr = dsd_rtl_stream_io_hook_return_pwr(state);
    symbol_note_replay_center(opts, state, state->rtl_symbol_cache_center_hz);
    state->lastsample = work->sample;
    /* One sample per symbol here, which the measurement recognises as a grid with no
       sub-symbol structure to report on. */
    if (work->timing_level >= DSD_NEO_SYMBOL_TIMING_SYNC_LINE) {
        dsd_symbol_timing_trace_push_sample(state, work->sample);
        dsd_symbol_timing_trace_push_span(state, 1);
    }
    dsd_symbol_history_push(state, work->sample);
    state->symbolcnt++;
    symbol_clock_tick(opts, state);
    symbol_maybe_publish_rtl_input_level(opts, state);
    return 1;
}

static inline void
symbol_prepare_span(const dsd_opts* opts, dsd_state* state, symbol_work_ctx* work, int have_sync) {
    if (work->rtl_fsk_discriminator_output) {
        symbol_apply_rtl_fsk_discriminator_timing(opts, state, work);
    } else if (!work->rtl_symbol_rate_output) {
        maybe_auto_center(opts, state, have_sync);
        maybe_adjust_sps_for_output_rate(opts, state);
    } else {
        dsd_state_set_symbol_span(state, 1, 0);
        state->jitter = -1;
        apply_rtl_symbol_thresholds(state, work->rtl_symbol_levels);
    }

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int freeze_window = (cfg && cfg->window_freeze_is_set) ? (cfg->window_freeze != 0) : 0;
    if (state->rf_mod == 0) {
        select_window_c4fm(state, &work->l_edge_pre, &work->r_edge_pre, freeze_window);
    } else if (state->rf_mod == 1) {
        select_window_qpsk(&work->l_edge_pre, &work->r_edge_pre, freeze_window);
    } else {
        select_window_gfsk(&work->l_edge_pre, &work->r_edge_pre, freeze_window);
    }

    work->symbol_span = state->samplesPerSymbol;
    if (work->symbol_span < 1) {
        work->symbol_span = 1;
    }
    if (work->rtl_symbol_rate_output) {
        work->symbol_span = 1;
    }
    if (!work->rtl_direct_output && opts->audio_in_type == AUDIO_IN_RTL && state->rf_mod == 1) {
        int dsp_cqpsk = 0;
        int dsp_timing = 0;
        dsd_rtl_stream_metrics_hook_cqpsk_status(&dsp_cqpsk, &dsp_timing);
        if (dsp_cqpsk && dsp_timing) {
            work->cqpsk_symbol_rate = 1;
            work->symbol_span = 1;
        }
    }
    if (work->symbol_span <= 1) {
        state->jitter = -1;
    }
}
#endif

static inline void
symbol_print_timing_line(const dsd_state* state, int timing_level) {
    if (!symbol_timing_debug_enabled(state, timing_level)) {
        return;
    }
    if (state->jitter >= 0) {
        DSD_FPRINTF(stderr, " %i\n", state->jitter);
    } else {
        DSD_FPRINTF(stderr, "\n");
    }
}

/* The symbol capture ended and the session goes on with the Pulse input: as for a PCM file (symbol_input_ended()),
   the engine makes the switch between frames, and a frame-sync hunt read leaves the hunt for it. The frame being
   decoded finishes on erasures: the symbol that stands in is marked unusable, so the two-level readers give its bit no
   confidence, as the dibit readers give its dibit none (issue #634). */
static inline int
symbol_bin_input_ended(dsd_state* state, int hunting, float* symbol_out) {
    state->input_fallback_pending = 1;
    if (hunting) {
        state->input_interrupted = 1;
    }
    *symbol_out = 0.0f;
    state->symbol_replay_symbol_unusable = 1;
    return 1;
}

static inline int
symbol_process_symbol_bin_input(dsd_opts* opts, dsd_state* state, float* symbol_out, int hunting) {
    /* The dibit reader takes the record's dibit and metric for every symbol of a capture. */
    state->symbol_replay_fixup = 1U;
    if (opts->symbolfile == NULL) {
        if (state->input_fallback_pending) {
            return symbol_bin_input_ended(state, hunting, symbol_out);
        }
        DSD_DIAG_FPRINTF(stderr, "Error Opening File %s\n", opts->audio_in_dev);
        *symbol_out = -1.0f;
        return 1;
    }

    int replay_retry_count = 0;
    for (;;) {
        /* The engine's setup checked the capture it opened (dsd_engine_setup_open_audio_paths()); this checks one a
           debug pass reopened or an input switch installed, once. */
        if (dsd_symbol_replay_check_header(opts, state) != 0) {
            dsd_request_shutdown(opts, state);
            *symbol_out = 0.0f;
            return 1;
        }

        int read_ok = 0;
        if (state->symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_SOFT) {
            read_ok = read_soft_symbol_record(opts, state, symbol_out);
        } else {
            int c = fgetc(opts->symbolfile);
            if (c != EOF) {
                state->symbolc = c & 3;
                state->symbol_replay_has_soft = 0;
                state->symbol_replay_symbol_unusable = 0;
                *symbol_out = dsd_symbol_level_from_dibit((uint8_t)state->symbolc);
                read_ok = 1;
            }
        }
        if (read_ok) {
            return 1;
        }

        fclose(opts->symbolfile);
        opts->symbolfile = NULL;
        DSD_FPRINTF(stderr, "\nEnd of %s\n", opts->audio_in_dev);
        if (state->debug_mode == 1) {
            opts->symbolfile = dsd_fopen_existing_regular_file(opts->audio_in_dev, "rb");
            opts->audio_in_type = AUDIO_IN_SYMBOL_BIN;
            state->symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_UNKNOWN;
            state->symbol_replay_header_checked = 0;
            state->symbol_replay_has_soft = 0;
            if (opts->symbolfile == NULL) {
                /* No capture to start over from: the session ends, as at the end of a capture played once, and says why
                   as dsd_symbol_replay_check_header() does. */
                const int open_error = errno;
                LOG_ERROR("Error opening symbol capture %s again: %s\n", opts->audio_in_dev, strerror(open_error));
                dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, open_error);
                dsd_request_shutdown(opts, state);
                *symbol_out = 0.0f;
                return 1;
            }
            /* The capture starts over: its symbols do not follow the last pass's (issue #729). */
            dsd_state_begin_symbol_epoch(state);
            if (replay_retry_count++ == 0) {
                continue;
            }
            *symbol_out = 0.0f;
            return 1;
        }
        /* Frontend kind on purpose; same reasoning as the PCM end-of-file path above. */
        if (opts->audio_out_type == 0 && dsd_opts_frontend_active(opts)) {
            return symbol_bin_input_ended(state, hunting, symbol_out);
        }
        dsd_request_shutdown(opts, state);
        *symbol_out = 0.0f;
        return 1;
    }
}

static inline int
symbol_process_symbol_flt_input(dsd_opts* opts, dsd_state* state, float* symbol_out) {
    uint32_t raw_symbol = 0U;
    size_t read_count = fread(&raw_symbol, sizeof(raw_symbol), 1, opts->symbolfile);
    if (read_count != 1) {
        dsd_exitflag_store(1);
        *symbol_out = 0.0f;
        state->symbol_replay_symbol_unusable = 1;
        state->symbol_replay_fixup = 1U;
        return 1;
    }
    if (feof(opts->symbolfile)) {
        dsd_exitflag_store(1);
    }
    /* An unusable symbol reads as 0, the symbol this reader gives when it has none, and in its place, so the symbols
       after it keep their positions. It is marked as an erasure: 0 is no confidence only when the thresholds centre
       on it, and then only for the high bit. */
    state->symbol_replay_symbol_unusable = 0;
    state->symbol_replay_fixup = 0U;
    if (!symbol_file_bits_in_range(raw_symbol, SYMBOL_FILE_FLT_LIMIT_BITS)) {
        raw_symbol = 0U;
        state->symbol_replay_symbol_unusable = 1;
        state->symbol_replay_fixup = 1U;
    }
    float float_symbol = 0.0f;
    DSD_MEMCPY(&float_symbol, &raw_symbol, sizeof(float_symbol));
    *symbol_out = float_symbol * symbol_file_flt_scale(opts);
    return 1;
}

/* Take the next sample and, when it is live rather than handed back, record it. */
static int
symbol_take_sample_into_history(dsd_opts* opts, dsd_state* state, symbol_work_ctx* work) {
    if (!symbol_take_sample(opts, state, work)) {
        return 0;
    }
    if (!work->sample_replayed) {
        seam_note_raw(&state->matched_filter, work->sample);
    }
    return 1;
}

/*
 * The stream the grid samples changes identity when a sync names a protocol: up
 * to that point the grid reads the raw discriminator, afterwards the matched
 * filter's output, which describes the signal one group delay in the past. Left
 * alone that makes the decoder re-read content it has already consumed -- four
 * symbols for NXDN48 at 20 samples per symbol, 4.5 for P25p1, and for P25p1 half
 * a symbol of phase on top -- at every accept, which noCarrier makes roughly
 * once per frame rather than once per call (issue #444). Switching back is the
 * mirror image: the samples the filter still had in flight would be skipped.
 *
 * So treat every switch as a move of the content position and pay it off in
 * samples. On the stream it is leaving, the sample in hand would have produced
 * the position after the last one read; the new stream puts a different
 * position under that same sample, and the difference is either consumed (a
 * longer delay: prime the filter with the history it missed, then feed it that
 * many samples and discard what they produce, since those describe positions
 * already read) or handed back (a shorter delay, or none: re-read that many
 * samples from the history through the new filter before live input resumes).
 * Only the change in delay is owed, so between two filters, which is what AUTO
 * does when the sync it accepts changes protocol, it is their difference; M17's
 * switch-on adds the move its sync word asks for (seam_switch_on_move()). A
 * samples-per-symbol change is the same discontinuity by another route, because
 * the redesign clears the filter's history.
 */
static int
symbol_sync_matched_filter_seam(dsd_opts* opts, dsd_state* state, int have_sync, symbol_work_ctx* work) {
#ifdef USE_RADIO
    const int rtl_symbol_rate_output = work->rtl_symbol_rate_output;
    const int cqpsk_symbol_rate = work->cqpsk_symbol_rate;
#else
    const int rtl_symbol_rate_output = 0;
    const int cqpsk_symbol_rate = 0;
#endif
    const dsd_sps_filter_kind kind = symbol_matched_filter_kind(opts, state, rtl_symbol_rate_output, cqpsk_symbol_rate);
    work->matched_filter_kind = (int)kind;
    dsd_matched_filter_seam* seam = &state->matched_filter;
    const int sps = state->samplesPerSymbol;
    if ((int)kind == seam->kind && sps == seam->sps) {
        return 1;
    }

    const int previous_delay = seam->delay;
    const int previous_kind = seam->kind;
    const int previous_sps = seam->sps;
    const int delay = dsd_sps_filter_group_delay(kind, sps);
    /* A new span changes how many samples a symbol takes from `raw`; a new filter alone does not, since the seam keeps
       the content position (a hand-back, which does, stamps where it ends: symbol_take_sample()). */
    if (sps != seam->sps) {
        seam->steady_clock = state->symbol_clock;
        dsd_symbol_anchor_span_changed(state);
    }
    seam->kind = (int)kind;
    seam->sps = sps;
    seam->delay = delay;

    /* The sample in hand is the newest the history holds, unless a hand-back is
       still being read out, in which case those come after it. */
    const int newer_than_in_hand = seam->replay;
    /* Whether the samples an anchor recorded still line up with those to come (symbol_anchor.c): a new filter shapes
       them differently, and a rewind the history cannot cover skips content. A fractional rate alternating
       samplesPerSymbol, and the group delay with it, moves nothing, and keeps the anchor's history. Whether the grid
       still sits where it did in the content: a rewind the history cannot cover, or a new span, moves it. */
    int anchor_stale = (int)kind != previous_kind;
    int content_kept = sps == previous_sps;
    /* Positive: samples to consume; negative: samples to hand back. */
    const int owed = delay - previous_delay + seam_switch_on_move(state, kind);
    if (owed < 0) {
        int rewind = -owed;
        const int held_before_in_hand = seam->raw_count - newer_than_in_hand - 1;
        if (rewind > held_before_in_hand) {
            rewind = held_before_in_hand > 0 ? held_before_in_hand : 0;
            anchor_stale = 1;
            content_kept = 0;
        }
        seam->replay = newer_than_in_hand + 1 + rewind;
        seam_prime(seam, kind, sps, seam->replay, delay);
        /* The oldest handed-back sample replaces the one in hand, which is read
           again in its turn. */
        if (!symbol_take_sample(opts, state, work)) {
            return 0;
        }
    } else {
        seam_prime(seam, kind, sps, newer_than_in_hand + 1, delay);
        for (int n = owed; n > 0; n--) {
            (void)dsd_sps_filter_apply(kind, work->sample, sps);
            if (!work->sample_replayed) {
                symbol_process_analog_capture(opts, state, work, have_sync);
            }
            if (!symbol_take_sample_into_history(opts, state, work)) {
                return 0;
            }
        }
    }
    /* The crossing that was pending belonged to the stream that just ended. */
    state->jitter = -1;
    dsd_symbol_timing_trace_reset(state);
    if (anchor_stale) {
        dsd_symbol_anchor_filter_switched(state, content_kept);
        work->anchor = NULL;
        work->seam_content_kept = content_kept;
        return 2;
    }
    return 1;
}

/* The grid gives back the move it took at this symbol's start, at the sample just taken (span index @p i): the samples
   ahead are not the ones it was measured for. Once: whatever gives it back clears what was taken. A move of more
   samples than the span, given back after the span's last sample was read, has read samples the loop cannot return:
   the next symbol takes that many fewer, so the grid is where it would have been without the move from then on. */
static void
symbol_give_back_anchor_move(dsd_state* state, symbol_work_ctx* work, int* i) {
    *i += work->anchor_taken;
    const int read_past_span = *i + 1 - work->symbol_span;
    if (work->bound_anchor != NULL && read_past_span > 0) {
        dsd_symbol_anchor_owe_samples(state, -read_past_span);
    }
    work->anchor_taken = 0;
    work->anchor_applied = 0;
    if (work->bound_anchor != NULL) {
        dsd_symbol_anchor_raw_move_given_back(work->bound_anchor);
        work->bound_anchor = NULL;
    }
}

/* The grid reads a stream that is not the one the samples before it came from (a retune, a flush, an input change, a
   carrier boundary, a trunked replay's centre change, a stream gap, a hunt read a queued command cut after a pause in
   the input, which the engine took up: issue #1056): those samples are no part of the NXDN48 word measured on the
   seam's raw history from here (anchor_hunt_word_locate()), nor of the YSF word the frame sync re-reads there
   (dsd_symbol_reread_ysf_word(); #1034's YSF move still reads across them, issue #1103), and a move measured there
   before is stamped with the count this moves (issue #1055). Noted at each symbol's start and end, which places a change within the symbol it
   came in (the samples of that symbol are left out of the next word's window, one way or the other), and at every
   sample of a symbol that took the NXDN48 word's bound move, which gives the move back at the sample the change came
   at. */
static inline void
seam_note_stream(const dsd_opts* opts, dsd_state* state) {
    dsd_matched_filter_seam* seam = &state->matched_filter;
    const uint32_t center = opts->iq_replay_center_freq;
    if (seam->stream_epoch != state->symbol_clock_epoch || seam->stream_carrier != state->carrier_seq
        || seam->stream_center != center || seam->stream_gap_seq != state->rtl_stream_gap_seq
        || seam->stream_interrupt_seq != state->input_interrupt_seq) {
        seam->stream_epoch = state->symbol_clock_epoch;
        seam->stream_carrier = state->carrier_seq;
        seam->stream_center = center;
        seam->stream_gap_seq = state->rtl_stream_gap_seq;
        seam->stream_interrupt_seq = state->input_interrupt_seq;
        seam->stream_seq++;
        seam->raw_since_change = 0;
    }
}

/* Picks up a pending anchor move before the symbol's first sample and says whether this symbol records samples; the
   anchor is in play only around a sync word a protocol named (symbol_anchor.c), otherwise this is one test. Returns
   the span index the symbol starts from. */
static int
symbol_anchor_begin(dsd_state* state, symbol_work_ctx* work) {
    int i = 0;
    work->anchor_applied = 0;
    work->anchor_taken = 0;
    dsd_symbol_anchor* anchor = (state->symbol_anchor_hot != 0U)
                                    ? DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR)
                                    : NULL;
    if (anchor != NULL) {
        /* A sync word placed the grid (one read inside the frame, or a P25 word the hunt read with nothing recorded,
           measured on the seam's raw history): move it the samples it asked for, a positive measurement (the symbols
           sit later than the grid) by consuming more samples. The crossing pending from the previous symbol is not
           acted on as well. */
        const int from_raw = dsd_symbol_anchor_slip_from_raw(anchor);
        const int bound = dsd_symbol_anchor_slip_bound(anchor);
        const int slip = dsd_symbol_anchor_take_slip(anchor, state);
        if (slip != 0 && work->symbol_span > 1) {
            i = -slip;
            work->anchor_applied = from_raw ? 0 : slip;
            work->anchor_taken = slip;
            work->bound_anchor = bound ? anchor : NULL;
            state->jitter = -1;
        }
        work->anchor = dsd_symbol_anchor_recording(anchor) ? anchor : NULL;
        work->anchor_holds_grid = dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype);
        if (!dsd_symbol_anchor_hot(anchor)) {
            state->symbol_anchor_hot = 0U;
        }
    }
    work->recording = work->timing_level >= DSD_NEO_SYMBOL_TIMING_SYNC_LINE || work->anchor != NULL;
    return i;
}

#ifdef USE_RADIO
/* This sample opens a new stream: every retune and replay RESET bumps the stream generation, which flushes whatever
   was cached. Averaging it with what the old stream left in this symbol would make the symbol depend on how full the
   cache happened to be when the flush landed. The caller restarts the span. */
static void
symbol_rtl_span_restart(const dsd_opts* opts, dsd_state* state, symbol_work_ctx* work) {
    work->rtl_span_restart = 0;
    work->sum = 0.0f;
    work->count = 0;
    if (work->rtl_fsk_discriminator_output && state->samplesPerSymbol > 1) {
        work->symbol_span = state->samplesPerSymbol;
    }
    state->jitter = -1;
    /* The recorded raw history is from the stream that just ended, so it
       cannot prime a filter for the one starting here. */
    seam_forget(&state->matched_filter);
    /* The new stream starts with this sample: note the change now (the flush already moved the epoch), so the samples
       the restarted span takes count towards the raw window of a word read on it (issue #1055). */
    seam_note_stream(opts, state);
    state->matched_filter.raw_since_change = 0;
    seam_note_raw(&state->matched_filter, work->sample);
    /* Same reasoning for the timing trace: correlating a sync word across a
       stream seam would measure the flush, not the grid. */
    dsd_symbol_timing_trace_reset(state);
    dsd_symbol_anchor_reset(state);
    work->anchor = NULL;
    work->anchor_applied = 0;
    work->timing_samples = 0;
    work->anchor_taken = 0;
    work->bound_anchor = NULL;
}
#endif

/* A sample of this symbol came off another PCM input generation than the symbol clock last saw: a TCP or UDP
   reconnect, an input switch, a reopened file. The sync anchor's recording, its raw-history mark and the walk bound to
   it describe the old input, and a move measured on them says nothing of the new one (issue #1034): the anchor starts
   over, and a move this symbol took is given back, so the samples are read as they would have been without it. Nothing
   else about the samples changes: the span, the seam and the filters go on as before. */
static void
symbol_pcm_input_changed(const dsd_opts* opts, dsd_state* state, symbol_work_ctx* work, int* i) {
    work->pcm_generation = opts->pcm_input_generation;
    dsd_symbol_anchor_reset(state);
    /* After the reset, which would drop what the give-back owes the next symbol. */
    symbol_give_back_anchor_move(state, work, i);
    work->anchor = NULL;
}

static inline void
symbol_note_pcm_input(const dsd_opts* opts, dsd_state* state, symbol_work_ctx* work, int* i) {
    if (opts->pcm_input_generation != work->pcm_generation) {
        symbol_pcm_input_changed(opts, state, work, i);
    }
}

/* What the sample just taken says about the stream the symbol reads: a PCM input change, a change of the stream a
   raw-history move was measured on, a matched-filter switch, an RTL stream restart. Each moves the span index @p i as
   it needs. Returns 0 when the input ended. */
static inline int
symbol_follow_stream(dsd_opts* opts, dsd_state* state, int have_sync, symbol_work_ctx* work, int* i) {
    symbol_note_pcm_input(opts, state, work, i);
    /* A sample a raw-history move's stream ended on (a replay batch's new centre moving the carrier count, a catch-up
       across a flush): the move goes back once, as for a PCM input change above. */
    if (work->bound_anchor != NULL) {
        seam_note_stream(opts, state);
        if (!dsd_symbol_anchor_bound_stamp_holds(work->bound_anchor, state)) {
            symbol_give_back_anchor_move(state, work, i);
        }
    }
    /* Before the span-restart check below, so a flush the catch-up runs into is handled by it rather than being
       swallowed here. */
    const int seam = symbol_sync_matched_filter_seam(opts, state, have_sync, work);
    if (seam == 0) {
        return 0;
    }
    /* A switch that discarded the anchor's samples: a move measured on them goes back. A raw-history move holds where
       the seam kept the content position, and goes back where it could not. */
    if (seam == 2 && (work->anchor_applied != 0 || (work->bound_anchor != NULL && !work->seam_content_kept))) {
        symbol_give_back_anchor_move(state, work, i);
    }
#ifdef USE_RADIO
    if (work->rtl_span_restart) {
        symbol_rtl_span_restart(opts, state, work);
        *i = 0;
    }
#endif
    return 1;
}

/* A while loop rather than a for: the span index is not a plain counter. The
   timing nudge moves it before the first sample is taken, and a stream flush
   restarts the span from it, so every step it takes belongs in the body where
   it reads as one. */
static int
symbol_process_live_samples(dsd_opts* opts, dsd_state* state, int have_sync, symbol_work_ctx* work) {
    work->pcm_generation = state->symbol_clock_input;
    seam_note_stream(opts, state);
    int i = symbol_anchor_begin(state, work);
    while (i < work->symbol_span) {
        symbol_adjust_timing_index(state, have_sync || work->anchor_holds_grid, work->symbol_span, &i);
        if (!symbol_take_sample_into_history(opts, state, work)) {
            return 0;
        }
        if (!symbol_follow_stream(opts, state, have_sync, work, &i)) {
            return 0;
        }

        if (!work->sample_replayed) {
            symbol_process_analog_capture(opts, state, work, have_sync);
        }
        work->sample =
            dsd_sps_filter_apply((dsd_sps_filter_kind)work->matched_filter_kind, work->sample, state->samplesPerSymbol);
        work->sample = symbol_apply_sync_clip(state, have_sync, work->sample);
        if (work->recording) {
            if (work->timing_level >= DSD_NEO_SYMBOL_TIMING_SYNC_LINE) {
                dsd_symbol_timing_trace_push_sample(state, work->sample);
                work->timing_samples++;
            }
            if (work->anchor != NULL) {
                dsd_symbol_anchor_push_sample(work->anchor, work->sample, i == state->symbolCenter);
            }
        }
        symbol_update_jitter(state, work->timing_level, i, work->sample);
        symbol_accumulate_sample(state, work, i, work->sample);
        state->lastsample = work->sample;
        i++;
    }
    if (work->anchor != NULL) {
        dsd_symbol_anchor_end_symbol(work->anchor, work->symbol_span);
        if (!dsd_symbol_anchor_hot(work->anchor)) {
            state->symbol_anchor_hot = 0U;
        }
    }
    if (work->timing_level >= DSD_NEO_SYMBOL_TIMING_SYNC_LINE) {
        dsd_symbol_timing_trace_push_span(state, work->timing_samples);
    }
    seam_note_stream(opts, state);
    return 1;
}

#if defined(_MSC_VER)
#define SYMBOL_NOINLINE __declspec(noinline)
#else
#define SYMBOL_NOINLINE __attribute__((noinline))
#endif

/* YSF at the span the sub-sample read is measured for: 4800 symbol/s at 48 kHz. Other spans keep the window. */
#define SYMBOL_INSTANT_SPAN DSD_YSF_REREAD_SPS

/*
 * Issue #1035. The YSF symbol is the mean of the samples centre - 1 .. centre + 2 (select_window_c4fm()), half a sample
 * after the centre, and the sync anchor moves the grid in whole samples. Behind the YSF matched filter (RRC 0.2) the eye
 * is narrow: a sample off it costs about a third of a level. Once a held word's measurement places an instant
 * (symbol_anchor.c "The YSF instant"), its frame and the held hunt behind it are also read between the two
 * matched-filter outputs around it, refiltered from the seam's raw history once the symbol's samples are in (the
 * sample loop is the same for every symbol), the offset following the symbol clock's drift; that reading decides the
 * frame's dibits (dsd_state::symbol_instant), while the hunt slices its signs on the window as before. A cold
 * acquisition (the first two frames after no held grid) and any grid no held word placed read the window alone, as
 * before. Only C4FM YSF behind its matched filter, at SYMBOL_INSTANT_SPAN on a stream of exactly 48 kHz, on live
 * samples, with the window not frozen.
 */
static int
symbol_instant_eligible(const dsd_opts* opts, const dsd_state* state, const symbol_work_ctx* work) {
    /* The instant decides as on thresholds fitted to its own word, which is the sync word's calibration: off with it
       (DSD_NEO_SYNC_WARMSTART=0). An input that ended and stands in zeros until the frame ends has no instant. */
    if (work->symbol_span != SYMBOL_INSTANT_SPAN || opts->audio_in_type == AUDIO_IN_SYMBOL_BIN
        || opts->audio_in_type == AUDIO_IN_SYMBOL_FLT || state->input_fallback_pending
        || !dsd_symbol_anchor_ysf_domain(opts, state) || !dsd_sync_warm_start_enabled()) {
        return 0;
    }
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    return !(cfg && cfg->window_freeze_is_set && cfg->window_freeze != 0);
}

/* Whether this symbol may be read at the instant: a held grid (an unheld hunt's crossing loop moves it), the YSF
   matched filter, the PCM input the symbol started on. */
static int
symbol_instant_readable(const dsd_opts* opts, const dsd_state* state, const symbol_work_ctx* work) {
    return !(work->hunting && !work->anchor_holds_grid) && work->matched_filter_kind == (int)DSD_SPS_FILTER_DMR
           && opts->pcm_input_generation == state->symbol_clock_input;
}

/* The YSF instant's tracker ends, if the state has one. Off the per-symbol path. */
static SYMBOL_NOINLINE void
symbol_instant_end(const dsd_state* state) {
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    if (anchor != NULL) {
        dsd_symbol_anchor_ysf_end(anchor);
    }
}

#ifdef DSD_NEO_TEST_HOOKS
/* Tests: no symbol may read at the instant, every tracker ends (a twin run that decodes with the window alone). */
static int g_symbol_test_instant_off;

void
dsd_symbol_test_set_instant_off(int off) {
    g_symbol_test_instant_off = off != 0;
}
#endif

/* After a YSF symbol's samples are in and its stream settled (the last seam note): its read at the instant, beside the
   window's, when the grid may read one; otherwise the tracker ends. */
static SYMBOL_NOINLINE void
symbol_read_at_instant_ysf(const dsd_opts* opts, dsd_state* state, const symbol_work_ctx* work, int have_sync) {
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    if (anchor == NULL) {
        return;
    }
    int may_read = symbol_instant_eligible(opts, state, work) && symbol_instant_readable(opts, state, work);
#ifdef DSD_NEO_TEST_HOOKS
    may_read = may_read && !g_symbol_test_instant_off;
#endif
    float at_instant = 0.0f;
    if (dsd_symbol_anchor_ysf_read(anchor, state, have_sync, work->symbol_span, may_read, &at_instant)) {
        state->symbol_instant = at_instant;
        state->symbol_instant_live = 1U;
    }
}

/* Every other mode stops at this test. */
static inline void
symbol_read_at_instant(const dsd_opts* opts, dsd_state* state, const symbol_work_ctx* work, int have_sync) {
    if (state->rf_mod == 0 && DSD_SYNC_IS_YSF(state->lastsynctype)) {
        symbol_read_at_instant_ysf(opts, state, work, have_sync);
    }
}

// apply_rtl_symbol_thresholds() writes through state in the USE_RADIO build, which is the
// configuration this ships in; only the radio-less build could take a const pointer here.
// cppcheck-suppress-begin constParameterPointer
static inline float
symbol_finalize_live_symbol(dsd_state* state, const symbol_work_ctx* work) {
    float symbol = (work->count > 0) ? (work->sum / (float)work->count) : 0.0f;
#ifdef USE_RADIO
    if (work->rtl_symbol_rate_output) {
        apply_rtl_symbol_thresholds(state, work->rtl_symbol_levels);
    }
#endif
    symbol_print_timing_line(state, work->timing_level);
    return symbol;
}

// cppcheck-suppress-end constParameterPointer

#ifndef USE_RADIO
static inline void
symbol_prepare_span_no_radio(dsd_state* state, symbol_work_ctx* work) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int freeze_window = (cfg && cfg->window_freeze_is_set) ? (cfg->window_freeze != 0) : 0;
    if (state->rf_mod == 0) {
        select_window_c4fm(state, &work->l_edge_pre, &work->r_edge_pre, freeze_window);
    } else if (state->rf_mod == 1) {
        select_window_qpsk(&work->l_edge_pre, &work->r_edge_pre, freeze_window);
    } else {
        select_window_gfsk(&work->l_edge_pre, &work->r_edge_pre, freeze_window);
    }
    work->symbol_span = state->samplesPerSymbol;
    if (work->symbol_span < 1) {
        work->symbol_span = 1;
    }
    if (work->symbol_span <= 1) {
        state->jitter = -1;
    }
}
#endif

static inline void
symbol_apply_replay_overrides(dsd_opts* opts, dsd_state* state, float* symbol, int hunting) {
    if (opts->audio_in_type == AUDIO_IN_SYMBOL_BIN) {
        (void)symbol_process_symbol_bin_input(opts, state, symbol, hunting);
    }
    if (opts->audio_in_type == AUDIO_IN_SYMBOL_FLT) {
        (void)symbol_process_symbol_flt_input(opts, state, symbol);
    }
}

static inline float
symbol_commit_symbol(dsd_opts* opts, dsd_state* state, int have_sync, const symbol_work_ctx* work, float symbol) {
    (void)have_sync;
    (void)work;
#ifndef USE_RADIO
    (void)opts;
#endif
    dsd_symbol_history_push(state, symbol);
    state->symbolcnt++;
    symbol_clock_tick(opts, state);
#ifdef USE_RADIO
    symbol_maybe_publish_rtl_input_level(opts, state);
#endif
    return symbol;
}

/* Whether an interruption a read recorded stands for every symbol until the engine loop consumes it: a stream gap
   (symbol_rtl_stream_gap()) or a yield (symbol_rtl_read_yielded()) always, one a search visit made
   (symbol_rtl_read_failed()) while the search runs, since that read counted no symbol and the count may sit off the
   throttle for the rest of the frame. A scan's idle hunt read (DSD_INTERRUPT_SCAN_IDLE, issue #834) cut no frame and
   never stands. */
static inline int
symbol_interruption_stands(const dsd_state* state) {
    return state->input_interrupted
           && (state->input_interrupt_reason == DSD_INTERRUPT_YIELD
               || state->input_interrupt_reason == DSD_INTERRUPT_STREAM_GAP || dsd_signal_search_is_running(state));
}

/* Whether a search visit takes the decoder back from a long protocol reader. The yield check runs every 64 symbols. */
static inline int
symbol_search_yields(const dsd_opts* opts, dsd_state* state) {
    return (state->symbolcnt & 63) == 0 && dsd_frame_sync_hook_signal_search_should_yield(opts, state);
}

void
dsd_symbol_apply_input_drop(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || !state->input_drop_pending) {
        return;
    }
    state->input_drop_pending = 0U;
    /* Asked for on an input since replaced (an input switch, a reopened stream): the new input holds no old channel. */
    if (state->input_drop_generation != opts->pcm_input_generation) {
        return;
    }
    /* What the input held at the mark goes; what arrived after it is the new channel's. A device keeps the audio it
       captured since the mark; a stream or ring drops up to the count marked on it. */
    const dsd_input_cut* cut = &state->input_drop_cut;
    long dropped = DSD_INPUT_DISCARD_NOT_APPLICABLE;
    switch (opts->audio_in_type) {
        case AUDIO_IN_PULSE:
            if (opts->audio_in_stream) {
                (void)dsd_audio_discard_input(opts->audio_in_stream, cut->marked_ns);
            }
            break;
        case AUDIO_IN_UDP: dropped = dsd_net_audio_input_hook_udp_discard_through(opts, cut); break;
        case AUDIO_IN_TCP: dropped = dsd_net_audio_input_hook_tcp_discard_through(opts->tcp_in_ctx, cut); break;
        case AUDIO_IN_STDIN: dropped = dsd_pcm_stream_discard_through(opts->audio_in_stdin, cut); break;
        default: break;
    }
    /* A low-rate stream's staged upsampled outputs and FIR history came from the last samples the decoder read: from
       before the mark when the cut applied and the decoder had not read past it already, and then they go with the
       rest, so no old-channel audio is mixed into the new channel's first samples. Read past it (a confirmation taken
       late), they start again from the last sample, the new channel's. A cut that does not apply (stdin from a file,
       another input's cut) keeps them, as it keeps the input. */
    if (dsd_pcm_input_uses_staged_resampler(opts)) {
        if (dropped >= 0) {
            dsd_pcm_input_forget_staged(opts);
        } else if (dropped == DSD_INPUT_DISCARD_READ_PAST) {
            /* The last sample read is the new channel's, but its staged outputs and the FIR history may still hold
               samples from before the mark: rebuilt from it alone. */
            dsd_pcm_input_restart_staged(opts);
        }
    }
}

static float
symbol_read(dsd_opts* opts, dsd_state* state, int have_sync) {
    /* A rigctl peer's confirmed retune left the frequency left's samples queued in the input (issue #834): this
       decoder thread's, or one the P25 watchdog posted, taken here at the next read after it. Only a rigctl retune is
       posted, and only while rigctl is in use (dsd_engine_note_rigctl_retune()), so a run without it never loads the
       shared count here (on the MSVC atomics fallback a locked operation per symbol); a post outstanding when rigctl
       stops is taken there (svc_rigctl_connect()), and a tune notice's reconcile takes any post too. */
    if (opts->use_rigctl == 1) {
        frame_sync_take_unflushed_retunes(opts, state);
    }
    if (state->input_drop_pending) {
        dsd_symbol_apply_input_drop(opts, state);
    }
    /* Long protocol readers also leave a search visit at its deadline, or once a read gave up on a stalled input, and
       leave the frame a gap in the radio stream cut. Completing their bounded frame with unusable symbols lets the
       engine regain its tick guard safely. The recorded interruption marks them on every input: the frame decoders
       drop the frame it cut (dsd_state_frame_read_lost()) and two-level reliability gives them no confidence, so none
       plays, publishes or counts as evidence. */
    if (symbol_interruption_stands(state)) {
        state->symbol_replay_symbol_unusable = 1;
        symbol_instant_end(state);
        return 0.0f;
    }
    if (symbol_search_yields(opts, state)) {
        dsd_state_raise_input_interrupt(state, DSD_INTERRUPT_SEARCH);
        state->symbol_replay_symbol_unusable = 1;
        symbol_instant_end(state);
        return 0.0f;
    }
    symbol_work_ctx work;
    symbol_work_ctx_init(&work, state);
    work.hunting = have_sync == 0;

#ifdef USE_RADIO
    symbol_init_rtl_profile(opts, state, &work);
    int fast_status = symbol_try_rtl_symbol_rate_fast_path(opts, state, &work);
    if (fast_status < 0) {
        return 0.0f;
    }
    if (fast_status > 0) {
        return work.sample;
    }
    symbol_prepare_span(opts, state, &work, have_sync);
#else
    symbol_prepare_span_no_radio(state, &work);
#endif

    if (!symbol_process_live_samples(opts, state, have_sync, &work)) {
        /* A span given up part way: the next read starts a new one wherever the input resumes. */
        symbol_instant_end(state);
        return 0.0f;
    }

    float symbol = symbol_finalize_live_symbol(state, &work);
    symbol_read_at_instant(opts, state, &work, have_sync);

    symbol_apply_replay_overrides(opts, state, &symbol, work.hunting);
    return symbol_commit_symbol(opts, state, have_sync, &work, symbol);
}

/* A carrier change that runs while the symbol's samples are read splits it (dsd_state_note_carrier_change()). */
float
getSymbol(dsd_opts* opts, dsd_state* state, int have_sync) {
    state->symbol_instant_live = 0U;
    state->symbol_read_active = 1U;
    const float symbol = symbol_read(opts, state, have_sync);
    state->symbol_read_active = 0U;
    return symbol;
}
