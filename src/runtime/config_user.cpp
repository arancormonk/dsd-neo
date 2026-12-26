// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * User-facing INI configuration for DSD-neo.
 *
 * Parses and writes a small, stable subset of options (input/output/mode/
 * trunking) to allow users to persist common preferences without impacting
 * existing CLI/environment workflows.
 */

#include <algorithm>
#include <cmath>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/frontend_types.h>
#include <dsd-neo/core/lrrp_ports.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/real_if_settings.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/core/udp_comp_ports.h>
#include <dsd-neo/dsp/real_if.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_schema.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/freq_parse.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/spec_fields.h>
#include <dsd-neo/runtime/squelch.h>
#include <errno.h>
#include <iterator>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include "config_user_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/runtime/call_alert.h"

#if defined(_WIN32)
#include <windows.h>
#endif

// Internal helpers ------------------------------------------------------------

void
user_config_strip_inline_comment(char* line) {
    if (!line) {
        return;
    }
    int in_quote = 0;
    for (char* p = line; *p; ++p) {
        /* Only double quotes protect a comment character, in every section: an apostrophe is ordinary text in a path
           or a name ("/home/o'neil"). The [receive] names renderer double-quotes every name. */
        if (*p == '"') {
            in_quote = !in_quote;
            continue;
        }
        if (!in_quote && (*p == '#' || *p == ';')) {
            *p = '\0';
            break;
        }
    }
}

int
user_config_parse_bool_value(const char* val, int* out_value) {
    if (!val || !*val || !out_value) {
        return -1;
    }
    if (dsd_strcasecmp(val, "1") == 0 || dsd_strcasecmp(val, "true") == 0 || dsd_strcasecmp(val, "yes") == 0
        || dsd_strcasecmp(val, "on") == 0) {
        *out_value = 1;
        return 0;
    }
    if (dsd_strcasecmp(val, "0") == 0 || dsd_strcasecmp(val, "false") == 0 || dsd_strcasecmp(val, "no") == 0
        || dsd_strcasecmp(val, "off") == 0) {
        *out_value = 0;
        return 0;
    }
    return -1;
}

int
user_config_parse_int_value(const char* val, int* out_value) {
    if (!val || !*val || !out_value) {
        return -1;
    }
    errno = 0;
    char* end = NULL;
    long parsed = strtol(val, &end, 10);
    if (errno == ERANGE || end == val || (end && *end != '\0') || parsed < INT_MIN || parsed > INT_MAX) {
        return -1;
    }
    *out_value = (int)parsed;
    return 0;
}

int
user_config_parse_double_value(const char* val, double* out_value) {
    if (!val || !*val || !out_value) {
        return -1;
    }
    errno = 0;
    char* end = NULL;
    const double parsed = dsd_strtod_c(val, &end); /* a config is written with '.', whatever the host's locale */
    const dsd_double_kind kind = dsd_double_kind_of(parsed, nullptr); /* by the bits: no subnormal (issue #1037) */
    if (errno == ERANGE || end == val || (end && *end != '\0')
        || (kind != DSD_DOUBLE_ZERO && kind != DSD_DOUBLE_NORMAL)) {
        return -1;
    }
    /* strtod() also accepts hex-float spellings ("0x10" == 16.0); the config grammar is
       decimal, so reject any parse that consumed characters outside decimal float syntax. */
    if (strspn(val, " \t\n\v\f\r0123456789+-.eE") != strlen(val)) {
        return -1;
    }
    *out_value = parsed;
    return 0;
}

/* One byte of a physical line into @p line: past @p line_size - 1 bytes, or a NUL, the line turns invalid and keeps
   nothing more. */
static void
read_line_put(char* line, size_t line_size, size_t* used, int c, int* invalid) {
    if (*invalid || c == '\0' || *used + 1U >= line_size) {
        *invalid = 1;
        return;
    }
    line[(*used)++] = (char)c;
}

/* End a line read whole: @p line terminated after its @p used bytes, or, when it turned @p invalid and the caller cannot
   tell (no @p invalid_out), left empty; *@p invalid_out told. */
static void
read_line_finish(char* line, size_t used, int invalid, int* invalid_out) {
    line[(invalid && !invalid_out) ? 0U : used] = '\0';
    if (invalid_out) {
        *invalid_out = invalid;
    }
}

int
user_config_read_line(FILE* stream, char* line, size_t line_size, int* invalid_out) {
    if (invalid_out) {
        *invalid_out = 0;
    }
    if (!stream || !line || line_size < 2U) {
        return 0;
    }
    int c = getc(stream);
    if (c == EOF) {
        line[0] = '\0';
        return ferror(stream) ? -1 : 0;
    }
    size_t used = 0U;
    int invalid = 0;
    while (c != EOF && c != '\n') {
        if (c == '\r') {
            const int next = getc(stream);
            if (next == '\n') {
                break; /* CRLF ends the line as LF does: the CR is no content byte */
            }
            read_line_put(line, line_size, &used, c, &invalid);
            c = next;
            continue;
        }
        read_line_put(line, line_size, &used, c, &invalid);
        c = getc(stream);
    }
    if (c == EOF && ferror(stream)) {
        line[0] = '\0'; /* a read error, not the end: no part of the line is kept (issue #931) */
        return -1;
    }
    read_line_finish(line, used, invalid, invalid_out);
    return 1;
}

char*
user_config_trim_ascii_whitespace(char* text) {
    if (!text) {
        return text;
    }
    const char* first = text;
    while (*first && dsd_ascii_isspace((unsigned char)*first)) {
        first++;
    }
    if (first != text) {
        DSD_MEMMOVE(text, first, strlen(first) + 1U);
    }
    size_t text_len = strlen(text);
    while (text_len > 0U && dsd_ascii_isspace((unsigned char)text[text_len - 1U])) {
        text[--text_len] = '\0';
    }
    return text;
}

void
user_config_lowercase_ascii(char* text) {
    if (!text) {
        return;
    }
    /* ASCII only, whatever the locale: under tr_TR tolower() leaves 'I' as it is, so a [PROFILE.x] header read before
       logging sets the locale and one read after would differ (issue #1042). */
    for (char* p = text; *p; ++p) {
        if (*p >= 'A' && *p <= 'Z') {
            *p = (char)(*p - 'A' + 'a');
        }
    }
}

void
user_config_strip_wrapping_quotes(char* val) {
    if (!val) {
        return;
    }
    size_t val_len = strlen(val);
    if (val_len >= 2U && val[0] == '"' && val[val_len - 1U] == '"') {
        DSD_MEMMOVE(val, val + 1, val_len - 2U);
        val[val_len - 2U] = '\0';
    }
}

int
user_config_quoted_value_survives(const char* key, const char* name, size_t name_size) {
    if (!key || !name || name_size == 0U || memchr(name, '\0', name_size) == NULL) {
        return 0;
    }
    if (name[0] == '\0') {
        return 1;
    }
    /* An LF ends the physical line (user_config_read_line()); every other byte stays in it, a CR before anything but
       an LF included, and the closing quote always follows the name. */
    if (strchr(name, '\n') != NULL) {
        return 0;
    }
    /* The line the writer writes, read back as the loader reads it: its comment strip, trim and quote strip. */
    char line[8192];
    const int n = DSD_SNPRINTF(line, sizeof line, "%s = \"%s\"", key, name);
    if (n < 0 || static_cast<size_t>(n) >= sizeof line) {
        DSD_SECURE_ZERO(line, sizeof line);
        return 0;
    }
    user_config_strip_inline_comment(line);
    user_config_trim_ascii_whitespace(line);
    char* eq = strchr(line, '=');
    int same = 0;
    if (eq) {
        char* val = eq + 1;
        user_config_trim_ascii_whitespace(val);
        user_config_strip_wrapping_quotes(val);
        same = strcmp(val, name) == 0;
    }
    DSD_SECURE_ZERO(line, sizeof line); /* the value may be a credential (an app key, an rdio-scanner key) */
    return same;
}

void
user_cfg_reset(dsdneoUserConfig* cfg) {
    if (!cfg) {
        return;
    }
    DSD_MEMSET(cfg, 0, sizeof(*cfg));
    // Set trunking tune defaults to match main.c init defaults
    cfg->trunk_tune_group_calls = 1;
    cfg->trunk_tune_private_calls = 1;
    cfg->trunk_tune_data_calls = 0;
    cfg->trunk_tune_enc_calls = 1;
    cfg->trunk_persist_tg_lockouts = 1;
    cfg->trunk_scan_idle_dwell_ms = 3000;
    cfg->trunk_scan_activity_hold_ms = 1200;
    cfg->trunk_scan_voice_only = 0;
    cfg->trunk_scan_skip_silent = 0;
    cfg->trunk_scan_skip_silent_ms = 0;
    cfg->trunk_scan_voice_qualify_ms = 1000;
    cfg->trunk_scan_voice_hold_ms = 2000;
    cfg->trunk_scan_max_visit_ms = 0;
    cfg->rtl_auto_ppm = 0;
    cfg->rtl_auto_ppm_is_set = 0;
    dsd_airspy_config_defaults(&cfg->airspy);
    cfg->soapy_bandwidth_hz = -1;
    cfg->soapy_bandwidth_hz_is_set = 0;
    cfg->input_warn_db = -40.0;
    cfg->input_warn_db_is_set = 0;
    dsd_real_if_settings_default(&cfg->if_settings);

    cfg->call_alert_enabled = 0;
    cfg->call_alert_events = DSD_CALL_ALERT_EVENT_ALL;

    // Recording defaults (match initOpts)
    cfg->per_call_wav = 0;
    DSD_SNPRINTF(cfg->per_call_wav_dir, sizeof cfg->per_call_wav_dir, "%s", "./WAV");
    cfg->per_call_wav_dir[sizeof cfg->per_call_wav_dir - 1] = '\0';
    cfg->rdio_mode = DSD_RDIO_MODE_OFF;
    cfg->rdio_system_id = 0;
    DSD_SNPRINTF(cfg->rdio_api_url, sizeof cfg->rdio_api_url, "%s", "http://127.0.0.1:3000");
    cfg->rdio_api_url[sizeof cfg->rdio_api_url - 1] = '\0';
    cfg->rdio_api_key[0] = '\0';
    cfg->rdio_upload_timeout_ms = 5000;
    cfg->rdio_upload_retries = 1;
    cfg->rdio_api_delete_after_upload = 0;
    cfg->rdio_analog_system_id = 0;
    cfg->rdio_analog_talkgroup = 0;
    cfg->rdio_unknown_talkgroup = 0;
    cfg->rdio_system_by_frequency = 0;
    cfg->unknown_talkgroups_only = 0;
    cfg->analog_max_gap_ms = DSD_ANALOG_RECORD_MAX_GAP_DEFAULT_MS;
    cfg->analog_preroll_ms = DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS;

    // DSP defaults (match runtime defaults)
    cfg->iq_balance = 0;
    cfg->iq_dc_block = 0;
    cfg->iq_balance_is_set = 0;
    cfg->iq_dc_block_is_set = 0;
}

static void
close_frame_log_handle(dsd_opts* opts) {
    if (!opts || opts->frame_log_f == NULL) {
        return;
    }
    fflush(opts->frame_log_f);
    fclose(opts->frame_log_f);
    opts->frame_log_f = NULL;
}

static void
close_p25_sm_log_handle(dsd_opts* opts) {
    if (!opts || opts->p25_sm_log_f == NULL) {
        return;
    }
    fflush(opts->p25_sm_log_f);
    fclose(opts->p25_sm_log_f);
    opts->p25_sm_log_f = NULL;
}

namespace {

struct decode_mode_name_map_t {
    dsdneoUserDecodeMode mode;
    const char* value;
};

struct decode_mode_alias_map_t {
    const char* alias;
    dsdneoUserDecodeMode mode;
};

} // namespace

static const decode_mode_name_map_t k_decode_mode_names[] = {
    {DSDCFG_MODE_AUTO, "auto"},     {DSDCFG_MODE_P25P1, "p25p1"},       {DSDCFG_MODE_P25P2, "p25p2"},
    {DSDCFG_MODE_DMR, "dmr"},       {DSDCFG_MODE_DMR_MONO, "dmr_mono"}, {DSDCFG_MODE_NXDN48, "nxdn48"},
    {DSDCFG_MODE_NXDN96, "nxdn96"}, {DSDCFG_MODE_X2TDMA, "x2tdma"},     {DSDCFG_MODE_YSF, "ysf"},
    {DSDCFG_MODE_DSTAR, "dstar"},   {DSDCFG_MODE_EDACS_PV, "edacs_pv"}, {DSDCFG_MODE_DPMR, "dpmr"},
    {DSDCFG_MODE_M17, "m17"},       {DSDCFG_MODE_TDMA, "tdma"},         {DSDCFG_MODE_ANALOG, "analog"},
    {DSDCFG_MODE_AM, "am"},         {DSDCFG_MODE_TETRA, "tetra"},
};

/* Read-only compatibility spellings are translated directly to the current decode-mode enum. Canonical config
 * rendering continues to use k_decode_mode_names. */
static const decode_mode_alias_map_t k_decode_mode_aliases[] = {
    {"p25p1_only", DSDCFG_MODE_P25P1},  {"p25p2_only", DSDCFG_MODE_P25P2},      {"edacs", DSDCFG_MODE_EDACS_PV},
    {"provoice", DSDCFG_MODE_EDACS_PV}, {"analog_monitor", DSDCFG_MODE_ANALOG},
};

static const char*
decode_mode_to_ini_name(dsdneoUserDecodeMode mode) {
    for (size_t i = 0; i < sizeof(k_decode_mode_names) / sizeof(k_decode_mode_names[0]); i++) {
        if (k_decode_mode_names[i].mode == mode) {
            return k_decode_mode_names[i].value;
        }
    }
    return NULL;
}

int
user_config_parse_decode_mode_value(const char* val, dsdneoUserDecodeMode* out_mode) {
    if (!val || !*val || !out_mode) {
        return -1;
    }

    for (size_t i = 0; i < sizeof(k_decode_mode_names) / sizeof(k_decode_mode_names[0]); i++) {
        if (dsd_strcasecmp(val, k_decode_mode_names[i].value) == 0) {
            *out_mode = k_decode_mode_names[i].mode;
            return 0;
        }
    }
    for (size_t i = 0; i < sizeof(k_decode_mode_aliases) / sizeof(k_decode_mode_aliases[0]); i++) {
        if (dsd_strcasecmp(val, k_decode_mode_aliases[i].alias) == 0) {
            *out_mode = k_decode_mode_aliases[i].mode;
            return 0;
        }
    }
    return -1;
}

static void
copy_token_string(char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    DSD_SNPRINTF(dst, dst_size, "%s", src);
    dst[dst_size - 1] = '\0';
}

/* The spec's first @p max_tokens fields, each in its place, empty ones included, as the engine reads them
   (dsd_spec_split_fields()); 0 when @p in does not fit @p scratch. */
static size_t
split_colon_tokens(char* scratch, size_t scratch_size, const char* in, char** out_tokens, size_t max_tokens) {
    const int count = dsd_spec_split_fields(in, scratch, scratch_size, out_tokens, max_tokens);
    if (count < 0) {
        return 0;
    }
    return (size_t)count < max_tokens ? (size_t)count : max_tokens;
}

static void
snapshot_parse_optional_int_token(char* const* tokens, size_t token_count, size_t index, int* value, int* is_set) {
    if (!tokens || !value || index >= token_count) {
        return;
    }
    if (dsd_parse_int_strict(tokens[index], 10, INT_MIN, INT_MAX, value) != 0) {
        *value = 0;
    }
    if (is_set) {
        *is_set = 1;
    }
}

/* @p src into @p dst whole, or @p dst left empty with @p bit marked in input_unholdable when it does not fit (issue
   #1027 B22, B27): a value cut to fit names another file, device or host, which a save would write. */
static void
snapshot_copy_whole(dsdneoUserConfig* cfg, unsigned bit, char* dst, size_t dst_size, const char* src) {
    if (src == NULL) {
        src = "";
    }
    if (strlen(src) < dst_size) {
        DSD_SNPRINTF(dst, dst_size, "%s", src);
        cfg->input_unholdable &= ~bit;
    } else {
        dst[0] = '\0';
        cfg->input_unholdable |= bit;
    }
}

/* An empty field leaves @p dst: the spec leaves that place at its default. Copied whole (snapshot_copy_whole()). */
static void
snapshot_copy_optional_token(char* const* tokens, size_t token_count, size_t index, dsdneoUserConfig* cfg, unsigned bit,
                             char* dst, size_t dst_size) {
    if (tokens && index < token_count && tokens[index][0] != '\0') {
        snapshot_copy_whole(cfg, bit, dst, dst_size, tokens[index]);
    }
}

static void
snapshot_parse_rtl_tuning_tokens(char* const* tokens, size_t token_count, size_t gain_index, dsdneoUserConfig* cfg) {
    snapshot_parse_optional_int_token(tokens, token_count, gain_index, &cfg->rtl_gain, &cfg->rtl_gain_is_set);
    snapshot_parse_optional_int_token(tokens, token_count, gain_index + 1, &cfg->rtl_ppm, &cfg->rtl_ppm_is_set);
    snapshot_parse_optional_int_token(tokens, token_count, gain_index + 2, &cfg->rtl_bw_khz, NULL);
    snapshot_parse_optional_int_token(tokens, token_count, gain_index + 3, &cfg->rtl_sql, NULL);
    snapshot_parse_optional_int_token(tokens, token_count, gain_index + 4, &cfg->rtl_volume, NULL);
}

static int
resolve_configured_rtl_ppm(const dsdneoUserConfig* cfg, const dsd_opts* opts) {
    if (!cfg) {
        return opts ? opts->rtlsdr_ppm_error : 0;
    }
    if (cfg->rtl_ppm_is_set) {
        return cfg->rtl_ppm;
    }
    return opts ? opts->rtlsdr_ppm_error : 0;
}

/* The AUTO margin rtl_sql_margin_db names: 0 (unset) is the default. */
static int
user_config_sql_margin_db(const dsdneoUserConfig* cfg) {
    return cfg->rtl_sql_margin_db > 0 ? cfg->rtl_sql_margin_db : DSD_SQUELCH_MARGIN_DEFAULT_DB;
}

static void
apply_shared_radio_tuning_from_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg || !opts) {
        return;
    }

    if (cfg->rtl_freq[0]) {
        opts->rtlsdr_center_freq = dsd_parse_freq_hz(cfg->rtl_freq);
    }

    int gain = dsd_user_config_rtl_gain_is_set(cfg) ? cfg->rtl_gain : opts->rtl_gain_value;
    int ppm = resolve_configured_rtl_ppm(cfg, opts);
    int bw = cfg->rtl_bw_khz ? cfg->rtl_bw_khz : opts->rtl_dsp_bw_khz;
    int sql = cfg->rtl_sql;
    int vol = cfg->rtl_volume ? cfg->rtl_volume : opts->rtl_volume_multiplier;

    bw = dsd_analog_rtl_dsp_bw_or_default(bw);

    opts->rtl_gain_value = gain;
    opts->rtlsdr_ppm_error = ppm;
    opts->rtl_dsp_bw_khz = bw;
    if (cfg->rtl_bw_khz) {
        opts->rtl_dsp_bw_source = DSD_RTL_DSP_BW_SOURCE_EXPLICIT;
    }
    /* rtl_sql is the level under every mode, kept for a switch back from auto or noise. */
    opts->rtl_squelch_level = dsd_squelch_level_from_sql((double)sql);
    opts->rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    dsd_squelch_analog_default_note_written(opts);
    if (dsd_squelch_mode_is_dynamic(cfg->rtl_sql_mode)) {
        const dsd_squelch_setting setting =
            dsd_squelch_setting_dynamic(cfg->rtl_sql_mode, user_config_sql_margin_db(cfg));
        dsd_squelch_setting_store(opts, &setting);
    }
    opts->rtl_volume_multiplier = dsd_opts_rtl_volume_multiplier_or_default(vol);
}

/* The digital resample policy @p name names (DSD_DIGITAL_RESAMPLE_*), anything else read as "auto"; said with
   @p say_unknown. */
static int
digital_resample_mode_of(const char* name, int say_unknown) {
    if (!name || !name[0] || dsd_strcasecmp(name, "auto") == 0) {
        return 0; /* DSD_DIGITAL_RESAMPLE_AUTO */
    }
    if (dsd_strcasecmp(name, "on") == 0) {
        return 1; /* DSD_DIGITAL_RESAMPLE_ON */
    }
    if (dsd_strcasecmp(name, "off") == 0) {
        return 2; /* DSD_DIGITAL_RESAMPLE_OFF */
    }
    if (say_unknown) {
        DSD_FPRINTF(stderr, "Config: unrecognized digital_resample value \"%s\"; using \"auto\".\n", name);
    }
    return 0;
}

static int
digital_resample_mode_from_name(const char* name) {
    return digital_resample_mode_of(name, 1);
}

int
dsd_user_config_digital_resample_after(const dsdneoUserConfig* cfg, int current) {
    /* A live apply takes the digital_resample an [input] names, whatever its source, and keeps the running policy when
       it names none (apply_input_config(), issue #1027). The loader holds a named empty value as "auto". */
    if (!cfg || !cfg->has_input || cfg->digital_resample[0] == '\0') {
        return current;
    }
    return digital_resample_mode_of(
        memchr(cfg->digital_resample, '\0', sizeof cfg->digital_resample) != nullptr ? cfg->digital_resample : "", 0);
}

static const char*
digital_resample_mode_name(int mode) {
    switch (mode) {
        case 1: return "on";
        case 2: return "off";
        default: return "auto";
    }
}

namespace {

/* A SoapySDR device setting a config names: its text and the option it sets. Empty text names none. A @c choice is one
   of a fixed list, read without regard to case, an empty option being its "auto"; anything else is the driver's own text,
   which only it can read. */
struct SoapyTextSetting {
    const char* named;
    char* option;
    size_t option_size;
    bool choice;
};

enum { SOAPY_TEXT_SETTINGS = 6 };

} // namespace

static void
soapy_text_settings(const dsdneoUserConfig* cfg, dsd_opts* opts, SoapyTextSetting (&out)[SOAPY_TEXT_SETTINGS]) {
    out[0] = {cfg->soapy_profile, opts->soapy_profile, sizeof opts->soapy_profile, true};
    out[1] = {cfg->soapy_stream_format, opts->soapy_stream_format, sizeof opts->soapy_stream_format, true};
    out[2] = {cfg->soapy_antenna, opts->soapy_antenna, sizeof opts->soapy_antenna, false};
    out[3] = {cfg->soapy_clock, opts->soapy_clock, sizeof opts->soapy_clock, false};
    out[4] = {cfg->soapy_settings, opts->soapy_settings, sizeof opts->soapy_settings, false};
    out[5] = {cfg->soapy_gains, opts->soapy_gains, sizeof opts->soapy_gains, false};
}

static void
apply_soapy_tuning_from_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg || !opts) {
        return;
    }
    SoapyTextSetting settings[SOAPY_TEXT_SETTINGS];
    soapy_text_settings(cfg, opts, settings);
    for (const SoapyTextSetting& setting : settings) {
        if (setting.named[0]) {
            copy_token_string(setting.option, setting.option_size, setting.named);
        }
    }
    if (cfg->soapy_bandwidth_hz_is_set) {
        opts->soapy_bandwidth_hz = cfg->soapy_bandwidth_hz;
    }
}

int
dsd_user_config_soapy_settings_change(const dsdneoUserConfig* cfg, const dsd_opts* opts) {
    if (!cfg || !opts || !cfg->has_input || cfg->input_source != DSDCFG_INPUT_SOAPY) {
        return 0;
    }
    if (cfg->soapy_bandwidth_hz_is_set && cfg->soapy_bandwidth_hz != opts->soapy_bandwidth_hz) {
        return 1;
    }
    /* The one list of the settings names writable options, for the apply; nothing here writes them. */
    SoapyTextSetting settings[SOAPY_TEXT_SETTINGS];
    soapy_text_settings(cfg, const_cast<dsd_opts*>(opts), settings);
    const auto changes = [](const SoapyTextSetting& setting) {
        if (setting.choice) {
            return setting.named[0] != '\0'
                   && dsd_strcasecmp(setting.named, setting.option[0] ? setting.option : "auto") != 0;
        }
        /* As far as the option holds it: the apply cuts a longer text there. */
        return setting.named[0] != '\0' && strncmp(setting.named, setting.option, setting.option_size - 1U) != 0;
    };
    return std::any_of(std::begin(settings), std::end(settings), changes) ? 1 : 0;
}

/* The squelch a save writes: the configured default beneath any scan row's own (--squelch-db, issue #521), whose
   value is effective state. Off is a setting in its own right, and 0 is how the CLI and the config key both spell it:
   rendering it through pwr_to_dB() saved -120, which reloaded as a real threshold. A level saves as the key's whole
   dB from -120 to -1 (dsd_squelch_level_whole_db()), so a whole-dB gate decides after a reload as it did before (the
   unset -110 dB default reloads as -110), an active level never saves as off (truncating saved -0.25 dB and a linear
   1 as 0; issue #899 B15), and one the key cannot hold saves as the nearest, which the render says. The mode and
   margin the same way; the level stays the level under auto and noise. */
static void
snapshot_squelch_values(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    /* Outside a scope, the session's squelch beneath an analog default in force: the default is no INI key (issue
       #899), so a save never makes it an explicit squelch. */
    double own_level = 0.0;
    int own_mode = DSD_SQUELCH_MODE_LEVEL;
    int own_margin_db = DSD_SQUELCH_MARGIN_DEFAULT_DB;
    dsd_squelch_configured_fields(opts, &own_level, &own_mode, &own_margin_db);
    const double squelch = configured ? configured->rtl_squelch_level : own_level;
    (void)dsd_squelch_level_whole_db(squelch, &cfg->rtl_sql);
    cfg->rtl_sql_rounded = !dsd_squelch_level_is_whole_db(squelch, NULL);
    cfg->rtl_sql_unrounded_db = cfg->rtl_sql_rounded ? 10.0 * std::log10(squelch) : 0.0;
    cfg->rtl_sql_mode = configured ? configured->rtl_squelch_mode : own_mode;
    cfg->rtl_sql_margin_db = configured ? configured->rtl_squelch_margin_db : own_margin_db;
}

/* A PCM session (issue #628) saves its squelch, off included (`rtl_sql = 0`), so loading the save puts back what ran,
   as an RTL session's does. Only a config without the keys (one saved before audio input had a squelch) leaves the
   squelch a load finds alone. */
static void
snapshot_pcm_squelch_values(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    if (dsd_squelch_input_kind(opts) != DSD_SQUELCH_INPUT_AUDIO) {
        return;
    }
    snapshot_squelch_values(opts, state, cfg);
    cfg->rtl_sql_is_set = 1;
}

static void
snapshot_apply_live_rtl_values(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    if (!opts || !cfg) {
        return;
    }

    /* Under --trunk-scan the gain in force may be the parked target's own rtl_gain; the save writes the configured gain
       beneath it, which the coordinator publishes (issue #518 follow-up). */
    cfg->rtl_gain = (state && opts->trunk_scan_enabled == 1 && state->trunk_scan_target_count > 0U)
                        ? (int)state->trunk_scan_configured_gain
                        : opts->rtl_gain_value;
    /* A session always runs a gain; AGC is 0, which the save writes rather than omits. */
    cfg->rtl_gain_is_set = 1;
    cfg->rtl_ppm = opts->rtlsdr_ppm_error;
    cfg->rtl_ppm_is_set = 1;
    cfg->rtl_bw_khz = opts->rtl_dsp_bw_khz;
    snapshot_squelch_values(opts, state, cfg);
    cfg->rtl_sql_is_set = 1;
    cfg->rtl_volume = opts->rtl_volume_multiplier;
    if (opts->rtlsdr_center_freq > 0) {
        DSD_SNPRINTF(cfg->rtl_freq, sizeof cfg->rtl_freq, "%u", opts->rtlsdr_center_freq);
        cfg->rtl_freq[sizeof cfg->rtl_freq - 1] = '\0';
        cfg->input_unholdable &= ~(unsigned)DSD_USER_CONFIG_UNHOLDABLE_RTL_FREQ; /* the frequency it runs, whole */
    }
}

/* The digital resample policy the session holds, by name, for every input it saves (issue #1027 B4): every source
   applies the key, and a PCM session's policy is the one a later radio row runs. Auto is the default; it drops any
   explicit value, so a policy returned to auto is not frozen at its previous setting by autosave. */
static void
snapshot_digital_resample(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    dsd_user_config_set_digital_resample(cfg, opts->digital_resample_mode);
}

void
dsd_user_config_set_digital_resample(dsdneoUserConfig* cfg, int mode) {
    if (cfg != nullptr) {
        copy_token_string(cfg->digital_resample, sizeof cfg->digital_resample, digital_resample_mode_name(mode));
    }
}

static void
snapshot_apply_live_soapy_values(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    if (!opts || !cfg) {
        return;
    }
    if (opts->soapy_profile[0]) {
        copy_token_string(cfg->soapy_profile, sizeof cfg->soapy_profile, opts->soapy_profile);
    }
    if (opts->soapy_stream_format[0]) {
        copy_token_string(cfg->soapy_stream_format, sizeof cfg->soapy_stream_format, opts->soapy_stream_format);
    }
    if (opts->soapy_antenna[0]) {
        copy_token_string(cfg->soapy_antenna, sizeof cfg->soapy_antenna, opts->soapy_antenna);
    }
    if (opts->soapy_clock[0]) {
        copy_token_string(cfg->soapy_clock, sizeof cfg->soapy_clock, opts->soapy_clock);
    }
    if (opts->soapy_settings[0]) {
        copy_token_string(cfg->soapy_settings, sizeof cfg->soapy_settings, opts->soapy_settings);
    }
    if (opts->soapy_gains[0]) {
        copy_token_string(cfg->soapy_gains, sizeof cfg->soapy_gains, opts->soapy_gains);
    }
    if (opts->soapy_bandwidth_hz >= 0) {
        cfg->soapy_bandwidth_hz = opts->soapy_bandwidth_hz;
        cfg->soapy_bandwidth_hz_is_set = 1;
    }
}

/* The dongle an rtl: spec's device field @p field names (dsd_rtl_device_field_parse()), as rtl_serial or rtl_device,
   the other cleared. The spec alone names it: a bare `rtl` or an empty field is index 0 with no serial, as a start of
   the same spec opens (dsd_rtl_spec_select_device()), whatever device the options last held. A field the parser
   refuses stays refused (rtl_serial_invalid): a save never turns it into an index. */
static void
snapshot_rtl_device_field(const char* field, dsdneoUserConfig* cfg) {
    int index = 0;
    char serial[DSD_RTL_SERIAL_MAX + 1];
    serial[0] = '\0';
    if (dsd_rtl_device_field_parse(field, &index, serial, sizeof serial) == DSD_RTL_DEV_INVALID) {
        cfg->rtl_serial_invalid = 1;
    }
    /* A dongle named by serial names no index: the one it opened at is where the serial resolved this time, not an
       index the config chose, so none is saved beside it. */
    const int by_index = serial[0] == '\0' && !cfg->rtl_serial_invalid;
    cfg->rtl_device = by_index ? index : 0;
    DSD_SNPRINTF(cfg->rtl_serial, sizeof cfg->rtl_serial, "%s", serial);
    cfg->rtl_device_is_set = by_index;
    cfg->rtl_serial_is_set = 1;
}

static void
snapshot_parse_rtl_device_spec(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    if (!opts || !cfg) {
        return;
    }

    char buf[sizeof opts->audio_in_dev];
    char* tok[9] = {0};
    size_t n = split_colon_tokens(buf, sizeof buf, opts->audio_in_dev, tok, sizeof(tok) / sizeof(tok[0]));
    snapshot_rtl_device_field(n > 1 ? tok[1] : NULL, cfg);
    snapshot_copy_optional_token(tok, n, 2, cfg, DSD_USER_CONFIG_UNHOLDABLE_RTL_FREQ, cfg->rtl_freq,
                                 sizeof cfg->rtl_freq);
    snapshot_parse_rtl_tuning_tokens(tok, n, 3, cfg);
}

static void
snapshot_parse_rtltcp_device_spec(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    if (!opts || !cfg) {
        return;
    }

    char buf[sizeof opts->audio_in_dev];
    char* tok[10] = {0};
    size_t n = split_colon_tokens(buf, sizeof buf, opts->audio_in_dev, tok, sizeof(tok) / sizeof(tok[0]));
    /* An empty host or port field is the one the session connects to, its default. */
    snapshot_copy_whole(cfg, DSD_USER_CONFIG_UNHOLDABLE_RTLTCP_HOST, cfg->rtltcp_host, sizeof cfg->rtltcp_host,
                        opts->rtltcp_hostname);
    snapshot_copy_optional_token(tok, n, 1, cfg, DSD_USER_CONFIG_UNHOLDABLE_RTLTCP_HOST, cfg->rtltcp_host,
                                 sizeof cfg->rtltcp_host);
    cfg->rtltcp_port = opts->rtltcp_portno;
    if (n > 2 && tok[2][0] != '\0') {
        snapshot_parse_optional_int_token(tok, n, 2, &cfg->rtltcp_port, NULL);
    }
    snapshot_copy_optional_token(tok, n, 3, cfg, DSD_USER_CONFIG_UNHOLDABLE_RTL_FREQ, cfg->rtl_freq,
                                 sizeof cfg->rtl_freq);
    snapshot_parse_rtl_tuning_tokens(tok, n, 4, cfg);
}

static void
snapshot_parse_soapy_device_spec(const char* audio_in_dev, dsdneoUserConfig* cfg) {
    if (!audio_in_dev || !cfg) {
        return;
    }

    const char* colon = strchr(audio_in_dev, ':');
    if (colon && *(colon + 1) != '\0') {
        snapshot_copy_whole(cfg, DSD_USER_CONFIG_UNHOLDABLE_SOAPY_ARGS, cfg->soapy_args, sizeof cfg->soapy_args,
                            colon + 1);
    }
}

/* The host and port of a `tcp:` or `udp:` spec; an empty or missing field is @p default_host or @p default_port, the
   session's, as the engine reads it. The host whole, or marked (@p bit, snapshot_copy_whole()). */
static void
snapshot_parse_host_port_spec(const char* audio_in_dev, const char* default_host, int default_port,
                              dsdneoUserConfig* cfg, unsigned bit, char* host, size_t host_size, int* port) {
    if (!audio_in_dev || !host || host_size == 0 || !port) {
        return;
    }

    char buf[2048];
    char* tok[4] = {0};
    size_t n = split_colon_tokens(buf, sizeof buf, audio_in_dev, tok, sizeof(tok) / sizeof(tok[0]));
    snapshot_copy_whole(cfg, bit, host, host_size, n > 1 && tok[1][0] != '\0' ? tok[1] : default_host);
    *port = default_port;
    if (n > 2 && tok[2][0] != '\0') {
        if (dsd_parse_int_strict(tok[2], 10, INT_MIN, INT_MAX, port) != 0) {
            *port = 0;
        }
    }
}

/* The address a `udp:` input with an empty bind field binds: the one the engine set, else its default. */
static const char*
snapshot_udp_bind_default(const dsd_opts* opts) {
    return opts->udp_in_bindaddr[0] != '\0' ? opts->udp_in_bindaddr : "127.0.0.1";
}

static void
ensure_dir_exists(const char* path) {
    if (!path || !*path) {
        return;
    }

    char buf[1024];
    DSD_SNPRINTF(buf, sizeof buf, "%s", path);
    buf[sizeof buf - 1] = '\0';

    // strip trailing slash if present
    size_t n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '/' || buf[n - 1] == '\\')) {
        buf[--n] = '\0';
    }

    if (n == 0) {
        return;
    }

    // Walk components and mkdir progressively.
    char* p = buf;
    while (*p) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            if (strlen(buf) > 0) {
                dsd_mkdir(buf, 0700);
            }
            *p = saved;
        }
        p++;
    }
    dsd_mkdir(buf, 0700);
}

// Default path ---------------------------------------------------------------

/* A default path @p n bytes long (DSD_SNPRINTF's count) that did not fit @p size is no path: a cut one names another
   file, which a save would write and the autosave adopt (issue #1024). */
static void
default_path_set(char* buf, size_t size, int n) {
    if (n < 0 || (size_t)n >= size) {
        buf[0] = '\0';
    }
}

const char*
dsd_user_config_default_path(void) {
    static char buf[1024];
    static int inited = 0;

    if (inited) {
        return buf[0] ? buf : NULL;
    }

    buf[0] = '\0';

#if defined(_WIN32)
    const dsd_env_value appdata_value("APPDATA");
    const char* appdata = appdata_value.c_str();
    if (appdata && *appdata) {
        default_path_set(buf, sizeof buf, DSD_SNPRINTF(buf, sizeof buf, "%s\\dsd-neo\\config.ini", appdata));
    }
#else
    const dsd_env_value xdg_value("XDG_CONFIG_HOME");
    const char* xdg = xdg_value.c_str();
    if (xdg && *xdg) {
        default_path_set(buf, sizeof buf, DSD_SNPRINTF(buf, sizeof buf, "%s/dsd-neo/config.ini", xdg));
    } else {
        const dsd_env_value home_value("HOME");
        const char* home = home_value.c_str();
        if (home && *home) {
            default_path_set(buf, sizeof buf, DSD_SNPRINTF(buf, sizeof buf, "%s/.config/dsd-neo/config.ini", home));
        }
    }
#endif

    inited = 1;
    return buf[0] ? buf : NULL;
}

// INI writer ------------------------------------------------------------------

static int
config_parent_dir(const char* save_path, char* dir, size_t dir_size) {
    if (!save_path || !dir || dir_size == 0) {
        return -1;
    }

    int n = DSD_SNPRINTF(dir, dir_size, "%s", save_path);
    if (n < 0 || n >= (int)dir_size) {
        return -1;
    }
    dir[dir_size - 1] = '\0';

    char* last_sep = strrchr(dir, '/');
#if defined(_WIN32)
    char* last_sep2 = strrchr(dir, '\\');
    if (!last_sep || (last_sep2 && last_sep2 > last_sep)) {
        last_sep = last_sep2;
    }
#endif
    if (!last_sep) {
        dir[0] = '\0';
        return 0;
    }

    *last_sep = '\0';
    return 1;
}

/* One physical line, its bytes as they are in the file (LF or CRLF included) up to @p raw_size of them. */
namespace {
struct config_raw_line {
    char raw[USER_CONFIG_LINE_BYTES + 2]; /* the longest valid line's content, a CR and its LF */
    size_t len;
    int overflow; /* longer than raw: more bytes follow on the stream, up to the LF */
};
} // namespace

/* The next physical line of @p in into @p l: 1 while there is one, 0 at the end, -1 on a read error. */
static int
config_read_raw_line(FILE* in, config_raw_line* l) {
    l->len = 0U;
    l->overflow = 0;
    int c = getc(in);
    if (c == EOF) {
        return ferror(in) ? -1 : 0;
    }
    for (; c != EOF; c = getc(in)) {
        if (l->len == sizeof l->raw) {
            (void)ungetc(c, in);
            l->overflow = 1;
            return 1;
        }
        l->raw[l->len++] = (char)c;
        if (c == '\n') {
            break;
        }
    }
    return ferror(in) ? -1 : 1;
}

/* What the loader makes of @p l (user_config_line_section_kind()), read by its rules (user_config_read_line(): LF or
   CRLF ends the line, and a NUL or more than USER_CONFIG_LINE_BYTES - 1 content bytes make the whole line one it
   ignores, which keeps the section as it was: -1). */
static int
config_raw_line_section_kind(const config_raw_line* l) {
    if (l->overflow) {
        return -1;
    }
    size_t content = l->len;
    if (content > 0U && l->raw[content - 1U] == '\n') {
        content--;
        if (content > 0U && l->raw[content - 1U] == '\r') {
            content--;
        }
    }
    if (content >= USER_CONFIG_LINE_BYTES || memchr(l->raw, '\0', content) != nullptr) {
        return -1;
    }
    char line[USER_CONFIG_LINE_BYTES];
    DSD_MEMCPY(line, l->raw, content);
    line[content] = '\0';
    const int kind = user_config_line_section_kind(line);
    DSD_SECURE_ZERO(line, sizeof line); /* a line can hold a key */
    return kind;
}

/* The rest of an overflowing line from @p in, to @p out when @p keep: 0, or -1 on a read or write error. */
static int
config_copy_line_rest(FILE* in, FILE* out, int keep) {
    for (int c = getc(in); c != EOF; c = getc(in)) {
        if (keep && putc(c, out) == EOF) {
            return -1;
        }
        if (c == '\n') {
            break;
        }
    }
    return ferror(in) ? -1 : 0;
}

/* The `[profile.NAME]` sections of @p in (the file a save replaces), byte for byte, appended to @p out (issue #1042):
   the settings a save writes hold no profile. A line is kept from a profile header the loader reads up to the next
   header it reads; the lines it ignores (too long, a NUL, a `[` without `]`) stay in the section they are in. Read in
   bounded lines. 0, or -1 on a read or write error. */
static int
config_copy_profile_sections(FILE* in, FILE* out) {
    config_raw_line* l = static_cast<config_raw_line*>(calloc(1, sizeof *l));
    if (l == nullptr) {
        return -1;
    }
    int in_profile = 0;
    int rc = 0;
    int got = 0;
    while (rc == 0 && (got = config_read_raw_line(in, l)) > 0) {
        const int kind = config_raw_line_section_kind(l);
        if (kind >= 0) {
            in_profile = kind;
        }
        if (in_profile && fwrite(l->raw, 1U, l->len, out) != l->len) {
            rc = -1;
        } else if (l->overflow) {
            rc = config_copy_line_rest(in, out, in_profile);
        }
    }
    DSD_SECURE_ZERO(l, sizeof *l);
    free(l);
    return (rc != 0 || got < 0) ? -1 : 0;
}

/* Whether the settings @p tmp holds (a save's, rendered) would read as a `[profile.NAME]` header anywhere: a value with a
   line break could start one, and the save would then keep it as a profile of the file it replaces. 1 yes, 0 no, -1 on
   a read error. */
static int
config_rendered_holds_profile_header(FILE* tmp) {
    if (fflush(tmp) != 0 || fseek(tmp, 0L, SEEK_SET) != 0) {
        return -1;
    }
    config_raw_line* l = static_cast<config_raw_line*>(calloc(1, sizeof *l));
    if (l == nullptr) {
        return -1;
    }
    int found = 0;
    int got = 0;
    while (!found && (got = config_read_raw_line(tmp, l)) > 0) {
        found = config_raw_line_section_kind(l) == 1;
        if (l->overflow && config_copy_line_rest(tmp, nullptr, 0) != 0) {
            got = -1;
            break;
        }
    }
    DSD_SECURE_ZERO(l, sizeof *l);
    free(l);
    if (got < 0) {
        return -1;
    }
    return (fseek(tmp, 0L, SEEK_END) != 0) ? -1 : found;
}

/* The settings of @p cfg, then the profile sections of the file at @p save_path (none when it is not there), into
   @p tmp. 0, or -1 with the reason logged when the file is there but cannot be read, a setting would write a profile
   header, or a write fails: the save then replaces nothing. */
static int config_rendered_holds_every_quoted_key(FILE* tmp, const dsdneoUserConfig* cfg);

static int
config_render_with_profiles(FILE* tmp, const dsdneoUserConfig* cfg, const char* save_path, const char* shown_path) {
    if (dsd_user_config_render_ini(cfg, tmp) != 0) {
        return -1; /* the save checked its numbers first (config_numbers_survive()); kept for a direct path */
    }
    /* The render checks each quoted key again and leaves out one it cannot write, as --print-config must; a save checked
       them before it began, so a key missing now (an expansion that failed the second time) fails it, the file as it
       was. Judged from this render's own output (review round 3). */
    const int whole = config_rendered_holds_every_quoted_key(tmp, cfg);
    if (whole <= 0) {
        LOG_WARN(
            "WARNING: Config not saved to %s: a setting the save checked could not be written as checked; the file "
            "is left as it was.\n",
            shown_path);
        return -1;
    }
    const int holds = config_rendered_holds_profile_header(tmp);
    if (holds > 0) {
        LOG_WARN("WARNING: Config not saved to %s: a setting holds a line break that would read as a [profile] "
                 "section or a section header the save keeps; the file is left as it was.\n",
                 shown_path);
        return -1;
    }
    if (holds < 0) {
        LOG_WARN("WARNING: Config not saved to %s: writing the settings to its temporary file failed (%s); the file is "
                 "left as it was.\n",
                 shown_path, strerror(errno));
        return -1;
    }
    char opened[2048];
    FILE* in = dsd_path_fopen_resolved_read_file(save_path, opened, sizeof opened);
    if (in == nullptr) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return ferror(tmp) ? -1 : 0;
        }
        LOG_WARN("WARNING: Config not saved to %s: the file could not be read to keep its profile sections; it is left "
                 "as it was.\n",
                 shown_path);
        return -1;
    }
    const int copied = (putc('\n', tmp) == EOF) ? -1 : config_copy_profile_sections(in, tmp);
    fclose(in);
    if (copied != 0 || ferror(tmp)) {
        LOG_WARN("WARNING: Config not saved to %s: its profile sections could not be kept; the file is left as it "
                 "was.\n",
                 shown_path);
        return -1;
    }
    return 0;
}

static int
config_write_temp_file(FILE* fp, const dsdneoUserConfig* cfg, const char* save_path, const char* shown_path) {
    if (!fp) {
        return -1;
    }

    if (config_render_with_profiles(fp, cfg, save_path, shown_path) != 0) {
        fclose(fp);
        return -1;
    }

    if (fflush(fp) != 0 || ferror(fp)) {
        int saved_errno = errno;
        LOG_WARN("WARNING: Config not saved to %s: writing its temporary file failed (%s); the file is left as it "
                 "was.\n",
                 shown_path, strerror(saved_errno));
        fclose(fp);
        errno = saved_errno;
        return -1;
    }

    int fd = dsd_fileno(fp);
    if (fd >= 0) {
        (void)dsd_fchmod(fd, 0600);
        if (dsd_fsync(fd) != 0) {
            int saved_errno = errno;
            fclose(fp);
            errno = saved_errno;
            return -1;
        }
    }

    if (fclose(fp) != 0) {
        return -1;
    }
    return 0;
}

static int
config_replace_temp_file(const char* tmp, const char* save_path) {
    if (dsd_replace_file_with_temp(tmp, save_path) != 0) {
        (void)dsd_remove_file(tmp);
        return -1;
    }
    return 0;
}

static int format_if_audio_input_spec(const dsdneoUserConfig* cfg, char* out, size_t out_size, char* why,
                                      size_t why_size);

/* Whether a save writes the IF audio input's keys (render_input_section()): an ifaudio [input] only (issue #947). */
static bool
config_renders_if_endpoint(const dsdneoUserConfig* cfg) {
    return cfg->has_input && cfg->input_source == DSDCFG_INPUT_IFAUDIO;
}

/* Quoted text keys (issue #1027 B5) -------------------------------------------

   Every key the writer writes as free text, quoted (`key = "value"`), in one table that the save and the render share:
   the value is written only when the loader reads its line back as the value, judged by
   user_config_quoted_value_survives() (a line break, or a '#' or ';' a '"' in the value leaves outside quotes, which the
   loader cuts at, does not), and for a path key also by the loader's expansion ($VAR, ${VAR}, a leading ~), which must
   give the value back. A save of a config holding one that does not refuses, naming the key, and leaves the file as it
   was (config_quoted_values_survive()); --print-config leaves the key out, saying so (render_quoted_key()). Keys written
   by name (an enum, a policy) or formatted from numbers are not here: they always read back. */

namespace {

enum quoted_key_flags : unsigned {
    QK_PATH = 1U << 0,          /* the loader expands it (copy_path_expanded()) */
    QK_BOUNDED = 1U << 1,       /* a C caller's field may not end inside it: read bounded */
    QK_SERIAL_MARKED = 1U << 2, /* rtl_serial: a refused serial is written as its marker instead */
    QK_LIST = 1U << 3,          /* a trunk-scan list's path: written for a list inside the span */
};

enum quoted_key_id {
    QK_PULSE_SOURCE,
    QK_RTL_SERIAL,
    QK_RTL_FREQ,
    QK_RTLTCP_HOST,
    QK_SOAPY_ARGS,
    QK_SOAPY_PROFILE,
    QK_SOAPY_STREAM_FORMAT,
    QK_SOAPY_ANTENNA,
    QK_SOAPY_CLOCK,
    QK_SOAPY_SETTINGS,
    QK_SOAPY_GAINS,
    QK_FILE_PATH,
    QK_TCP_HOST,
    QK_UDP_ADDR,
    QK_IQ_HOST,
    QK_IQ_RATE,
    QK_IQ_FORMAT,
    QK_IQ_FREQ,
    QK_IF_DEVICE,
    QK_IF_FREQ,
    QK_PULSE_SINK,
    QK_DMR_LRRP_PORTS,
    QK_DMR_UDP_COMP_PORTS,
    QK_CHAN_CSV,
    QK_GROUP_CSV,
    QK_P25_BANDPLAN_CSV,
    QK_SRC_CSV,
    QK_RR_USERNAME,
    QK_RR_APP_KEY,
    QK_TARGETS_CSV, /* list 1; list N is QK_TARGETS_CSV + N - 1 */
    QK_TARGETS_CSV_2,
    QK_TARGETS_CSV_3,
    QK_TARGETS_CSV_4,
    QK_TARGETS_CSV_5,
    QK_TARGETS_CSV_6,
    QK_TARGETS_CSV_7,
    QK_TARGETS_CSV_8,
    QK_EVENT_LOG,
    QK_FRAME_LOG,
    QK_P25_SM_LOG,
    QK_PER_CALL_WAV_DIR,
    QK_STATIC_WAV,
    QK_RAW_WAV,
    QK_RDIO_API_URL,
    QK_RDIO_API_KEY,
    QK_COUNT
};

/* One quoted key: its section and name, its field, and the writer branch that writes it: the section's has_* flag,
   the flag of a key written even empty (0 for none), and for an [input] key the sources whose writer writes it (a bit
   per dsdneoUserInputSource). */
struct quoted_key {
    const char* section;
    const char* key;
    size_t offset;
    size_t size;
    size_t has_offset;
    size_t named_offset;
    uint32_t sources;
    unsigned flags;
    int list;
    unsigned unholdable; /* its DSD_USER_CONFIG_UNHOLDABLE_* bit, 0 for none */
};

constexpr uint32_t
qk_source(dsdneoUserInputSource source) {
    return 1U << static_cast<unsigned>(source);
}

constexpr uint32_t k_qk_rtl_common = qk_source(DSDCFG_INPUT_RTL) | qk_source(DSDCFG_INPUT_RTLTCP)
                                     | qk_source(DSDCFG_INPUT_SOAPY) | qk_source(DSDCFG_INPUT_AIRSPY);
constexpr uint32_t k_qk_iq = qk_source(DSDCFG_INPUT_IQTCP) | qk_source(DSDCFG_INPUT_IQUDP);

#define QK_INPUT(name, field, sources, flags)                                                                          \
    {"input",                                                                                                          \
     name,                                                                                                             \
     offsetof(dsdneoUserConfig, field),                                                                                \
     sizeof(dsdneoUserConfig::field),                                                                                  \
     offsetof(dsdneoUserConfig, has_input),                                                                            \
     0U,                                                                                                               \
     sources,                                                                                                          \
     flags,                                                                                                            \
     0,                                                                                                                \
     0U}
#define QK_INPUT_WHOLE(name, field, sources, flags, bit)                                                               \
    {"input",                                                                                                          \
     name,                                                                                                             \
     offsetof(dsdneoUserConfig, field),                                                                                \
     sizeof(dsdneoUserConfig::field),                                                                                  \
     offsetof(dsdneoUserConfig, has_input),                                                                            \
     0U,                                                                                                               \
     sources,                                                                                                          \
     flags,                                                                                                            \
     0,                                                                                                                \
     bit}
#define QK_INPUT_NAMED(name, field, sources, named, flags)                                                             \
    {"input",                                                                                                          \
     name,                                                                                                             \
     offsetof(dsdneoUserConfig, field),                                                                                \
     sizeof(dsdneoUserConfig::field),                                                                                  \
     offsetof(dsdneoUserConfig, has_input),                                                                            \
     offsetof(dsdneoUserConfig, named),                                                                                \
     sources,                                                                                                          \
     flags,                                                                                                            \
     0,                                                                                                                \
     0U}
#define QK_KEY(section, name, field, has, flags)                                                                       \
    {section,                                                                                                          \
     name,                                                                                                             \
     offsetof(dsdneoUserConfig, field),                                                                                \
     sizeof(dsdneoUserConfig::field),                                                                                  \
     offsetof(dsdneoUserConfig, has),                                                                                  \
     0U,                                                                                                               \
     0U,                                                                                                               \
     flags,                                                                                                            \
     0,                                                                                                                \
     0U}
#define QK_TARGETS(name, n)                                                                                            \
    {"trunk_scan",                                                                                                     \
     name,                                                                                                             \
     offsetof(dsdneoUserConfig, trunk_scan_lists) + (n) * sizeof(dsd_trunk_scan_list_spec)                             \
         + offsetof(dsd_trunk_scan_list_spec, path),                                                                   \
     sizeof(dsd_trunk_scan_list_spec::path),                                                                           \
     offsetof(dsdneoUserConfig, has_trunk_scan),                                                                       \
     0U,                                                                                                               \
     0U,                                                                                                               \
     QK_PATH | QK_LIST,                                                                                                \
     n,                                                                                                                \
     0U}

constexpr quoted_key k_quoted_keys[QK_COUNT] = {
    QK_INPUT("pulse_source", pulse_input, qk_source(DSDCFG_INPUT_PULSE), 0U),
    QK_INPUT("rtl_serial", rtl_serial, qk_source(DSDCFG_INPUT_RTL) | qk_source(DSDCFG_INPUT_AIRSPY), QK_SERIAL_MARKED),
    QK_INPUT_WHOLE("rtl_freq", rtl_freq, k_qk_rtl_common, 0U, DSD_USER_CONFIG_UNHOLDABLE_RTL_FREQ),
    QK_INPUT_WHOLE("rtltcp_host", rtltcp_host, qk_source(DSDCFG_INPUT_RTLTCP), 0U,
                   DSD_USER_CONFIG_UNHOLDABLE_RTLTCP_HOST),
    QK_INPUT_WHOLE("soapy_args", soapy_args, qk_source(DSDCFG_INPUT_SOAPY), 0U, DSD_USER_CONFIG_UNHOLDABLE_SOAPY_ARGS),
    QK_INPUT("soapy_profile", soapy_profile, qk_source(DSDCFG_INPUT_SOAPY), 0U),
    QK_INPUT("soapy_stream_format", soapy_stream_format, qk_source(DSDCFG_INPUT_SOAPY), 0U),
    QK_INPUT("soapy_antenna", soapy_antenna, qk_source(DSDCFG_INPUT_SOAPY), 0U),
    QK_INPUT("soapy_clock", soapy_clock, qk_source(DSDCFG_INPUT_SOAPY), 0U),
    QK_INPUT("soapy_settings", soapy_settings, qk_source(DSDCFG_INPUT_SOAPY), 0U),
    QK_INPUT("soapy_gains", soapy_gains, qk_source(DSDCFG_INPUT_SOAPY), 0U),
    QK_INPUT_WHOLE("file_path", file_path, qk_source(DSDCFG_INPUT_FILE), QK_PATH, DSD_USER_CONFIG_UNHOLDABLE_FILE_PATH),
    QK_INPUT_WHOLE("tcp_host", tcp_host, qk_source(DSDCFG_INPUT_TCP), 0U, DSD_USER_CONFIG_UNHOLDABLE_TCP_HOST),
    QK_INPUT_WHOLE("udp_addr", udp_addr, qk_source(DSDCFG_INPUT_UDP), 0U, DSD_USER_CONFIG_UNHOLDABLE_UDP_ADDR),
    QK_INPUT("iq_host", iq_host, k_qk_iq, 0U),
    QK_INPUT("iq_rate", iq_rate, k_qk_iq, 0U),
    QK_INPUT("iq_format", iq_format, k_qk_iq, 0U),
    QK_INPUT("iq_freq", iq_freq, k_qk_iq, 0U),
    QK_INPUT_NAMED("if_device", if_device, qk_source(DSDCFG_INPUT_IFAUDIO), if_device_is_set, 0U),
    QK_INPUT_NAMED("if_freq", if_freq, qk_source(DSDCFG_INPUT_IFAUDIO), if_freq_is_set, QK_BOUNDED),
    QK_KEY("output", "pulse_sink", pulse_output, has_output, 0U),
    QK_KEY("mode", "dmr_lrrp_ports", dmr_lrrp_ports, has_mode, 0U),
    QK_KEY("mode", "dmr_udp_comp_ports", dmr_udp_comp_ports, has_mode, 0U),
    QK_KEY("trunking", "chan_csv", trunk_chan_csv, has_trunking, QK_PATH),
    QK_KEY("trunking", "group_csv", trunk_group_csv, has_trunking, QK_PATH),
    QK_KEY("trunking", "p25_bandplan_csv", trunk_p25_bandplan_csv, has_trunking, QK_PATH),
    QK_KEY("trunking", "src_csv", trunk_src_csv, has_trunking, QK_PATH),
    QK_KEY("radioreference", "username", rr_username, has_radioreference, 0U),
    QK_KEY("radioreference", "app_key", rr_app_key, has_radioreference, 0U),
    QK_TARGETS("targets_csv", 0),
    QK_TARGETS("targets_csv_2", 1),
    QK_TARGETS("targets_csv_3", 2),
    QK_TARGETS("targets_csv_4", 3),
    QK_TARGETS("targets_csv_5", 4),
    QK_TARGETS("targets_csv_6", 5),
    QK_TARGETS("targets_csv_7", 6),
    QK_TARGETS("targets_csv_8", 7),
    QK_KEY("logging", "event_log", event_log, has_logging, QK_PATH),
    QK_KEY("logging", "frame_log", frame_log, has_logging, QK_PATH),
    QK_KEY("logging", "p25_sm_log", p25_sm_log, has_logging, QK_PATH),
    QK_KEY("recording", "per_call_wav_dir", per_call_wav_dir, has_recording, QK_PATH),
    QK_KEY("recording", "static_wav", static_wav_path, has_recording, QK_PATH),
    QK_KEY("recording", "raw_wav", raw_wav_path, has_recording, QK_PATH),
    QK_KEY("recording", "rdio_api_url", rdio_api_url, has_recording, 0U),
    QK_KEY("recording", "rdio_api_key", rdio_api_key, has_recording, 0U),
};

#undef QK_INPUT
#undef QK_INPUT_WHOLE
#undef QK_INPUT_NAMED
#undef QK_KEY
#undef QK_TARGETS

static_assert(DSD_TRUNK_SCAN_MAX_LISTS == 8, "k_quoted_keys names targets_csv to targets_csv_8");
static_assert(QK_EVENT_LOG == QK_TARGETS_CSV + DSD_TRUNK_SCAN_MAX_LISTS, "a quoted key for every trunk-scan list");
static_assert(DSDCFG_INPUT_IFAUDIO < 32, "a quoted key's sources are a bit per input source");

} // namespace

static const char*
quoted_key_field(const dsdneoUserConfig* cfg, const quoted_key* k) {
    return reinterpret_cast<const char*>(cfg) + k->offset;
}

static int
quoted_key_flag(const dsdneoUserConfig* cfg, size_t offset) {
    int flag = 0;
    DSD_MEMCPY(&flag, reinterpret_cast<const unsigned char*>(cfg) + offset, sizeof flag);
    return flag;
}

/* Whether @p cfg's section and writer branch write @p k, whatever its value. */
static bool
quoted_key_branch(const dsdneoUserConfig* cfg, const quoted_key* k) {
    if (!quoted_key_flag(cfg, k->has_offset)) {
        return false;
    }
    if (k->sources != 0U
        && ((unsigned)cfg->input_source >= 32U || (k->sources & (1U << (unsigned)cfg->input_source)) == 0U)) {
        return false;
    }
    if ((k->flags & QK_SERIAL_MARKED) != 0U && cfg->rtl_serial_invalid) {
        return false;
    }
    if ((k->flags & QK_LIST) != 0U && (k->list >= cfg->trunk_scan_list_count || k->list >= DSD_TRUNK_SCAN_MAX_LISTS)) {
        return false;
    }
    return true;
}

/* Whether the writer writes @p k's line for @p cfg: its section and writer branch, and a value (or a key written even
   empty, named so). */
static bool
quoted_key_rendered(const dsdneoUserConfig* cfg, const quoted_key* k) {
    return quoted_key_branch(cfg, k)
           && (quoted_key_field(cfg, k)[0] != '\0' || (k->named_offset != 0U && quoted_key_flag(cfg, k->named_offset)));
}

/* Whether the writer would write @p k's line for @p cfg with a value a session's snapshot could not hold whole (issue
   #1027 B22, B27): the field is empty, and marked. */
static bool
quoted_key_unholdable(const dsdneoUserConfig* cfg, const quoted_key* k) {
    return k->unholdable != 0U && (cfg->input_unholdable & k->unholdable) != 0U && quoted_key_branch(cfg, k);
}

const char*
dsd_user_config_unholdable_key(const dsdneoUserConfig* cfg) {
    if (cfg == nullptr || cfg->input_unholdable == 0U) {
        return nullptr;
    }
    const quoted_key* found = std::find_if(std::begin(k_quoted_keys), std::end(k_quoted_keys),
                                           [cfg](const quoted_key& k) { return quoted_key_unholdable(cfg, &k); });
    return found != std::end(k_quoted_keys) ? found->key : nullptr;
}

/* Whether the loader reads @p k's line back as its value (user_config_quoted_value_survives()), a path key's expansion
   included. A bounded field is judged on the bytes the writer writes; another with no end inside it fails. The
   buffers that held the value are wiped: it may be a credential. */
static bool
quoted_key_survives(const dsdneoUserConfig* cfg, const quoted_key* k) {
    const char* value = quoted_key_field(cfg, k);
    char bounded[sizeof(dsdneoUserConfig::if_freq) + 1U];
    if ((k->flags & QK_BOUNDED) != 0U && k->size < sizeof bounded) {
        const size_t n = strnlen(value, k->size);
        DSD_MEMCPY(bounded, value, n);
        bounded[n] = '\0';
        value = bounded;
    }
    const size_t size = value == bounded ? sizeof bounded : k->size;
    bool survives = user_config_quoted_value_survives(k->key, value, size) != 0;
    if (survives && (k->flags & QK_SERIAL_MARKED) != 0U && value[0] != '\0') {
        /* A raw serial (a C caller's; a refused one is written as its marker, quoted_key_branch()) is read back only
           when the loader takes it as a serial (apply_rtl_serial()), else it clears it and refuses the input. */
        survives = dsd_rtl_serial_is_valid(value) != 0;
    }
    if (survives && (k->flags & QK_PATH) != 0U) {
        /* In the room the loader expands it in (copy_path_expanded()): a larger buffer can expand what the loader's
           cannot, and a save would write a path that reloads empty. */
        char expanded[USER_CONFIG_PATH_EXPAND_SIZE];
        survives = dsd_config_expand_path(value, expanded, sizeof expanded) == 0 && strcmp(expanded, value) == 0;
        DSD_SECURE_ZERO(expanded, sizeof expanded);
    }
    DSD_SECURE_ZERO(bounded, sizeof bounded);
    return survives;
}

static void render_quoted_key(FILE* out, const dsdneoUserConfig* cfg, int id);

/* Whether the render in @p tmp (a save's) wrote a line for every quoted key @p cfg writes: 1, 0 when one is missing, -1
   when @p tmp cannot be read. The render's text is wiped once read: it can hold a credential. */
static int
config_rendered_holds_every_quoted_key(FILE* tmp, const dsdneoUserConfig* cfg) {
    if (fflush(tmp) != 0 || fseek(tmp, 0L, SEEK_END) != 0) {
        return -1;
    }
    const long size = ftell(tmp);
    if (size < 0L || fseek(tmp, 0L, SEEK_SET) != 0) {
        return -1;
    }
    /* Room for the whole render up front, so the text is never moved and left behind unwiped by a reallocation. */
    std::string text;
    text.reserve((size_t)size + 2U);
    text.push_back('\n');
    char buf[4096];
    size_t got = 0U;
    while ((got = fread(buf, 1U, sizeof buf, tmp)) > 0U) {
        text.append(buf, got);
    }
    DSD_SECURE_ZERO(buf, sizeof buf);
    const int read_ok = !ferror(tmp) && fseek(tmp, 0L, SEEK_END) == 0;
    int whole = 1;
    for (const quoted_key& k : k_quoted_keys) {
        if (quoted_key_rendered(cfg, &k) && text.find(std::string("\n") + k.key + " = \"") == std::string::npos) {
            whole = 0;
        }
    }
    if (!text.empty()) {
        DSD_SECURE_ZERO(&text[0], text.size());
    }
    return read_ok ? whole : -1;
}

/* Whether every quoted key @p cfg would save reads back unchanged: one that would not fails the save, the file at
   @p path left as it was, the log naming the key (never the value), so a later load never opens another device, file
   or account, or none, in place of the one the session ran. */
static int
config_quoted_values_survive(const char* path, const dsdneoUserConfig* cfg) {
    for (const quoted_key& k : k_quoted_keys) {
        if (quoted_key_unholdable(cfg, &k)) {
            LOG_WARN("WARNING: Config not saved to %s: its [%s] %s the session ran is longer than the config can hold "
                     "whole; the file is left as it was.\n",
                     path, k.section, k.key);
            return 0;
        }
        if (!quoted_key_rendered(cfg, &k) || quoted_key_survives(cfg, &k)) {
            continue;
        }
        LOG_WARN("WARNING: Config not saved to %s: its [%s] %s cannot be written so that it reads back unchanged (a "
                 "line break, a quote and a comment character the loader would cut it at, in a path a $ or ~ the "
                 "loader would expand, or an RTL-SDR serial the loader refuses); the file is left as it was.\n",
                 path, k.section, k.key);
        return 0;
    }
    return 1;
}

int
dsd_user_config_path_names_session_variable(const char* path) {
    return dsd_config_path_names_variable(path, "DSD_NEO_");
}

/* The IF values a save writes read back as they are held and start (issue #947): no IF key outside an IF audio
   [input] (dsd_user_config_if_keys_refused_key()); an IF audio [input]'s if_freq builds a spec
   (dsd_user_config_if_audio_input_spec(), which reads the field bounded) and its if_hz is one the sound card's 48 kHz
   converts (dsd_real_if_check()); and no flagged IF lane or orientation is one no INI text gives
   (dsd_user_config_if_settings_refused_key()); and its analog monitor fits the band its IF carries and the rate it is
   planned to (dsd_user_config_if_monitor_refused(), as --validate-config judges both; a replay's dry run asks the
   same, issue #1027). A save that would write a config the next
   start refuses, or one that reads as other settings, replaces nothing. */
static int
config_if_values_survive(const char* path, const dsdneoUserConfig* cfg) {
    const char* field = dsd_user_config_if_keys_refused_key(cfg);
    if (field == nullptr) {
        field = dsd_user_config_if_settings_refused_key(cfg);
    }
    char spec[DSD_IF_AUDIO_SPEC_TEXT_MAX];
    if (field == nullptr && config_renders_if_endpoint(cfg)) {
        const uint32_t if_hz = cfg->if_hz_is_set ? cfg->if_settings.if_hz : DSD_REAL_IF_SETTINGS_DEFAULT_HZ;
        if (format_if_audio_input_spec(cfg, spec, sizeof spec, nullptr, 0U) != 0) {
            field = "if_freq";
        } else if (dsd_real_if_check(DSD_IF_AUDIO_RATE_HZ, if_hz) != DSD_REAL_IF_OK) {
            field = "if_hz";
        }
    }
    if (field == nullptr && config_renders_if_endpoint(cfg)) {
        char why[256];
        if (dsd_user_config_if_monitor_refused(cfg, why, sizeof why)) {
            LOG_WARN("WARNING: Config not saved to %s: %s; the file is left as it was.\n", path, why);
            return 0;
        }
    }
    if (field == nullptr) {
        return 1;
    }
    LOG_WARN("WARNING: Config not saved to %s: its [input] %s is not a value the config can hold; the file is left as "
             "it was.\n",
             path, field);
    return 0;
}

/* An [input]'s digital resample policy that ends within its field (a C caller's may not): a save that would write one
   that does not replaces nothing. */
static int
config_digital_resample_survives(const char* path, const dsdneoUserConfig* cfg) {
    if (!cfg->has_input || memchr(cfg->digital_resample, '\0', sizeof cfg->digital_resample) != nullptr) {
        return 1;
    }
    LOG_WARN("WARNING: Config not saved to %s: its [input] digital_resample does not end within its field; the file is "
             "left as it was.\n",
             path);
    return 0;
}

/* An Airspy [input] whose settings the writer cannot write (a C caller's raw ones the rules refuse, not marked
   refused; or a gain or rate the rules refuse, refused serial or not): dsd_airspy_config_render() writes no Airspy key
   for them, so the reload would open the first Airspy found. The save is refused, the file left as it was. */
static int
config_airspy_values_survive(const char* path, const dsdneoUserConfig* cfg) {
    if (!cfg->has_input || cfg->input_source != DSDCFG_INPUT_AIRSPY
        || (dsd_airspy_config_settings_valid(&cfg->airspy)
            && (cfg->airspy_invalid || dsd_airspy_config_serial_valid(&cfg->airspy)))) {
        return 1;
    }
    LOG_WARN("WARNING: Config not saved to %s: its [input] Airspy settings (airspy_serial or a gain) are not ones the "
             "config can hold; the file is left as it was.\n",
             path);
    return 0;
}

static bool config_numbers_survive(const dsdneoUserConfig* cfg, char* warn_db, size_t warn_db_size);

int
dsd_user_config_save_atomic(const char* path, const dsdneoUserConfig* cfg) {
    if (!path || !*path || !cfg) {
        return -1;
    }
    char warn_db[40]; /* checked before the temp file; the render formats and checks it again, writing that text */
    if (!config_quoted_values_survive(path, cfg) || !config_if_values_survive(path, cfg)
        || !config_digital_resample_survives(path, cfg) || !config_airspy_values_survive(path, cfg)
        || !config_numbers_survive(cfg, warn_db, sizeof warn_db)) {
        return -1;
    }

    char save_path[2048];
    if (dsd_path_expand_user(path, save_path, sizeof save_path) != 0) {
        return -1;
    }

    char dir[2048];
    int has_dir = config_parent_dir(save_path, dir, sizeof dir);
    if (has_dir < 0) {
        return -1;
    }
    if (has_dir) {
        ensure_dir_exists(dir);
    }

    char tmp[2048];
    /* Binary: the profile sections a save keeps are written back byte for byte (on Windows text mode would add a CR
       to every line, again at every save). */
    FILE* tmp_fp = dsd_fopen_private_temp_for_replace(save_path, tmp, sizeof tmp, "w+b");
    if (!tmp_fp) {
        return -1;
    }

    if (config_write_temp_file(tmp_fp, cfg, save_path, path) != 0) {
        (void)dsd_remove_file(tmp);
        return -1;
    }

    return config_replace_temp_file(tmp, save_path);
}

const char*
dsd_user_imports_dir(void) {
    // No `static int inited` latch, unlike dsd_user_config_default_path(): a latch
    // would cache the failure case forever and would make the pair untestable.
    static char buf[1024];

    buf[0] = '\0';

    const char* cfg = dsd_user_config_default_path();
    if (!cfg || !*cfg) {
        return NULL;
    }

    // Replace the final component rather than appending to a directory that may
    // not have one: config_parent_dir() returns 1 only when it stripped a parent.
    char dir[1024];
    if (config_parent_dir(cfg, dir, sizeof dir) != 1) {
        return NULL;
    }

#if defined(_WIN32)
    int n = DSD_SNPRINTF(buf, sizeof buf, "%s\\imports", dir);
#else
    int n = DSD_SNPRINTF(buf, sizeof buf, "%s/imports", dir);
#endif
    if (n < 0 || (size_t)n >= sizeof buf) {
        buf[0] = '\0';
        return NULL;
    }
    return buf;
}

int
dsd_user_imports_dir_create(void) {
    const char* dir = dsd_user_imports_dir();
    if (!dir || !*dir) {
        return -1;
    }

    // ensure_dir_exists() is `static void` and discards every dsd_mkdir() result;
    // it is shared with dsd_user_config_save_atomic(), so its signature stays as
    // it is and the outcome is verified here instead. Its internal char buf[1024]
    // also truncates pathological paths silently - the stat below is what catches
    // that.
    ensure_dir_exists(dir);

    dsd_stat_t st;
    if (dsd_stat_path(dir, &st) != 0 || dsd_stat_is_regular(&st)) {
        return -1;
    }
    return 0;
}

static const char*
ini_bool(int value) {
    return value ? "true" : "false";
}

static const char*
frontend_kind_to_ini_name(dsd_frontend_kind frontend) {
    switch (frontend) {
        case DSD_FRONTEND_TERMINAL: return "terminal";
        case DSD_FRONTEND_NONE:
        default: return "none";
    }
}

static void
render_input_source(FILE* out, dsdneoUserInputSource source) {
    switch (source) {
        case DSDCFG_INPUT_PULSE: DSD_FPRINTF(out, "source = \"pulse\"\n"); break;
        case DSDCFG_INPUT_RTL: DSD_FPRINTF(out, "source = \"rtl\"\n"); break;
        case DSDCFG_INPUT_RTLTCP: DSD_FPRINTF(out, "source = \"rtltcp\"\n"); break;
        case DSDCFG_INPUT_AIRSPY: DSD_FPRINTF(out, "source = \"airspy\"\n"); break;
        case DSDCFG_INPUT_SOAPY: DSD_FPRINTF(out, "source = \"soapy\"\n"); break;
        case DSDCFG_INPUT_FILE: DSD_FPRINTF(out, "source = \"file\"\n"); break;
        case DSDCFG_INPUT_TCP: DSD_FPRINTF(out, "source = \"tcp\"\n"); break;
        case DSDCFG_INPUT_UDP: DSD_FPRINTF(out, "source = \"udp\"\n"); break;
        case DSDCFG_INPUT_IQTCP: DSD_FPRINTF(out, "source = \"iqtcp\"\n"); break;
        case DSDCFG_INPUT_IQUDP: DSD_FPRINTF(out, "source = \"iqudp\"\n"); break;
        case DSDCFG_INPUT_IFAUDIO: DSD_FPRINTF(out, "source = \"ifaudio\"\n"); break;
        default: break;
    }
}

/* The squelch keys: rtl_sql always, and the mode and margin under auto or noise. A level a snapshot rounded to rtl_sql's
   whole dB is said (issue #899 B15): the fixed gate compares the level itself, so the reload decides a little
   differently. None while the session's analog default stands (issue #899): any key is an explicit squelch, which
   would end the default on the next start. */
static void
render_input_squelch(FILE* out, const dsdneoUserConfig* cfg) {
    if (cfg->rtl_sql_analog_default) {
        return;
    }
    if (cfg->rtl_sql_rounded) {
        char level[400];
        (void)dsd_format_fixed_c(level, sizeof level, 2, cfg->rtl_sql_unrounded_db); /* the '.' the config reads */
        LOG_WARN("WARNING: The squelch level %s dB is saved as rtl_sql = %d: rtl_sql holds whole dB, so it is rounded "
                 "to the nearest one from -120 to -1.\n",
                 level, cfg->rtl_sql);
    }
    DSD_FPRINTF(out, "rtl_sql = %d\n", cfg->rtl_sql);
    if (dsd_squelch_mode_is_dynamic(cfg->rtl_sql_mode)) {
        DSD_FPRINTF(out, "rtl_sql_mode = \"%s\"\n", cfg->rtl_sql_mode == DSD_SQUELCH_MODE_NOISE ? "noise" : "auto");
        DSD_FPRINTF(out, "rtl_sql_margin_db = %d\n", user_config_sql_margin_db(cfg));
    }
}

/* A PCM source's squelch keys, or a source-less [input]'s, when its config or session set them (issues #628, #899). */
static void
render_input_pcm_squelch(FILE* out, const dsdneoUserConfig* cfg) {
    if (cfg->rtl_sql_is_set) {
        render_input_squelch(out, cfg);
    }
}

/* The digital resample policy an [input] names, by the name of the policy it runs (issue #1027 item 4): text the policy
   reads as auto (`off"#`, an unknown name) saves as "auto", so the reload runs what the session ran, never another
   policy the text reads as once quoted. Read within its field through dsd_user_config_digital_resample_after() (a C
   caller's field may not end inside it; a save refuses one, config_digital_resample_survives()). Every source applies
   it (apply_input_config()), so the [input] writer writes it once for every source, a source-less one included. */
static void
render_digital_resample(FILE* out, const dsdneoUserConfig* cfg) {
    /* Always by name, auto included (review round 3): an omitted key carries no meaning in a saved [input]. A field
       that names none reads as auto, as it does at the start. */
    DSD_FPRINTF(out, "digital_resample = \"%s\"\n",
                digital_resample_mode_name(dsd_user_config_digital_resample_after(cfg, 0)));
}

static void
render_input_rtl_common(FILE* out, const dsdneoUserConfig* cfg, int include_auto_ppm) {
    if (!out || !cfg) {
        return;
    }
    render_quoted_key(out, cfg, QK_RTL_FREQ);
    if (dsd_user_config_rtl_gain_is_set(cfg)) {
        DSD_FPRINTF(out, "rtl_gain = %d\n", cfg->rtl_gain);
    }
    if (cfg->rtl_ppm_is_set) {
        DSD_FPRINTF(out, "rtl_ppm = %d\n", cfg->rtl_ppm);
    }
    if (cfg->rtl_bw_khz) {
        DSD_FPRINTF(out, "rtl_bw_khz = %d\n", cfg->rtl_bw_khz);
    }
    render_input_squelch(out, cfg);
    if (cfg->rtl_volume) {
        DSD_FPRINTF(out, "rtl_volume = %d\n", cfg->rtl_volume);
    }
    if (include_auto_ppm && dsd_user_config_auto_ppm_is_set(cfg)) {
        DSD_FPRINTF(out, "auto_ppm = %s\n", ini_bool(cfg->rtl_auto_ppm));
    }
}

/* A quoted key's line (k_quoted_keys), the value literally, quoted, when the writer writes it. A save never gets here
   with a value the loader would not read back unchanged (config_quoted_values_survive() refuses it first);
   --print-config leaves such a key out, saying so (never the value), rather than print a line that reads as another
   value. */
static void
render_quoted_key(FILE* out, const dsdneoUserConfig* cfg, int id) {
    const quoted_key* k = &k_quoted_keys[id];
    if (quoted_key_unholdable(cfg, k)) {
        LOG_WARN("WARNING: %s is left out: the value the session ran is longer than the config can hold whole.\n",
                 k->key);
        return;
    }
    if (!quoted_key_rendered(cfg, k)) {
        return;
    }
    if (!quoted_key_survives(cfg, k)) {
        LOG_WARN("WARNING: %s is left out: the config cannot hold its value as it is (a line break, a quote and a "
                 "comment character the loader would cut it at, in a path a $ or ~ the loader would expand, or an "
                 "RTL-SDR serial the loader refuses).\n",
                 k->key);
        return;
    }
    const char* value = quoted_key_field(cfg, k);
    DSD_FPRINTF(out, "%s = \"%.*s\"\n", k->key, (int)strnlen(value, k->size), value);
}

static void
render_input_pulse(FILE* out, const dsdneoUserConfig* cfg) {
    render_quoted_key(out, cfg, QK_PULSE_SOURCE);
}

/* An rtl_serial the loader refused, saved as a value it refuses again: the input it named stays refused on the next
   start instead of opening rtl_device's index. */
static const char kRtlSerialRefused[] = ":";

/* The dongle the input opens: its serial, quoted (a valid serial holds no '"', so the reader gives back every
   character, spaces, '#', ';' and '=' included), or its index. */
static void
render_input_rtl_selector(FILE* out, const dsdneoUserConfig* cfg) {
    /* The index beside a serial is kept when the config names one (a retained [input] that had both): a patch clearing
       the serial after a reload falls back on it, as before the save. A serial-only config gets none. */
    const int names_device = cfg->rtl_device_is_set || cfg->rtl_device != 0;
    if ((cfg->rtl_serial_invalid || cfg->rtl_serial[0]) && names_device) {
        DSD_FPRINTF(out, "rtl_device = %d\n", cfg->rtl_device);
    }
    if (cfg->rtl_serial_invalid) {
        LOG_WARN(
            "WARNING: rtl_serial was refused when the config was loaded; it is saved as rtl_serial = \"%s\", which "
            "keeps the RTL-SDR input refused until it names the dongle's serial.\n",
            kRtlSerialRefused);
        DSD_FPRINTF(out, "rtl_serial = \"%s\"\n", kRtlSerialRefused);
    } else if (cfg->rtl_serial[0]) {
        render_quoted_key(out, cfg, QK_RTL_SERIAL);
    } else {
        DSD_FPRINTF(out, "rtl_device = %d\n", cfg->rtl_device);
    }
}

static void
render_input_rtl(FILE* out, const dsdneoUserConfig* cfg) {
    render_input_rtl_selector(out, cfg);
    render_input_rtl_common(out, cfg, cfg->input_source != DSDCFG_INPUT_AIRSPY); /* an Airspy's does not read it */
}

/* An Airspy [input]'s keys. A selection the loader refused (airspy_invalid: the serial named was refused, and the one
   left in place is the default or an earlier valid one) saves as the refusal marker rtl_serial uses, which the loader
   refuses again, so the next start refuses the Airspy input as this one did instead of opening the first Airspy found
   or another (issue #1027 B25). */
static void
render_input_airspy(FILE* out, const dsdneoUserConfig* cfg) {
    render_input_rtl(out, cfg);
    if (!cfg->airspy_invalid) {
        dsd_airspy_config_render(out, &cfg->airspy);
        return;
    }
    LOG_WARN("WARNING: airspy_serial was refused when the config was loaded; it is saved as airspy_serial = \"%s\", "
             "which keeps the Airspy input refused until it names the Airspy's serial.\n",
             kRtlSerialRefused);
    dsd_airspy_config_render_refused(out, &cfg->airspy, kRtlSerialRefused);
}

static void
render_input_rtltcp(FILE* out, const dsdneoUserConfig* cfg) {
    render_quoted_key(out, cfg, QK_RTLTCP_HOST);
    if (cfg->rtltcp_port) {
        DSD_FPRINTF(out, "rtltcp_port = %d\n", cfg->rtltcp_port);
    }
    render_input_rtl_common(out, cfg, 1);
}

static void
render_input_soapy(FILE* out, const dsdneoUserConfig* cfg) {
    render_quoted_key(out, cfg, QK_SOAPY_ARGS);
    render_quoted_key(out, cfg, QK_SOAPY_PROFILE);
    render_quoted_key(out, cfg, QK_SOAPY_STREAM_FORMAT);
    render_quoted_key(out, cfg, QK_SOAPY_ANTENNA);
    render_quoted_key(out, cfg, QK_SOAPY_CLOCK);
    render_quoted_key(out, cfg, QK_SOAPY_SETTINGS);
    render_quoted_key(out, cfg, QK_SOAPY_GAINS);
    if (cfg->soapy_bandwidth_hz_is_set) {
        DSD_FPRINTF(out, "soapy_bandwidth_hz = %d\n", cfg->soapy_bandwidth_hz);
    }
    render_input_rtl_common(out, cfg, 0);
}

static void
render_input_file(FILE* out, const dsdneoUserConfig* cfg) {
    render_quoted_key(out, cfg, QK_FILE_PATH);
    if (cfg->file_sample_rate) {
        DSD_FPRINTF(out, "file_sample_rate = %d\n", cfg->file_sample_rate);
    }
}

static void
render_input_tcp(FILE* out, const dsdneoUserConfig* cfg) {
    render_quoted_key(out, cfg, QK_TCP_HOST);
    if (cfg->tcp_port) {
        DSD_FPRINTF(out, "tcp_port = %d\n", cfg->tcp_port);
    }
}

static void
render_input_udp(FILE* out, const dsdneoUserConfig* cfg) {
    render_quoted_key(out, cfg, QK_UDP_ADDR);
    if (cfg->udp_port) {
        DSD_FPRINTF(out, "udp_port = %d\n", cfg->udp_port);
    }
}

/* A raw I/Q stream (issue #743): the spec's fields, then the keys that act on it (the DSP bandwidth request, the
   squelch, the monitor volume, the digital resample policy). No tuner key: the sending program tunes. */
static void
render_input_iq_stream(FILE* out, const dsdneoUserConfig* cfg) {
    render_quoted_key(out, cfg, QK_IQ_HOST);
    if (cfg->iq_port) {
        DSD_FPRINTF(out, "iq_port = %d\n", cfg->iq_port);
    }
    render_quoted_key(out, cfg, QK_IQ_RATE);
    render_quoted_key(out, cfg, QK_IQ_FORMAT);
    render_quoted_key(out, cfg, QK_IQ_FREQ);
    if (cfg->rtl_bw_khz) {
        DSD_FPRINTF(out, "rtl_bw_khz = %d\n", cfg->rtl_bw_khz);
    }
    render_input_pcm_squelch(out, cfg);
    if (cfg->rtl_volume) {
        DSD_FPRINTF(out, "rtl_volume = %d\n", cfg->rtl_volume);
    }
}

/* The IF settings an IF audio [input] names (issue #947). */
static void
render_input_if_settings(FILE* out, const dsdneoUserConfig* cfg) {
    if (cfg->if_hz_is_set) {
        DSD_FPRINTF(out, "if_hz = %u\n", (unsigned)cfg->if_settings.if_hz);
    }
    if (cfg->if_spectrum_is_set) {
        DSD_FPRINTF(out, "if_spectrum = \"%s\"\n", cfg->if_settings.inverted ? "inverted" : "upright");
    }
    if (cfg->if_channel_is_set) {
        DSD_FPRINTF(out, "if_channel = \"%s\"\n", dsd_real_if_settings_lane_name(cfg->if_settings.lane));
    }
}

/* A receiver's IF audio input (issue #947): the device and the receiver's frequency (either set explicitly empty, the
   default input or an unknown frequency, written so), the IF settings, then the keys that act on it, as on an I/Q
   stream. No tuner key: the receiver tunes. */
static void
render_input_if_audio(FILE* out, const dsdneoUserConfig* cfg) {
    render_quoted_key(out, cfg, QK_IF_DEVICE);
    /* Read bounded: a C caller's field need not end inside it (a save refuses one, config_if_values_survive()). */
    render_quoted_key(out, cfg, QK_IF_FREQ);
    render_input_if_settings(out, cfg);
    if (cfg->rtl_bw_khz) {
        DSD_FPRINTF(out, "rtl_bw_khz = %d\n", cfg->rtl_bw_khz);
    }
    render_input_pcm_squelch(out, cfg);
    if (cfg->rtl_volume) {
        DSD_FPRINTF(out, "rtl_volume = %d\n", cfg->rtl_volume);
    }
}

/* @p value as the shortest text that reads back as the same double, bit for bit (dsd_format_double_round_trip_c(): the
   "C" locale's '.', any rounding mode), with ".0" after an integral one so a saved threshold keeps the spelling it
   always had ("-55.0"). Issue #1037 (B20): "%.1f" saved -40.05 as -40.0. 0, or -1 with @p out "" when the value cannot
   be written so (not finite, which the loader refuses; no "C" locale for a caller that never set one up; or no text
   reads back in this rounding mode). */
static int
render_round_trip_double(char* out, size_t out_size, double value) {
    const dsd_double_kind kind = dsd_double_kind_of(value, nullptr);
    if (kind == DSD_DOUBLE_INFINITE || kind == DSD_DOUBLE_NAN) {
        if (out_size > 0U) {
            out[0] = '\0';
        }
        return -1; /* "inf" and "nan" read back, but the loader refuses them: the file would load the default */
    }
    const int len = dsd_format_double_round_trip_c(out, out_size, value);
    if (len < 0 || (size_t)len >= out_size) {
        if (out_size > 0U) {
            out[0] = '\0';
        }
        return -1;
    }
    if (strpbrk(out, ".eEnN") == NULL && (size_t)len + 2U < out_size) {
        DSD_MEMCPY(out + len, ".0", 3U);
    }
    return 0;
}

/* The config's numbers as the text that reads back as each: a save or an export formats them here, once, and writes
   that text, or fails (the existing file left as it was, nothing printed) rather than leave a number out (issue
   #1037). */
static bool
config_numbers_survive(const dsdneoUserConfig* cfg, char* warn_db, size_t warn_db_size) {
    if (cfg->has_input && render_round_trip_double(warn_db, warn_db_size, cfg->input_warn_db) != 0) {
        char shown[40];
        (void)dsd_format_double_c(shown, sizeof shown, 17, cfg->input_warn_db);
        LOG_ERROR("Config: input_warn_db (%s) has no text here that reads back as the same number; the config was "
                  "not written\n",
                  shown);
        return false;
    }
    return true;
}

static void
render_input_section(FILE* out, const dsdneoUserConfig* cfg, const char* warn_db) {
    DSD_FPRINTF(out, "[input]\n");
    render_input_source(out, cfg->input_source);
    switch (cfg->input_source) {
        case DSDCFG_INPUT_PULSE:
            render_input_pulse(out, cfg);
            render_input_pcm_squelch(out, cfg);
            break;
        case DSDCFG_INPUT_RTL: render_input_rtl(out, cfg); break;
        case DSDCFG_INPUT_RTLTCP: render_input_rtltcp(out, cfg); break;
        case DSDCFG_INPUT_AIRSPY: render_input_airspy(out, cfg); break;
        case DSDCFG_INPUT_SOAPY: render_input_soapy(out, cfg); break;
        case DSDCFG_INPUT_FILE:
            render_input_file(out, cfg);
            render_input_pcm_squelch(out, cfg);
            break;
        case DSDCFG_INPUT_TCP:
            render_input_tcp(out, cfg);
            render_input_pcm_squelch(out, cfg);
            break;
        case DSDCFG_INPUT_UDP:
            render_input_udp(out, cfg);
            render_input_pcm_squelch(out, cfg);
            break;
        case DSDCFG_INPUT_IQTCP:
        case DSDCFG_INPUT_IQUDP: render_input_iq_stream(out, cfg); break;
        case DSDCFG_INPUT_IFAUDIO: render_input_if_audio(out, cfg); break;
        /* An [input] that names no source (an I/Q replay's retained input) keeps the squelch keys it applies (issue
           #899), with no source invented for them. */
        case DSDCFG_INPUT_UNSET: render_input_pcm_squelch(out, cfg); break;
        default: break;
    }
    render_digital_resample(out, cfg);
    DSD_FPRINTF(out, "input_warn_db = %s\n", warn_db); /* formatted once, checked (config_numbers_survive()) */
    DSD_FPRINTF(out, "\n");
}

static void
render_output_section(FILE* out, const dsdneoUserConfig* cfg) {
    DSD_FPRINTF(out, "[output]\n");
    switch (cfg->output_backend) {
        case DSDCFG_OUTPUT_PULSE: DSD_FPRINTF(out, "backend = \"pulse\"\n"); break;
        case DSDCFG_OUTPUT_NULL: DSD_FPRINTF(out, "backend = \"null\"\n"); break;
        default: break;
    }
    render_quoted_key(out, cfg, QK_PULSE_SINK);
    if (cfg->frontend_kind_is_set) {
        DSD_FPRINTF(out, "frontend = \"%s\"\n", frontend_kind_to_ini_name(cfg->frontend_kind));
    }
    if (cfg->terminal_mouse_wheel_is_set) {
        DSD_FPRINTF(out, "terminal_mouse_wheel = %s\n", cfg->terminal_mouse_wheel ? "true" : "false");
    }
    DSD_FPRINTF(out, "\n");
}

/* Every index linked, each as "127=65535" plus a comma, must fit the rendered list. */
static_assert(sizeof(dsdneoUserConfig::dmr_udp_comp_ports) >= DSD_UDP_COMP_PORT_MAP_SIZE * sizeof("127=65535,"),
              "mode.dmr_udp_comp_ports must hold a fully linked map");

/* The addressing mode a config with any EDACS variant key selects: edacs_addressing when it was given, else the older
   edacs_ea boolean (standard or extended). */
static dsdneoUserEdacsAddressing
config_edacs_addressing(const dsdneoUserConfig* cfg) {
    if (cfg->edacs_addressing != DSDCFG_EDACS_ADDRESSING_UNSET) {
        return cfg->edacs_addressing;
    }
    return cfg->edacs_ea ? DSDCFG_EDACS_ADDRESSING_EXTENDED : DSDCFG_EDACS_ADDRESSING_STANDARD;
}

static const char*
edacs_addressing_ini_name(dsdneoUserEdacsAddressing addressing) {
    switch (addressing) {
        case DSDCFG_EDACS_ADDRESSING_NONE: return "none";
        case DSDCFG_EDACS_ADDRESSING_EXTENDED: return "extended";
        default: return "standard";
    }
}

static void
render_mode_section(FILE* out, const dsdneoUserConfig* cfg) {
    DSD_FPRINTF(out, "[mode]\n");
    const char* decode_name = decode_mode_to_ini_name(cfg->decode_mode);
    if (decode_name) {
        DSD_FPRINTF(out, "decode = \"%s\"\n", decode_name);
    }
    if (cfg->has_dmr_mono) {
        DSD_FPRINTF(out, "dmr_mono = %s\n", ini_bool(cfg->dmr_mono));
    }
    render_quoted_key(out, cfg, QK_DMR_LRRP_PORTS);
    render_quoted_key(out, cfg, QK_DMR_UDP_COMP_PORTS);
    /* Only the tri-state key is written, so a saved file holds one answer for the addressing mode; an edacs_ea read
       from an older file is written back as its edacs_addressing. */
    if (cfg->has_edacs_variant) {
        DSD_FPRINTF(out, "edacs_addressing = \"%s\"\n", edacs_addressing_ini_name(config_edacs_addressing(cfg)));
        DSD_FPRINTF(out, "edacs_esk = %s\n", ini_bool(cfg->edacs_esk));
    }
    if (cfg->has_demod) {
        switch (cfg->demod_path) {
            case DSDCFG_DEMOD_AUTO: DSD_FPRINTF(out, "demod = \"auto\"\n"); break;
            case DSDCFG_DEMOD_C4FM: DSD_FPRINTF(out, "demod = \"c4fm\"\n"); break;
            case DSDCFG_DEMOD_GFSK: DSD_FPRINTF(out, "demod = \"gfsk\"\n"); break;
            case DSDCFG_DEMOD_QPSK: DSD_FPRINTF(out, "demod = \"qpsk\"\n"); break;
            default: break;
        }
    }
    DSD_FPRINTF(out, "\n");
}

static void
render_trunking_section(FILE* out, const dsdneoUserConfig* cfg) {
    DSD_FPRINTF(out, "[trunking]\n");
    DSD_FPRINTF(out, "enabled = %s\n", ini_bool(cfg->trunk_enabled));
    render_quoted_key(out, cfg, QK_CHAN_CSV);
    render_quoted_key(out, cfg, QK_GROUP_CSV);
    render_quoted_key(out, cfg, QK_P25_BANDPLAN_CSV);
    render_quoted_key(out, cfg, QK_SRC_CSV);
    DSD_FPRINTF(out, "allow_list = %s\n", ini_bool(cfg->trunk_use_allow_list));
    DSD_FPRINTF(out, "tune_group_calls = %s\n", ini_bool(cfg->trunk_tune_group_calls));
    DSD_FPRINTF(out, "tune_private_calls = %s\n", ini_bool(cfg->trunk_tune_private_calls));
    DSD_FPRINTF(out, "tune_data_calls = %s\n", ini_bool(cfg->trunk_tune_data_calls));
    DSD_FPRINTF(out, "tune_enc_calls = %s\n", ini_bool(cfg->trunk_tune_enc_calls));
    DSD_FPRINTF(out, "persist_tg_lockouts = %s\n", ini_bool(cfg->trunk_persist_tg_lockouts));
    DSD_FPRINTF(out, "scanner = %s\n", ini_bool(cfg->trunk_scanner));
    DSD_FPRINTF(out, "p25_prefer_candidates = %s\n", ini_bool(cfg->trunk_p25_prefer_candidates));
    DSD_FPRINTF(out, "scan_voice_only = %s\n", ini_bool(cfg->trunk_scan_voice_only));
    DSD_FPRINTF(out, "scan_skip_silent = %s\n", ini_bool(cfg->trunk_scan_skip_silent));
    DSD_FPRINTF(out, "scan_skip_silent_ms = %d\n", cfg->trunk_scan_skip_silent_ms);
    DSD_FPRINTF(out, "scan_voice_qualify_ms = %d\n", cfg->trunk_scan_voice_qualify_ms);
    DSD_FPRINTF(out, "scan_voice_hold_ms = %d\n", cfg->trunk_scan_voice_hold_ms);
    DSD_FPRINTF(out, "scan_max_visit_ms = %d\n", cfg->trunk_scan_max_visit_ms);
    DSD_FPRINTF(out, "\n");
}

static void
render_radioreference_section(FILE* out, const dsdneoUserConfig* cfg) {
    DSD_FPRINTF(out, "[radioreference]\n");
    render_quoted_key(out, cfg, QK_RR_USERNAME);
    render_quoted_key(out, cfg, QK_RR_APP_KEY);
    DSD_FPRINTF(out, "\n");
}

/* List 1 is targets_csv, list N targets_csv_N (issue #697); lists_off names the lists that start off. Each path is a
   line of its own, so every line stays far below the loader's line buffer. A save ends its lists with an empty key
   (targets_csv itself when it has none) and always writes lists_off, so loading it over a session with more lists,
   or other off states, gives the saved set exactly. */
static void
render_trunk_scan_lists(FILE* out, const dsdneoUserConfig* cfg) {
    char off[3 * DSD_TRUNK_SCAN_MAX_LISTS + 1] = "";
    size_t used = 0U;
    const int count =
        cfg->trunk_scan_list_count < DSD_TRUNK_SCAN_MAX_LISTS ? cfg->trunk_scan_list_count : DSD_TRUNK_SCAN_MAX_LISTS;
    for (int i = 0; i < count; i++) {
        const dsd_trunk_scan_list_spec* list = &cfg->trunk_scan_lists[i];
        render_quoted_key(out, cfg, QK_TARGETS_CSV + i);
        if (list->start_off != 0U && used < sizeof off) {
            const int n = DSD_SNPRINTF(off + used, sizeof off - used, "%s%d", used ? ", " : "", i + 1);
            used += n > 0 ? (size_t)n : 0U;
        }
    }
    if (count <= 0) {
        DSD_FPRINTF(out, "targets_csv = \"\"\n");
    } else if (count < DSD_TRUNK_SCAN_MAX_LISTS) {
        DSD_FPRINTF(out, "targets_csv_%d = \"\"\n", count + 1);
    }
    if (used > 0U) {
        DSD_FPRINTF(out, "lists_off = %s\n", off);
    } else {
        DSD_FPRINTF(out, "lists_off = \"\"\n");
    }
}

static void
render_trunk_scan_section(FILE* out, const dsdneoUserConfig* cfg) {
    DSD_FPRINTF(out, "[trunk_scan]\n");
    DSD_FPRINTF(out, "enabled = %s\n", ini_bool(cfg->trunk_scan_enabled));
    render_trunk_scan_lists(out, cfg);
    DSD_FPRINTF(out, "idle_dwell_ms = %d\n", cfg->trunk_scan_idle_dwell_ms);
    DSD_FPRINTF(out, "activity_hold_ms = %d\n", cfg->trunk_scan_activity_hold_ms);
    DSD_FPRINTF(out, "\n");
}

static void
render_logging_section(FILE* out, const dsdneoUserConfig* cfg) {
    DSD_FPRINTF(out, "[logging]\n");
    render_quoted_key(out, cfg, QK_EVENT_LOG);
    render_quoted_key(out, cfg, QK_FRAME_LOG);
    render_quoted_key(out, cfg, QK_P25_SM_LOG);
    DSD_FPRINTF(out, "\n");
}

static void
render_alerts_section(FILE* out, const dsdneoUserConfig* cfg) {
    uint8_t events = dsd_call_alert_mask_events((uint8_t)cfg->call_alert_events);
    DSD_FPRINTF(out, "[alerts]\n");
    DSD_FPRINTF(out, "enabled = %s\n", ini_bool(cfg->call_alert_enabled));
    DSD_FPRINTF(out, "voice_start = %s\n", (events & DSD_CALL_ALERT_EVENT_VOICE_START) ? "true" : "false");
    DSD_FPRINTF(out, "voice_end = %s\n", (events & DSD_CALL_ALERT_EVENT_VOICE_END) ? "true" : "false");
    DSD_FPRINTF(out, "data = %s\n", (events & DSD_CALL_ALERT_EVENT_DATA) ? "true" : "false");
    DSD_FPRINTF(out, "\n");
}

static void
render_recording_section(FILE* out, const dsdneoUserConfig* cfg) {
    DSD_FPRINTF(out, "[recording]\n");
    DSD_FPRINTF(out, "per_call_wav = %s\n", ini_bool(cfg->per_call_wav));
    render_quoted_key(out, cfg, QK_PER_CALL_WAV_DIR);
    render_quoted_key(out, cfg, QK_STATIC_WAV);
    render_quoted_key(out, cfg, QK_RAW_WAV);
    DSD_FPRINTF(out, "unknown_talkgroups_only = %s\n", ini_bool(cfg->unknown_talkgroups_only));
    DSD_FPRINTF(out, "analog_max_gap_ms = %d\n", cfg->analog_max_gap_ms);
    DSD_FPRINTF(out, "analog_preroll_ms = %d\n", cfg->analog_preroll_ms);
    DSD_FPRINTF(out, "rdio_mode = \"%s\"\n", dsd_rdio_mode_to_string(cfg->rdio_mode));
    if (cfg->rdio_system_id > 0) {
        DSD_FPRINTF(out, "rdio_system_id = %d\n", cfg->rdio_system_id);
    }
    render_quoted_key(out, cfg, QK_RDIO_API_URL);
    render_quoted_key(out, cfg, QK_RDIO_API_KEY);
    if (cfg->rdio_upload_timeout_ms > 0) {
        DSD_FPRINTF(out, "rdio_upload_timeout_ms = %d\n", cfg->rdio_upload_timeout_ms);
    }
    if (cfg->rdio_upload_retries >= 0) {
        DSD_FPRINTF(out, "rdio_upload_retries = %d\n", cfg->rdio_upload_retries);
    }
    DSD_FPRINTF(out, "rdio_api_delete_after_upload = %s\n", ini_bool(cfg->rdio_api_delete_after_upload));
    if (cfg->rdio_analog_system_id > 0) {
        DSD_FPRINTF(out, "rdio_analog_system_id = %d\n", cfg->rdio_analog_system_id);
    }
    if (cfg->rdio_analog_talkgroup > 0) {
        DSD_FPRINTF(out, "rdio_analog_talkgroup = %d\n", cfg->rdio_analog_talkgroup);
    }
    if (cfg->rdio_unknown_talkgroup > 0) {
        DSD_FPRINTF(out, "rdio_unknown_talkgroup = %d\n", cfg->rdio_unknown_talkgroup);
    }
    if (cfg->rdio_system_by_frequency) {
        DSD_FPRINTF(out, "rdio_system_by_frequency = true\n");
    }
    DSD_FPRINTF(out, "\n");
}

static void
render_dsp_section(FILE* out, const dsdneoUserConfig* cfg) {
    /* The keys named: one left out keeps what runs when the file is loaded live, which false would switch off. A
       session's snapshot names both. */
    DSD_FPRINTF(out, "[dsp]\n");
    if (dsd_user_config_iq_balance_is_set(cfg)) {
        DSD_FPRINTF(out, "iq_balance = %s\n", ini_bool(cfg->iq_balance));
    }
    if (dsd_user_config_iq_dc_block_is_set(cfg)) {
        DSD_FPRINTF(out, "iq_dc_block = %s\n", ini_bool(cfg->iq_dc_block));
    }
    DSD_FPRINTF(out, "\n");
}

/* Only explicit widths are written: a width left at its default (0) is not a value, so its key is left out and a later
   default reaches the config. The section header is always written, even with no key under it: a present section
   sets every key it owns, so loading the file puts the default back over an explicit width a session had. */
static void
render_analog_section(FILE* out, const dsdneoUserConfig* cfg) {
    DSD_FPRINTF(out, "[analog]\n");
    if (cfg->analog_nfm_bandwidth_hz > 0) {
        DSD_FPRINTF(out, "nfm_bandwidth_hz = %d\n", cfg->analog_nfm_bandwidth_hz);
    }
    if (cfg->analog_am_bandwidth_hz > 0) {
        DSD_FPRINTF(out, "am_bandwidth_hz = %d\n", cfg->analog_am_bandwidth_hz);
    }
    /* The tone policy (issue #527): the mode when it is on, the list whenever there is one (off keeps it); a key left
       out loads back as off and an empty list. */
    const char* tone_mode = dsd_tone_filter_mode_name(cfg->analog_tone_filter);
    if (tone_mode && cfg->analog_tone_filter != DSD_TONE_FILTER_OFF) {
        DSD_FPRINTF(out, "tone_filter = \"%s\"\n", tone_mode);
    }
    char tone_list[DSD_TONE_LIST_TEXT_MAX + 1];
    if (dsd_tone_set_format(&cfg->analog_tone_set, tone_list, sizeof tone_list) > 0) {
        DSD_FPRINTF(out, "tone_list = \"%s\"\n", tone_list);
    }
    DSD_FPRINTF(out, "\n");
}

static void
render_receive_section(FILE* out, const dsdneoUserConfig* cfg) {
    DSD_FPRINTF(out, "[receive]\n");
    for (int kind = 0; kind < DSD_RECEIVE_FILTER_COUNT; kind++) {
        const dsd_receive_filter* filter = &cfg->receive.filters[kind];
        const char* name = dsd_receive_kind_name(kind);
        char list[DSD_RECEIVE_LIST_MAX + 1];
        DSD_FPRINTF(out, "%s_enabled = %s\n", name, ini_bool(filter->enabled));
        if (dsd_receive_set_format(kind, &filter->allow, list, sizeof(list)) > 0) {
            DSD_FPRINTF(out, "%s_allow = %s\n", name, list);
        }
        if (dsd_receive_set_format(kind, &filter->block, list, sizeof(list)) > 0) {
            DSD_FPRINTF(out, "%s_block = %s\n", name, list);
        }
    }
    char names[DSD_RECEIVE_NAMES_TEXT_MAX + 1];
    if (dsd_receive_names_format(&cfg->receive.names, names, sizeof(names)) > 0) {
        DSD_FPRINTF(out, "names = %s\n", names);
    }
    DSD_FPRINTF(out, "\n");
}

static void
render_ini_sections(const dsdneoUserConfig* cfg, FILE* stream, const char* warn_db) {

    if (cfg->has_input) {
        render_input_section(stream, cfg, warn_db);
    }
    if (cfg->has_output) {
        render_output_section(stream, cfg);
    }
    if (cfg->has_mode) {
        render_mode_section(stream, cfg);
    }
    if (cfg->has_trunking) {
        render_trunking_section(stream, cfg);
    }
    if (cfg->has_radioreference) {
        render_radioreference_section(stream, cfg);
    }
    if (cfg->has_trunk_scan) {
        render_trunk_scan_section(stream, cfg);
    }
    if (cfg->has_logging) {
        render_logging_section(stream, cfg);
    }
    if (cfg->has_alerts) {
        render_alerts_section(stream, cfg);
    }
    if (cfg->has_recording) {
        render_recording_section(stream, cfg);
    }
    if (cfg->has_dsp) {
        render_dsp_section(stream, cfg);
    }
    if (cfg->has_receive) {
        render_receive_section(stream, cfg);
    }
    if (cfg->has_analog) {
        render_analog_section(stream, cfg);
    }
}

int
dsd_user_config_render_ini(const dsdneoUserConfig* cfg, FILE* stream) {
    char warn_db[40];
    if (!cfg || !stream || !config_numbers_survive(cfg, warn_db, sizeof warn_db)) {
        return -1;
    }
    render_ini_sections(cfg, stream, warn_db);
    return 0;
}

// Mapping helpers -------------------------------------------------------------

/* The spec's sql field: auto+N or noise+N under rtl_sql_mode = auto or noise, else rtl_sql's whole dB. */
static void
format_rtl_sql_field(const dsdneoUserConfig* cfg, char* out, size_t out_size) {
    if (dsd_squelch_mode_is_dynamic(cfg->rtl_sql_mode)) {
        DSD_SNPRINTF(out, out_size, "%s+%d", cfg->rtl_sql_mode == DSD_SQUELCH_MODE_NOISE ? "noise" : "auto",
                     user_config_sql_margin_db(cfg));
    } else {
        DSD_SNPRINTF(out, out_size, "%d", cfg->rtl_sql);
    }
}

static void
resolve_rtl_spec_values(const dsdneoUserConfig* cfg, const dsd_opts* opts, int* gain, int* ppm, int* bw, char* sql,
                        size_t sql_size, int* vol) {
    if (!cfg || !opts || !gain || !ppm || !bw || !sql || !vol) {
        return;
    }
    *gain = dsd_user_config_rtl_gain_is_set(cfg) ? cfg->rtl_gain : opts->rtl_gain_value;
    *ppm = resolve_configured_rtl_ppm(cfg, opts);
    *bw = cfg->rtl_bw_khz ? cfg->rtl_bw_khz : opts->rtl_dsp_bw_khz;
    format_rtl_sql_field(cfg, sql, sql_size);
    *vol = cfg->rtl_volume ? cfg->rtl_volume : opts->rtl_volume_multiplier;
}

static void
apply_input_source_pulse(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (cfg->pulse_input[0]) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "pulse:%s", cfg->pulse_input);
    } else {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    }
}

/* The device field of the spec an RTL-SDR [input] builds: `serial=<sn>` for rtl_serial, which wins, else rtl_device's
   index (a negative one, which the key's range refuses, reads as 0, as the device command takes it). A refused
   rtl_serial writes `serial=`, a field the spec parser refuses (dsd_rtl_input_spec_apply()), so the start refuses the
   input rather than open another dongle. */
static void
format_rtl_device_field(const dsdneoUserConfig* cfg, char* out, size_t out_size) {
    if (cfg->rtl_serial_invalid
        || dsd_rtl_device_field_format(cfg->rtl_device < 0 ? 0 : cfg->rtl_device, cfg->rtl_serial, out, out_size)
               != 0) {
        DSD_SNPRINTF(out, out_size, "%s", "serial=");
    }
}

static int
format_rtl_input_spec(const dsdneoUserConfig* cfg, const dsd_opts* opts, char* out, size_t out_size) {
    if (!cfg->rtl_freq[0]) {
        return -1;
    }
    int gain = 0;
    int ppm = 0;
    int bw = 0;
    char sql[16];
    int vol = 0;
    resolve_rtl_spec_values(cfg, opts, &gain, &ppm, &bw, sql, sizeof sql, &vol);
    char dev[DSD_RTL_SERIAL_MAX + 8];
    format_rtl_device_field(cfg, dev, sizeof dev);
    /* The whole spec or none: one cut to fit would end inside the serial and name another dongle. */
    const int n = DSD_SNPRINTF(out, out_size, "rtl:%s:%s:%d:%d:%d:%s:%d", dev, cfg->rtl_freq, gain, ppm, bw, sql, vol);
    if (n < 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return -1;
    }
    return 0;
}

static int
format_rtltcp_input_spec(const dsdneoUserConfig* cfg, const dsd_opts* opts, char* out, size_t out_size) {
    if (!cfg->rtltcp_host[0]) {
        return -1;
    }
    if (!cfg->rtl_freq[0]) {
        DSD_SNPRINTF(out, out_size, "rtltcp:%s:%d", cfg->rtltcp_host, cfg->rtltcp_port ? cfg->rtltcp_port : 1234);
        return 0;
    }

    int gain = 0;
    int ppm = 0;
    int bw = 0;
    char sql[16];
    int vol = 0;
    resolve_rtl_spec_values(cfg, opts, &gain, &ppm, &bw, sql, sizeof sql, &vol);
    DSD_SNPRINTF(out, out_size, "rtltcp:%s:%d:%s:%d:%d:%d:%s:%d", cfg->rtltcp_host,
                 cfg->rtltcp_port ? cfg->rtltcp_port : 1234, cfg->rtl_freq, gain, ppm, bw, sql, vol);
    return 0;
}

static void
format_soapy_input_spec(const dsdneoUserConfig* cfg, char* out, size_t out_size) {
    if (cfg->soapy_args[0]) {
        DSD_SNPRINTF(out, out_size, "soapy:%s", cfg->soapy_args);
    } else {
        DSD_SNPRINTF(out, out_size, "%s", "soapy");
    }
}

/* An Airspy [input] opens the first Airspy; its serial and settings travel in dsd_opts.airspy, not in the spec. */
static const char kAirspyInputSpec[] = "airspy";

/* A raw I/Q stream [input] (issue #743): iqtcp:iq_host:iq_port:iq_rate:iq_format[:iq_freq] in its canonical form (the
   form a -i spec takes too), so a config naming the running stream another way builds the same spec. -1, with the
   parser's reason in @p why (may be NULL), when the fields build no spec. */
static int
format_iq_stream_input_spec_field(const dsdneoUserConfig* cfg, char* out, size_t out_size, char* why, size_t why_size,
                                  dsd_iq_net_field* bad_field) {
    char text[DSD_IQ_NET_SPEC_TEXT_MAX + 128];
    DSD_SNPRINTF(text, sizeof text, "%s:%s:%d:%s:%s%s%s", cfg->input_source == DSDCFG_INPUT_IQUDP ? "iqudp" : "iqtcp",
                 cfg->iq_host, cfg->iq_port, cfg->iq_rate, cfg->iq_format, cfg->iq_freq[0] ? ":" : "", cfg->iq_freq);
    dsd_iq_net_spec spec;
    if (dsd_iq_net_spec_parse_field(text, &spec, why, why_size, bad_field) != 0) {
        return -1;
    }
    if (dsd_iq_net_spec_format(&spec, out, out_size) < 0) {
        if (why && why_size > 0U) {
            DSD_SNPRINTF(why, why_size, "%s", "the I/Q stream spec does not fit");
        }
        return -1;
    }
    return 0;
}

static int
format_iq_stream_input_spec(const dsdneoUserConfig* cfg, char* out, size_t out_size, char* why, size_t why_size) {
    return format_iq_stream_input_spec_field(cfg, out, out_size, why, why_size, NULL);
}

const char*
dsd_user_config_iq_stream_bad_key(const dsdneoUserConfig* cfg) {
    if (!cfg || !cfg->has_input
        || (cfg->input_source != DSDCFG_INPUT_IQTCP && cfg->input_source != DSDCFG_INPUT_IQUDP)) {
        return NULL;
    }
    char spec[DSD_IQ_NET_SPEC_TEXT_MAX];
    dsd_iq_net_field field = DSD_IQ_NET_FIELD_NONE;
    if (format_iq_stream_input_spec_field(cfg, spec, sizeof spec, NULL, 0U, &field) == 0) {
        return NULL;
    }
    switch (field) {
        case DSD_IQ_NET_FIELD_HOST: return "iq_host";
        case DSD_IQ_NET_FIELD_PORT: return "iq_port";
        case DSD_IQ_NET_FIELD_RATE: return "iq_rate";
        case DSD_IQ_NET_FIELD_FORMAT: return "iq_format";
        case DSD_IQ_NET_FIELD_FREQ: return "iq_freq";
        default: return "source";
    }
}

int
dsd_user_config_iq_stream_input_spec(const dsdneoUserConfig* cfg, char* out, size_t out_size, char* why,
                                     size_t why_size) {
    if (why && why_size > 0U) {
        why[0] = '\0';
    }
    if (!cfg || !out || out_size == 0U || !cfg->has_input
        || (cfg->input_source != DSDCFG_INPUT_IQTCP && cfg->input_source != DSDCFG_INPUT_IQUDP)) {
        return -1;
    }
    return format_iq_stream_input_spec(cfg, out, out_size, why, why_size);
}

/* A receiver's IF audio [input] (issue #947): ifaudio:if_freq:if_device in its canonical form. -1, with the parser's
   reason in @p why (may be NULL), when if_freq is no frequency. */
static int
format_if_audio_input_spec(const dsdneoUserConfig* cfg, char* out, size_t out_size, char* why, size_t why_size) {
    /* A config built in memory (the control API's config_apply) may hold fields no loader wrote: each is read only
       within its own bytes. */
    if (!memchr(cfg->if_freq, '\0', sizeof cfg->if_freq) || !memchr(cfg->if_device, '\0', sizeof cfg->if_device)) {
        if (why && why_size > 0U) {
            DSD_SNPRINTF(why, why_size, "%s", "if_freq or if_device is not a terminated string");
        }
        return -1;
    }
    /* The frequency is a field on its own, whole: a ':' in it is no separator to a device name. Parsed alone, then the
       device joined as the config names it, colons and all. A refusal names the key and what it takes, never the text
       (it may hold anything pasted there: a key, a password). */
    char text[DSD_IF_AUDIO_SPEC_TEXT_MAX + 64];
    DSD_SNPRINTF(text, sizeof text, "ifaudio:%s", cfg->if_freq);
    dsd_if_audio_spec spec;
    if (strchr(cfg->if_freq, ':') != nullptr || dsd_if_audio_spec_parse(text, &spec, nullptr, 0U) != 0) {
        if (why && why_size > 0U) {
            DSD_SNPRINTF(why, why_size, "%s",
                         "if_freq is not a frequency: Hz, or a number with k, M or G, up to 4294.967295 MHz (empty or "
                         "0 for unknown)");
        }
        return -1;
    }
    DSD_SNPRINTF(text, sizeof text, "ifaudio:%s:%s", cfg->if_freq, cfg->if_device);
    if (dsd_if_audio_spec_parse(text, &spec, nullptr, 0U) != 0) {
        if (why && why_size > 0U) {
            DSD_SNPRINTF(why, why_size, "%s", "if_device is not a device name the IF audio input can open");
        }
        return -1;
    }
    if (dsd_if_audio_spec_format(&spec, out, out_size) < 0) {
        if (why && why_size > 0U) {
            DSD_SNPRINTF(why, why_size, "%s", "the IF audio spec does not fit");
        }
        return -1;
    }
    return 0;
}

int
dsd_user_config_if_audio_input_spec(const dsdneoUserConfig* cfg, char* out, size_t out_size, char* why,
                                    size_t why_size) {
    if (why && why_size > 0U) {
        why[0] = '\0';
    }
    if (!cfg || !out || out_size == 0U || !cfg->has_input || cfg->input_source != DSDCFG_INPUT_IFAUDIO) {
        return -1;
    }
    return format_if_audio_input_spec(cfg, out, out_size, why, why_size);
}

int
dsd_user_config_radio_input_spec(const dsdneoUserConfig* cfg, const dsd_opts* opts, char* out, size_t out_size) {
    if (!cfg || !opts || !out || out_size == 0U || !cfg->has_input) {
        return -1;
    }
    switch (cfg->input_source) {
        case DSDCFG_INPUT_RTL: return format_rtl_input_spec(cfg, opts, out, out_size);
        case DSDCFG_INPUT_RTLTCP: return format_rtltcp_input_spec(cfg, opts, out, out_size);
        case DSDCFG_INPUT_SOAPY: format_soapy_input_spec(cfg, out, out_size); return 0;
        case DSDCFG_INPUT_AIRSPY: DSD_SNPRINTF(out, out_size, "%s", kAirspyInputSpec); return 0;
        case DSDCFG_INPUT_IQTCP:
        case DSDCFG_INPUT_IQUDP: return format_iq_stream_input_spec(cfg, out, out_size, NULL, 0U);
        case DSDCFG_INPUT_IFAUDIO: return format_if_audio_input_spec(cfg, out, out_size, NULL, 0U);
        default: return -1;
    }
}

/* Field @p index of the running input's spec into @p out, "" when it has none; -1 when it does not fit. */
static int
running_spec_field(const dsd_opts* opts, size_t index, char* out, size_t out_size) {
    char buf[sizeof opts->audio_in_dev];
    char* tok[10] = {nullptr};
    const size_t n = split_colon_tokens(buf, sizeof buf, opts->audio_in_dev, tok, sizeof(tok) / sizeof(tok[0]));
    const char* text = index < n ? tok[index] : "";
    if (strlen(text) >= out_size) {
        return -1;
    }
    DSD_SNPRINTF(out, out_size, "%s", text);
    return 0;
}

/* Whether @p cfg's tuning keys, a value left out read as the spec reads it, are the ones the session would save. */
static int
config_repeats_live_tuning(const dsdneoUserConfig* cfg, const dsd_opts* opts, const dsd_state* state) {
    dsdneoUserConfig live;
    dsd_user_config_init(&live);
    snapshot_apply_live_rtl_values(opts, state, &live);
    const int dynamic = dsd_squelch_mode_is_dynamic(live.rtl_sql_mode);
    const int same_squelch = dynamic == dsd_squelch_mode_is_dynamic(cfg->rtl_sql_mode)
                             && (dynamic ? live.rtl_sql_mode == cfg->rtl_sql_mode
                                               && user_config_sql_margin_db(&live) == user_config_sql_margin_db(cfg)
                                         : live.rtl_sql == cfg->rtl_sql);
    return same_squelch && (!dsd_user_config_rtl_gain_is_set(cfg) || cfg->rtl_gain == live.rtl_gain)
           && (!cfg->rtl_ppm_is_set || cfg->rtl_ppm == live.rtl_ppm)
           && (!cfg->rtl_bw_khz || cfg->rtl_bw_khz == live.rtl_bw_khz)
           && (!cfg->rtl_volume || cfg->rtl_volume == live.rtl_volume);
}

/* Whether @p cfg opens the RTL-SDR or rtl_tcp server @p opts runs with the values the session runs: for a running spec
   that names no frequency, and so none of the fields after it. */
static int
config_repeats_running_radio(const dsdneoUserConfig* cfg, const dsd_opts* opts, const dsd_state* state) {
    if (cfg->input_source == DSDCFG_INPUT_RTLTCP) {
        char head[sizeof opts->audio_in_dev];
        dsdneoUserConfig bare = *cfg;
        bare.rtl_freq[0] = '\0';
        if (format_rtltcp_input_spec(&bare, opts, head, sizeof head) != 0 || strcmp(head, opts->audio_in_dev) != 0) {
            return 0;
        }
    } else {
        char dev[DSD_RTL_SERIAL_MAX + 8];
        char wanted[DSD_RTL_SERIAL_MAX + 8];
        format_rtl_device_field(cfg, wanted, sizeof wanted);
        if (running_spec_field(opts, 1U, dev, sizeof dev) != 0 || strcmp(dev[0] != '\0' ? dev : "0", wanted) != 0) {
            return 0;
        }
    }
    return config_repeats_live_tuning(cfg, opts, state);
}

/* Whether @p cfg, an RTL-SDR or rtl_tcp [input], builds the spec of the one @p opts runs but for its frequency, with the
   running spec's then written to its rtl_freq ("" when that names none). */
static int
config_moves_only_the_frequency(dsdneoUserConfig* cfg, const dsd_opts* opts, const dsd_state* state) {
    size_t freq_field = 2U;
    if (cfg->input_source == DSDCFG_INPUT_RTLTCP && dsd_opts_audio_in_dev_is_rtltcp_spec(opts->audio_in_dev)) {
        freq_field = 3U;
    } else if (cfg->input_source != DSDCFG_INPUT_RTL || !dsd_opts_audio_in_dev_is_rtl_spec(opts->audio_in_dev)) {
        return 0;
    }
    if (running_spec_field(opts, freq_field, cfg->rtl_freq, sizeof cfg->rtl_freq) != 0) {
        return 0;
    }
    if (cfg->rtl_freq[0] == '\0') {
        return config_repeats_running_radio(cfg, opts, state);
    }
    char spec[sizeof opts->audio_in_dev];
    return dsd_user_config_radio_input_spec(cfg, opts, spec, sizeof spec) == 0 && strcmp(spec, opts->audio_in_dev) == 0;
}

int
dsd_user_config_keep_running_frequency(dsdneoUserConfig* cfg, const dsd_opts* opts, const dsd_state* state) {
    if (!cfg || !opts || !state || !cfg->has_input || cfg->rtl_freq[0] == '\0') {
        return 0;
    }
    char wanted[sizeof cfg->rtl_freq];
    DSD_SNPRINTF(wanted, sizeof wanted, "%s", cfg->rtl_freq);
    if (state->rtl_ctx != nullptr && config_moves_only_the_frequency(cfg, opts, state)) {
        return 1;
    }
    if (opts->rtlsdr_center_freq > 0U) {
        DSD_SNPRINTF(cfg->rtl_freq, sizeof cfg->rtl_freq, "%u", opts->rtlsdr_center_freq);
    } else {
        DSD_SNPRINTF(cfg->rtl_freq, sizeof cfg->rtl_freq, "%s", wanted);
    }
    return 0;
}

int
dsd_user_config_input_sets_device(const dsdneoUserConfig* cfg) {
    if (!cfg || !cfg->has_input) {
        return 0;
    }
    char spec[DSD_IF_AUDIO_SPEC_TEXT_MAX];
    switch (cfg->input_source) {
        case DSDCFG_INPUT_PULSE:
        case DSDCFG_INPUT_SOAPY:
        case DSDCFG_INPUT_AIRSPY: return 1;
        case DSDCFG_INPUT_RTL: return cfg->rtl_freq[0] != '\0';
        case DSDCFG_INPUT_RTLTCP: return cfg->rtltcp_host[0] != '\0';
        case DSDCFG_INPUT_FILE: return cfg->file_path[0] != '\0';
        case DSDCFG_INPUT_TCP: return cfg->tcp_host[0] != '\0';
        case DSDCFG_INPUT_UDP: return cfg->udp_addr[0] != '\0';
        case DSDCFG_INPUT_IQTCP:
        case DSDCFG_INPUT_IQUDP: return format_iq_stream_input_spec(cfg, spec, sizeof spec, NULL, 0U) == 0;
        case DSDCFG_INPUT_IFAUDIO: return format_if_audio_input_spec(cfg, spec, sizeof spec, NULL, 0U) == 0;
        default: return 0;
    }
}

/* An rtl: or rtltcp: spec's sql field under rtl_sql_mode = auto or noise is auto+N or noise+N, which carries no
   level: rtl_sql, the level beneath the dynamic squelch, is applied here instead (as the shared tuning does for
   SoapySDR and Airspy), so a switch back to a level and a save find it. --squelch keeps the level it set. */
static void
apply_rtl_sql_level_beneath_auto(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (dsd_squelch_mode_is_dynamic(cfg->rtl_sql_mode) && !opts->rtl_squelch_cli_set) {
        opts->rtl_squelch_level = dsd_squelch_level_from_sql((double)cfg->rtl_sql);
    }
}

/* An RTL-SDR or rtl_tcp [input]'s rtl_bw_khz is an explicit DSP bandwidth request of its own (issue #701), not only a
   field of the spec it builds: an I/Q replay that --iq-replay puts in place of the input plans its rate chain to it. */
static void
apply_input_rtl_bw_request(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (cfg->rtl_bw_khz) {
        dsd_opts_set_rtl_dsp_bw(opts, dsd_analog_rtl_dsp_bw_or_default(cfg->rtl_bw_khz),
                                DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    }
}

static void
apply_input_source_rtl(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    apply_input_rtl_bw_request(cfg, opts);
    char spec[sizeof opts->audio_in_dev];
    if (format_rtl_input_spec(cfg, opts, spec, sizeof spec) == 0) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", spec);
        apply_rtl_sql_level_beneath_auto(cfg, opts);
    }
}

static void
apply_input_source_rtltcp(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    apply_input_rtl_bw_request(cfg, opts);
    char spec[sizeof opts->audio_in_dev];
    if (format_rtltcp_input_spec(cfg, opts, spec, sizeof spec) == 0) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", spec);
        apply_rtl_sql_level_beneath_auto(cfg, opts);
    }
}

static void apply_squelch_keys_from_config(const dsdneoUserConfig* cfg, dsd_opts* opts);

/* A raw I/Q stream [input] (issue #743): the spec it builds is the input, rtl_bw_khz the DSP bandwidth request its rate
   is planned to, and the squelch and monitor volume act on it as on any radio input. Gain, PPM, auto-PPM and rtl_freq
   belong to inputs DSD-neo tunes: they are not applied (the sending program tunes; iq_freq names its frequency).
   Fields that build no spec leave the input as it was, which --validate-config reports. */
static void
apply_input_source_iq_stream(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    char spec[sizeof opts->audio_in_dev];
    char why[DSD_IQ_NET_SPEC_TEXT_MAX + 128];
    if (format_iq_stream_input_spec(cfg, spec, sizeof spec, why, sizeof why) != 0) {
        LOG_WARN("Config: [input] source = \"%s\" builds no I/Q stream (%s); the input is left as it was\n",
                 cfg->input_source == DSDCFG_INPUT_IQUDP ? "iqudp" : "iqtcp", why);
        return;
    }
    apply_input_rtl_bw_request(cfg, opts);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", spec);
    opts->rtltcp_enabled = 0;
    apply_squelch_keys_from_config(cfg, opts);
    if (cfg->rtl_volume) {
        opts->rtl_volume_multiplier = dsd_opts_rtl_volume_multiplier_or_default(cfg->rtl_volume);
    }
}

/* A receiver's IF audio [input] (issue #947): as an I/Q stream's (apply_input_source_iq_stream()); if_freq names the
   receiver's frequency, and no tuner key applies (the receiver tunes). */
static void
apply_input_source_if_audio(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    char spec[sizeof opts->audio_in_dev];
    char why[DSD_IF_AUDIO_SPEC_TEXT_MAX + 128];
    /* The endpoint apart from the receive settings: an if_freq that builds no spec leaves the input as it was (the start
       refuses it unless -i names the input), and the bandwidth, squelch and volume still apply, as they would to the
       IF audio input a -i names in its place. */
    if (format_if_audio_input_spec(cfg, spec, sizeof spec, why, sizeof why) != 0) {
        LOG_WARN("Config: [input] source = \"ifaudio\" builds no IF audio input (%s); the input is left as it was\n",
                 why);
    } else {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", spec);
        opts->rtltcp_enabled = 0;
    }
    apply_input_rtl_bw_request(cfg, opts);
    apply_squelch_keys_from_config(cfg, opts);
    if (cfg->rtl_volume) {
        opts->rtl_volume_multiplier = dsd_opts_rtl_volume_multiplier_or_default(cfg->rtl_volume);
    }
}

static void
apply_input_source_soapy(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    format_soapy_input_spec(cfg, opts->audio_in_dev, sizeof opts->audio_in_dev);
    apply_shared_radio_tuning_from_config(cfg, opts);
    apply_soapy_tuning_from_config(cfg, opts);
}

static void
apply_input_source_file(const dsdneoUserConfig* cfg, dsd_opts* opts, int apply_file_input_rate_now) {
    if (!cfg->file_path[0]) {
        return;
    }
    int configured_rate = (cfg->file_sample_rate > 0) ? cfg->file_sample_rate : 48000;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", cfg->file_path);
    opts->staged_file_sample_rate = configured_rate;
    if (apply_file_input_rate_now) {
        dsd_opts_apply_input_sample_rate(opts, configured_rate);
    }
}

static void
apply_input_source_tcp(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (cfg->tcp_host[0]) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "tcp:%s:%d", cfg->tcp_host,
                     cfg->tcp_port ? cfg->tcp_port : 7355);
    }
}

static void
apply_input_source_udp(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (cfg->udp_addr[0]) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "udp:%s:%d", cfg->udp_addr,
                     cfg->udp_port ? cfg->udp_port : 7355);
    }
}

static void
apply_input_rtl_auto_ppm(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    /* Named only (issue #1072): a config without the key leaves the setting that runs. At the start an exported
       DSD_NEO_AUTO_PPM and --auto-ppm still win (dsd_apply_start_environment_to_opts()). */
    if (!cfg || !opts || !dsd_user_config_auto_ppm_is_set(cfg)
        || (cfg->input_source != DSDCFG_INPUT_RTL && cfg->input_source != DSDCFG_INPUT_RTLTCP)) {
        return;
    }
    opts->rtl_auto_ppm = cfg->rtl_auto_ppm ? 1 : 0;
}

/* A PCM source's squelch keys (issue #628), when the config names them: the noise squelch runs on audio input, and a
   level always did. An [input] that names no source sets the squelch of the input running the same way (issue #899):
   its keys are a squelch someone chose, whichever input it is. --squelch wins; a config without them leaves the
   session's squelch as it is. */
static void
apply_squelch_keys_from_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg->rtl_sql_is_set || opts->rtl_squelch_cli_set) {
        return;
    }
    opts->rtl_squelch_level = dsd_squelch_level_from_sql((double)cfg->rtl_sql);
    opts->rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    dsd_squelch_analog_default_note_written(opts);
    if (dsd_squelch_mode_is_dynamic(cfg->rtl_sql_mode)) {
        const dsd_squelch_setting setting =
            dsd_squelch_setting_dynamic(cfg->rtl_sql_mode, user_config_sql_margin_db(cfg));
        dsd_squelch_setting_store(opts, &setting);
    }
}

/* The sources whose squelch keys apply_squelch_keys_from_config() sets: the PCM ones, and an [input] that names none. */
static int
input_source_takes_squelch_keys(dsdneoUserInputSource source) {
    return source == DSDCFG_INPUT_PULSE || source == DSDCFG_INPUT_FILE || source == DSDCFG_INPUT_TCP
           || source == DSDCFG_INPUT_UDP || source == DSDCFG_INPUT_UNSET;
}

static void
apply_input_source_config(const dsdneoUserConfig* cfg, dsd_opts* opts, int apply_file_input_rate_now) {
    if (input_source_takes_squelch_keys(cfg->input_source)) {
        apply_squelch_keys_from_config(cfg, opts);
    }
    switch (cfg->input_source) {
        case DSDCFG_INPUT_PULSE: apply_input_source_pulse(cfg, opts); break;
        case DSDCFG_INPUT_RTL: apply_input_source_rtl(cfg, opts); break;
        case DSDCFG_INPUT_RTLTCP: apply_input_source_rtltcp(cfg, opts); break;
        case DSDCFG_INPUT_AIRSPY:
            opts->airspy = cfg->airspy;
            opts->airspy_config_error = cfg->airspy_invalid;
            DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", kAirspyInputSpec);
            opts->rtltcp_enabled = 0;
            apply_shared_radio_tuning_from_config(cfg, opts);
            opts->rtlsdr_ppm_error = 0; /* an Airspy takes no correction, named or the previous receiver's */
            break;
        case DSDCFG_INPUT_SOAPY: apply_input_source_soapy(cfg, opts); break;
        case DSDCFG_INPUT_FILE: apply_input_source_file(cfg, opts, apply_file_input_rate_now); break;
        case DSDCFG_INPUT_TCP: apply_input_source_tcp(cfg, opts); break;
        case DSDCFG_INPUT_UDP: apply_input_source_udp(cfg, opts); break;
        case DSDCFG_INPUT_IQTCP:
        case DSDCFG_INPUT_IQUDP: apply_input_source_iq_stream(cfg, opts); break;
        case DSDCFG_INPUT_IFAUDIO: apply_input_source_if_audio(cfg, opts); break;
        default: break;
    }
}

static void
apply_input_config(const dsdneoUserConfig* cfg, dsd_opts* opts, int apply_file_input_rate_now, int live) {
    if (!cfg || !opts || !cfg->has_input) {
        return;
    }

    opts->staged_file_sample_rate = 0;
    apply_input_source_config(cfg, opts, apply_file_input_rate_now);
    apply_input_rtl_auto_ppm(cfg, opts);
    /* Source-independent advisory threshold; clamp to the same [-200, 0] window
       the CLI, env, and runtime menu command enforce. */
    if (cfg->input_warn_db_is_set) {
        double warn_db = cfg->input_warn_db;
        if (warn_db < -200.0) {
            warn_db = -200.0;
        }
        if (warn_db > 0.0) {
            warn_db = 0.0;
        }
        opts->input_warn_db = warn_db;
    }
    /* The digital resample policy governs the whole rtl-family demod chain, including IQ replay, which can run under
       any configured input source: every [input] applies it. At the start one that names none runs auto; a live apply
       (@p live) keeps the running policy then (issue #1027), as a running stream does, which copies it only when it
       opens: a replay's retained [input] keeps it too (dsd_user_config_merge_retained_input()), so the save holds what
       runs. */
    if (!live || cfg->digital_resample[0] != '\0') {
        opts->digital_resample_mode = digital_resample_mode_from_name(
            memchr(cfg->digital_resample, '\0', sizeof cfg->digital_resample) != nullptr ? cfg->digital_resample : "");
    }
    /* The IF settings an IF audio [input] names (issue #947): no other source holds one. */
    if (cfg->input_source != DSDCFG_INPUT_IFAUDIO) {
        return;
    }
    if (cfg->if_hz_is_set) {
        opts->real_if.if_hz = cfg->if_settings.if_hz;
    }
    if (cfg->if_spectrum_is_set) {
        opts->real_if.inverted = cfg->if_settings.inverted;
    }
    if (cfg->if_channel_is_set) {
        opts->real_if.lane = cfg->if_settings.lane;
    }
}

static void
apply_output_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg || !opts || !cfg->has_output) {
        return;
    }
    switch (cfg->output_backend) {
        case DSDCFG_OUTPUT_PULSE:
            if (cfg->pulse_output[0]) {
                DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "pulse:%s", cfg->pulse_output);
            } else {
                DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "pulse");
            }
            break;
        case DSDCFG_OUTPUT_NULL: DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "null"); break;
        default: break;
    }
    if (cfg->frontend_kind_is_set) {
        opts->frontend_kind = cfg->frontend_kind;
    }
    if (cfg->terminal_mouse_wheel_is_set) {
        opts->frontend_terminal_display.mouse_wheel = cfg->terminal_mouse_wheel ? 1 : 0;
    }
}

/* @p stage_mode: the preset is staged for an apply that can still be put back (dsd_stage_user_config_to_opts()), whose
   caller commits it. */
static void
apply_mode_config(const dsdneoUserConfig* cfg, dsd_opts* opts, dsd_state* state, int stage_mode) {
    if (cfg->has_mode && stage_mode) {
        (void)dsd_stage_decode_mode_preset(cfg->decode_mode, DSD_DECODE_PRESET_PROFILE_CONFIG, opts, state);
    } else if (cfg->has_mode) {
        (void)dsd_apply_decode_mode_preset(cfg->decode_mode, DSD_DECODE_PRESET_PROFILE_CONFIG, opts, state);
    }
    if (cfg->has_dmr_mono && !(cfg->has_mode && cfg->decode_mode == DSDCFG_MODE_DMR_MONO)) {
        opts->dmr_mono = cfg->dmr_mono ? 1 : 0;
    }
    /* The parse rebuilds the table, so a runtime reload replaces the list instead of
       accumulating; entries the validator already warned about are simply left out. */
    if (cfg->dmr_lrrp_ports[0]) {
        (void)dsd_lrrp_port_list_parse(cfg->dmr_lrrp_ports, opts->lrrp_extra_ports, DSD_LRRP_EXTRA_PORT_MAX,
                                       &opts->lrrp_extra_port_count);
    }
    /* Same for the compressed-UDP port links: the map is rebuilt, not merged. */
    if (cfg->dmr_udp_comp_ports[0]) {
        (void)dsd_udp_comp_port_list_parse(cfg->dmr_udp_comp_ports, opts->dmr_udp_comp_ports);
    }
    /* Must follow dsd_apply_decode_mode_preset() above: decode_mode_apply_edacs_pv()
       zeroes both fields unconditionally, so applying these first would silently
       lose them. Unlike dmr_mono there is no preset that carries the variant
       itself - one edacs_pv preset covers all five CLI forms - so no guard. "none" puts back the -1 that the
       edacs_pv preset's standard addressing replaced: ProVoice alone (-fp). */
    if (cfg->has_edacs_variant) {
        const dsdneoUserEdacsAddressing addressing = config_edacs_addressing(cfg);
        state->ea_mode = (addressing == DSDCFG_EDACS_ADDRESSING_NONE)       ? -1
                         : (addressing == DSDCFG_EDACS_ADDRESSING_EXTENDED) ? 1
                                                                            : 0;
        state->esk_mask = cfg->edacs_esk ? (unsigned short)0xA0 : (unsigned short)0;
    }
}

static void
apply_demod_mode(dsd_opts* opts, dsd_state* state, int mod_c4fm, int mod_qpsk, int mod_gfsk, int mod_cli_lock,
                 int rf_mod) {
    if (!opts || !state) {
        return;
    }
    opts->mod_c4fm = mod_c4fm;
    opts->mod_qpsk = mod_qpsk;
    opts->mod_gfsk = mod_gfsk;
    opts->mod_p25p2_c4fm = 0;
    opts->mod_p25p2_profile_lock = 0;
    opts->mod_cli_lock = mod_cli_lock;
    state->rf_mod = rf_mod;
}

static void
apply_demod_config(const dsdneoUserConfig* cfg, dsd_opts* opts, dsd_state* state) {
    if (!cfg || !opts || !state || !cfg->has_demod) {
        return;
    }
    switch (cfg->demod_path) {
        case DSDCFG_DEMOD_AUTO: apply_demod_mode(opts, state, 1, 1, 1, 0, 0); break;
        case DSDCFG_DEMOD_C4FM: apply_demod_mode(opts, state, 1, 0, 0, 1, 0); break;
        case DSDCFG_DEMOD_GFSK: apply_demod_mode(opts, state, 0, 0, 1, 1, 2); break;
        case DSDCFG_DEMOD_QPSK: apply_demod_mode(opts, state, 0, 1, 0, 1, 1); break;
        default: break;
    }
}

static void
apply_trunking_path(char* dst, size_t dst_size, const char* src) {
    if (src[0]) {
        DSD_SNPRINTF(dst, dst_size, "%s", src);
        dst[dst_size - 1] = '\0';
    }
}

int
dsd_user_config_scanner_after(const dsdneoUserConfig* cfg, const dsd_opts* opts) {
    if (!cfg) {
        return 0;
    }
    if (!cfg->has_trunking) {
        return (opts && opts->scanner_mode == 1) ? 1 : 0;
    }
    return (cfg->trunk_scanner && !cfg->trunk_enabled) ? 1 : 0;
}

static void
apply_trunking_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg || !opts || !cfg->has_trunking) {
        return;
    }
    if (cfg->trunk_enabled) {
        opts->trunk_enable = 1;
    }
    apply_trunking_path(opts->chan_in_file, sizeof opts->chan_in_file, cfg->trunk_chan_csv);
    apply_trunking_path(opts->group_in_file, sizeof opts->group_in_file, cfg->trunk_group_csv);
    /* Path only: the engine imports the band plan at start, once the CLI has had its say. */
    apply_trunking_path(opts->p25_bandplan_in_file, sizeof opts->p25_bandplan_in_file, cfg->trunk_p25_bandplan_csv);
    apply_trunking_path(opts->src_in_file, sizeof opts->src_in_file, cfg->trunk_src_csv);
    opts->trunk_use_allow_list = cfg->trunk_use_allow_list ? 1 : 0;
    opts->trunk_tune_group_calls = cfg->trunk_tune_group_calls ? 1 : 0;
    opts->trunk_tune_private_calls = cfg->trunk_tune_private_calls ? 1 : 0;
    opts->trunk_tune_data_calls = cfg->trunk_tune_data_calls ? 1 : 0;
    opts->trunk_tune_enc_calls = cfg->trunk_tune_enc_calls ? 1 : 0;
    opts->persist_tg_lockouts = cfg->trunk_persist_tg_lockouts ? 1 : 0;
    /* Exactly one automatic tuner owner, the invariant ui_handle_trunk_set/
       ui_handle_scanner_toggle (src/app_control/actions/actions_trunk.c) and
       rr_apply_tuner_owner (src/app_control/app_command_queue.c) both enforce.
       A bare assignment here would leave trunking AND the scanner live together -
       the trunking SM following a control channel while
       no_carrier_step_scanner_mode_if_needed() retunes off it every hangtime -
       because the trunk_enabled branch above is deliberately one-way and never
       clears. trunk_enabled wins when a config asks for both, matching
       rr_apply_tuner_owner. */
    if (dsd_user_config_scanner_after(cfg, opts)) {
        opts->scanner_mode = 1;
        opts->trunk_enable = 0;
    } else {
        opts->scanner_mode = 0;
    }
    opts->p25_prefer_candidates = cfg->trunk_p25_prefer_candidates ? (uint8_t)1 : (uint8_t)0;
    opts->scan_voice_only = cfg->trunk_scan_voice_only ? 1 : 0;
    opts->scan_skip_silent = cfg->trunk_scan_skip_silent ? 1 : 0;
    opts->scan_skip_silent_ms = cfg->trunk_scan_skip_silent_ms;
    opts->scan_voice_qualify_ms = cfg->trunk_scan_voice_qualify_ms;
    opts->scan_voice_hold_ms = cfg->trunk_scan_voice_hold_ms;
    opts->scan_max_visit_ms = cfg->trunk_scan_max_visit_ms;
}

static void
apply_radioreference_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg || !opts || !cfg->has_radioreference) {
        return;
    }
    if (cfg->rr_username[0]) {
        DSD_SNPRINTF(opts->rr_username, sizeof opts->rr_username, "%s", cfg->rr_username);
        opts->rr_username[sizeof opts->rr_username - 1] = '\0';
    }
    if (cfg->rr_app_key[0]) {
        DSD_SNPRINTF(opts->rr_app_key, sizeof opts->rr_app_key, "%s", cfg->rr_app_key);
        opts->rr_app_key[sizeof opts->rr_app_key - 1] = '\0';
    }
}

/* Whether a config names list @p i's path: a key it read, or, built field by field (a test's), a path it fills in. */
static int
user_config_names_list_path(const dsdneoUserConfig* cfg, int i) {
    return (cfg->trunk_scan_lists_named & (1U << i)) != 0U || cfg->trunk_scan_lists[i].path[0] != '\0';
}

static int
user_config_names_lists_off(const dsdneoUserConfig* cfg) {
    int named = cfg->trunk_scan_lists_off_is_set != 0;
    for (int i = 0; i < DSD_TRUNK_SCAN_MAX_LISTS; i++) {
        named |= cfg->trunk_scan_lists[i].start_off != 0U;
    }
    return named;
}

int
dsd_user_config_names_trunk_scan_lists(const dsdneoUserConfig* cfg) {
    if (cfg == nullptr) {
        return 0;
    }
    int named = user_config_names_lists_off(cfg);
    for (int i = 0; i < DSD_TRUNK_SCAN_MAX_LISTS; i++) {
        named |= user_config_names_list_path(cfg, i);
    }
    return named;
}

void
dsd_user_config_compose_trunk_scan_lists(const dsdneoUserConfig* cfg, dsd_trunk_scan_list_spec* lists, int* count) {
    if (cfg == nullptr || lists == nullptr || count == nullptr) {
        return;
    }
    const int off_named = user_config_names_lists_off(cfg);
    int cleared = 0; /* an empty targets_csv_N clears list N and every later one, the base's included */
    for (int i = 0; i < DSD_TRUNK_SCAN_MAX_LISTS; i++) {
        if (i >= *count) {
            DSD_MEMSET(&lists[i], 0, sizeof lists[i]); /* what lies past the base's lists is none of its own */
        }
        if (cleared || user_config_names_list_path(cfg, i)) {
            DSD_SNPRINTF(lists[i].path, sizeof lists[i].path, "%s", cfg->trunk_scan_lists[i].path);
            cleared |= cfg->trunk_scan_lists[i].path[0] == '\0';
        }
        if (off_named) {
            lists[i].start_off = cfg->trunk_scan_lists[i].start_off != 0U ? 1U : 0U;
        } else if (cleared) {
            lists[i].start_off = 0U; /* a list the empty key removes goes with its off state, as in the loader */
        }
    }
    *count = dsd_trunk_scan_lists_span(lists);
}

static void
apply_trunk_scan_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg || !opts || !cfg->has_trunk_scan) {
        return;
    }
    opts->trunk_scan_enabled = cfg->trunk_scan_enabled ? 1 : 0;
    dsd_user_config_compose_trunk_scan_lists(cfg, opts->trunk_scan_lists, &opts->trunk_scan_list_count);
    opts->trunk_scan_idle_dwell_ms = cfg->trunk_scan_idle_dwell_ms;
    opts->trunk_scan_activity_hold_ms = cfg->trunk_scan_activity_hold_ms;
}

static void
apply_logging_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg || !opts || !cfg->has_logging) {
        return;
    }

    DSD_SNPRINTF(opts->event_out_file, sizeof opts->event_out_file, "%s", cfg->event_log);
    opts->event_out_file[sizeof opts->event_out_file - 1] = '\0';

    char frame_log_file_next[sizeof opts->frame_log_file];
    DSD_SNPRINTF(frame_log_file_next, sizeof frame_log_file_next, "%s", cfg->frame_log);
    frame_log_file_next[sizeof frame_log_file_next - 1] = '\0';
    if (strcmp(opts->frame_log_file, frame_log_file_next) != 0) {
        close_frame_log_handle(opts);
        opts->frame_log_open_error_reported = 0;
        opts->frame_log_write_error_reported = 0;
    }
    DSD_SNPRINTF(opts->frame_log_file, sizeof opts->frame_log_file, "%s", frame_log_file_next);
    opts->frame_log_file[sizeof opts->frame_log_file - 1] = '\0';

    char p25_sm_log_file_next[sizeof opts->p25_sm_log_file];
    DSD_SNPRINTF(p25_sm_log_file_next, sizeof p25_sm_log_file_next, "%s", cfg->p25_sm_log);
    p25_sm_log_file_next[sizeof p25_sm_log_file_next - 1] = '\0';
    if (strcmp(opts->p25_sm_log_file, p25_sm_log_file_next) != 0) {
        close_p25_sm_log_handle(opts);
        opts->p25_sm_log_open_error_reported = 0;
        opts->p25_sm_log_write_error_reported = 0;
    }
    DSD_SNPRINTF(opts->p25_sm_log_file, sizeof opts->p25_sm_log_file, "%s", p25_sm_log_file_next);
    opts->p25_sm_log_file[sizeof opts->p25_sm_log_file - 1] = '\0';
}

static void
apply_alerts_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg || !opts || !cfg->has_alerts) {
        return;
    }
    uint8_t events = dsd_call_alert_mask_events((uint8_t)cfg->call_alert_events);
    opts->call_alert = (cfg->call_alert_enabled && events != 0) ? 1 : 0;
    opts->call_alert_events = events;
}

static void
apply_recording_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg || !opts || !cfg->has_recording) {
        return;
    }

    if (cfg->per_call_wav_dir[0]) {
        DSD_SNPRINTF(opts->wav_out_dir, sizeof opts->wav_out_dir, "%s", cfg->per_call_wav_dir);
        opts->wav_out_dir[sizeof opts->wav_out_dir - 1] = '\0';
    }

    if (cfg->per_call_wav) {
        opts->dmr_stereo_wav = 1;
        opts->static_wav_file = 0;
    } else if (cfg->static_wav_path[0]) {
        opts->dmr_stereo_wav = 0;
        opts->static_wav_file = 1;
        DSD_SNPRINTF(opts->wav_out_file, sizeof opts->wav_out_file, "%s", cfg->static_wav_path);
        opts->wav_out_file[sizeof opts->wav_out_file - 1] = '\0';
    } else {
        opts->dmr_stereo_wav = 0;
        opts->static_wav_file = 0;
    }

    if (cfg->raw_wav_path[0]) {
        DSD_SNPRINTF(opts->wav_out_file_raw, sizeof opts->wav_out_file_raw, "%s", cfg->raw_wav_path);
        opts->wav_out_file_raw[sizeof opts->wav_out_file_raw - 1] = '\0';
    } else {
        opts->wav_out_file_raw[0] = '\0';
    }

    opts->rdio_mode = cfg->rdio_mode;
    opts->rdio_system_id = cfg->rdio_system_id;
    opts->rdio_upload_timeout_ms = cfg->rdio_upload_timeout_ms;
    opts->rdio_upload_retries = cfg->rdio_upload_retries;
    opts->rdio_api_delete_after_upload = cfg->rdio_api_delete_after_upload;
    opts->rdio_analog_system_id = cfg->rdio_analog_system_id;
    opts->rdio_analog_talkgroup = cfg->rdio_analog_talkgroup;
    opts->rdio_unknown_talkgroup = cfg->rdio_unknown_talkgroup;
    opts->rdio_system_by_frequency = cfg->rdio_system_by_frequency ? 1 : 0;
    opts->record_unknown_only = cfg->unknown_talkgroups_only ? 1 : 0;
    opts->analog_record_max_gap_ms = cfg->analog_max_gap_ms;
    opts->analog_record_preroll_ms = cfg->analog_preroll_ms;

    if (cfg->rdio_api_url[0]) {
        DSD_SNPRINTF(opts->rdio_api_url, sizeof opts->rdio_api_url, "%s", cfg->rdio_api_url);
        opts->rdio_api_url[sizeof opts->rdio_api_url - 1] = '\0';
    }
    if (cfg->rdio_api_key[0]) {
        DSD_SNPRINTF(opts->rdio_api_key, sizeof opts->rdio_api_key, "%s", cfg->rdio_api_key);
        opts->rdio_api_key[sizeof opts->rdio_api_key - 1] = '\0';
    }
}

static void
apply_dsp_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg || !opts || !cfg->has_dsp) {
        return;
    }
    /* The keys named, as for auto_ppm (apply_input_rtl_auto_ppm()). */
    if (dsd_user_config_iq_balance_is_set(cfg)) {
        opts->rtl_iq_balance = cfg->iq_balance ? 1 : 0;
    }
    if (dsd_user_config_iq_dc_block_is_set(cfg)) {
        opts->rtl_iq_dc_block = cfg->iq_dc_block ? 1 : 0;
    }
}

/* A section that is present sets every key it owns: a width left out is the default (0). The loader only stores
   in-range widths; anything else in a hand-built config is treated as the default rather than trusted. */
static void
apply_analog_config(const dsdneoUserConfig* cfg, dsd_opts* opts) {
    if (!cfg || !opts || !cfg->has_analog) {
        return;
    }
    const int nfm = cfg->analog_nfm_bandwidth_hz;
    opts->analog_nfm_bandwidth_hz = dsd_analog_width_in_range(DSD_ANALOG_DEMOD_FM, nfm) ? nfm : 0;
    const int am = cfg->analog_am_bandwidth_hz;
    opts->analog_am_bandwidth_hz = dsd_analog_width_in_range(DSD_ANALOG_DEMOD_AM, am) ? am : 0;
    /* A list policy with no usable list (refused, or none given) runs as off, as --validate-config warns it would. */
    opts->analog_tone_set = cfg->analog_tone_set;
    opts->analog_tone_filter = cfg->analog_tone_filter;
    if (dsd_tone_filter_mode_name(opts->analog_tone_filter) == NULL) {
        opts->analog_tone_filter = DSD_TONE_FILTER_OFF;
    }
    if (opts->analog_tone_filter != DSD_TONE_FILTER_OFF
        && (cfg->analog_tone_list_refused || dsd_tone_set_count(&opts->analog_tone_set) == 0)) {
        LOG_WARN("Config: tone_filter = %s has no usable tone_list; the tone filter stays off\n",
                 dsd_tone_filter_mode_name(opts->analog_tone_filter));
        opts->analog_tone_filter = DSD_TONE_FILTER_OFF;
    }
}

/* A config applied before the input opens (the pre-CLI and the immediate apply): its preset starts on its own timing
   (dsd_decode_mode_set_start_symbol_timing()), and nothing is scaled for the file rate, which the input's open does
   once, from the rate the timing is recorded at (issue #1027). */
static void
apply_startup_symbol_timing(const dsdneoUserConfig* cfg, const dsd_opts* opts, dsd_state* state) {
    if (cfg->has_mode) {
        (void)dsd_decode_mode_set_start_symbol_timing(cfg->decode_mode, opts, state);
    }
}

/* A live apply's file rate (the stage): the running session's timing follows the rate the config applies. */
static void
apply_file_input_symbol_timing(const dsdneoUserConfig* cfg, const dsd_opts* opts, dsd_state* state,
                               int old_effective_input_rate, int apply_file_input_rate_now) {
    if (!cfg || !opts || !state || !apply_file_input_rate_now || !cfg->has_input
        || cfg->input_source != DSDCFG_INPUT_FILE || cfg->file_path[0] == '\0') {
        return;
    }

    int effective_input_rate = dsd_opts_effective_input_rate(opts);
    /* A [mode] without a decode key ran no preset (DSDCFG_MODE_UNSET): the session's own timing is rescaled. */
    if (!cfg->has_mode || dsd_apply_decode_mode_symbol_timing(cfg->decode_mode, effective_input_rate, state) != 0) {
        dsd_state_rescale_symbol_timing(state, old_effective_input_rate, effective_input_rate);
    }
}

static void
dsd_apply_user_config_to_opts_impl(const dsdneoUserConfig* cfg, dsd_opts* opts, dsd_state* state,
                                   int apply_file_input_rate_now, int stage_mode) {
    if (!cfg || !opts || !state) {
        return;
    }

    /* A config's squelch keys are a squelch someone chose: the analog default stays out for the session (issue
       #899). */
    if (cfg->has_input && cfg->rtl_sql_is_set) {
        dsd_squelch_analog_default_end(opts);
    }
    const int old_effective_input_rate = dsd_opts_effective_input_rate(opts);
    apply_input_config(cfg, opts, apply_file_input_rate_now, stage_mode); /* stage_mode: the live apply's */
    apply_output_config(cfg, opts);
    apply_mode_config(cfg, opts, state, stage_mode);
    apply_demod_config(cfg, opts, state);
    apply_trunking_config(cfg, opts);
    apply_radioreference_config(cfg, opts);
    apply_trunk_scan_config(cfg, opts);
    apply_logging_config(cfg, opts);
    apply_alerts_config(cfg, opts);
    apply_recording_config(cfg, opts);
    apply_dsp_config(cfg, opts);
    apply_analog_config(cfg, opts);
    if (cfg->has_receive && !cfg->receive_refused) {
        (void)dsd_scan_mode_set_configured_receive(opts, state, &cfg->receive);
    }
    if (stage_mode) {
        apply_file_input_symbol_timing(cfg, opts, state, old_effective_input_rate, apply_file_input_rate_now);
    } else {
        apply_startup_symbol_timing(cfg, opts, state);
    }
}

void
dsd_apply_user_config_to_opts(const dsdneoUserConfig* cfg, dsd_opts* opts, dsd_state* state) {
    dsd_apply_user_config_to_opts_impl(cfg, opts, state, 1, 0);
}

void
dsd_stage_user_config_to_opts(const dsdneoUserConfig* cfg, dsd_opts* opts, dsd_state* state) {
    dsd_apply_user_config_to_opts_impl(cfg, opts, state, 1, 1);
}

void
dsd_apply_user_config_to_opts_pre_cli(const dsdneoUserConfig* cfg, dsd_opts* opts, dsd_state* state) {
    dsd_apply_user_config_to_opts_impl(cfg, opts, state, 0, 0);
}

void
dsd_finalize_user_config_file_input_after_cli(const dsdneoUserConfig* cfg, dsd_opts* opts, const dsd_state* state) {
    if (!cfg || !opts || !state) {
        return;
    }
    if (!cfg->has_input || cfg->input_source != DSDCFG_INPUT_FILE || cfg->file_path[0] == '\0') {
        return;
    }
    if (strcmp(opts->audio_in_dev, cfg->file_path) != 0) {
        return;
    }

    /* The rate only: the symbol timing is converted once, when the file opens, from the rate it is recorded at
       (issue #1027). */
    int configured_rate = (cfg->file_sample_rate > 0) ? cfg->file_sample_rate : 48000;
    opts->staged_file_sample_rate = configured_rate;
    if (opts->wav_sample_rate != configured_rate) {
        dsd_opts_apply_input_sample_rate(opts, configured_rate);
    }
}

/* A bare "tcp" connects to the session's TCP endpoint, localhost:7355 unless something moved it, so it saves as that
   tcp source rather than as a file named "tcp" (issue #743). */
static void
snapshot_tcp_input_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    cfg->input_source = DSDCFG_INPUT_TCP;
    if (strcmp(opts->audio_in_dev, "tcp") == 0) {
        snapshot_copy_whole(cfg, DSD_USER_CONFIG_UNHOLDABLE_TCP_HOST, cfg->tcp_host, sizeof cfg->tcp_host,
                            opts->tcp_hostname[0] ? opts->tcp_hostname : "localhost");
        cfg->tcp_port = opts->tcp_portno > 0 ? opts->tcp_portno : 7355;
    } else {
        snapshot_parse_host_port_spec(opts->audio_in_dev, opts->tcp_hostname, opts->tcp_portno, cfg,
                                      DSD_USER_CONFIG_UNHOLDABLE_TCP_HOST, cfg->tcp_host, sizeof cfg->tcp_host,
                                      &cfg->tcp_port);
    }
    snapshot_pcm_squelch_values(opts, state, cfg);
}

/* A bare "udp" binds the session's UDP address, 127.0.0.1:7355 unless something moved it: saved as that udp source. */
static void
snapshot_udp_input_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    cfg->input_source = DSDCFG_INPUT_UDP;
    if (strcmp(opts->audio_in_dev, "udp") == 0) {
        snapshot_copy_whole(cfg, DSD_USER_CONFIG_UNHOLDABLE_UDP_ADDR, cfg->udp_addr, sizeof cfg->udp_addr,
                            opts->udp_in_bindaddr[0] ? opts->udp_in_bindaddr : "127.0.0.1");
        cfg->udp_port = opts->udp_in_portno > 0 ? opts->udp_in_portno : 7355;
    } else {
        snapshot_parse_host_port_spec(opts->audio_in_dev, snapshot_udp_bind_default(opts), opts->udp_in_portno, cfg,
                                      DSD_USER_CONFIG_UNHOLDABLE_UDP_ADDR, cfg->udp_addr, sizeof cfg->udp_addr,
                                      &cfg->udp_port);
    }
    snapshot_pcm_squelch_values(opts, state, cfg);
}

/* A raw I/Q stream (issue #743) saves as its own source, its spec's fields in the canonical text, with the keys that
   act on it: the DSP bandwidth, the squelch, the monitor volume and the digital resample policy. No gain, PPM, auto-PPM
   or rtl_freq: the sending program tunes, and the session's values of those belong to the inputs DSD-neo tunes. A spec
   that does not read saves no [input]. */
static void
snapshot_iq_stream_input_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    dsd_iq_net_spec spec;
    if (dsd_iq_net_spec_parse(opts->audio_in_dev, &spec, NULL, 0U) != 0) {
        cfg->has_input = 0;
        return;
    }
    cfg->input_source = spec.kind == DSD_IQ_NET_KIND_UDP ? DSDCFG_INPUT_IQUDP : DSDCFG_INPUT_IQTCP;
    DSD_SNPRINTF(cfg->iq_host, sizeof cfg->iq_host, "%s", spec.host);
    cfg->iq_port = spec.port;
    DSD_SNPRINTF(cfg->iq_rate, sizeof cfg->iq_rate, "%u", spec.rate_hz);
    DSD_SNPRINTF(cfg->iq_format, sizeof cfg->iq_format, "%s", dsd_iq_net_format_name(spec.format));
    if (spec.freq_hz != 0U) {
        DSD_SNPRINTF(cfg->iq_freq, sizeof cfg->iq_freq, "%u", spec.freq_hz);
    }
    cfg->rtl_bw_khz = opts->rtl_dsp_bw_khz;
    snapshot_squelch_values(opts, state, cfg);
    cfg->rtl_sql_is_set = 1;
    cfg->rtl_volume = opts->rtl_volume_multiplier;
}

/* A receiver's IF audio input (issue #947) saves as its own source: the device and the receiver's frequency from its
   spec, with the keys that act on it, as an I/Q stream does (snapshot_iq_stream_input_config()). The IF settings save
   with every input (snapshot_input_config()). A spec that does not read saves no [input]. */
static void
snapshot_if_audio_input_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    dsd_if_audio_spec spec;
    if (dsd_if_audio_spec_parse(opts->audio_in_dev, &spec, NULL, 0U) != 0) {
        cfg->has_input = 0;
        return;
    }
    cfg->input_source = DSDCFG_INPUT_IFAUDIO;
    DSD_SNPRINTF(cfg->if_device, sizeof cfg->if_device, "%s", spec.device);
    cfg->if_device_is_set = 1;
    if (spec.freq_hz != 0U) {
        DSD_SNPRINTF(cfg->if_freq, sizeof cfg->if_freq, "%u", spec.freq_hz);
    }
    cfg->if_freq_is_set = 1;
    cfg->rtl_bw_khz = opts->rtl_dsp_bw_khz;
    snapshot_squelch_values(opts, state, cfg);
    cfg->rtl_sql_is_set = 1;
    cfg->rtl_volume = opts->rtl_volume_multiplier;
}

/* An RTL-SDR, rtl_tcp, SoapySDR, raw I/Q stream or IF audio input saved as its source; 0 when @p opts runs none. */
static int
snapshot_radio_spec_input_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    /* A bare "rtl" or "rtltcp" too: the RTL-SDR row names its device "rtl" when no radio ran (issue #634). */
    if (dsd_opts_audio_in_dev_is_rtl_spec(opts->audio_in_dev)) {
        cfg->input_source = DSDCFG_INPUT_RTL;
        snapshot_parse_rtl_device_spec(opts, cfg);
        snapshot_apply_live_rtl_values(opts, state, cfg);
    } else if (dsd_opts_audio_in_dev_is_rtltcp_spec(opts->audio_in_dev)) {
        cfg->input_source = DSDCFG_INPUT_RTLTCP;
        snapshot_parse_rtltcp_device_spec(opts, cfg);
        snapshot_apply_live_rtl_values(opts, state, cfg);
    } else if ((strcmp(opts->audio_in_dev, "soapy") == 0) || (strncmp(opts->audio_in_dev, "soapy:", 6) == 0)) {
        cfg->input_source = DSDCFG_INPUT_SOAPY;
        snapshot_parse_soapy_device_spec(opts->audio_in_dev, cfg);
        snapshot_apply_live_rtl_values(opts, state, cfg);
        snapshot_apply_live_soapy_values(opts, cfg);
    } else if (dsd_opts_audio_in_dev_is_iq_stream_spec(opts->audio_in_dev)) {
        snapshot_iq_stream_input_config(opts, state, cfg);
    } else if (dsd_opts_audio_in_dev_is_if_audio_spec(opts->audio_in_dev)) {
        snapshot_if_audio_input_config(opts, state, cfg);
    } else {
        return 0;
    }
    return 1;
}

/* A TCP, UDP, Pulse or file input saved as its source. */
static void
snapshot_pcm_input_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    if (dsd_opts_audio_in_dev_is_tcp_spec(opts->audio_in_dev)) {
        snapshot_tcp_input_config(opts, state, cfg);
    } else if (dsd_opts_audio_in_dev_is_udp_spec(opts->audio_in_dev)) {
        snapshot_udp_input_config(opts, state, cfg);
    } else if (dsd_opts_audio_in_dev_is_pulse_spec(opts->audio_in_dev)) {
        /* `pulse` or `pulse:<dev>`, as startup reads it: a file named `pulse.wav` is a file. */
        cfg->input_source = DSDCFG_INPUT_PULSE;
        const char* dev = NULL;
        if (opts->audio_in_dev[5] == ':') {
            dev = opts->audio_in_dev + 6;
        }
        /* Whole: every way a name reaches the input holds it to DSD_AUDIO_DEVICE_NAME_MAX, so one that does not fit
           was never opened, and is not saved cut to another name. */
        if (dev && *dev && strlen(dev) < sizeof cfg->pulse_input) {
            DSD_SNPRINTF(cfg->pulse_input, sizeof cfg->pulse_input, "%s", dev);
        }
        snapshot_pcm_squelch_values(opts, state, cfg);
    } else {
        cfg->input_source = DSDCFG_INPUT_FILE;
        /* Whole: -i takes a longer path than file_path holds (issue #1027 B22). */
        snapshot_copy_whole(cfg, DSD_USER_CONFIG_UNHOLDABLE_FILE_PATH, cfg->file_path, sizeof cfg->file_path,
                            opts->audio_in_dev);
        /* The rate the next headerless file opens at: a staged file rate, else the configured raw rate. A running
           file's own rate (a WAV header's, a .rrc file's 48 kHz) holds for that file only, and the raw rate it replaced
           (wav_header_replaced_rate) is the configured one. */
        const int header_replaced = opts->audio_in_type == AUDIO_IN_WAV && opts->staged_file_sample_rate <= 0
                                    && opts->wav_header_replaced_rate > 0;
        cfg->file_sample_rate =
            header_replaced ? opts->wav_header_replaced_rate : dsd_opts_requested_file_sample_rate(opts);
        snapshot_pcm_squelch_values(opts, state, cfg);
    }
}

static void
snapshot_other_input_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    cfg->has_input = 1;
    if (!snapshot_radio_spec_input_config(opts, state, cfg)) {
        snapshot_pcm_input_config(opts, state, cfg);
    }
    if (cfg->input_source == DSDCFG_INPUT_RTL || cfg->input_source == DSDCFG_INPUT_RTLTCP) {
        cfg->rtl_auto_ppm = opts->rtl_auto_ppm ? 1 : 0;
        cfg->rtl_auto_ppm_is_set = 1;
    }
}

static void
snapshot_input_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    /* An I/Q replay has no INI form: its session saves the [input] of the config it loaded as it was loaded, with none
       of the replay's own centre or gain, or no [input] at all when it loaded none (issue #743). Written as a file
       input, it broke the config: the next start refuses a direct iqreplay: input. A receiver's IF audio input saves as
       its own source (issue #947). */
    if (dsd_opts_input_saves_loaded_input(opts)) {
        (void)dsd_user_config_retained_input(state, cfg);
        return;
    }
    if (dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)) {
        cfg->has_input = 1;
        cfg->input_source = DSDCFG_INPUT_AIRSPY;
        cfg->airspy = opts->airspy;
        /* A configured serial the loader refused refuses the session's Airspy input too: it saves refused. */
        cfg->airspy_invalid = opts->airspy_config_error ? 1 : 0;
        snapshot_apply_live_rtl_values(opts, state, cfg);
        cfg->rtl_ppm = 0; /* no correction to save, as no auto_ppm */
        cfg->rtl_ppm_is_set = 0;
    } else {
        snapshot_other_input_config(opts, state, cfg);
    }
    if (cfg->has_input) {
        snapshot_digital_resample(opts, cfg);
    }

    /* LOW advisories exist for every input source, so the threshold snapshots unconditionally. */
    cfg->input_warn_db = opts->input_warn_db;
    cfg->input_warn_db_is_set = 1;
    /* The IF settings an IF audio input runs (issue #947); no other source saves one. */
    if (cfg->has_input && cfg->input_source == DSDCFG_INPUT_IFAUDIO) {
        cfg->if_settings = opts->real_if;
        if (opts->real_if.if_hz == 0U) {
            /* Options never given an IF (zeroed, not initialized): no centre to save. */
            cfg->if_settings.if_hz = DSD_REAL_IF_SETTINGS_DEFAULT_HZ;
        }
        cfg->if_hz_is_set = opts->real_if.if_hz != 0U;
        cfg->if_spectrum_is_set = 1;
        cfg->if_channel_is_set = 1;
    }
}

static void
snapshot_output_config(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    cfg->has_output = 1;
    /* Read the one way -o is checked and the engine opens it (issue #1037); udp, m17udp and stdout have no INI form. */
    dsd_output_backend backend = DSD_OUTPUT_BACKEND_NONE;
    (void)dsd_output_spec_classify(opts->audio_out_dev, &backend);
    if (backend == DSD_OUTPUT_BACKEND_PULSE) {
        cfg->output_backend = DSDCFG_OUTPUT_PULSE;
        const char* dev = NULL;
        if (opts->audio_out_dev[5] == ':') {
            dev = opts->audio_out_dev + 6;
        }
        /* As the input's. */
        if (dev && *dev && strlen(dev) < sizeof cfg->pulse_output) {
            DSD_SNPRINTF(cfg->pulse_output, sizeof cfg->pulse_output, "%s", dev);
        }
    } else if (backend == DSD_OUTPUT_BACKEND_NULL) {
        cfg->output_backend = DSDCFG_OUTPUT_NULL;
    } else {
        cfg->output_backend = DSDCFG_OUTPUT_UNSET;
    }
    cfg->frontend_kind = opts->frontend_kind;
    cfg->frontend_kind_is_set = 1;
    cfg->terminal_mouse_wheel = opts->frontend_terminal_display.mouse_wheel ? 1 : 0;
    cfg->terminal_mouse_wheel_is_set = 1;
}

static void
snapshot_mode_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    cfg->has_mode = 1;
    /* Exact, not the AUTO-falling-back spelling: a decoder set no preset reproduces must render
       no `decode` key at all. Saving it as "auto" would reload as every decoder enabled, so such a
       set would come back wider than it was saved. A session that never chose a mode runs the
       default set, Auto, and saves as `auto`. */
    cfg->decode_mode = dsd_scan_mode_configured_preset_exact(opts, state);
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    cfg->has_dmr_mono = 1;
    cfg->dmr_mono = (configured ? configured->dmr_mono : opts->dmr_mono) ? 1 : 0;
    cfg->dmr_lrrp_ports[0] = '\0';
    for (int i = 0; i < opts->lrrp_extra_port_count && i < DSD_LRRP_EXTRA_PORT_MAX; i++) {
        size_t used = strlen(cfg->dmr_lrrp_ports);
        DSD_SNPRINTF(cfg->dmr_lrrp_ports + used, sizeof cfg->dmr_lrrp_ports - used, "%s%u", used ? "," : "",
                     (unsigned)opts->lrrp_extra_ports[i]);
    }
    dsd_udp_comp_port_list_format(opts->dmr_udp_comp_ports, cfg->dmr_udp_comp_ports, sizeof cfg->dmr_udp_comp_ports);
    /* The only snapshotter that reads dsd_state. NOT unconditional, unlike
       dmr_mono: ea_mode is TRI-state - dsd_init.c seeds it at -1 ("no EDACS
       addressing mode chosen yet"), which edacs-fme.c, provoice.c, dsd_events.c
       and the ncurses EDACS rows all distinguish from 0 (standard). Writing -1
       through a truthiness test would save it as "extended addressing" and there
       is no way back: the in-session toggle only ever produces 0 or 1. Omitting
       the keys until the answer exists is what keeps -1 reachable, and
       apply_mode_config() leaves ea_mode alone when they are absent.
       The one exception is a session saved as decode = "edacs_pv" with no
       addressing mode (ProVoice alone, -fp): that preset selects standard
       addressing, so -1 is written as edacs_addressing = "none" to survive it.
       esk_mask can only be non-zero once one of -fh/-fH/-fe/-fE has run, so it is
       never stranded by the same gate. */
    cfg->has_edacs_variant = (state->ea_mode >= 0 || cfg->decode_mode == DSDCFG_MODE_EDACS_PV) ? 1 : 0;
    cfg->edacs_ea = (state->ea_mode > 0) ? 1 : 0;
    cfg->edacs_addressing = (state->ea_mode > 0)    ? DSDCFG_EDACS_ADDRESSING_EXTENDED
                            : (state->ea_mode == 0) ? DSDCFG_EDACS_ADDRESSING_STANDARD
                                                    : DSDCFG_EDACS_ADDRESSING_NONE;
    cfg->edacs_esk = (state->esk_mask != 0) ? 1 : 0;
}

static void
snapshot_demod_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    if (!(configured ? configured->mod_cli_lock : opts->mod_cli_lock)) {
        return;
    }
    cfg->has_demod = 1;
    if (configured ? configured->mod_gfsk : opts->mod_gfsk) {
        cfg->demod_path = DSDCFG_DEMOD_GFSK;
    } else if (configured ? configured->mod_qpsk : opts->mod_qpsk) {
        cfg->demod_path = DSDCFG_DEMOD_QPSK;
    } else if (configured ? configured->mod_c4fm : opts->mod_c4fm) {
        cfg->demod_path = DSDCFG_DEMOD_C4FM;
    } else {
        cfg->demod_path = DSDCFG_DEMOD_AUTO;
    }
}

/* Under --trunk-scan each target's type sets the live flag while it is parked; the save writes the setting the session
   runs outside the scan, which the coordinator publishes (issue #671). */
static int
snapshot_trunk_enabled(const dsd_opts* opts, const dsd_state* state) {
    const bool trunk_scan_running =
        state != nullptr && opts->trunk_scan_enabled == 1 && state->trunk_scan_target_count > 0U;
    const int trunk_enable = trunk_scan_running ? state->trunk_scan_configured_trunk_enable : opts->trunk_enable;
    return (trunk_enable != 0) ? 1 : 0;
}

/* A -Y scan the operator paused is still the session's scan: the next launch runs it (issue #671). A stopped one saves
   off. */
static int
snapshot_trunk_scanner(const dsd_opts* opts, const dsd_state* state) {
    return (opts->scanner_mode != 0 || (state != nullptr && state->lcn_scan_paused != 0U)) ? 1 : 0;
}

static void
snapshot_trunking_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    cfg->has_trunking = 1;
    cfg->trunk_enabled = snapshot_trunk_enabled(opts, state);
    DSD_SNPRINTF(cfg->trunk_chan_csv, sizeof cfg->trunk_chan_csv, "%s", opts->chan_in_file);
    cfg->trunk_chan_csv[sizeof cfg->trunk_chan_csv - 1] = '\0';
    DSD_SNPRINTF(cfg->trunk_group_csv, sizeof cfg->trunk_group_csv, "%s",
                 configured ? configured->group_in_file : opts->group_in_file);
    cfg->trunk_group_csv[sizeof cfg->trunk_group_csv - 1] = '\0';
    DSD_SNPRINTF(cfg->trunk_p25_bandplan_csv, sizeof cfg->trunk_p25_bandplan_csv, "%s", opts->p25_bandplan_in_file);
    cfg->trunk_p25_bandplan_csv[sizeof cfg->trunk_p25_bandplan_csv - 1] = '\0';
    DSD_SNPRINTF(cfg->trunk_src_csv, sizeof cfg->trunk_src_csv, "%s", opts->src_in_file);
    cfg->trunk_src_csv[sizeof cfg->trunk_src_csv - 1] = '\0';
    cfg->trunk_persist_tg_lockouts = opts->persist_tg_lockouts != 0;
    cfg->trunk_use_allow_list = opts->trunk_use_allow_list ? 1 : 0;
    cfg->trunk_tune_group_calls = opts->trunk_tune_group_calls ? 1 : 0;
    cfg->trunk_tune_private_calls = opts->trunk_tune_private_calls ? 1 : 0;
    cfg->trunk_tune_data_calls = (configured ? configured->trunk_tune_data_calls : opts->trunk_tune_data_calls) != 0;
    cfg->trunk_tune_enc_calls = (configured ? configured->trunk_tune_enc_calls : opts->trunk_tune_enc_calls) != 0;
    cfg->trunk_scanner = snapshot_trunk_scanner(opts, state);
    cfg->trunk_p25_prefer_candidates =
        (configured ? configured->p25_prefer_candidates : opts->p25_prefer_candidates) != 0;
    cfg->trunk_scan_voice_only = (configured ? configured->scan_voice_only : opts->scan_voice_only) ? 1 : 0;
    cfg->trunk_scan_skip_silent = opts->scan_skip_silent ? 1 : 0; /* session-wide: never captured per row */
    cfg->trunk_scan_skip_silent_ms = opts->scan_skip_silent_ms;   /* session-wide, as above */
    cfg->trunk_scan_voice_qualify_ms = configured ? configured->scan_voice_qualify_ms : opts->scan_voice_qualify_ms;
    cfg->trunk_scan_voice_hold_ms = configured ? configured->scan_voice_hold_ms : opts->scan_voice_hold_ms;
    cfg->trunk_scan_max_visit_ms = configured ? configured->scan_max_visit_ms : opts->scan_max_visit_ms;
}

static void
snapshot_radioreference_config(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    cfg->has_radioreference = (opts->rr_username[0] || opts->rr_app_key[0]) ? 1 : 0;
    DSD_SNPRINTF(cfg->rr_username, sizeof cfg->rr_username, "%s", opts->rr_username);
    cfg->rr_username[sizeof cfg->rr_username - 1] = '\0';
    DSD_SNPRINTF(cfg->rr_app_key, sizeof cfg->rr_app_key, "%s", opts->rr_app_key);
    cfg->rr_app_key[sizeof cfg->rr_app_key - 1] = '\0';
}

/* A snapshot names every list key, as a save writes them all. */
static void
snapshot_trunk_scan_lists(const dsd_trunk_scan_list_spec* lists, int count, dsdneoUserConfig* cfg) {
    DSD_MEMSET(cfg->trunk_scan_lists, 0, sizeof cfg->trunk_scan_lists);
    for (int i = 0; i < count && i < DSD_TRUNK_SCAN_MAX_LISTS; i++) {
        cfg->trunk_scan_lists[i] = lists[i];
    }
    cfg->trunk_scan_list_count = dsd_trunk_scan_lists_span(cfg->trunk_scan_lists);
    cfg->trunk_scan_lists_named = (1U << DSD_TRUNK_SCAN_MAX_LISTS) - 1U;
    cfg->trunk_scan_lists_off_is_set = 1;
}

static void
snapshot_trunk_scan_config(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    cfg->has_trunk_scan = 1;
    cfg->trunk_scan_enabled = opts->trunk_scan_enabled ? 1 : 0;
    /* The configured lists and start states, never a list switched on or off in the session (issue #697). */
    snapshot_trunk_scan_lists(opts->trunk_scan_lists, opts->trunk_scan_list_count, cfg);
    cfg->trunk_scan_idle_dwell_ms = opts->trunk_scan_idle_dwell_ms;
    cfg->trunk_scan_activity_hold_ms = opts->trunk_scan_activity_hold_ms;
}

static void
snapshot_logging_config(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    cfg->has_logging = 1;
    DSD_SNPRINTF(cfg->event_log, sizeof cfg->event_log, "%s", opts->event_out_file);
    cfg->event_log[sizeof cfg->event_log - 1] = '\0';
    DSD_SNPRINTF(cfg->frame_log, sizeof cfg->frame_log, "%s", opts->frame_log_file);
    cfg->frame_log[sizeof cfg->frame_log - 1] = '\0';
    DSD_SNPRINTF(cfg->p25_sm_log, sizeof cfg->p25_sm_log, "%s", opts->p25_sm_log_file);
    cfg->p25_sm_log[sizeof cfg->p25_sm_log - 1] = '\0';
}

static void
snapshot_alerts_config(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    cfg->has_alerts = 1;
    cfg->call_alert_enabled = opts->call_alert ? 1 : 0;
    cfg->call_alert_events = opts->call_alert ? dsd_call_alert_normalize_events(opts->call_alert_events)
                                              : dsd_call_alert_mask_events(opts->call_alert_events);
}

static void
snapshot_recording_config(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    cfg->has_recording = 1;
    cfg->per_call_wav = opts->dmr_stereo_wav ? 1 : 0;
    DSD_SNPRINTF(cfg->per_call_wav_dir, sizeof cfg->per_call_wav_dir, "%s", opts->wav_out_dir);
    cfg->per_call_wav_dir[sizeof cfg->per_call_wav_dir - 1] = '\0';
    if (opts->static_wav_file && opts->wav_out_file[0] != '\0') {
        DSD_SNPRINTF(cfg->static_wav_path, sizeof cfg->static_wav_path, "%s", opts->wav_out_file);
        cfg->static_wav_path[sizeof cfg->static_wav_path - 1] = '\0';
    } else {
        cfg->static_wav_path[0] = '\0';
    }
    DSD_SNPRINTF(cfg->raw_wav_path, sizeof cfg->raw_wav_path, "%s", opts->wav_out_file_raw);
    cfg->raw_wav_path[sizeof cfg->raw_wav_path - 1] = '\0';
    cfg->rdio_mode = opts->rdio_mode;
    cfg->rdio_system_id = opts->rdio_system_id;
    DSD_SNPRINTF(cfg->rdio_api_url, sizeof cfg->rdio_api_url, "%s", opts->rdio_api_url);
    cfg->rdio_api_url[sizeof cfg->rdio_api_url - 1] = '\0';
    DSD_SNPRINTF(cfg->rdio_api_key, sizeof cfg->rdio_api_key, "%s", opts->rdio_api_key);
    cfg->rdio_api_key[sizeof cfg->rdio_api_key - 1] = '\0';
    cfg->rdio_upload_timeout_ms = opts->rdio_upload_timeout_ms;
    cfg->rdio_upload_retries = opts->rdio_upload_retries;
    cfg->rdio_api_delete_after_upload = opts->rdio_api_delete_after_upload ? 1 : 0;
    cfg->rdio_analog_system_id = opts->rdio_analog_system_id;
    cfg->rdio_analog_talkgroup = opts->rdio_analog_talkgroup;
    cfg->rdio_unknown_talkgroup = opts->rdio_unknown_talkgroup;
    cfg->rdio_system_by_frequency = opts->rdio_system_by_frequency ? 1 : 0;
    cfg->unknown_talkgroups_only = opts->record_unknown_only ? 1 : 0;
    cfg->analog_max_gap_ms = opts->analog_record_max_gap_ms;
    cfg->analog_preroll_ms = opts->analog_record_preroll_ms;
}

static void
snapshot_dsp_config(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    cfg->has_dsp = 1;
    cfg->iq_balance = opts->rtl_iq_balance ? 1 : 0;
    cfg->iq_balance_is_set = 1;
    cfg->iq_dc_block = opts->rtl_iq_dc_block ? 1 : 0;
    cfg->iq_dc_block_is_set = 1;
}

/* The configured widths, 0 when the default is in force. A scan row's own width (issue #526), an nfm row's
   --nfm-bandwidth-hz or an am row's --am-bandwidth-hz, runs over the width of its kind in dsd_opts while the row is on
   air, so each comes from the configured view, as the decode mode does.
   The section is always part of a snapshot, as every other section is, so a saved default is a setting that loads
   back. */
static void
snapshot_analog_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    cfg->analog_nfm_bandwidth_hz = dsd_scan_mode_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_FM);
    cfg->analog_am_bandwidth_hz = dsd_scan_mode_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_AM);
    /* So does the tone policy (issue #527): an nfm row's own runs over dsd_opts while the row is on air. */
    dsd_scan_mode_configured_tone_policy(opts, state, &cfg->analog_tone_filter, &cfg->analog_tone_set);
    cfg->analog_tone_list_refused = 0;
    cfg->has_analog = 1;
    cfg->has_receive = 1;
    cfg->receive_refused = 0;
    dsd_scan_mode_configured_receive(opts, state, &cfg->receive);
}

/* What a config apply left for the next start (dsd_opts_next_start, issue #671): the session runs the values above,
   but a save writes these, so the restart the apply asked for runs them. */
static void
snapshot_next_start_config(const dsd_opts* opts, dsdneoUserConfig* cfg) {
    const dsd_opts_next_start* next = &opts->next_start;
    if ((next->pending & DSD_NEXT_START_FRONTEND) != 0U) {
        cfg->frontend_kind = next->frontend_kind;
        cfg->frontend_kind_is_set = 1;
    }
    if ((next->pending & DSD_NEXT_START_TRUNK_SCAN) != 0U) {
        cfg->trunk_scan_enabled = (next->trunk_scan_enabled != 0) ? 1 : 0;
    }
    if ((next->pending & DSD_NEXT_START_TRUNK_SCAN_TARGETS) != 0U) {
        snapshot_trunk_scan_lists(next->trunk_scan_lists, next->trunk_scan_list_count, cfg);
    }
    if ((next->pending & DSD_NEXT_START_TRUNK_SCAN_IDLE_DWELL) != 0U) {
        cfg->trunk_scan_idle_dwell_ms = next->trunk_scan_idle_dwell_ms;
    }
    if ((next->pending & DSD_NEXT_START_TRUNK_SCAN_ACTIVITY_HOLD) != 0U) {
        cfg->trunk_scan_activity_hold_ms = next->trunk_scan_activity_hold_ms;
    }
    if ((next->pending & DSD_NEXT_START_CHANNEL_MAP) != 0U) {
        DSD_SNPRINTF(cfg->trunk_chan_csv, sizeof cfg->trunk_chan_csv, "%s", next->chan_in_file);
    }
    if ((next->pending & DSD_NEXT_START_BAND_PLAN) != 0U) {
        DSD_SNPRINTF(cfg->trunk_p25_bandplan_csv, sizeof cfg->trunk_p25_bandplan_csv, "%s", next->p25_bandplan_in_file);
    }
}

void
dsd_snapshot_opts_to_user_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    if (!opts || !state || !cfg) {
        return;
    }
    dsd_snapshot_opts_to_user_config_as_run(opts, state, cfg);
    /* Last, over the next-start values too: a save beside an I/Q stream [input] (a replay session's retained one) must
       start (issue #743, D8). */
    dsd_user_config_turn_off_beside_fixed_stream(cfg);
}

void
dsd_snapshot_opts_to_user_config_as_run(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    if (!opts || !state || !cfg) {
        return;
    }

    user_cfg_reset(cfg);
    snapshot_input_config(opts, state, cfg);
    /* While --squelch-analog-default stands (no squelch set this session, issue #899) the save writes no squelch key,
       for any input and a replay's retained [input] alike: a config that never set one, so the next start runs the
       default again. Once a squelch was set explicitly it writes the session's, as without the option. */
    cfg->rtl_sql_analog_default = dsd_squelch_analog_default_pending(opts);
    snapshot_output_config(opts, cfg);
    snapshot_mode_config(opts, state, cfg);
    snapshot_demod_config(opts, state, cfg);
    snapshot_trunking_config(opts, state, cfg);
    snapshot_radioreference_config(opts, cfg);
    snapshot_trunk_scan_config(opts, cfg);
    snapshot_logging_config(opts, cfg);
    snapshot_alerts_config(opts, cfg);
    snapshot_recording_config(opts, cfg);
    snapshot_dsp_config(opts, cfg);
    snapshot_analog_config(opts, state, cfg);
    snapshot_next_start_config(opts, cfg);
}

// Template generation ---------------------------------------------------------

static void
render_template_intro(FILE* stream) {
    DSD_FPRINTF(stream, "# DSD-neo configuration template\n");
    DSD_FPRINTF(stream, "# Generated by: dsd-neo --dump-config-template\n");
    DSD_FPRINTF(stream, "#\n");
    DSD_FPRINTF(stream, "# Uncomment and modify values as needed.\n");
    DSD_FPRINTF(stream, "# Lines starting with # are comments.\n");
    DSD_FPRINTF(stream, "#\n");
    DSD_FPRINTF(stream, "# User-config precedence: defaults < config file < CLI arguments\n");
    DSD_FPRINTF(stream, "# Selected DSD_NEO_* environment variables are separate runtime overrides.\n");
    DSD_FPRINTF(stream, "\n");
}

static void
render_template_type_hint(FILE* stream, const dsdcfg_schema_entry_t* e) {
    if (!stream || !e) {
        return;
    }
    switch (e->type) {
        case DSDCFG_TYPE_ENUM:
            if (e->allowed) {
                DSD_FPRINTF(stream, "# Allowed: %s\n", e->allowed);
            }
            break;
        case DSDCFG_TYPE_INT:
            if (e->max_val > 0) {
                DSD_FPRINTF(stream, "# Range: %d to %d\n", e->min_val, e->max_val);
            } else if (e->min_val != 0) {
                DSD_FPRINTF(stream, "# Minimum: %d\n", e->min_val);
            }
            break;
        case DSDCFG_TYPE_DOUBLE:
            /* DOUBLE bounds mirror the validation guard: max_val is literal (0 is a real
               ceiling, e.g. the 0 dBFS input_warn_db bound), so a bounded entry always
               states its full window. */
            if (e->min_val != 0 || e->max_val != 0) {
                DSD_FPRINTF(stream, "# Range: %d to %d\n", e->min_val, e->max_val);
            }
            break;
        case DSDCFG_TYPE_BOOL: DSD_FPRINTF(stream, "# Values: true, false\n"); break;
        case DSDCFG_TYPE_PATH: DSD_FPRINTF(stream, "# Path (supports ~ and $VAR expansion)\n"); break;
        case DSDCFG_TYPE_FREQ: DSD_FPRINTF(stream, "# Frequency (supports K/M/G suffix)\n"); break;
        default: break;
    }
}

static void
render_template_default_value(FILE* stream, const dsdcfg_schema_entry_t* e) {
    if (!stream || !e) {
        return;
    }
    if (e->default_str && e->default_str[0]) {
        if (e->type == DSDCFG_TYPE_STRING || e->type == DSDCFG_TYPE_ENUM || e->type == DSDCFG_TYPE_PATH
            || e->type == DSDCFG_TYPE_FREQ) {
            DSD_FPRINTF(stream, "# %s = \"%s\"\n", e->key, e->default_str);
        } else {
            DSD_FPRINTF(stream, "# %s = %s\n", e->key, e->default_str);
        }
        return;
    }
    DSD_FPRINTF(stream, "# %s = \n", e->key);
}

static void
render_template_schema_entry(FILE* stream, const dsdcfg_schema_entry_t* e) {
    if (!stream || !e) {
        return;
    }
    DSD_FPRINTF(stream, "# %s\n", e->description);
    render_template_type_hint(stream, e);
    render_template_default_value(stream, e);
    DSD_FPRINTF(stream, "\n");
}

static void
render_template_section(FILE* stream, const char* section) {
    if (!stream || !section) {
        return;
    }
    DSD_FPRINTF(stream, "[%s]\n", section);
    int schema_count = dsdcfg_schema_count();
    for (int i = 0; i < schema_count; i++) {
        const dsdcfg_schema_entry_t* e = dsdcfg_schema_get(i);
        if (!e || dsd_strcasecmp(e->section, section) != 0) {
            continue;
        }
        render_template_schema_entry(stream, e);
    }
}

static void
render_template_profile_example(FILE* stream) {
    DSD_FPRINTF(stream, "# --- Profiles ---\n");
    DSD_FPRINTF(stream, "# Define named profiles to quickly switch between configurations.\n");
    DSD_FPRINTF(stream, "# Use: dsd-neo --config config.ini --profile <name>\n");
    DSD_FPRINTF(stream, "#\n");
    DSD_FPRINTF(stream, "# [profile.example]\n");
    DSD_FPRINTF(stream, "# mode.decode = \"p25p1\"\n");
    DSD_FPRINTF(stream, "# trunking.enabled = true\n");
    DSD_FPRINTF(stream, "# trunk_scan.enabled = true\n");
    DSD_FPRINTF(stream, "# input.source = \"rtl\"\n");
    DSD_FPRINTF(stream, "# input.rtl_freq = \"851.375M\"\n");
}

void
dsd_user_config_render_template(FILE* stream) {
    if (!stream) {
        return;
    }

    render_template_intro(stream);

    const char* sections[16];
    int num_sections = dsdcfg_schema_sections(sections, 16);
    for (int s = 0; s < num_sections; s++) {
        render_template_section(stream, sections[s]);
    }

    render_template_profile_example(stream);
}
