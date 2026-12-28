// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/channel_scan_hooks.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* What the RTL demodulator holds while a row change is in progress. dsd_scan_mode_enter() leaves
 * the push to the dsd_scan_mode_options() call that completes the row, so one transition hands
 * the demod at most one level (a -60 dB row followed by another -60 dB row hands it none). */
typedef enum {
    SCAN_SQUELCH_SETTLED = 0, /* the demod holds what dsd_opts held before this entry point */
    SCAN_SQUELCH_ENTERED,     /* a row was entered; the demod still holds squelch_entered_from */
    SCAN_SQUELCH_UNKNOWN,     /* entered while suspended: a command may have pushed anything */
} scan_squelch_pending;

typedef struct {
    dsd_scan_settings configured;
    dsd_scan_settings effective;
    dsd_scan_modulation modulation;
    dsd_scan_mode mode;
    dsdneoUserDecodeMode configured_mode;
    int suspended;
    dsd_scan_option_values options;
    dsd_squelch_setting squelch_entered_from;
    scan_squelch_pending squelch_pending;
    /* The landing decision the row's symbol timing used (issue #583): 1 when the row was timed for the output rate the
     * digital family lands on, 0 when for the live rate. Set by every timing of the row, and held at 1 by the row's
     * later timings until the engine spends it on the row's retune (dsd_scan_mode_take_timed_digital_family()), which
     * carries the digital family by it; a row's entry clears it. Decoder thread only. */
    int timed_digital_family;
    /* The CQPSK choice the row's symbol timing used (issue #890): 1 or 0 when the row makes its own
     * (scan_scope_cqpsk_choice()), -1 when it lands with the decoder's. Set by every timing of a row, a row
     * dsd_scan_mode_prepare() stages included, so the retune prepared next for that row queues the chain its timing
     * assumed (dsd_scan_mode_timed_cqpsk()). Decoder thread only. */
    int timed_cqpsk;
} scan_scope;

static const char* const mode_names[] = {"",      "p25", "dmr", "nxdn96", "nxdn48", "dpmr",
                                         "dstar", "ysf", "m17", "nfm",    "am",     "tetra-dmo"};
static const dsdneoUserDecodeMode mode_presets[] = {
    DSDCFG_MODE_AUTO,  DSDCFG_MODE_TDMA, DSDCFG_MODE_DMR, DSDCFG_MODE_NXDN96, DSDCFG_MODE_NXDN48, DSDCFG_MODE_DPMR,
    DSDCFG_MODE_DSTAR, DSDCFG_MODE_YSF,  DSDCFG_MODE_M17, DSDCFG_MODE_ANALOG, DSDCFG_MODE_AM,     DSDCFG_MODE_TETRA};

_Static_assert(sizeof(mode_names) / sizeof(mode_names[0]) == (size_t)DSD_SCAN_MODE_LAST + 1U,
               "every scan class needs a name");
_Static_assert(sizeof(mode_presets) / sizeof(mode_presets[0]) == (size_t)DSD_SCAN_MODE_LAST + 1U,
               "every scan class needs a decode preset");

const char*
dsd_scan_mode_name(dsd_scan_mode mode) {
    return (unsigned)mode < sizeof(mode_names) / sizeof(mode_names[0]) ? mode_names[mode] : "";
}

int
dsd_scan_mode_is_analog(dsd_scan_mode mode) {
    return dsd_scan_mode_analog_kind(mode) >= 0;
}

int
dsd_scan_mode_analog_kind(dsd_scan_mode mode) {
    switch (mode) {
        case DSD_SCAN_MODE_NFM: return DSD_ANALOG_DEMOD_FM;
        case DSD_SCAN_MODE_AM: return DSD_ANALOG_DEMOD_AM;
        case DSD_SCAN_MODE_INHERIT:
        case DSD_SCAN_MODE_P25:
        case DSD_SCAN_MODE_DMR:
        case DSD_SCAN_MODE_NXDN96:
        case DSD_SCAN_MODE_NXDN48:
        case DSD_SCAN_MODE_DPMR:
        case DSD_SCAN_MODE_DSTAR:
        case DSD_SCAN_MODE_YSF:
        case DSD_SCAN_MODE_M17:
        case DSD_SCAN_MODE_TETRA_DMO: return -1;
    }
    return -1;
}

/* Trim @p text into [*begin, *begin + *len). */
static void
scan_mode_trim(const char* text, const char** begin, size_t* len) {
    while (dsd_ascii_isspace((unsigned char)*text)) {
        text++;
    }
    size_t n = strlen(text);
    while (n && dsd_ascii_isspace((unsigned char)text[n - 1])) {
        n--;
    }
    *begin = text;
    *len = n;
}

/* Whether the trimmed @p text of @p len bytes is @p lower, ignoring ASCII case. */
static int
scan_mode_text_is(const char* text, size_t len, const char* lower) {
    if (strlen(lower) != len) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        if (dsd_ascii_tolower((unsigned char)text[i]) != lower[i]) {
            return 0;
        }
    }
    return 1;
}

const char*
dsd_scan_mode_alias_hint(const char* text) {
    static const char* const analog_fm[] = {"fm", "analog", "wfm", "nbfm", "fm-conventional"};
    if (!text) {
        return NULL;
    }
    const char* begin = NULL;
    size_t len = 0;
    scan_mode_trim(text, &begin, &len);
    for (size_t i = 0; i < sizeof(analog_fm) / sizeof(analog_fm[0]); i++) {
        if (scan_mode_text_is(begin, len, analog_fm[i])) {
            return mode_names[DSD_SCAN_MODE_NFM];
        }
    }
    return NULL;
}

int
dsd_scan_mode_names_list(char* out, size_t out_size) {
    if (!out || out_size == 0U) {
        return -1;
    }
    out[0] = '\0';
    size_t used = 0;
    for (size_t i = DSD_SCAN_MODE_P25; i < sizeof(mode_names) / sizeof(mode_names[0]); i++) {
        const int n = DSD_SNPRINTF(out + used, out_size - used, "%s%s", used ? ", " : "", mode_names[i]);
        if (n < 0 || (size_t)n >= out_size - used) {
            out[0] = '\0';
            return -1;
        }
        used += (size_t)n;
    }
    return 0;
}

int
dsd_scan_mode_parse(const char* text, dsd_scan_mode* mode) {
    if (!mode) {
        return -1;
    }
    if (!text) {
        *mode = DSD_SCAN_MODE_INHERIT;
        return 0;
    }
    const char* begin = NULL;
    size_t len = 0;
    scan_mode_trim(text, &begin, &len);
    for (size_t i = 0; i < sizeof(mode_names) / sizeof(mode_names[0]); i++) {
        if (scan_mode_text_is(begin, len, mode_names[i])) {
            *mode = (dsd_scan_mode)i;
            return 0;
        }
    }
    return -1;
}

static scan_scope*
scan_scope_get(const dsd_state* state) {
    return DSD_STATE_EXT_GET_AS(scan_scope, state, DSD_STATE_EXT_RUNTIME_SCAN_MODE);
}

void
dsd_scan_settings_capture(const dsd_opts* opts, const dsd_state* state, dsd_scan_settings* out) {
    if (!opts || !state || !out) {
        return;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    /* The configured squelch, not the analog default an analog channel runs in its place (issue #899). */
    dsd_squelch_configured_fields(opts, &out->rtl_squelch_level, &out->rtl_squelch_mode, &out->rtl_squelch_margin_db);
    out->analog_tone_set = opts->analog_tone_set;
    out->receive = opts->receive;
    out->analog_tone_filter = opts->analog_tone_filter;
    out->force_key = state->M;
    out->aggressive_framesync = opts->aggressive_framesync;
    out->dmr_crc_relaxed_default = opts->dmr_crc_relaxed_default;
    out->scan_voice_only = opts->scan_voice_only;
    out->scan_voice_qualify_ms = opts->scan_voice_qualify_ms;
    out->scan_voice_hold_ms = opts->scan_voice_hold_ms;
    out->scan_max_visit_ms = opts->scan_max_visit_ms;
    out->dmr_mute_encL = opts->dmr_mute_encL;
    out->dmr_mute_encR = opts->dmr_mute_encR;
    out->unmute_encrypted_p25 = opts->unmute_encrypted_p25;
    out->trunk_tune_data_calls = opts->trunk_tune_data_calls;
    out->trunk_tune_enc_calls = opts->trunk_tune_enc_calls;
    out->p25_prefer_candidates = opts->p25_prefer_candidates;
    DSD_MEMCPY(out->group_in_file, opts->group_in_file, sizeof(out->group_in_file));
    out->frame_dstar = opts->frame_dstar;
    out->frame_x2tdma = opts->frame_x2tdma;
    out->frame_p25p1 = opts->frame_p25p1;
    out->frame_p25p2 = opts->frame_p25p2;
    out->frame_nxdn48 = opts->frame_nxdn48;
    out->frame_nxdn96 = opts->frame_nxdn96;
    out->frame_dmr = opts->frame_dmr;
    out->frame_dpmr = opts->frame_dpmr;
    out->frame_provoice = opts->frame_provoice;
    out->frame_ysf = opts->frame_ysf;
    out->frame_m17 = opts->frame_m17;
    out->frame_tetra = opts->frame_tetra;
    out->mod_c4fm = opts->mod_c4fm;
    out->mod_qpsk = opts->mod_qpsk;
    out->mod_gfsk = opts->mod_gfsk;
    out->mod_cli_lock = opts->mod_cli_lock;
    out->mod_p25p2_c4fm = opts->mod_p25p2_c4fm;
    out->mod_p25p2_profile_lock = opts->mod_p25p2_profile_lock;
    out->inverted_p2 = opts->inverted_p2;
    out->inverted_x2tdma = opts->inverted_x2tdma;
    out->inverted_dmr = opts->inverted_dmr;
    out->inverted_dpmr = opts->inverted_dpmr;
    out->inverted_ysf = opts->inverted_ysf;
    out->inverted_m17 = opts->inverted_m17;
    out->dmr_stereo = opts->dmr_stereo;
    out->dmr_mono = opts->dmr_mono;
    out->use_cosine_filter = opts->use_cosine_filter;
    out->ssize = opts->ssize;
    out->msize = opts->msize;
    out->analog_only = opts->analog_only;
    out->monitor_input_audio = opts->monitor_input_audio;
    out->analog_demod = opts->analog_demod;
    out->analog_nfm_bandwidth_hz = opts->analog_nfm_bandwidth_hz;
    out->analog_am_bandwidth_hz = opts->analog_am_bandwidth_hz;
    DSD_MEMCPY(out->output_name, opts->output_name, sizeof(out->output_name));
    out->state_rf_mod = state->rf_mod;
    out->state_samplesPerSymbol = state->samplesPerSymbol;
    out->state_symbolCenter = state->symbolCenter;
    out->state_dmr_stereo = state->dmr_stereo;
    out->state_sps_hunt_idx = state->sps_hunt_idx;
    out->state_symbol_timing_symbol_rate_hz = state->symbol_timing_symbol_rate_hz;
}

_Static_assert(sizeof(((dsd_scan_option_values*)0)->group_file) == sizeof(((dsd_opts*)0)->group_in_file),
               "row group paths are copied verbatim over dsd_opts::group_in_file");
_Static_assert(sizeof(((dsd_scan_settings*)0)->group_in_file) == sizeof(((dsd_opts*)0)->group_in_file),
               "scan settings snapshot dsd_opts::group_in_file verbatim");

static void
scan_settings_restore_row_opts(const dsd_scan_settings* saved, dsd_opts* opts) {
    opts->rtl_squelch_level = saved->rtl_squelch_level;
    opts->rtl_squelch_mode = saved->rtl_squelch_mode;
    opts->rtl_squelch_margin_db = saved->rtl_squelch_margin_db;
    dsd_squelch_analog_default_note_written(opts);
    opts->analog_tone_set = saved->analog_tone_set;
    opts->receive = saved->receive;
    opts->analog_tone_filter = saved->analog_tone_filter;
    opts->aggressive_framesync = saved->aggressive_framesync;
    opts->dmr_crc_relaxed_default = saved->dmr_crc_relaxed_default;
    opts->scan_voice_only = saved->scan_voice_only;
    opts->scan_voice_qualify_ms = saved->scan_voice_qualify_ms;
    opts->scan_voice_hold_ms = saved->scan_voice_hold_ms;
    opts->scan_max_visit_ms = saved->scan_max_visit_ms;
    opts->dmr_mute_encL = saved->dmr_mute_encL;
    opts->dmr_mute_encR = saved->dmr_mute_encR;
    opts->unmute_encrypted_p25 = saved->unmute_encrypted_p25;
    opts->trunk_tune_data_calls = saved->trunk_tune_data_calls;
    opts->trunk_tune_enc_calls = saved->trunk_tune_enc_calls;
    opts->p25_prefer_candidates = (uint8_t)saved->p25_prefer_candidates;
    DSD_MEMCPY(opts->group_in_file, saved->group_in_file, sizeof(opts->group_in_file));
}

/* Row-scoped nonsecret options are policy, not acquisition: they never restage a tune
 * or interrupt a parked row, so they travel beside the comparison, not through it. */
static void
scan_settings_copy_row_opts(dsd_scan_settings* dst, const dsd_scan_settings* src) {
    dst->rtl_squelch_level = src->rtl_squelch_level;
    dst->rtl_squelch_mode = src->rtl_squelch_mode;
    dst->rtl_squelch_margin_db = src->rtl_squelch_margin_db;
    dst->analog_tone_set = src->analog_tone_set;
    dst->receive = src->receive;
    dst->analog_tone_filter = src->analog_tone_filter;
    dst->force_key = src->force_key;
    dst->aggressive_framesync = src->aggressive_framesync;
    dst->dmr_crc_relaxed_default = src->dmr_crc_relaxed_default;
    dst->scan_voice_only = src->scan_voice_only;
    dst->scan_voice_qualify_ms = src->scan_voice_qualify_ms;
    dst->scan_voice_hold_ms = src->scan_voice_hold_ms;
    dst->scan_max_visit_ms = src->scan_max_visit_ms;
    dst->dmr_mute_encL = src->dmr_mute_encL;
    dst->dmr_mute_encR = src->dmr_mute_encR;
    dst->unmute_encrypted_p25 = src->unmute_encrypted_p25;
    dst->trunk_tune_data_calls = src->trunk_tune_data_calls;
    dst->trunk_tune_enc_calls = src->trunk_tune_enc_calls;
    dst->p25_prefer_candidates = src->p25_prefer_candidates;
    DSD_MEMCPY(dst->group_in_file, src->group_in_file, sizeof(dst->group_in_file));
}

/* The analog channel widths are acquisition settings a row may override (DSD_SCAN_OPT_BANDWIDTH), so
 * they come back with the decoder settings and again before a row's options are installed. */
static void
scan_settings_restore_widths(const dsd_scan_settings* saved, dsd_opts* opts) {
    opts->analog_nfm_bandwidth_hz = saved->analog_nfm_bandwidth_hz;
    opts->analog_am_bandwidth_hz = saved->analog_am_bandwidth_hz;
}

static void
scan_settings_restore_opts(const dsd_scan_settings* saved, dsd_opts* opts) {
    scan_settings_restore_row_opts(saved, opts);
    scan_settings_restore_widths(saved, opts);
    opts->frame_dstar = saved->frame_dstar;
    opts->frame_x2tdma = saved->frame_x2tdma;
    opts->frame_p25p1 = saved->frame_p25p1;
    opts->frame_p25p2 = saved->frame_p25p2;
    opts->frame_nxdn48 = saved->frame_nxdn48;
    opts->frame_nxdn96 = saved->frame_nxdn96;
    opts->frame_dmr = saved->frame_dmr;
    opts->frame_dpmr = saved->frame_dpmr;
    opts->frame_provoice = saved->frame_provoice;
    opts->frame_ysf = saved->frame_ysf;
    opts->frame_m17 = saved->frame_m17;
    opts->frame_tetra = saved->frame_tetra;
    opts->mod_c4fm = saved->mod_c4fm;
    opts->mod_qpsk = saved->mod_qpsk;
    opts->mod_gfsk = saved->mod_gfsk;
    opts->mod_cli_lock = saved->mod_cli_lock;
    opts->mod_p25p2_c4fm = saved->mod_p25p2_c4fm;
    opts->mod_p25p2_profile_lock = saved->mod_p25p2_profile_lock;
    opts->inverted_p2 = saved->inverted_p2;
    opts->inverted_x2tdma = saved->inverted_x2tdma;
    opts->inverted_dmr = saved->inverted_dmr;
    opts->inverted_dpmr = saved->inverted_dpmr;
    opts->inverted_ysf = saved->inverted_ysf;
    opts->inverted_m17 = saved->inverted_m17;
    opts->dmr_stereo = saved->dmr_stereo;
    opts->dmr_mono = saved->dmr_mono;
    opts->use_cosine_filter = saved->use_cosine_filter;
    opts->ssize = saved->ssize;
    opts->msize = saved->msize;
    opts->analog_only = saved->analog_only;
    opts->monitor_input_audio = saved->monitor_input_audio;
    opts->analog_demod = saved->analog_demod;
    DSD_MEMCPY(opts->output_name, saved->output_name, sizeof(opts->output_name));
}

void
dsd_scan_settings_restore(const dsd_scan_settings* saved, dsd_opts* opts, dsd_state* state) {
    if (!saved || !opts || !state) {
        return;
    }
    scan_settings_restore_opts(saved, opts);
    state->M = saved->force_key;
    state->rf_mod = saved->state_rf_mod;
    dsd_state_set_symbol_timing(state, saved->state_samplesPerSymbol, saved->state_symbolCenter,
                                saved->state_symbol_timing_symbol_rate_hz);
    state->dmr_stereo = saved->state_dmr_stereo;
    state->sps_hunt_idx = saved->state_sps_hunt_idx;
}

static int
scan_settings_fields_equal(const dsd_scan_settings* a, const dsd_scan_settings* b, const size_t* fields, size_t count) {
    for (size_t i = 0; i < count; i++) {
        const int* av = (const int*)((const unsigned char*)a + fields[i]);
        const int* bv = (const int*)((const unsigned char*)b + fields[i]);
        if (*av != *bv) {
            return 0;
        }
    }
    return 1;
}

/* Whether @p settings filter with the configured channel width of analog kind @p kind: only the analog family does, and
 * only with the width of the analog kind it runs (dsd_scan_settings::analog_demod). A digital row runs its own channel
 * profile, and the other kind's width filters nothing until a switch to that kind, so either width edited where it is
 * not in force (the width command, a config apply) is no acquisition change there (issue #524). */
static int
scan_settings_width_in_force(const dsd_scan_settings* settings, int kind) {
    return settings->analog_only == 1
           && (settings->analog_demod == DSD_ANALOG_DEMOD_AM) == (kind == DSD_ANALOG_DEMOD_AM);
}

/* The channel width in force equal in @p a and @p b, whose analog_demod the caller has already found equal. */
static int
scan_settings_width_in_force_equal(const dsd_scan_settings* a, const dsd_scan_settings* b) {
    if (scan_settings_width_in_force(a, DSD_ANALOG_DEMOD_AM)) {
        return a->analog_am_bandwidth_hz == b->analog_am_bandwidth_hz;
    }
    if (scan_settings_width_in_force(a, DSD_ANALOG_DEMOD_FM)) {
        return a->analog_nfm_bandwidth_hz == b->analog_nfm_bandwidth_hz;
    }
    return 1;
}

/* The configured channel widths @p src does not run (scan_settings_width_in_force()) into @p dst: configuration a
 * command may have edited, which the row keeps as edited rather than put back, since dsd_scan_settings_equal() never
 * compared them. */
static void
scan_settings_copy_idle_widths(dsd_scan_settings* dst, const dsd_scan_settings* src) {
    if (!scan_settings_width_in_force(src, DSD_ANALOG_DEMOD_FM)) {
        dst->analog_nfm_bandwidth_hz = src->analog_nfm_bandwidth_hz;
    }
    if (!scan_settings_width_in_force(src, DSD_ANALOG_DEMOD_AM)) {
        dst->analog_am_bandwidth_hz = src->analog_am_bandwidth_hz;
    }
}

int
dsd_scan_settings_equal(const dsd_scan_settings* a, const dsd_scan_settings* b, int include_timing) {
    /* Explicit membership, independent of struct order and padding. */
    static const size_t options[] = {
        offsetof(dsd_scan_settings, frame_dstar),
        offsetof(dsd_scan_settings, frame_x2tdma),
        offsetof(dsd_scan_settings, frame_p25p1),
        offsetof(dsd_scan_settings, frame_p25p2),
        offsetof(dsd_scan_settings, frame_nxdn48),
        offsetof(dsd_scan_settings, frame_nxdn96),
        offsetof(dsd_scan_settings, frame_dmr),
        offsetof(dsd_scan_settings, frame_dpmr),
        offsetof(dsd_scan_settings, frame_provoice),
        offsetof(dsd_scan_settings, frame_ysf),
        offsetof(dsd_scan_settings, frame_m17),
        offsetof(dsd_scan_settings, frame_tetra),
        offsetof(dsd_scan_settings, mod_c4fm),
        offsetof(dsd_scan_settings, mod_qpsk),
        offsetof(dsd_scan_settings, mod_gfsk),
        offsetof(dsd_scan_settings, mod_cli_lock),
        offsetof(dsd_scan_settings, mod_p25p2_c4fm),
        offsetof(dsd_scan_settings, mod_p25p2_profile_lock),
        offsetof(dsd_scan_settings, inverted_p2),
        offsetof(dsd_scan_settings, inverted_x2tdma),
        offsetof(dsd_scan_settings, inverted_dmr),
        offsetof(dsd_scan_settings, inverted_dpmr),
        offsetof(dsd_scan_settings, inverted_ysf),
        offsetof(dsd_scan_settings, inverted_m17),
        offsetof(dsd_scan_settings, dmr_stereo),
        offsetof(dsd_scan_settings, dmr_mono),
        offsetof(dsd_scan_settings, use_cosine_filter),
        offsetof(dsd_scan_settings, ssize),
        offsetof(dsd_scan_settings, msize),
        offsetof(dsd_scan_settings, analog_only),
        offsetof(dsd_scan_settings, monitor_input_audio),
        offsetof(dsd_scan_settings, analog_demod),
    };
    static const size_t timing[] = {
        offsetof(dsd_scan_settings, state_rf_mod),       offsetof(dsd_scan_settings, state_samplesPerSymbol),
        offsetof(dsd_scan_settings, state_symbolCenter), offsetof(dsd_scan_settings, state_dmr_stereo),
        offsetof(dsd_scan_settings, state_sps_hunt_idx),
    };
    if (!a || !b) {
        return 0;
    }
    return scan_settings_fields_equal(a, b, options, sizeof(options) / sizeof(options[0]))
           && scan_settings_width_in_force_equal(a, b)
           && strncmp(a->output_name, b->output_name, sizeof(a->output_name)) == 0
           && (!include_timing || scan_settings_fields_equal(a, b, timing, sizeof(timing) / sizeof(timing[0])));
}

dsd_scan_key_capability
dsd_scan_mode_key_capability(dsd_scan_mode mode) {
    switch (mode) {
        case DSD_SCAN_MODE_INHERIT:
        case DSD_SCAN_MODE_P25:
        case DSD_SCAN_MODE_DMR:
        case DSD_SCAN_MODE_NXDN96:
        case DSD_SCAN_MODE_NXDN48: return DSD_SCAN_KEYS_FULL;
        case DSD_SCAN_MODE_DPMR: return DSD_SCAN_KEYS_SCRAMBLER;
        case DSD_SCAN_MODE_M17: return DSD_SCAN_KEYS_SESSION;
        case DSD_SCAN_MODE_DSTAR:
        case DSD_SCAN_MODE_YSF:
        case DSD_SCAN_MODE_NFM:
        case DSD_SCAN_MODE_AM:
        case DSD_SCAN_MODE_TETRA_DMO:
        default: return DSD_SCAN_KEYS_NONE;
    }
}

const char*
dsd_scan_mode_key_refusal(dsd_scan_mode mode) {
    switch (dsd_scan_mode_key_capability(mode)) {
        case DSD_SCAN_KEYS_SCRAMBLER: return "it takes only an -R scrambler key in its options";
        case DSD_SCAN_KEYS_SESSION: return "it takes no keys of its own: the session's keys apply";
        case DSD_SCAN_KEYS_NONE: return "it decrypts nothing";
        case DSD_SCAN_KEYS_FULL:
        default: return NULL;
    }
}

dsd_decode_mode_profile
dsd_scan_mode_profile(dsd_scan_mode mode) {
    return dsd_decode_mode_profile_for(
        (unsigned)mode < sizeof(mode_presets) / sizeof(mode_presets[0]) ? mode_presets[mode] : DSDCFG_MODE_AUTO);
}

dsd_scan_mode
dsd_scan_mode_active(const dsd_state* state) {
    const scan_scope* scope = scan_scope_get(state);
    return scope && !scope->suspended ? scope->mode : DSD_SCAN_MODE_INHERIT;
}

dsd_scan_mode
dsd_scan_mode_row(const dsd_state* state) {
    const scan_scope* scope = scan_scope_get(state);
    return scope ? scope->mode : DSD_SCAN_MODE_INHERIT;
}

const dsd_scan_settings*
dsd_scan_mode_suspended_effective(const dsd_state* state) {
    const scan_scope* scope = scan_scope_get(state);
    return scope && scope->suspended ? &scope->effective : NULL;
}

/* Whether the target @p scope runs makes its own CQPSK choice, which stands over DSD_NEO_CQPSK where its tune lands out
 * of the analog family (issue #583), and the CQPSK state the row lands with, in @p out_cqpsk. The choice is the
 * target's under --trunk-scan for a P25 target with a modulation value (auto, c4fm or cqpsk), whose state is the
 * modulation its decoder runs (@p decoder_cqpsk: the scanner puts the target's modulation, or an auto target's learned
 * one, into rf_mod before the row is timed), and for every other digital target, whose CQPSK state is its class's
 * whatever the decoder's rf_mod says (issue #890): off for DMR, NXDN at either rate, dPMR, D-STAR, YSF and M17, which
 * the engine's landing profile always lands on the FSK discriminator (a -mq lock leaves such a target with no
 * modulation of its own on rf_mod 1), and on for TETRA DMO, which runs only on the CQPSK chain. Under --trunk-scan the
 * scopes are the coordinator's, one per target type's class, so this is the rule the engine attaches the digital
 * family by (dsd_engine_prepare_digital_family()), with the CQPSK state its landing profile queues
 * (dsd_engine_trunk_scan_active_class_landing()): the decoder is timed, and a republish asks, for the CQPSK state the
 * tune lands. A -Y row of the same modes, and a P25 target with no modulation, make no choice of their own: they land
 * with @p decoder_cqpsk where an open of the mode would, DSD_NEO_CQPSK deciding when set. A -Y tetra-dmo row is the
 * exception (issue #890): its class has one chain, the CQPSK one, whatever a global -m lock puts on rf_mod, so it lands
 * there as a tetra-dmo-conventional target does (docs/trunk-scan.md: a lock may keep its slicer setting, while the
 * chain stays the class's). */
static int
scan_scope_cqpsk_choice(const dsd_opts* opts, const scan_scope* scope, int decoder_cqpsk, int* out_cqpsk) {
    *out_cqpsk = decoder_cqpsk ? 1 : 0;
    if (!scope || scope->mode == DSD_SCAN_MODE_INHERIT || dsd_scan_mode_is_analog(scope->mode)) {
        return 0;
    }
    if (opts->trunk_scan_enabled != 1) {
        if (scope->mode != DSD_SCAN_MODE_TETRA_DMO) {
            return 0;
        }
        *out_cqpsk = 1;
        return 1;
    }
    if (scope->mode == DSD_SCAN_MODE_P25) {
        return (scope->modulation == DSD_SCAN_MODULATION_AUTO || scope->modulation == DSD_SCAN_MODULATION_C4FM
                || scope->modulation == DSD_SCAN_MODULATION_CQPSK)
                   ? 1
                   : 0;
    }
    /* TETRA's pi/4-DQPSK runs only on the CQPSK chain (EN 300 396-2 clause 5.3); every other class, the FSK
       discriminator. */
    *out_cqpsk = scope->mode == DSD_SCAN_MODE_TETRA_DMO ? 1 : 0;
    return 1;
}

/* The output rate a tune that lands no family leaves an RTL stream at, or 0 when it publishes none. On a front end that
 * stays digital the row's tune or request still moves it where the chain or the symbol rate moves the digital_resample
 * decision (CQPSK symbols are never resampled, an FSK stream below 48 kHz is), and it runs the CQPSK state it is asked
 * for, whatever DSD_NEO_CQPSK says. A row with no symbol clock and the M17 encoder's monitor keep the live rate. */
static int
scan_stream_rate_hz(const dsd_opts* opts, int symbol_rate_hz, int cqpsk) {
    if (symbol_rate_hz > 0 && !dsd_opts_is_analog_family(opts) && opts->m17encoder != 1) {
        const unsigned int profile_hz =
            dsd_rtl_stream_metrics_hook_output_rate_for_family(DSD_RX_FAMILY_DIGITAL, cqpsk ? 1 : 0, symbol_rate_hz, 1);
        if (profile_hz > 0U) {
            return (int)profile_hz;
        }
    }
    return (int)dsd_rtl_stream_metrics_hook_output_rate_hz();
}

/* The rate a row with @p symbol_rate_hz (0: no symbol clock) is timed for; see dsd_scan_mode_symbol_timing_rate_hz().
 * @p cqpsk_explicit says @p cqpsk is the target's own choice (scan_scope_cqpsk_choice(), which gives both). @p row is
 * the live scope of the row being timed, which records the landing decision this timing used (NULL: the configured
 * decoder, no row). The settings in force say whether the digital family lands: a typed digital row's do on an analog
 * session too, whatever mode is configured (issue #1195). */
static int
scan_timing_rate_hz(const dsd_opts* opts, scan_scope* row, int symbol_rate_hz, int cqpsk, int cqpsk_explicit) {
    const int input_rate = dsd_opts_current_input_timing_rate(opts);
    const int timed_digital_family = row && row->timed_digital_family;
    if (row) {
        row->timed_digital_family = 0;
    }
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return input_rate;
    }
    if (symbol_rate_hz > 0 && !dsd_opts_is_analog_family(opts)
        && (timed_digital_family || dsd_rtl_stream_metrics_hook_family_landing_after_pending())) {
        /* The tune switches the family, and the output rate with it, only once it lands on the demod thread. It
           lands the digital family whenever the engine attaches one to it, by the same answer (issue #583): the
           analog family runs now, or an analog retune or request already outstanding lands it, or a retune that
           carries the digital family is still outstanding (the row's own, when a command re-times the row before it
           lands), which lands the digital family's landing even on a front end already digital. A row already timed
           for that landing stays timed for it even when the answer has fallen to 0 since (the analog work
           outstanding then failed, or was refused or replaced): the engine attaches the family to the row's retune
           by the row's decision too (dsd_scan_mode_take_timed_digital_family()). It lands the target's own CQPSK
           choice where it has one, and otherwise the one DSD_NEO_CQPSK names when set. */
        const unsigned int landing_hz = dsd_rtl_stream_metrics_hook_output_rate_for_family(
            DSD_RX_FAMILY_DIGITAL, cqpsk ? 1 : 0, symbol_rate_hz, cqpsk_explicit ? 1 : 0);
        if (landing_hz > 0U) {
            if (row) {
                row->timed_digital_family = 1;
            }
            return (int)landing_hz;
        }
    }
    const int stream_rate = scan_stream_rate_hz(opts, symbol_rate_hz, cqpsk);
    return stream_rate > 0 ? stream_rate : input_rate;
}

int
dsd_scan_mode_symbol_timing_rate_hz(const dsd_opts* opts, const dsd_state* state, int symbol_rate_hz, int cqpsk) {
    if (!opts) {
        return 0;
    }
    scan_scope* scope = scan_scope_get(state);
    int landing_cqpsk = 0;
    const int cqpsk_explicit = scan_scope_cqpsk_choice(opts, scope, cqpsk, &landing_cqpsk);
    return scan_timing_rate_hz(opts, scope, symbol_rate_hz, landing_cqpsk, cqpsk_explicit);
}

int
dsd_scan_mode_timed_digital_family(const dsd_state* state) {
    const scan_scope* scope = scan_scope_get(state);
    return scope && scope->timed_digital_family ? 1 : 0;
}

int
dsd_scan_mode_cqpsk_explicit(const dsd_opts* opts, const dsd_state* state, int* out_cqpsk) {
    int cqpsk = (state && state->rf_mod == 1) ? 1 : 0;
    const int cqpsk_explicit = opts ? scan_scope_cqpsk_choice(opts, scan_scope_get(state), cqpsk, &cqpsk) : 0;
    if (out_cqpsk) {
        *out_cqpsk = cqpsk;
    }
    return cqpsk_explicit;
}

int
dsd_scan_mode_chain_rf_mod(const dsd_opts* opts, const dsd_state* state) {
    if (!state) {
        return 0;
    }
    int row_cqpsk = 0;
    if (!dsd_scan_mode_cqpsk_explicit(opts, state, &row_cqpsk)) {
        return state->rf_mod;
    }
    if (row_cqpsk) {
        return 1;
    }
    return state->rf_mod == 1 ? 2 : state->rf_mod;
}

int
dsd_scan_mode_timed_cqpsk(const dsd_state* state, int* out_cqpsk) {
    const scan_scope* scope = state ? scan_scope_get(state) : NULL;
    if (!scope || scope->timed_cqpsk < 0) {
        return 0;
    }
    if (out_cqpsk) {
        *out_cqpsk = scope->timed_cqpsk ? 1 : 0;
    }
    return 1;
}

int
dsd_scan_mode_take_timed_digital_family(const dsd_state* state) {
    scan_scope* scope = scan_scope_get(state);
    if (!scope || !scope->timed_digital_family) {
        return 0;
    }
    scope->timed_digital_family = 0;
    return 1;
}

/* Time the decoder for the row @p scope describes, whose class dsd_opts already holds here. An analog row has no symbol
 * clock and keeps the live rate. The live scope records the decision, @p scope itself or,
 * for a row dsd_scan_mode_prepare() stages on a temporary scope, the one its tune is prepared under. */
static void
scan_scope_apply_timing(const dsd_opts* opts, dsd_state* state, const scan_scope* scope,
                        dsd_decode_mode_profile profile) {
    const int clock_hz = dsd_scan_mode_is_analog(scope->mode) ? 0 : profile.symbol_rate_hz;
    int landing_cqpsk = 0;
    const int cqpsk_explicit = scan_scope_cqpsk_choice(opts, scope, state->rf_mod == 1, &landing_cqpsk);
    scan_scope* live = scan_scope_get(state);
    if (live) {
        live->timed_cqpsk = cqpsk_explicit ? landing_cqpsk : -1;
    }
    const int rate_hz = scan_timing_rate_hz(opts, live, clock_hz, landing_cqpsk, cqpsk_explicit);
    const int sps = dsd_opts_compute_sps_rate(opts, profile.symbol_rate_hz, rate_hz);
    dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), profile.symbol_rate_hz);
    state->sps_hunt_idx = (int)profile.sps_profile_index;
}

/* How a row's decoder is put in place: staged for a tune whose settings are put back after it (dsd_scan_mode_prepare()),
 * or committed with the row (dsd_scan_mode_enter(), dsd_scan_mode_resume()). */
typedef enum { SCAN_ROW_STAGED = 0, SCAN_ROW_COMMITTED = 1 } scan_row_apply;

/* Put the row @p scope describes over the configured decoder, all but its symbol timing, and fill @p out_profile with
 * the profile the row is timed with. Returns 0 for a blank row, which runs the configured decoder with its timing. The
 * caller times the row (scan_scope_apply_timing()) once the modulation the row runs is decided: the preset's, the
 * configured lock's or the scope's, and on resume the one a P25 row learned (dsd_scan_mode_resume()). A typed row of
 * any class but tetra-dmo runs no TETRA decoder: committed, it leaves TETRA as its preset does (keeping the state
 * allocated while a scan session with a TETRA DMO row holds it, dsd_state::tetra_ext_scan_held, issue #890); staged, the
 * TETRA session stays whole until a commit (dsd_stage_decode_mode_preset()), so a transition that fails before one goes
 * back to it as it was. A tetra-dmo row runs the TETRA preset (issue #890), which keeps the TETRA decoder and what it
 * holds; the scan starts that state cold at the landing (tetra_scan_visit_reset()).
 */
static int
scan_scope_apply_row_decoder(dsd_opts* opts, dsd_state* state, const scan_scope* scope, scan_row_apply how,
                             dsd_decode_mode_profile* out_profile) {
    dsd_scan_settings_restore(&scope->configured, opts, state);
    if (scope->mode == DSD_SCAN_MODE_INHERIT) {
        *out_profile = dsd_scan_mode_profile(DSD_SCAN_MODE_INHERIT);
        return 0;
    }
    opts->mod_p25p2_c4fm = 0;
    opts->mod_p25p2_profile_lock = 0;
    const int channels = opts->pulse_digi_out_channels;
    const int rate = opts->pulse_digi_rate_out;
    /* The configured EDACS addressing is the session's, which a row's preset would clear: the row leaves it be. */
    const int ea_mode = state->ea_mode;
    const unsigned short esk_mask = state->esk_mask;
    if (how == SCAN_ROW_COMMITTED) {
        (void)dsd_apply_decode_mode_preset(mode_presets[scope->mode], DSD_DECODE_PRESET_PROFILE_CLI, opts, state);
    } else {
        (void)dsd_stage_decode_mode_preset(mode_presets[scope->mode], DSD_DECODE_PRESET_PROFILE_CLI, opts, state);
    }
    state->ea_mode = ea_mode;
    state->esk_mask = esk_mask;
    if (scope->mode == DSD_SCAN_MODE_P25) {
        opts->frame_dmr = 0;
        opts->frame_x2tdma = 0;
        DSD_SNPRINTF(opts->output_name, sizeof(opts->output_name), "%s", "P25");
    }
    opts->pulse_digi_out_channels = channels;
    opts->pulse_digi_rate_out = rate;
    if (scope->configured.mod_cli_lock) {
        opts->mod_c4fm = scope->configured.mod_c4fm;
        opts->mod_qpsk = scope->configured.mod_qpsk;
        opts->mod_gfsk = scope->configured.mod_gfsk;
        if (scope->mode == DSD_SCAN_MODE_P25) {
            opts->mod_p25p2_c4fm = scope->configured.mod_p25p2_c4fm;
            opts->mod_p25p2_profile_lock = scope->configured.mod_p25p2_profile_lock;
        }
        state->rf_mod = dsd_opts_modulation(opts);
    }
    if (scope->modulation != DSD_SCAN_MODULATION_INHERIT) {
        dsd_scan_mode_apply_modulation(opts, scope->mode, scope->modulation);
        state->rf_mod = dsd_opts_modulation(opts);
    }
    *out_profile = dsd_scan_mode_profile(scope->mode);
    if (scope->mode == DSD_SCAN_MODE_P25 && opts->mod_p25p2_profile_lock
        && scope->configured.state_sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4) {
        *out_profile = dsd_decode_mode_profile_for(DSDCFG_MODE_P25P2);
    }
    return 1;
}

static void
scan_scope_apply_decoder(dsd_opts* opts, dsd_state* state, const scan_scope* scope, scan_row_apply how) {
    dsd_decode_mode_profile profile;
    if (scan_scope_apply_row_decoder(opts, state, scope, how, &profile)) {
        scan_scope_apply_timing(opts, state, scope, profile);
        return;
    }
    /* A blank row runs the configured decoder with its timing, and so its chain: no choice of its own, so none a row
       timed before it left on the live scope (issue #890) answers for it. */
    scan_scope* live = scan_scope_get(state);
    if (live) {
        live->timed_cqpsk = -1;
    }
}

typedef void (*scan_option_applier)(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values);

static void
scan_option_apply_force(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)opts;
    state->M = values->force;
}

static void
scan_option_apply_crc(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    dsd_opts_set_relaxed_crc(opts, !values->strict_crc);
}

static void
scan_option_apply_voice(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    opts->scan_voice_only = values->voice_only;
}

static void
scan_option_apply_qualify(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    opts->scan_voice_qualify_ms = values->qualify_ms;
}

static void
scan_option_apply_hold(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    opts->scan_voice_hold_ms = values->hold_ms;
}

static void
scan_option_apply_max_visit(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    opts->scan_max_visit_ms = values->max_visit_ms;
}

static void
scan_option_apply_mute_dmr(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    opts->dmr_mute_encL = values->mute_dmr;
    opts->dmr_mute_encR = values->mute_dmr;
}

static void
scan_option_apply_mute_p25(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    (void)values;
    /* Direct option text arms decryption; undecodable P25 audio stays muted. */
    opts->unmute_encrypted_p25 = 0;
}

static void
scan_option_apply_data(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    opts->trunk_tune_data_calls = values->tune_data_calls;
}

static void
scan_option_apply_p25_candidates(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    (void)values;
    opts->p25_prefer_candidates = 1;
}

static void
scan_option_apply_enc(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    opts->trunk_tune_enc_calls = values->tune_enc_calls;
}

static void
scan_option_apply_group(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    DSD_MEMCPY(opts->group_in_file, values->group_file, sizeof(opts->group_in_file));
}

static void
scan_option_apply_squelch(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    if (dsd_squelch_mode_is_dynamic(values->squelch_mode)) {
        const dsd_squelch_setting setting =
            dsd_squelch_setting_dynamic(values->squelch_mode, values->squelch_margin_db);
        dsd_squelch_setting_store(opts, &setting);
        return;
    }
    /* The rtl_sql conversion every other squelch entry point uses: 0 is off. */
    opts->rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    opts->rtl_squelch_level = dsd_squelch_level_from_sql((double)values->squelch_db);
}

static void
scan_option_apply_bandwidth(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    /* The width of the demodulator the row's own spelling names: an am row's --am-bandwidth-hz, an nfm row's
     * --nfm-bandwidth-hz. */
    if (values->channel_bw_kind == DSD_ANALOG_DEMOD_AM) {
        opts->analog_am_bandwidth_hz = values->channel_bw_hz;
    } else {
        opts->analog_nfm_bandwidth_hz = values->channel_bw_hz;
    }
}

static void
scan_option_apply_tone(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    /* Only an nfm row parses a policy; --no-tone-filter turns it off for the row. */
    opts->analog_tone_filter = values->tone_filter;
    opts->analog_tone_set = values->tone_set;
}

/* One applier per row option that lands in dsd_opts/dsd_state. A new row option adds a row
 * here, never a branch: the lookup stays flat however many options the grammar grows. */
static void
scan_option_apply_receive(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    (void)state;
    for (int kind = 0; kind < DSD_RECEIVE_FILTER_COUNT; kind++) {
        if (values->present & (DSD_SCAN_OPT_SLOT << kind)) {
            opts->receive.filters[kind] = values->receive.filters[kind];
        }
    }
    if (values->present & DSD_SCAN_OPT_NAMES) {
        opts->receive.names = values->receive.names;
    }
}

static const struct {
    uint32_t field;
    scan_option_applier apply;
} scan_option_appliers[] = {
    {DSD_SCAN_OPT_FORCE, scan_option_apply_force},
    {DSD_SCAN_OPT_CRC, scan_option_apply_crc},
    {DSD_SCAN_OPT_VOICE, scan_option_apply_voice},
    {DSD_SCAN_OPT_QUALIFY, scan_option_apply_qualify},
    {DSD_SCAN_OPT_HOLD, scan_option_apply_hold},
    {DSD_SCAN_OPT_MAX_VISIT, scan_option_apply_max_visit},
    {DSD_SCAN_OPT_MUTE_DMR, scan_option_apply_mute_dmr},
    {DSD_SCAN_OPT_MUTE_P25, scan_option_apply_mute_p25},
    {DSD_SCAN_OPT_DATA, scan_option_apply_data},
    {DSD_SCAN_OPT_P25_CANDIDATES, scan_option_apply_p25_candidates},
    {DSD_SCAN_OPT_ENC, scan_option_apply_enc},
    {DSD_SCAN_OPT_GROUP, scan_option_apply_group},
    {DSD_SCAN_OPT_SQUELCH, scan_option_apply_squelch},
    {DSD_SCAN_OPT_BANDWIDTH, scan_option_apply_bandwidth},
    {DSD_SCAN_OPT_TONE, scan_option_apply_tone},
    {DSD_SCAN_OPT_RECEIVE, scan_option_apply_receive},
};

static void
scan_options_apply(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    for (size_t i = 0; i < sizeof(scan_option_appliers) / sizeof(scan_option_appliers[0]); i++) {
        if (values->present & scan_option_appliers[i].field) {
            scan_option_appliers[i].apply(opts, state, values);
        }
    }
}

/* Squelch levels are mean powers spanning many decades (-100 dB is 1e-10), so "changed" is a
 * relative test (dsd_squelch_setting_equal()); off (0.0) differs from every real threshold, and AUTO from every level. */
static int
scan_squelch_changed(const dsd_squelch_setting* before, const dsd_opts* opts) {
    const dsd_squelch_setting after = dsd_squelch_setting_of_opts(opts);
    return !dsd_squelch_setting_equal(before, &after);
}

/* Hand the RTL demodulator the squelch now in force. Only the scope's entry points call this:
 * prepare and scan_scope_apply() also run on temporary scopes and never reach the hardware. The engine's settle
 * (dsd_receiver_gate_settle_hook_run(), issue #899) writes the gate only while none of the decoder's own tune or family
 * requests is outstanding, so a row's edit or commit never lands on a channel the receiver has not reached; a runtime
 * with no engine installed hands the fields over as they are. */
static void
scan_squelch_push(const dsd_opts* opts, const dsd_state* state) {
    if (opts->audio_in_type != AUDIO_IN_RTL || dsd_receiver_gate_settle_hook_run(opts, state)) {
        return;
    }
    const dsd_squelch_setting setting = dsd_squelch_setting_of_opts(opts);
    (void)dsd_rtl_stream_metrics_hook_set_channel_squelch_setting(&setting);
}

/* Push the level now in force when it differs from what the demod holds: `held` (dsd_opts before
 * this entry point), or the level from before a pending enter. A suspended scope already holds
 * the configured values in dsd_opts, while the demod was last told the row's threshold (suspend
 * does not push; resume does), so after an entry point that found the scope suspended the demod
 * level is unknown and the push is unconditional. */
static void
scan_squelch_settle(scan_scope* scope, const dsd_opts* opts, const dsd_state* state, dsd_squelch_setting held) {
    const scan_squelch_pending pending = scope->squelch_pending;
    scope->squelch_pending = SCAN_SQUELCH_SETTLED;
    if (pending == SCAN_SQUELCH_ENTERED) {
        held = scope->squelch_entered_from;
    }
    if (pending == SCAN_SQUELCH_UNKNOWN || scan_squelch_changed(&held, opts)) {
        scan_squelch_push(opts, state);
    }
}

static void
scan_scope_apply(dsd_opts* opts, dsd_state* state, const scan_scope* scope, scan_row_apply how) {
    scan_scope_apply_decoder(opts, state, scope, how);
    scan_options_apply(opts, state, &scope->options);
}

/* The last number dsd_scan_mode_options() stamped (decoder thread only); never 0, which no install stamps. */
static uint32_t g_scan_scope_seq;

int
dsd_scan_mode_options(dsd_opts* opts, dsd_state* state, const dsd_scan_option_values* values) {
    scan_scope* scope = scan_scope_get(state);
    if (!scope || !opts) {
        return -1;
    }
    DSD_MEMSET(&scope->options, 0, sizeof(scope->options));
    if (values) {
        scope->options = *values;
    }
    /* The options and the row on air reach the frontends in two snapshots: the same number in both says the options
       are this row's (dsd_app_scan_row_view::opts_match), whichever was published first. */
    g_scan_scope_seq = (g_scan_scope_seq % UINT32_MAX) + 1U; /* 1..UINT32_MAX, wrapping past 0 */
    opts->scan_row_scope_seq = g_scan_scope_seq;
    state->scan_row_scope_seq = g_scan_scope_seq;
    if (!scope->suspended) {
        const dsd_squelch_setting squelch_before = dsd_squelch_setting_of_opts(opts);
        scan_settings_restore_row_opts(&scope->configured, opts);
        scan_settings_restore_widths(&scope->configured, opts);
        state->M = scope->configured.force_key;
        scan_options_apply(opts, state, &scope->options);
        /* An analog row with no squelch of its own runs the analog default (issue #899), in the same push. */
        (void)dsd_squelch_analog_default_sync(opts, state);
        scan_squelch_settle(scope, opts, state, squelch_before);
    }
    return 0;
}

/* A scope's storage held for a later dsd_scan_mode_begin_reserved(): the scope itself, first, so the scope and its
   reserve are one allocation that free() releases either way. */
struct dsd_scan_scope_reserve {
    scan_scope scope;
};

/* Open @p scope (zeroed storage) with the configured baseline @p opts and @p state hold now. */
static void
scan_scope_open(const dsd_opts* opts, dsd_state* state, scan_scope* scope) {
    dsd_scan_settings_capture(opts, state, &scope->configured);
    scope->configured_mode = dsd_infer_decode_mode_preset_exact(opts);
    scope->timed_cqpsk = -1; /* no row timed yet */
    (void)dsd_state_ext_set(state, DSD_STATE_EXT_RUNTIME_SCAN_MODE, scope, free);
}

int
dsd_scan_mode_begin(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    if (scan_scope_get(state)) {
        return 0;
    }
    scan_scope* scope = (scan_scope*)calloc(1, sizeof(*scope));
    if (!scope) {
        return -1;
    }
    scan_scope_open(opts, state, scope);
    return 0;
}

dsd_scan_scope_reserve*
dsd_scan_mode_reserve(void) {
    return (dsd_scan_scope_reserve*)calloc(1, sizeof(dsd_scan_scope_reserve));
}

void
dsd_scan_mode_begin_reserved(const dsd_opts* opts, dsd_state* state, dsd_scan_scope_reserve* reserve) {
    if (!reserve) {
        return;
    }
    if (!opts || !state || scan_scope_get(state)) {
        free(reserve);
        return;
    }
    scan_scope_open(opts, state, &reserve->scope);
}

void
dsd_scan_mode_reserve_free(dsd_scan_scope_reserve* reserve) {
    free(reserve);
}

int
dsd_scan_mode_enter(dsd_opts* opts, dsd_state* state, dsd_scan_mode mode) {
    if (!opts || !state || (unsigned)mode >= sizeof(mode_presets) / sizeof(mode_presets[0])) {
        return -1;
    }
    if (dsd_scan_mode_begin(opts, state) != 0) {
        return -1;
    }
    scan_scope* scope = scan_scope_get(state);
    if (!scope) {
        return -1;
    }
    const dsd_squelch_setting squelch_before = dsd_squelch_setting_of_opts(opts);
    const int was_suspended = scope->suspended;
    DSD_MEMSET(&scope->options, 0, sizeof(scope->options));
    scope->modulation = 0;
    scope->mode = mode;
    scope->suspended = 0;
    /* A new row makes its own landing decision. */
    scope->timed_digital_family = 0;
    scan_scope_apply(opts, state, scope, SCAN_ROW_COMMITTED);
    /* No push here: the row's own options follow, and dsd_scan_mode_options() pushes the net
     * change once. A transition already pending keeps its origin, since the demod has heard
     * nothing since. */
    if (was_suspended) {
        scope->squelch_pending = SCAN_SQUELCH_UNKNOWN;
    } else if (scope->squelch_pending == SCAN_SQUELCH_SETTLED) {
        scope->squelch_entered_from = squelch_before;
        scope->squelch_pending = SCAN_SQUELCH_ENTERED;
    }
    return 0;
}

dsdneoUserDecodeMode
dsd_scan_mode_configured_preset(const dsd_opts* opts, const dsd_state* state) {
    const dsdneoUserDecodeMode mode = dsd_scan_mode_configured_preset_exact(opts, state);
    return mode == DSDCFG_MODE_UNSET ? DSDCFG_MODE_AUTO : mode;
}

dsdneoUserDecodeMode
dsd_scan_mode_configured_preset_exact(const dsd_opts* opts, const dsd_state* state) {
    const scan_scope* scope = scan_scope_get(state);
    return scope && !scope->suspended ? scope->configured_mode : dsd_infer_decode_mode_preset_exact(opts);
}

void
dsd_scan_mode_leave(dsd_opts* opts, dsd_state* state) {
    scan_scope* scope = scan_scope_get(state);
    if (!scope || !opts) {
        return;
    }
    const dsd_squelch_setting squelch_before = dsd_squelch_setting_of_opts(opts);
    if (scope->suspended) {
        scope->squelch_pending = SCAN_SQUELCH_UNKNOWN;
        /* The options hold the configuration the suspending command left (its squelch edits included), which the
           session resolves its gate from once the scope is gone, not the copy taken before it ran (issue #899). */
        dsd_scan_settings_capture(opts, state, &scope->configured);
    } else {
        dsd_scan_settings_restore(&scope->configured, opts, state);
    }
    /* The session after the scan: no row, so the analog default goes by the decoder left on air (issue #899). */
    DSD_MEMSET(&scope->options, 0, sizeof(scope->options));
    scope->suspended = 0;
    (void)dsd_squelch_analog_default_sync(opts, state);
    scan_squelch_settle(scope, opts, state, squelch_before);
    (void)dsd_state_ext_set(state, DSD_STATE_EXT_RUNTIME_SCAN_MODE, NULL, NULL);
}

int
dsd_scan_mode_suspend(dsd_opts* opts, dsd_state* state) {
    scan_scope* scope = scan_scope_get(state);
    if (!scope || !opts || scope->suspended) {
        return 0;
    }
    dsd_scan_settings_capture(opts, state, &scope->effective);
    dsd_scan_settings_restore(&scope->configured, opts, state);
    scope->suspended = 1;
    return 1;
}

/* Whether the row on air under @p scope is analog. The options hold the row's decoder, or while a command holds the
   scope suspended the configured one, which an inherited row runs (as the command left it) and a typed row runs its own
   class over. */
static int
scan_row_on_air_analog(const dsd_opts* opts, const scan_scope* scope) {
    if (scope->suspended && scope->mode != DSD_SCAN_MODE_INHERIT) {
        return dsd_scan_mode_is_analog(scope->mode) && opts && opts->m17encoder != 1;
    }
    return dsd_opts_is_analog_family(opts);
}

dsd_squelch_setting
dsd_scan_mode_channel_squelch(const dsd_opts* opts, const dsd_state* state) {
    const scan_scope* scope = scan_scope_get(state);
    if (!scope) {
        return dsd_squelch_channel_gate(opts, state, NULL, dsd_opts_is_analog_family(opts));
    }
    return dsd_squelch_channel_gate(opts, state, &scope->options, scan_row_on_air_analog(opts, scope));
}

dsd_squelch_setting
dsd_scan_mode_digital_squelch(const dsd_opts* opts, const dsd_state* state) {
    const scan_scope* scope = scan_scope_get(state);
    /* A digital row's own squelch is its gate; an analog row's own belongs to that row, never to the digital landing
       after it, which runs the session's (issue #899). */
    const dsd_scan_option_values* row = scope && !scan_row_on_air_analog(opts, scope) ? &scope->options : NULL;
    return dsd_squelch_channel_gate(opts, state, row, 0);
}

int
dsd_scan_mode_updating(const dsd_state* state) {
    const scan_scope* scope = scan_scope_get(state);
    return scope && scope->suspended;
}

/* A command run while the scope was suspended timed the configured decoder at the live output rate. While the RTL front
 * end still runs the analog family for the analog row on air (issue #526) and the configured mode is digital, that is
 * the monitor's resampled audio rate, not the rate the configured decoder runs at: the digital family's, which an
 * untyped row's tune or the leave lands it on, and which nothing retimes it for once it is the saved baseline. Time it
 * for that family, as svc_publish_symbol_profile() times a mode change made outside a row. The profile is the
 * configured one (the scope is still suspended); a front end on the digital family needs nothing. */
static void
scan_configured_retime(const dsd_opts* opts, dsd_state* state) {
    if (opts->audio_in_type != AUDIO_IN_RTL || dsd_opts_is_analog_family(opts)
        || !dsd_rtl_stream_metrics_hook_analog_family_active()) {
        return;
    }
    const dsd_decode_mode_profile profile = dsd_scan_mode_effective_profile(opts, state);
    if (profile.symbol_rate_hz <= 0) {
        return;
    }
    /* The configured decoder is no target: its switch lands where an open of the mode would. It is no row either, so
       the row's landing decision is left as it is. */
    const int rate_hz = scan_timing_rate_hz(opts, NULL, profile.symbol_rate_hz, state->rf_mod == 1, 0);
    const int sps = dsd_opts_compute_sps_rate(opts, profile.symbol_rate_hz, rate_hz);
    dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), profile.symbol_rate_hz);
}

int
dsd_scan_mode_resume(dsd_opts* opts, dsd_state* state) {
    scan_scope* scope = scan_scope_get(state);
    if (!scope || !opts || !state || !scope->suspended) {
        return 0;
    }
    scan_configured_retime(opts, state);
    /* The receive policy in force before the suspension, to judge active calls by once the row's options are back. */
    const dsd_receive_policy receive_before = scope->effective.receive;
    dsd_scan_settings_capture(opts, state, &scope->configured);
    scope->configured_mode = dsd_infer_decode_mode_preset_exact(opts);
    scope->suspended = 0;
    dsd_decode_mode_profile profile;
    const int timed = scan_scope_apply_row_decoder(opts, state, scope, SCAN_ROW_COMMITTED, &profile);
    if (scope->mode == DSD_SCAN_MODE_P25) {
        /* Configuration updates do not move the receiver off its Phase 2 channel
         * or erase an unlocked modulation acquired on the current P25 row. */
        if (scope->effective.state_sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4) {
            profile = dsd_decode_mode_profile_for(DSDCFG_MODE_P25P2);
        }
        if (!opts->mod_cli_lock) {
            state->rf_mod = scope->effective.state_rf_mod;
        }
    }
    /* Timed once the row runs the modulation it keeps (issue #583): a modulation=auto target that learned CQPSK gets
       the preset's C4FM back from the row decoder until the lines above restore what it learned, and timed with that
       C4FM it would be timed for the FSK discriminator's landing (its own choice stands over DSD_NEO_CQPSK there)
       while it runs, and is republished with, CQPSK. */
    if (timed) {
        scan_scope_apply_timing(opts, state, scope, profile);
    }
    scan_options_apply(opts, state, &scope->options);
    dsd_scan_settings effective;
    dsd_scan_settings_capture(opts, state, &effective);
    /* Monitoring is audio routing, the row-scoped options are policy (forcing, CRC,
     * mutes, voice gate, group file), and a channel width the row does not filter with is
     * configuration. Fold them into the restored effective values without treating them as
     * an acquisition change or replacing live timing. */
    scope->effective.monitor_input_audio = opts->monitor_input_audio;
    scan_settings_copy_row_opts(&scope->effective, &effective);
    scan_settings_copy_idle_widths(&scope->effective, &effective);
    const int unchanged = dsd_scan_settings_equal(&scope->effective, &effective, 0);
    if (unchanged) {
        dsd_scan_settings_restore(&scope->effective, opts, state);
    }
    /* Unconditional: the command that ran while suspended may have pushed the configured
     * default straight to the demod (CONFIG_APPLY does), so a comparison with the pre-suspend
     * value would leave the row's threshold behind. The engine's settle writes it only for the channel the decoder
     * committed, which a -Y row whose retune has landed and waits for its commit is not (issue #899); without one, the
     * row on air's. */
    scope->squelch_pending = SCAN_SQUELCH_SETTLED;
    (void)dsd_squelch_analog_default_sync(opts, state);
    scan_squelch_push(opts, state);
    if (!dsd_receive_policy_equal(&receive_before, &opts->receive)) {
        dsd_frame_sync_hook_receive_policy_boundary(opts, state, dsd_receive_policy_filters_enabled(&receive_before));
    }
    return unchanged ? 0 : 1;
}

void
dsd_scan_mode_target_modulation(const dsd_state* state, dsd_scan_modulation modulation) {
    scan_scope* scope = scan_scope_get(state);
    if (scope && (unsigned)modulation <= DSD_SCAN_MODULATION_GFSK) {
        scope->modulation = modulation;
    }
}

int
dsd_scan_mode_auto_rf_mod(dsd_scan_mode mode) {
    switch (mode) {
        /* The C4FM classes: P25 Phase 1 (which a P25 target then learns), YSF, M17 and dPMR (TS 102 658 clause 4.2) are
           four-level FM, run on the C4FM slicer as their presets run them. */
        case DSD_SCAN_MODE_P25:
        case DSD_SCAN_MODE_YSF:
        case DSD_SCAN_MODE_M17:
        case DSD_SCAN_MODE_DPMR: return 0;
        /* GFSK: DMR and NXDN as trunk scan has always run them, and D-STAR's two-level GMSK (JARL STD6.0 clause
           3.1.2), which its preset names GFSK too. INHERIT keeps the GFSK this answered before it had a table. */
        case DSD_SCAN_MODE_INHERIT:
        case DSD_SCAN_MODE_DMR:
        case DSD_SCAN_MODE_NXDN96:
        case DSD_SCAN_MODE_NXDN48:
        case DSD_SCAN_MODE_DSTAR: return 2;
        case DSD_SCAN_MODE_TETRA_DMO: return 1;
        case DSD_SCAN_MODE_NFM:
        case DSD_SCAN_MODE_AM: return 0;
    }
    return 0;
}

void
dsd_scan_mode_apply_modulation(dsd_opts* opts, dsd_scan_mode mode, dsd_scan_modulation modulation) {
    if (!opts || modulation == DSD_SCAN_MODULATION_INHERIT || (unsigned)modulation > DSD_SCAN_MODULATION_GFSK) {
        return;
    }
    int mod;
    switch (modulation) {
        case DSD_SCAN_MODULATION_AUTO: mod = dsd_scan_mode_auto_rf_mod(mode); break;
        case DSD_SCAN_MODULATION_C4FM: mod = 0; break;
        case DSD_SCAN_MODULATION_CQPSK: mod = 1; break;
        case DSD_SCAN_MODULATION_GFSK: mod = 2; break;
        default: return;
    }
    opts->mod_cli_lock = modulation != DSD_SCAN_MODULATION_AUTO;
    opts->mod_p25p2_c4fm = 0;
    opts->mod_p25p2_profile_lock = 0;
    opts->mod_c4fm = mod == 0;
    opts->mod_qpsk = mod == 1;
    opts->mod_gfsk = mod == 2;
}

void
dsd_scan_mode_configured(const dsd_opts* opts, const dsd_state* state, dsd_scan_settings* out) {
    if (!opts || !state || !out) {
        return;
    }
    const scan_scope* scope = scan_scope_get(state);
    if (scope && !scope->suspended) {
        *out = scope->configured;
    } else {
        dsd_scan_settings_capture(opts, state, out);
    }
}

const dsd_scan_settings*
dsd_scan_mode_configured_view(const dsd_state* state) {
    const scan_scope* scope = scan_scope_get(state);
    return scope && !scope->suspended ? &scope->configured : NULL;
}

uint32_t
dsd_scan_mode_option_fields(const dsd_state* state) {
    const scan_scope* scope = scan_scope_get(state);
    return scope ? scope->options.present : 0;
}

const dsd_scan_option_values*
dsd_scan_mode_row_options(const dsd_state* state) {
    const scan_scope* scope = scan_scope_get(state);
    return scope ? &scope->options : NULL;
}

int
dsd_scan_mode_rigctl_request_is_session(const dsd_opts* opts, const dsd_state* state) {
    /* A paused trunk scan left its scopes: a manual request is the session's (issue #671). */
    if (!opts || dsd_trunk_scan_owns_tuner(opts, state)) {
        return 0;
    }
    if (!state) {
        return opts->scanner_mode != 1;
    }
    return scan_scope_get(state) == NULL;
}

int
dsd_scan_mode_set_configured_squelch(dsd_opts* opts, const dsd_state* state, double level) {
    const dsd_squelch_setting setting = dsd_squelch_setting_of_level(level);
    return dsd_scan_mode_set_configured_squelch_setting(opts, state, &setting);
}

int
dsd_scan_mode_set_configured_squelch_setting(dsd_opts* opts, const dsd_state* state,
                                             const dsd_squelch_setting* setting) {
    if (!opts || !setting) {
        return -1;
    }
    /* An edit of the configured squelch, from any frontend: the analog default stays out for the session (issue
       #899), and its base is back in the fields before the edit lands. */
    dsd_squelch_analog_default_end(opts);
    scan_scope* scope = state ? scan_scope_get(state) : NULL;
    /* Suspended or absent, dsd_opts holds the configured values and resume recaptures them. */
    if (scope && !scope->suspended) {
        if (dsd_squelch_mode_is_dynamic(setting->mode)) {
            scope->configured.rtl_squelch_mode = setting->mode;
            scope->configured.rtl_squelch_margin_db = setting->margin_db;
        } else {
            scope->configured.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
            scope->configured.rtl_squelch_level = setting->level > 0.0 ? setting->level : 0.0;
        }
        if (scope->options.present & DSD_SCAN_OPT_SQUELCH) {
            return 0;
        }
        /* The caller hands this setting to the demod, so a row change still waiting for its
         * options judges against it. */
        if (scope->squelch_pending == SCAN_SQUELCH_ENTERED) {
            scope->squelch_entered_from = *setting;
        }
    }
    dsd_squelch_setting_store(opts, setting);
    return 1;
}

int
dsd_scan_mode_set_configured_analog_width(dsd_opts* opts, const dsd_state* state, int kind, int width_hz) {
    if (!opts) {
        return -1;
    }
    const int am = kind == DSD_ANALOG_DEMOD_AM;
    scan_scope* scope = state ? scan_scope_get(state) : NULL;
    /* Suspended or absent, dsd_opts holds the configured values and resume recaptures them. */
    if (scope && !scope->suspended) {
        if (am) {
            scope->configured.analog_am_bandwidth_hz = width_hz;
        } else {
            scope->configured.analog_nfm_bandwidth_hz = width_hz;
        }
        /* A row width shadows the configured width of its own kind only (scan_option_apply_bandwidth()). */
        if ((scope->options.present & DSD_SCAN_OPT_BANDWIDTH)
            && (scope->options.channel_bw_kind == DSD_ANALOG_DEMOD_AM) == am) {
            return 0;
        }
    }
    if (am) {
        opts->analog_am_bandwidth_hz = width_hz;
    } else {
        opts->analog_nfm_bandwidth_hz = width_hz;
    }
    return 1;
}

int
dsd_scan_mode_set_configured_nfm_bandwidth(dsd_opts* opts, const dsd_state* state, int width_hz) {
    return dsd_scan_mode_set_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_FM, width_hz);
}

int
dsd_scan_mode_configured_analog_width(const dsd_opts* opts, const dsd_state* state, int kind) {
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    int width_hz = 0;
    if (configured) {
        width_hz =
            kind == DSD_ANALOG_DEMOD_AM ? configured->analog_am_bandwidth_hz : configured->analog_nfm_bandwidth_hz;
    } else if (opts) {
        width_hz = kind == DSD_ANALOG_DEMOD_AM ? opts->analog_am_bandwidth_hz : opts->analog_nfm_bandwidth_hz;
    }
    return width_hz > 0 ? width_hz : 0;
}

void
dsd_scan_mode_configured_tone_policy(const dsd_opts* opts, const dsd_state* state, int* mode, dsd_tone_set* set) {
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    int configured_mode = DSD_TONE_FILTER_OFF;
    dsd_tone_set configured_set;
    DSD_MEMSET(&configured_set, 0, sizeof(configured_set));
    if (configured) {
        configured_mode = configured->analog_tone_filter;
        configured_set = configured->analog_tone_set;
    } else if (opts) {
        configured_mode = opts->analog_tone_filter;
        configured_set = opts->analog_tone_set;
    }
    if (mode) {
        *mode = configured_mode;
    }
    if (set) {
        *set = configured_set;
    }
}

int
dsd_scan_mode_set_configured_tone_policy(dsd_opts* opts, const dsd_state* state, int mode, const dsd_tone_set* set) {
    if (!opts || !set) {
        return -1;
    }
    scan_scope* scope = state ? scan_scope_get(state) : NULL;
    /* Suspended or absent, dsd_opts holds the configured values and resume recaptures them. */
    if (scope && !scope->suspended) {
        scope->configured.analog_tone_filter = mode;
        scope->configured.analog_tone_set = *set;
        /* Only an nfm row parses a policy of its own (scan_option_apply_tone()). */
        if (scope->options.present & DSD_SCAN_OPT_TONE) {
            return 0;
        }
    }
    opts->analog_tone_filter = mode;
    opts->analog_tone_set = *set;
    return 1;
}

int
dsd_scan_mode_configured_relaxed_crc(const dsd_opts* opts, const dsd_state* state) {
    if (!opts) {
        return 0;
    }
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    if (!configured) {
        return dsd_opts_relaxed_crc(opts) ? 1 : 0;
    }
    return (configured->aggressive_framesync == 0 || configured->dmr_crc_relaxed_default != 0) ? 1 : 0;
}

int
dsd_scan_mode_configured_fm_monitor(const dsd_opts* opts, const dsd_state* state) {
    if (!opts) {
        return 0;
    }
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    const int analog_only = configured ? configured->analog_only : opts->analog_only;
    const int demod = configured ? configured->analog_demod : opts->analog_demod;
    return analog_only == 1 && demod == DSD_ANALOG_DEMOD_FM;
}

int
dsd_scan_mode_warn_tone_filter_unused(const dsd_opts* opts, const dsd_state* state, int hears_tones) {
    int mode = DSD_TONE_FILTER_OFF;
    dsd_scan_mode_configured_tone_policy(opts, state, &mode, NULL);
    if (!opts || hears_tones || (mode != DSD_TONE_FILTER_ALLOW && mode != DSD_TONE_FILTER_BLOCK)) {
        return 0;
    }
    LOG_WARN("WARNING: the tone filter (--tone-allow/--tone-block, [analog] tone_filter) has no effect in this "
             "session: nothing in it runs the analog FM monitor (-fA), an nfm scan row or an nfm-conventional "
             "target.\n");
    return 1;
}

void
dsd_scan_mode_copy_snapshot(dsd_state* dst, const dsd_state* src) {
    if (!dst || dst == src) {
        return;
    }
    const scan_scope* source = scan_scope_get(src);
    if (!source) {
        (void)dsd_state_ext_set(dst, DSD_STATE_EXT_RUNTIME_SCAN_MODE, NULL, NULL);
        return;
    }
    scan_scope* copy = scan_scope_get(dst);
    if (!copy) {
        copy = (scan_scope*)calloc(1, sizeof(*copy));
        if (!copy) {
            return;
        }
        (void)dsd_state_ext_set(dst, DSD_STATE_EXT_RUNTIME_SCAN_MODE, copy, free);
    }
    copy->configured = source->configured;
    copy->options = source->options;
    copy->modulation = source->modulation;
    copy->mode = source->mode;
    copy->configured_mode = source->configured_mode;
    copy->suspended = source->suspended;
    /* The effective backup matters only between suspend and resume. A normal
     * published snapshot never consumes it; a later suspend captures its own. */
    if (source->suspended) {
        copy->effective = source->effective;
    }
}

dsd_decode_mode_profile
dsd_scan_mode_effective_profile(const dsd_opts* opts, const dsd_state* state) {
    const dsd_scan_mode mode = dsd_scan_mode_active(state);
    if (mode == DSD_SCAN_MODE_INHERIT && state) {
        /* AUTO/custom baselines may have been captured anywhere in the hunt.
         * The restored index, timing and frontend must describe the same profile. */
        switch (state->sps_hunt_idx) {
            case DSD_FRAME_SYNC_SPS_PROFILE_4800_4: return dsd_decode_mode_profile_for(DSDCFG_MODE_P25P1);
            case DSD_FRAME_SYNC_SPS_PROFILE_2400_4: return dsd_decode_mode_profile_for(DSDCFG_MODE_NXDN48);
            case DSD_FRAME_SYNC_SPS_PROFILE_9600_2: return dsd_decode_mode_profile_for(DSDCFG_MODE_EDACS_PV);
            case DSD_FRAME_SYNC_SPS_PROFILE_6000_4: return dsd_decode_mode_profile_for(DSDCFG_MODE_P25P2);
            case DSD_FRAME_SYNC_SPS_PROFILE_4800_2: return dsd_decode_mode_profile_for(DSDCFG_MODE_DSTAR);
            case DSD_FRAME_SYNC_SPS_PROFILE_18000_4: return dsd_decode_mode_profile_for(DSDCFG_MODE_TETRA);
            default: break;
        }
    }
    if (mode == DSD_SCAN_MODE_P25 && state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4) {
        return dsd_decode_mode_profile_for(DSDCFG_MODE_P25P2);
    }
    return mode != DSD_SCAN_MODE_INHERIT ? dsd_scan_mode_profile(mode)
                                         : dsd_decode_mode_profile_for(dsd_infer_decode_mode_preset(opts));
}

int
dsd_scan_mode_prepare(dsd_opts* opts, dsd_state* state, dsd_scan_mode mode, const dsd_scan_option_values* row,
                      dsd_scan_settings* out) {
    if (!opts || !state || !out || (unsigned)mode >= sizeof(mode_presets) / sizeof(mode_presets[0])) {
        return -1;
    }
    if (dsd_scan_mode_begin(opts, state) != 0) {
        return -1;
    }
    /* The row staged here is the one the next retune is prepared for: it makes its own landing decision, which the
       live scope records (scan_scope_apply_timing()). */
    scan_scope* live = scan_scope_get(state);
    if (live) {
        live->timed_digital_family = 0;
        live->timed_cqpsk = -1; /* until the staged row's timing records its own choice */
    }
    /* Put back exactly as they were, the squelch the receiver runs included: a capture holds the configured squelch,
       and the analog default an analog row on air runs is not that (issue #899). */
    dsd_scan_settings effective;
    dsd_scan_settings_capture(opts, state, &effective);
    dsd_squelch_standing effective_squelch;
    dsd_squelch_standing_capture(opts, &effective_squelch);
    scan_scope temporary;
    DSD_MEMSET(&temporary, 0, sizeof(temporary));
    dsd_scan_mode_configured(opts, state, &temporary.configured);
    temporary.mode = mode;
    if (row) {
        temporary.options = *row;
    }
    if (mode == DSD_SCAN_MODE_INHERIT) {
        *out = temporary.configured;
    } else {
        scan_scope_apply(opts, state, &temporary, SCAN_ROW_STAGED);
        dsd_scan_settings_capture(opts, state, out);
        dsd_scan_settings_restore(&effective, opts, state);
        dsd_squelch_standing_restore(opts, &effective_squelch);
    }
    return 0;
}

void
dsd_scan_mode_configured_receive(const dsd_opts* opts, const dsd_state* state, dsd_receive_policy* out) {
    if (!out) {
        return;
    }
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    if (configured) {
        *out = configured->receive;
    } else if (opts) {
        *out = opts->receive;
    } else {
        DSD_MEMSET(out, 0, sizeof(*out));
    }
}

int
dsd_scan_mode_set_configured_receive(dsd_opts* opts, dsd_state* state, const dsd_receive_policy* policy) {
    if (!opts || !policy) {
        return -1;
    }
    scan_scope* scope = state ? scan_scope_get(state) : NULL;
    dsd_receive_policy effective = *policy;
    if (scope && !scope->suspended) {
        for (int kind = 0; kind < DSD_RECEIVE_FILTER_COUNT; ++kind) {
            if (scope->options.present & (DSD_SCAN_OPT_SLOT << kind)) {
                effective.filters[kind] = scope->options.receive.filters[kind];
            }
        }
        if (scope->options.present & DSD_SCAN_OPT_NAMES) {
            effective.names = scope->options.receive.names;
        }
    }
    /* The engine judges active calls by the policy now in force, once it is in force. A default hidden by the current
     * row does not interrupt reception. */
    /* While the scope is suspended (a CONFIG_APPLY) the policy in force is a passing one: dsd_scan_mode_resume()
     * judges the calls once the row's own options are back. */
    const int changed = state && !(scope && scope->suspended) && !dsd_receive_policy_equal(&effective, &opts->receive);
    const int filters_were_enabled = dsd_receive_policy_filters_enabled(&opts->receive);
    opts->receive = *policy;
    if (scope && !scope->suspended) {
        scope->configured.receive = *policy;
        scan_option_apply_receive(opts, NULL, &scope->options);
    }
    if (changed) {
        dsd_frame_sync_hook_receive_policy_boundary(opts, state, filters_were_enabled);
    }
    return 0;
}
