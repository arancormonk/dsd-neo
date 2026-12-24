// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Validation and diagnostics for INI-based user configuration.
 */

#include <algorithm>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/lrrp_ports.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/real_if_settings.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/core/udp_comp_ports.h>
#include <dsd-neo/dsp/real_if.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_schema.h>
#include <dsd-neo/runtime/freq_parse.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/scan_options.h>
#include <errno.h>
#include <iterator>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include "config_user_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"

static int
validate_bool_value(const char* val) {
    int parsed = 0;
    return user_config_parse_bool_value(val, &parsed);
}

namespace {
static const int DSD_CONFIG_VALIDATE_MAX_PROFILES = 64;
static const size_t DSD_CONFIG_VALIDATE_PROFILE_BUF_SIZE = 4096U;
} // namespace

static int
validate_enum_value(const char* val, const char* allowed) {
    if (!val || !allowed) {
        return -1;
    }

    char buf[256];
    DSD_SNPRINTF(buf, sizeof buf, "%s", allowed);
    buf[sizeof buf - 1] = '\0';

    char* save = NULL;
    const char* tok = dsd_strtok_r(buf, "|", &save);
    while (tok) {
        if (dsd_strcasecmp(val, tok) == 0) {
            return 0;
        }
        tok = dsd_strtok_r(NULL, "|", &save);
    }
    return -1;
}

static int
validate_enum_value_with_diagnostic(const char* val, const char* allowed, dsdcfg_diagnostics_t* diags, int line_num,
                                    const char* diag_section, const char* diag_key) {
    if (!val) {
        return -1;
    }
    if (allowed && validate_enum_value(val, allowed) != 0) {
        /* A value is never quoted: a mistaken one can be a credential (issue #931). */
        char msg[256];
        DSD_SNPRINTF(msg, sizeof msg, "Invalid value (allowed: %s)", allowed);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section ? diag_section : "", diag_key ? diag_key : "",
                         msg);
        return -1;
    }

    return 0;
}

static int
is_compatible_enum_value(const dsdcfg_schema_entry_t* entry, const char* val) {
    if (!entry || !val) {
        return 0;
    }

    /* Decode-mode compatibility values are translated by the same parser used by normal/profile loading. The
     * canonical schema list remains suitable for templates and error messages. */
    if (dsd_strcasecmp(entry->section, "mode") == 0 && dsd_strcasecmp(entry->key, "decode") == 0) {
        dsdneoUserDecodeMode mode = DSDCFG_MODE_UNSET;
        return user_config_parse_decode_mode_value(val, &mode) == 0;
    }

    /* An empty digital_resample is the reset to auto, which the loader holds as "auto" (issue #1027 B28). */
    if (dsd_strcasecmp(entry->section, "input") == 0 && dsd_strcasecmp(entry->key, "digital_resample") == 0) {
        return val[0] == '\0';
    }

    return dsd_strcasecmp(entry->section, "output") == 0 && dsd_strcasecmp(entry->key, "frontend") == 0
           && dsd_strcasecmp(val, "native") == 0;
}

/* Factored out of validate_entry_value() so the switch stays under the CCN 15 gate tools/lizard.sh --strict enforces. */
static void
validate_double_entry_value(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                            int line_num, const char* diag_section, const char* diag_key) {
    double dbl_val = 0.0;
    if (user_config_parse_double_value(val, &dbl_val) != 0) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, "Invalid numeric value");
    } else if ((entry->min_val != 0 || entry->max_val != 0)
               && (dbl_val < (double)entry->min_val || dbl_val > (double)entry->max_val)) {
        char msg[128];
        char shown[32];
        (void)dsd_format_double_c(shown, sizeof shown, 6, dbl_val); /* the '.' the config reads */
        DSD_SNPRINTF(msg, sizeof msg, "Value %s is out of range [%d, %d]", shown, entry->min_val, entry->max_val);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, line_num, diag_section, diag_key, msg);
    }
}

/* Whether @p val reads whole as a frequency's text: one finite C-locale number with at most one K/M/G suffix after it.
   Its range is checked elsewhere (an out-of-range one has its own message); this only refuses text that is no number. */
static int
freq_text_reads_whole(const char* val) {
    char* end = NULL;
    const double v = dsd_strtod_c(val, &end);
    if (end == val) {
        return 0;
    }
    if (*end == 'K' || *end == 'k' || *end == 'M' || *end == 'm' || *end == 'G' || *end == 'g') {
        end++;
    }
    const dsd_double_kind kind = dsd_double_kind_of(v, NULL);
    return *end == '\0' && (kind == DSD_DOUBLE_ZERO || kind == DSD_DOUBLE_NORMAL);
}

static void
validate_int_entry_value(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags, int line_num,
                         const char* diag_section, const char* diag_key) {
    int int_val = 0;
    if (user_config_parse_int_value(val, &int_val) != 0) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, "Invalid integer value");
    } else if ((entry->min_val != 0 || entry->max_val != 0) && (int_val < entry->min_val || int_val > entry->max_val)) {
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "Value %d is out of range [%d, %d]", int_val, entry->min_val, entry->max_val);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, line_num, diag_section, diag_key, msg);
    }
}

/* rtl_freq: startup reads text that is no frequency as 0 Hz (no frequency), so it is refused here (issue #1037). iq_freq
   and if_freq have checks of their own with their source (validate_composed_*()). */
static void
validate_freq_entry_value(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                          int line_num, const char* diag_section, const char* diag_key) {
    if (strcmp(entry->key, "rtl_freq") == 0 && val[0] != '\0' && !freq_text_reads_whole(val)) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key,
                         "Invalid frequency (use a number with an optional K, M or G suffix)");
    }
}

static void
validate_standard_entry_value(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                              int line_num, const char* diag_section, const char* diag_key) {
    if (!entry || !val || !diags) {
        return;
    }

    switch (entry->type) {
        case DSDCFG_TYPE_BOOL:
            if (validate_bool_value(val) != 0) {
                dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key,
                                 "Invalid boolean value (use true/false/yes/no/1/0)");
            }
            break;

        case DSDCFG_TYPE_INT: validate_int_entry_value(entry, val, diags, line_num, diag_section, diag_key); break;

        case DSDCFG_TYPE_DOUBLE:
            validate_double_entry_value(entry, val, diags, line_num, diag_section, diag_key);
            break;

        case DSDCFG_TYPE_FREQ: validate_freq_entry_value(entry, val, diags, line_num, diag_section, diag_key); break;

        case DSDCFG_TYPE_ENUM:
            if (!is_compatible_enum_value(entry, val)) {
                (void)validate_enum_value_with_diagnostic(val, entry->allowed, diags, line_num, diag_section, diag_key);
            }
            break;

        default: break;
    }
}

/* An analog width outside its kind's range, or not whole Hz, is an error rather than the schema walk's out-of-range
   warning: the loader refuses it (keeping the default) instead of clamping, and the message is the parser's, the same
   text the CLI prints. */
static int
validate_analog_width_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                            int line_num, const char* diag_section, const char* diag_key) {
    if (strcmp(entry->section, "analog") != 0) {
        return 0;
    }
    const int kind = (strcmp(entry->key, "nfm_bandwidth_hz") == 0)  ? DSD_ANALOG_DEMOD_FM
                     : (strcmp(entry->key, "am_bandwidth_hz") == 0) ? DSD_ANALOG_DEMOD_AM
                                                                    : -1;
    if (kind < 0) {
        return 0;
    }
    char err[DSD_ANALOG_ERROR_TEXT_MAX];
    int width_hz = 0;
    if (dsd_analog_width_parse(kind, val, &width_hz, err, sizeof err) != 0) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, err);
    }
    return 1;
}

/* A tone list is refused by entry number, never echoed, as the CLI and a scan row refuse it (issue #527); the loader
   then keeps the tone filter off, so the refusal is an error. An empty list is valid on its own: whether a policy needs
   one is the composed check's question. */
static int
validate_analog_tone_list_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                                int line_num, const char* diag_section, const char* diag_key) {
    if (strcmp(entry->section, "analog") != 0 || strcmp(entry->key, "tone_list") != 0) {
        return 0;
    }
    char err[DSD_TONE_LIST_ERROR_SIZE];
    dsd_tone_set set;
    if (val[0] != '\0' && dsd_tone_set_parse(val, &set, err, sizeof err) != 0) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, err);
    }
    return 1;
}

/* rtl_bw_khz takes a selectable DSP bandwidth, not any value in the schema's range: applying the config runs any other
   at the 48 kHz default (dsd_analog_rtl_dsp_bw_or_default()), so the warning names the list and what runs instead. Text
   that is no integer is left to the schema walk's integer check. */
static int
validate_rtl_bw_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags, int line_num,
                      const char* diag_section, const char* diag_key) {
    int khz = 0;
    if (strcmp(entry->section, "input") != 0 || strcmp(entry->key, "rtl_bw_khz") != 0
        || user_config_parse_int_value(val, &khz) != 0) {
        return 0;
    }
    if (!dsd_analog_rtl_dsp_bw_is_selectable(khz)) {
        char list[64];
        char msg[160];
        (void)dsd_analog_rtl_dsp_bw_list(DSD_ANALOG_RTL_DSP_BW_MAX_KHZ, list, sizeof list);
        DSD_SNPRINTF(msg, sizeof msg, "Value %d is not a DSP bandwidth (%s kHz); %d kHz is used", khz, list,
                     DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, line_num, diag_section, diag_key, msg);
    }
    return 1;
}

/* [recording] keys the loader refuses outside their range, keeping the value it had: the NFM max gap (issue #756), the
   NFM pre-roll and rdio-scanner analog keys (issue #668), the rdio-scanner unknown talkgroup (issue #888) and system ID
   (issue #931). */
namespace {
bool
recording_key_is_refused_out_of_range(const char* key) {
    return strcmp(key, "analog_max_gap_ms") == 0 || strcmp(key, "analog_preroll_ms") == 0
           || strcmp(key, "rdio_system_id") == 0 || strcmp(key, "rdio_analog_system_id") == 0
           || strcmp(key, "rdio_analog_talkgroup") == 0 || strcmp(key, "rdio_unknown_talkgroup") == 0;
}

/* A refused key (above) outside the schema's range is an error rather than the schema walk's warning, as an analog
   width is. Text that is no integer is left to the schema walk's integer check, which is an error already. */
bool
validate_refused_range_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                             int line_num, const char* diag_section, const char* diag_key) {
    int value = 0;
    if (strcmp(entry->section, "recording") != 0 || !recording_key_is_refused_out_of_range(entry->key)
        || user_config_parse_int_value(val, &value) != 0) {
        return false;
    }
    if (value < entry->min_val || value > entry->max_val) {
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "Value %d is out of range [%d, %d] and is refused, not clamped", value,
                     entry->min_val, entry->max_val);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, msg);
    }
    return true;
}
} // namespace

/* The skip-silent reading length (#834) takes 0 or 10..500, a window with a gap the schema's range cannot hold. The
   loader refuses any other whole number and keeps the value it had, so that is an error, at the top level and in a
   profile alike. Text that is no integer is left to the schema walk's integer check, which is an error already. */
static int
validate_scan_skip_silent_ms_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                                   int line_num, const char* diag_section, const char* diag_key) {
    int value = 0;
    if (strcmp(entry->section, "trunking") != 0 || strcmp(entry->key, "scan_skip_silent_ms") != 0
        || user_config_parse_int_value(val, &value) != 0) {
        return 0;
    }
    if (!dsd_scan_skip_silent_ms_is_valid(value)) {
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "Value %d is refused, not clamped; use 0 for the calibrated reading or %d..%d",
                     value, DSD_SCAN_SKIP_SILENT_MS_MIN, DSD_SCAN_SKIP_SILENT_MS_MAX);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, msg);
    }
    return 1;
}

/* lists_off (issue #697) is refused whole by the loader when it is not a list of list numbers, so that is an error;
   whether each number has a list is the composed check's question. */
static int
validate_trunk_scan_lists_off_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                                    int line_num, const char* diag_section, const char* diag_key) {
    if (strcmp(entry->section, "trunk_scan") != 0 || strcmp(entry->key, "lists_off") != 0) {
        return 0;
    }
    uint32_t mask = 0U;
    if (dsd_trunk_scan_lists_off_parse(val, &mask) != 0) {
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "Expected list numbers 1 to %d, comma-separated, each once",
                     DSD_TRUNK_SCAN_MAX_LISTS);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, msg);
    }
    return 1;
}

/* rtl_serial names the dongle exactly or not at all: a serial the rule refuses (dsd_rtl_serial_is_valid()) refuses the
   RTL-SDR input at the next start, never cut or trimmed into another serial, so it is an error. Empty selects by
   rtl_device. */
static int
validate_rtl_serial_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                          int line_num, const char* diag_section, const char* diag_key) {
    if (strcmp(entry->section, "input") != 0 || strcmp(entry->key, "rtl_serial") != 0) {
        return 0;
    }
    if (val[0] != '\0' && !dsd_rtl_serial_is_valid(val)) {
        char msg[192];
        DSD_SNPRINTF(
            msg, sizeof msg,
            "Not a serial the RTL-SDR input can open: give it exactly as dsd-neo --rtl-list shows it, up to %d "
            "printable characters with no ':' or '\"' and no space at either end",
            DSD_RTL_SERIAL_MAX);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, msg);
    }
    return 1;
}

/* [input] pulse_source, the IF audio input's if_device, and [output] pulse_sink (and the aliases pulse_input,
   pulse_output) name a device whole,
   literally: a name longer than the field refuses the whole config (DSD_USER_CONFIG_DEVICE_NAME_REFUSED), never cut to
   another device's. */
static int
is_pulse_device_key(const dsdcfg_schema_entry_t* entry) {
    if (strcmp(entry->section, "input") == 0) {
        return strcmp(entry->key, "pulse_source") == 0 || strcmp(entry->key, "pulse_input") == 0
               || strcmp(entry->key, "if_device") == 0;
    }
    if (strcmp(entry->section, "output") == 0) {
        return strcmp(entry->key, "pulse_sink") == 0 || strcmp(entry->key, "pulse_output") == 0;
    }
    return 0;
}

static_assert(sizeof(dsdneoUserConfig::pulse_input) == sizeof(dsdneoUserConfig::pulse_output)
                  && sizeof(dsdneoUserConfig::pulse_input) == sizeof(dsdneoUserConfig::if_device),
              "the input and output device names share one limit");

/* [input] if_hz (issue #947): a centre in Hz, or with a k suffix, as --if-hz reads it (the loader keeps the previous
   value for one that is not); whether a sound card's 48 kHz can carry it is judged with the IF audio input
   (validate_composed_if_audio()). */
static int
validate_if_hz_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags, int line_num,
                     const char* diag_section, const char* diag_key) {
    if (strcmp(entry->section, "input") != 0 || strcmp(entry->key, "if_hz") != 0) {
        return 0;
    }
    if (dsd_parse_freq_hz(val) == 0U) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key,
                         "Not a frequency (Hz, or a number with k); the previous value is kept");
    }
    return 1;
}

static int
validate_pulse_device_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                            int line_num, const char* diag_section, const char* diag_key) {
    if (!is_pulse_device_key(entry)) {
        return 0;
    }
    if (strlen(val) >= sizeof(dsdneoUserConfig::pulse_input)) {
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "Device name is longer than %zu bytes; the config is not loaded",
                     sizeof(dsdneoUserConfig::pulse_input) - 1U);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, msg);
    }
    return 1;
}

/* Another text key the loader holds whole (user_config_whole_text_capacity(), issue #1027): a value longer than its
   field refuses the whole config, never cut to another device, endpoint or account. Nonzero only when it reported
   one, so a value that fits goes on to the key's other checks. */
static int
validate_whole_text_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                          int line_num, const char* diag_section, const char* diag_key) {
    const size_t capacity = user_config_whole_text_capacity(entry->section, entry->key);
    if (capacity == 0U || strlen(val) < capacity) {
        return 0;
    }
    char msg[128];
    DSD_SNPRINTF(msg, sizeof msg, "Value is longer than %zu bytes; the config is not loaded", capacity - 1U);
    dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, msg);
    return 1;
}

/* A path the loader cannot expand, or whose expansion does not fit its key (user_config_path_capacity()), is refused
   by the loader (it keeps the previous value), never cut short. */
static int
validate_path_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags, int line_num,
                    const char* diag_section, const char* diag_key) {
    if (entry->type != DSDCFG_TYPE_PATH) {
        return 0;
    }
    const size_t capacity = user_config_path_capacity(entry->section, entry->key);
    char expanded[USER_CONFIG_PATH_EXPAND_SIZE];
    if (val[0] != '\0'
        && (dsd_config_expand_path(val, expanded, sizeof expanded) != 0
            || strlen(expanded) >= (capacity > 0U ? capacity : sizeof expanded))) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key,
                         "Path cannot be expanded or is too long; the previous value is kept");
    }
    return 1;
}

/* The rdio-scanner API URL and key (issue #931): one that does not fit its field is refused by the loader (it keeps the
   previous value), never cut short to another endpoint or credential. The message never quotes the value. */
static int
validate_rdio_credential_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                               int line_num, const char* diag_section, const char* diag_key) {
    if (strcmp(entry->section, "recording") != 0) {
        return 0;
    }
    size_t capacity = 0U;
    if (strcmp(entry->key, "rdio_api_url") == 0) {
        capacity = sizeof(dsdneoUserConfig::rdio_api_url);
    } else if (strcmp(entry->key, "rdio_api_key") == 0) {
        capacity = sizeof(dsdneoUserConfig::rdio_api_key);
    } else {
        return 0;
    }
    if (strlen(val) >= capacity) {
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "Value is too long (at most %zu bytes); the previous value is kept",
                     capacity - 1U);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, msg);
    }
    return 1;
}

/* soapy_gains and soapy_settings: their numbers are read whole later, so the loader refuses a value longer than the key
   holds (the previous value is kept) rather than cut it (issue #1037); the validator says so, at the same capacity. */
static int
validate_soapy_text_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags,
                          int line_num, const char* diag_section, const char* diag_key) {
    if (strcmp(entry->section, "input") != 0) {
        return 0;
    }
    size_t capacity = 0U;
    if (strcmp(entry->key, "soapy_gains") == 0) {
        capacity = sizeof(dsdneoUserConfig::soapy_gains);
    } else if (strcmp(entry->key, "soapy_settings") == 0) {
        capacity = sizeof(dsdneoUserConfig::soapy_settings);
    } else {
        return 0;
    }
    if (strlen(val) >= capacity) {
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "Value is too long (at most %zu bytes); the previous value is kept",
                     capacity - 1U);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, msg);
    }
    return 1;
}

/* The keys with a check of their own instead of the schema walk's: nonzero once one of them took @p entry. Factored out
   of validate_entry_value() so it stays under the CCN 15 gate tools/lizard.sh --strict enforces. */
static int
validate_keyed_entry(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags, int line_num,
                     const char* diag_section, const char* diag_key) {
    return validate_analog_width_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_analog_tone_list_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_rtl_bw_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_refused_range_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_scan_skip_silent_ms_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_trunk_scan_lists_off_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_rtl_serial_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_rdio_credential_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_soapy_text_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_pulse_device_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_whole_text_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_if_hz_entry(entry, val, diags, line_num, diag_section, diag_key)
           || validate_path_entry(entry, val, diags, line_num, diag_section, diag_key);
}

static void
validate_entry_value(const dsdcfg_schema_entry_t* entry, const char* val, dsdcfg_diagnostics_t* diags, int line_num,
                     const char* diag_section, const char* diag_key) {
    if (!entry || !val || !diags) {
        return;
    }
    if (validate_keyed_entry(entry, val, diags, line_num, diag_section, diag_key)) {
        return;
    }
    if (strcmp(entry->section, "receive") == 0) {
        dsd_receive_policy policy = {};
        char error[160];
        if (dsd_receive_config_set(&policy, entry->key, val, error, sizeof(error)) != 0) {
            dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, error);
        }
        return;
    }
    if (strcmp(entry->section, "input") == 0 && strncmp(entry->key, "airspy_", 7) == 0) {
        dsd_airspy_config config;
        dsd_airspy_config_defaults(&config);
        if (dsd_airspy_config_set(&config, entry->key, val) != 0) {
            dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, diag_section, diag_key, "Invalid Airspy setting");
        }
        return;
    }
    validate_standard_entry_value(entry, val, diags, line_num, diag_section, diag_key);
}

static int
is_known_config_section(const char* section) {
    if (!section || !*section) {
        return 0;
    }

    int count = dsdcfg_schema_count();
    for (int i = 0; i < count; i++) {
        const dsdcfg_schema_entry_t* entry = dsdcfg_schema_get(i);
        if (entry && dsd_strcasecmp(entry->section, section) == 0) {
            return 1;
        }
    }

    return 0;
}

/* The section @p p names, read as the loader reads it (user_config_parse_section_header()). Returns 1 when the lines
   after it belong to no section: its name is too long, so the loader ignores them. */
static int
handle_section_header(const char* p, int line_num, char* current_section, size_t current_section_size,
                      int* is_profile_section, dsdcfg_diagnostics_t* diags) {
    if (!p || !current_section || current_section_size == 0 || !is_profile_section || !diags) {
        return 0;
    }

    const int parsed = user_config_parse_section_header(p, current_section, current_section_size, 1);
    if (parsed == -1) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, "", "", "Malformed section header");
        return -1; /* no header: the section before it goes on, an ignored one included, as the loader reads it */
    }
    if (parsed == -2) {
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "Section name longer than %d bytes; the section and its lines are ignored",
                     (int)USER_CONFIG_SECTION_BYTES - 1);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, line_num, "", "", msg);
        *is_profile_section = 0;
        return 1;
    }

    *is_profile_section = (strncmp(current_section, "profile.", 8) == 0);
    if (!(*is_profile_section) && !is_known_config_section(current_section)) {
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "Unknown section [%s]", current_section);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, line_num, current_section, "", msg);
    }
    return 0;
}

static void
validate_top_level_key_value(const char* key, const char* val, dsdcfg_diagnostics_t* diags, int line_num) {
    if (!key || !val || !diags) {
        return;
    }

    if (dsd_strcasecmp(key, "version") == 0) {
        int ver = 0;
        if (user_config_parse_int_value(val, &ver) != 0) {
            dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, "", key, "version must be an integer");
        } else if (ver != 1) {
            dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, "", key,
                             "unsupported persisted config version (only version 1 is accepted)");
        }
        return;
    }

    if (dsd_strcasecmp(key, "include") == 0) {
        if (!val[0]) {
            dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, "", key, "include path is empty");
        }
        return;
    }

    std::string msg = std::string("Unknown top-level key '") + key + "'";
    dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, line_num, "", key, msg.c_str());
}

static void
validate_profile_key_value(char* key, const char* val, dsdcfg_diagnostics_t* diags, int line_num,
                           const char* current_section) {
    if (!key || !val || !diags || !current_section) {
        return;
    }

    char* dot = strchr(key, '.');
    if (!dot) {
        std::string msg = std::string("Profile key '") + key + "' should use section.key format";
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, line_num, current_section, key, msg.c_str());
        return;
    }

    /* The schema is looked up by section and key, and the diagnostic names the whole section.key, as the composed
       profile checks do. */
    *dot = '\0';
    const dsdcfg_schema_entry_t* entry = dsdcfg_schema_find(key, dot + 1);
    *dot = '.';
    if (!entry) {
        std::string msg = std::string("Unknown key '") + key + "' in profile";
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, line_num, current_section, key, msg.c_str());
    } else {
        validate_entry_value(entry, val, diags, line_num, current_section, key);
    }
}

static void
validate_section_key_value(char* key, const char* val, dsdcfg_diagnostics_t* diags, int line_num,
                           const char* current_section) {
    if (!key || !val || !diags || !current_section) {
        return;
    }

    std::string key_lc = key;
    if (!key_lc.empty()) {
        user_config_lowercase_ascii(&key_lc[0]);
    }

    const dsdcfg_schema_entry_t* entry = dsdcfg_schema_find(current_section, key_lc.c_str());
    if (!entry) {
        std::string msg = std::string("Unknown key '") + key + "' in section [" + current_section + "]";
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, line_num, current_section, key, msg.c_str());
        return;
    }

    validate_entry_value(entry, val, diags, line_num, current_section, key);
}

static void
validate_config_line(char* p, int line_num, const char* current_section, int is_profile_section,
                     dsdcfg_diagnostics_t* diags) {
    if (!p || !current_section || !diags) {
        return;
    }

    char* eq = strchr(p, '=');
    if (!eq) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, current_section, "",
                         "Line is not a comment, section, or key=value");
        return;
    }

    *eq = '\0';
    char* key = user_config_trim_ascii_whitespace(p);
    char* val = user_config_trim_ascii_whitespace(eq + 1);
    user_config_strip_wrapping_quotes(val);

    if (current_section[0] == '\0') {
        validate_top_level_key_value(key, val, diags, line_num);
        return;
    }
    if (is_profile_section) {
        validate_profile_key_value(key, val, diags, line_num, current_section);
        return;
    }
    validate_section_key_value(key, val, diags, line_num, current_section);
}

/* The rules startup refuses a composed config's trunk scan by (the CLI's runtime check, the engine setup and the trunk
   scan's own init check, issue #671): each names the key the error is reported on, under [section] in a file and as
   "section.key" in a profile. */
namespace {
struct trunk_scan_start_rule {
    const char* section;
    const char* key;
    bool (*breaks)(const dsdneoUserConfig* cfg);
    /* NULL for a rule a fixed live stream [input] breaks, whose message names the stream
       (trunk_scan_rule_message()). */
    const char* message;
    /* For a rule a fixed live stream [input] breaks (issues #743 D8, #947): turns the key off, as a session save writes
       it (dsd_user_config_turn_off_beside_fixed_stream()). NULL for the others. */
    void (*turn_off)(dsdneoUserConfig* cfg);
};

/* The lists of a trunk scan the config turns on (issue #697): list 1 named, no gap, every lists_off entry a list, one
   list starting on. */
bool
trunk_scan_lists_break(const dsdneoUserConfig* cfg, dsd_trunk_scan_lists_fault fault) {
    return cfg->trunk_scan_enabled != 0
           && dsd_trunk_scan_lists_check(cfg->trunk_scan_lists, cfg->trunk_scan_list_count, nullptr) == fault;
}

bool
trunk_scan_lacks_targets(const dsdneoUserConfig* cfg) {
    return trunk_scan_lists_break(cfg, DSD_TRUNK_SCAN_LISTS_NO_FIRST);
}

bool
trunk_scan_lists_gap(const dsdneoUserConfig* cfg) {
    return trunk_scan_lists_break(cfg, DSD_TRUNK_SCAN_LISTS_GAP);
}

bool
trunk_scan_lists_off_past_last(const dsdneoUserConfig* cfg) {
    return trunk_scan_lists_break(cfg, DSD_TRUNK_SCAN_LISTS_OFF_RANGE);
}

bool
trunk_scan_lists_all_off(const dsdneoUserConfig* cfg) {
    return trunk_scan_lists_break(cfg, DSD_TRUNK_SCAN_LISTS_ALL_OFF);
}

bool
trunk_scan_beside_channel_map(const dsdneoUserConfig* cfg) {
    return cfg->trunk_scan_enabled != 0 && cfg->trunk_chan_csv[0] != '\0';
}

bool
trunk_scan_beside_p25_bandplan(const dsdneoUserConfig* cfg) {
    return cfg->trunk_scan_enabled != 0 && cfg->trunk_p25_bandplan_csv[0] != '\0';
}

/* The loader runs the -Y scanner only with trunking off (trunking wins when a config asks for both). */
bool
trunk_scan_beside_scanner(const dsdneoUserConfig* cfg) {
    return cfg->trunk_scan_enabled != 0 && cfg->trunk_scanner != 0 && cfg->trunk_enabled == 0;
}

/* A raw I/Q stream input (issue #743). */
bool
input_is_iq_stream(const dsdneoUserConfig* cfg) {
    return cfg->has_input != 0 && (cfg->input_source == DSDCFG_INPUT_IQTCP || cfg->input_source == DSDCFG_INPUT_IQUDP);
}

/* A receiver's IF audio input (issue #947). */
bool
input_is_if_audio(const dsdneoUserConfig* cfg) {
    return cfg->has_input != 0 && cfg->input_source == DSDCFG_INPUT_IFAUDIO;
}

/* A fixed live stream input (issues #743 D8, #947) decodes the one channel a device outside DSD-neo picks: nothing can
   retune it, so a config that runs one cannot also follow a trunked system, scan with -Y or run a trunk scan. */
bool
input_is_fixed_stream(const dsdneoUserConfig* cfg) {
    return dsd_user_config_fixed_stream_kind(cfg) != DSD_FIXED_STREAM_NONE;
}

bool
fixed_stream_beside_trunking(const dsdneoUserConfig* cfg) {
    return input_is_fixed_stream(cfg) && cfg->trunk_enabled != 0;
}

bool
fixed_stream_beside_scanner(const dsdneoUserConfig* cfg) {
    return input_is_fixed_stream(cfg) && cfg->trunk_scanner != 0 && cfg->trunk_enabled == 0;
}

bool
fixed_stream_beside_trunk_scan(const dsdneoUserConfig* cfg) {
    return input_is_fixed_stream(cfg) && cfg->trunk_scan_enabled != 0;
}

void
turn_trunking_off(dsdneoUserConfig* cfg) {
    cfg->trunk_enabled = 0;
}

void
turn_scanner_off(dsdneoUserConfig* cfg) {
    cfg->trunk_scanner = 0;
}

void
turn_trunk_scan_off(dsdneoUserConfig* cfg) {
    cfg->trunk_scan_enabled = 0;
}

const trunk_scan_start_rule k_trunk_scan_start_rules[] = {
    {
        "trunk_scan",
        "targets_csv",
        trunk_scan_lacks_targets,
        "targets_csv is required when trunk_scan.enabled is true",
        nullptr,
    },
    {
        "trunk_scan",
        "targets_csv",
        trunk_scan_lists_gap,
        "trunk_scan lists are numbered without gaps: each targets_csv_N needs targets_csv and every lower one",
        nullptr,
    },
    {
        "trunk_scan",
        "lists_off",
        trunk_scan_lists_off_past_last,
        "trunk_scan.lists_off names a list number that has no targets_csv",
        nullptr,
    },
    {
        "trunk_scan",
        "lists_off",
        trunk_scan_lists_all_off,
        "trunk_scan.lists_off switches every list off; at least one list must start on",
        nullptr,
    },
    {
        "trunking",
        "chan_csv",
        trunk_scan_beside_channel_map,
        "trunking.chan_csv cannot be combined with trunk_scan.enabled; use per-target chan_csv values",
        nullptr,
    },
    {
        "trunking",
        "p25_bandplan_csv",
        trunk_scan_beside_p25_bandplan,
        "trunking.p25_bandplan_csv cannot be combined with trunk_scan.enabled; use per-target p25_bandplan_csv values",
        nullptr,
    },
    {
        "trunking",
        "scanner",
        trunk_scan_beside_scanner,
        "trunking.scanner cannot be combined with trunk_scan.enabled; the -Y scanner and a trunk scan both own the "
        "tuner",
        nullptr,
    },
    {
        "trunking",
        "enabled",
        fixed_stream_beside_trunking,
        nullptr,
        turn_trunking_off,
    },
    {
        "trunking",
        "scanner",
        fixed_stream_beside_scanner,
        nullptr,
        turn_scanner_off,
    },
    {
        "trunk_scan",
        "enabled",
        fixed_stream_beside_trunk_scan,
        nullptr,
        turn_trunk_scan_off,
    },
};

/* The message of @p rule, which @p cfg breaks, written into @p out: the rule's own, or for a fixed live stream's rule
   "<section>.<key> cannot be used with <the input>; it decodes only <its channel>", named for the stream @p cfg's
   [input] is (dsd_fixed_stream_words_of()). Returns @p out. */
const char*
trunk_scan_rule_message(const trunk_scan_start_rule& rule, const dsdneoUserConfig* cfg, char* out, size_t out_size) {
    if (rule.message != nullptr) {
        DSD_SNPRINTF(out, out_size, "%s", rule.message);
        return out;
    }
    const dsd_fixed_stream_words* words =
        dsd_fixed_stream_words_of((dsd_fixed_stream_kind)dsd_user_config_fixed_stream_kind(cfg));
    DSD_SNPRINTF(out, out_size, "%s.%s cannot be used with %s; it decodes only %s", rule.section, rule.key,
                 words->a_input, words->channel);
    return out;
}

/* Report every trunk-scan start rule @p cfg breaks; @p profile_section names the profile ("profile.<name>"), or NULL for
   the file's own sections. */
void
validate_composed_trunk_scan_start(const dsdneoUserConfig* cfg, const char* profile_section,
                                   dsdcfg_diagnostics_t* diags) {
    if (cfg == nullptr || diags == nullptr) {
        return;
    }
    for (const trunk_scan_start_rule& rule : k_trunk_scan_start_rules) {
        if (!rule.breaks(cfg)) {
            continue;
        }
        char message[192];
        (void)trunk_scan_rule_message(rule, cfg, message, sizeof message);
        if (profile_section == nullptr) {
            dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, rule.section, rule.key, message);
            continue;
        }
        char key[64];
        DSD_SNPRINTF(key, sizeof key, "%s.%s", rule.section, rule.key);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, profile_section, key, message);
    }
}
} // namespace

/* STRING keys get no format check from the schema walk, so the port list is checked here
   with the same parser the apply step uses. A bad entry is a warning: the good entries still
   load, matching how an unknown key is treated. */
static void
validate_composed_lrrp_ports(const dsdneoUserConfig* cfg, const char* section, const char* key,
                             dsdcfg_diagnostics_t* diags) {
    if (!cfg || !diags || cfg->dmr_lrrp_ports[0] == '\0') {
        return;
    }
    uint16_t ports[DSD_LRRP_EXTRA_PORT_MAX];
    int count = 0;
    int rejected = dsd_lrrp_port_list_parse(cfg->dmr_lrrp_ports, ports, DSD_LRRP_EXTRA_PORT_MAX, &count);
    if (rejected > 0) {
        char msg[192];
        DSD_SNPRINTF(msg, sizeof msg,
                     "dmr_lrrp_ports ignores %d entr%s: expected decimal ports 1..65535, at most %d, "
                     "comma-separated",
                     rejected, rejected == 1 ? "y" : "ies", DSD_LRRP_EXTRA_PORT_MAX);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, 0, section ? section : "mode", key ? key : "dmr_lrrp_ports", msg);
    }
}

/* Same as the LRRP port list: the apply step's parser decides, and a bad entry is a warning. */
static void
validate_composed_udp_comp_ports(const dsdneoUserConfig* cfg, const char* section, const char* key,
                                 dsdcfg_diagnostics_t* diags) {
    if (!cfg || !diags || cfg->dmr_udp_comp_ports[0] == '\0') {
        return;
    }
    uint16_t map[DSD_UDP_COMP_PORT_MAP_SIZE];
    int rejected = dsd_udp_comp_port_list_parse(cfg->dmr_udp_comp_ports, map);
    if (rejected > 0) {
        char msg[256];
        DSD_SNPRINTF(msg, sizeof msg,
                     "dmr_udp_comp_ports ignores %d entr%s: expected <index>=<port> with index %u..%u "
                     "(0-2 are ETSI-defined, 3-94 reserved), port 1..65535 and one port per index, comma-separated",
                     rejected, rejected == 1 ? "y" : "ies", DSD_UDP_COMP_PORT_IDX_FIRST, DSD_UDP_COMP_PORT_IDX_LAST);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, 0, section ? section : "mode", key ? key : "dmr_udp_comp_ports",
                         msg);
    }
}

/* INT keys only get a schema window check, and this key's window has to start at 0 so the
   always-emitted default validates. A 1..999 cap therefore passes the schema walk while the
   engine treats it as disabled, so say so here. A warning, not an error: the value loads. */
static void
validate_composed_scan_max_visit_ms(const dsdneoUserConfig* cfg, const char* section, const char* key,
                                    dsdcfg_diagnostics_t* diags) {
    if (!cfg || !diags || cfg->trunk_scan_max_visit_ms <= 0 || cfg->trunk_scan_max_visit_ms >= 1000) {
        return;
    }
    dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, 0, section ? section : "trunking", key ? key : "scan_max_visit_ms",
                     "scan_max_visit_ms below 1000 ms is ignored; use 0 to disable or 1000..3600000");
}

/* An explicit NFM width the analog preset will use, on a live radio input, must fit the DSP rate it runs at, which is
   the configured DSP bandwidth on every one (dsd_input_dsp_rate_policy(): an RTL-SDR's cascade lands on it, a SoapySDR
   or Airspy device's capture rate is stepped to it, issue #806), as the startup check holds it
   (dsd_engine_setup_check_analog_width()). Whether a SoapySDR device can deliver a rate stepped to that bandwidth is
   known only when it opens, which refuses one it cannot; an I/Q replay's sidecar sets its rate at stream start.
   rtl_bw_khz is that rate only where startup builds the input with it: an RTL-SDR source takes rtl_freq (without one it
   leaves the input as it was), an rtl_tcp source a host too (without one it connects as "rtltcp:host:port" at the
   48 kHz default, apply_input_source_rtl()/_rtltcp()), and a SoapySDR or Airspy source always applies it. */
static int
validate_configured_rtl_bw_khz(int bw) {
    /* What applying the config leaves in force: an unset or unsupported value is the 48 kHz default. */
    return dsd_analog_rtl_dsp_bw_or_default(bw);
}

/* The input spec a fixed live stream [input] builds (dsd_user_config_fixed_stream_kind(): a raw I/Q stream's from its
   iq_* keys) into @p out; 0, or -1 when its keys build none or it is none. */
static int
validate_fixed_stream_input_spec(const dsdneoUserConfig* cfg, char* out, size_t out_size) {
    switch ((dsd_fixed_stream_kind)dsd_user_config_fixed_stream_kind(cfg)) {
        case DSD_FIXED_STREAM_NONE: return -1;
        case DSD_FIXED_STREAM_IQ: return dsd_user_config_iq_stream_input_spec(cfg, out, out_size, nullptr, 0U);
        case DSD_FIXED_STREAM_IF_AUDIO: return dsd_user_config_if_audio_input_spec(cfg, out, out_size, nullptr, 0U);
    }
    return -1;
}

/* The rate source of the live radio input startup builds with rtl_bw_khz (it takes rtl_freq, and a host for rtl_tcp;
   a SoapySDR or Airspy source always applies it; a fixed live stream, whose source sets its rate, when its keys build
   a spec, issue #743), or -1 when the config builds none. */
static int
validate_config_live_radio_source(const dsdneoUserConfig* cfg) {
    if (!cfg->has_input) {
        return -1;
    }
    if (dsd_user_config_fixed_stream_kind(cfg) != DSD_FIXED_STREAM_NONE) {
        char spec[sizeof(dsd_opts::audio_in_dev)];
        return validate_fixed_stream_input_spec(cfg, spec, sizeof spec) == 0 ? DSD_ANALOG_RATE_PLANNED : -1;
    }
    switch (cfg->input_source) {
        case DSDCFG_INPUT_RTL: return cfg->rtl_freq[0] != '\0' ? DSD_ANALOG_RATE_RTL_BW : -1;
        case DSDCFG_INPUT_RTLTCP:
            return (cfg->rtl_freq[0] != '\0' && cfg->rtltcp_host[0] != '\0') ? DSD_ANALOG_RATE_RTL_BW : -1;
        case DSDCFG_INPUT_SOAPY:
        case DSDCFG_INPUT_AIRSPY: return DSD_ANALOG_RATE_DEVICE;
        default: return -1;
    }
}

/* The DSP rate an analog width is held to: the configured bandwidth on a live radio, and on a fixed live stream the
   target its source rate (a raw I/Q stream's RATE) is planned to (dsd_input_dsp_stream_plan_check(); analog runs TETRA
   off), 0 when no plan reaches it (reported on iq_rate, validate_composed_iq_stream()). */
static int
validate_configured_width_rate_hz(const dsdneoUserConfig* cfg) {
    const int rtl_bw_khz = validate_configured_rtl_bw_khz(cfg->rtl_bw_khz);
    if (validate_config_live_radio_source(cfg) != DSD_ANALOG_RATE_PLANNED) {
        return rtl_bw_khz * 1000;
    }
    char spec[sizeof(dsd_opts::audio_in_dev)];
    uint32_t rate_hz = 0U;
    if (validate_fixed_stream_input_spec(cfg, spec, sizeof spec) != 0
        || dsd_input_dsp_stream_plan_check(spec, rtl_bw_khz, 0, &rate_hz, nullptr, 0U) != 0) {
        return 0;
    }
    return (int)rate_hz;
}

/* An explicit NFM width held to the rate: one the config carries (has_analog; with it clear a save writes no [analog],
   so the start runs the default), under decode = analog, on an input whose rate the config plans. */
static int
validate_analog_width_rate_applies(const dsdneoUserConfig* cfg) {
    return cfg->has_analog && cfg->analog_nfm_bandwidth_hz > 0 && cfg->has_mode
           && cfg->decode_mode == DSDCFG_MODE_ANALOG && validate_config_live_radio_source(cfg) >= 0;
}

static void
validate_composed_analog_width(const dsdneoUserConfig* cfg, const char* section, const char* key,
                               dsdcfg_diagnostics_t* diags) {
    if (!cfg || !diags || !validate_analog_width_rate_applies(cfg)) {
        return;
    }
    const int rate_hz = validate_configured_width_rate_hz(cfg);
    char err[DSD_ANALOG_ERROR_TEXT_MAX];
    if (rate_hz > 0
        && dsd_analog_width_check_at(DSD_ANALOG_DEMOD_FM, cfg->analog_nfm_bandwidth_hz, rate_hz,
                                     validate_config_live_radio_source(cfg), err, sizeof err)
               != 0) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, section ? section : "analog", key ? key : "nfm_bandwidth_hz",
                         err);
    }
}

/* Issue #524: the AM width a config's decode = am runs (the 6000 Hz default included, which is held to the rate like an
   explicit width), on a live radio input, must fit the DSP rate it runs at, as for NFM above; an I/Q replay is checked
   against its rate at stream start, and a PCM input runs no channel filter (the session falls back to Analog there). */
static int
validate_am_width_rate_applies(const dsdneoUserConfig* cfg) {
    return cfg->has_mode && cfg->decode_mode == DSDCFG_MODE_AM && validate_config_live_radio_source(cfg) >= 0;
}

static void
validate_composed_am_width(const dsdneoUserConfig* cfg, const char* section, const char* key,
                           dsdcfg_diagnostics_t* diags) {
    if (!cfg || !diags || !validate_am_width_rate_applies(cfg)) {
        return;
    }
    const int configured_hz =
        (cfg->has_analog && dsd_analog_width_in_range(DSD_ANALOG_DEMOD_AM, cfg->analog_am_bandwidth_hz))
            ? cfg->analog_am_bandwidth_hz
            : 0;
    const int width_hz = dsd_analog_width_effective_hz(DSD_ANALOG_DEMOD_AM, configured_hz);
    const int rate_hz = validate_configured_width_rate_hz(cfg);
    char err[DSD_ANALOG_ERROR_TEXT_MAX];
    if (rate_hz > 0
        && dsd_analog_width_check_at(DSD_ANALOG_DEMOD_AM, width_hz, rate_hz, validate_config_live_radio_source(cfg),
                                     err, sizeof err)
               != 0) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, section ? section : "analog", key ? key : "am_bandwidth_hz", err);
    }
}

/* Inputs a file_path can name but no config can start (issue #743): a file input of one is the input's spec, which the
   start refuses or opens as something no [input] source describes. Each new spec kind with no INI form joins here. */
namespace {
struct file_path_spec_kind {
    int (*matches)(const char* path);
    const char* message;
};

const file_path_spec_kind k_file_path_spec_kinds[] = {
    {dsd_opts_audio_in_dev_is_iqreplay_spec, "file_path is an I/Q replay (iqreplay:...), which a config cannot start; "
                                             "replay a capture with --iq-replay <path>"},
    {dsd_opts_audio_in_dev_is_iqtcp_spec, "file_path is an I/Q stream (iqtcp:...), which a file input cannot start; "
                                          "use source = \"iqtcp\" with iq_host, iq_port, iq_rate and iq_format"},
    {dsd_opts_audio_in_dev_is_iqudp_spec, "file_path is an I/Q stream (iqudp:...), which a file input cannot start; "
                                          "use source = \"iqudp\" with iq_host, iq_port, iq_rate and iq_format"},
    {dsd_opts_audio_in_dev_is_if_audio_spec,
     "file_path is an IF audio input (ifaudio:...), which a file input cannot start; use source = \"ifaudio\" with "
     "if_device and if_freq"},
    /* issue #1037: '-' alone is stdin; a name starting with '-' is no file -i or a start opens */
    {dsd_input_file_path_is_dash_name, "file_path starts with '-', which names no input ('-' alone is stdin); write a "
                                       "file of that name as ./<name>"},
};
} // namespace

/* The input spec kind @p path names as a file_path, its scheme in any case as -i reads it
   (dsd_input_spec_normalize_scheme()), or NULL. Only the scheme is read: the copy holds every scheme and its colon. */
static const file_path_spec_kind*
file_path_spec_kind_of(const char* path) {
    if (path == nullptr) {
        return nullptr;
    }
    char scheme[32];
    const size_t len = strnlen(path, sizeof scheme - 1U);
    DSD_MEMCPY(scheme, path, len);
    scheme[len] = '\0';
    dsd_input_spec_normalize_scheme(scheme);
    const file_path_spec_kind* kind =
        std::find_if(std::begin(k_file_path_spec_kinds), std::end(k_file_path_spec_kinds),
                     [&scheme](const file_path_spec_kind& candidate) { return candidate.matches(scheme) != 0; });
    return kind != std::end(k_file_path_spec_kinds) ? kind : nullptr;
}

int
dsd_user_config_file_path_is_input_spec(const char* path) {
    return file_path_spec_kind_of(path) != nullptr ? 1 : 0;
}

const char*
dsd_user_config_file_path_refusal(const char* path) {
    const file_path_spec_kind* kind = file_path_spec_kind_of(path);
    return kind != nullptr ? kind->message : nullptr;
}

static void
validate_composed_file_path(const dsdneoUserConfig* cfg, const char* section, const char* key,
                            dsdcfg_diagnostics_t* diags) {
    if (!cfg || !diags || !cfg->has_input || cfg->input_source != DSDCFG_INPUT_FILE) {
        return;
    }
    const char* refusal = dsd_user_config_file_path_refusal(cfg->file_path);
    if (refusal != nullptr) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, section ? section : "input", key ? key : "file_path", refusal);
    }
}

/* The keys a fixed live stream does not use, which belong to the inputs DSD-neo tunes: said, as the stream ignores
   them, naming the stream @p cfg's [input] is (dsd_fixed_stream_words_of()). */
static void
validate_fixed_stream_unused_keys(const dsdneoUserConfig* cfg, const char* section, const char* prefix,
                                  dsdcfg_diagnostics_t* diags) {
    const dsd_fixed_stream_words* words =
        dsd_fixed_stream_words_of((dsd_fixed_stream_kind)dsd_user_config_fixed_stream_kind(cfg));

    const struct {
        const char* key;
        bool set;
        bool tunes;
    } k_unused[] = {
        {"rtl_gain", cfg->rtl_gain_is_set != 0, false},
        {"rtl_ppm", cfg->rtl_ppm_is_set != 0, false},
        {"auto_ppm", dsd_user_config_auto_ppm_is_set(cfg) != 0, false},
        {"rtl_freq", cfg->rtl_freq[0] != '\0', true},
    };

    for (const auto& u : k_unused) {
        if (!u.set) {
            continue;
        }
        char key[64];
        char msg[160];
        DSD_SNPRINTF(key, sizeof key, "%s%s", prefix, u.key);
        if (u.tunes) {
            DSD_SNPRINTF(msg, sizeof msg, "%s does not tune %s; give its receiver frequency as %s", u.key,
                         words->a_input, words->freq_key);
        } else {
            DSD_SNPRINTF(msg, sizeof msg, "%s is not used by %s: %s runs the radio", u.key, words->a_input,
                         words->picker);
        }
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, 0, section, key, msg);
    }
}

/* A raw I/Q stream [input] (issue #743): keys that build no spec are an error on the key the parser names, as is a RATE
   no plan takes to the DSP target the config runs (TETRA's under decode = tetra), with the planner's reason. Returns
   false when its keys build no spec, whose error is all it reports. */
static bool
validate_composed_iq_stream(const dsdneoUserConfig* cfg, const char* section, const char* prefix,
                            dsdcfg_diagnostics_t* diags) {
    char spec[DSD_IQ_NET_SPEC_TEXT_MAX];
    char why[DSD_IQ_NET_SPEC_TEXT_MAX + 128];
    char key[64];
    if (dsd_user_config_iq_stream_input_spec(cfg, spec, sizeof spec, why, sizeof why) != 0) {
        DSD_SNPRINTF(key, sizeof key, "%s%s", prefix, dsd_user_config_iq_stream_bad_key(cfg));
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, section, key, why);
        return false;
    }
    const int tetra = cfg->has_mode && cfg->decode_mode == DSDCFG_MODE_TETRA;
    if (dsd_input_dsp_stream_plan_check(spec, validate_configured_rtl_bw_khz(cfg->rtl_bw_khz), tetra, nullptr, why,
                                        sizeof why)
        != 0) {
        DSD_SNPRINTF(key, sizeof key, "%siq_rate", prefix);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, section, key, why);
    }
    return true;
}

/* The narrowest channel the unset NFM default takes below a 20 kHz DSP rate @p rate_hz, whatever DSD_NEO_CHANNEL_LPF
   says (it is not read): without the filter the whole DSP band; with it the 16 kHz default where the rate realizes it,
   else the older WIDE filter, whose protected band is the widest the rate realizes (dsd_analog_width_max_for_rate(),
   which rounds down, so this bound never exceeds the width the stream runs). 0 when no bound is known. */
static int
if_audio_low_rate_nfm_default_floor_hz(int rate_hz) {
    const int filtered_hz =
        std::min(dsd_analog_width_default_hz(DSD_ANALOG_DEMOD_FM), dsd_analog_width_max_for_rate(rate_hz));
    return filtered_hz > 0 ? std::min(filtered_hz, rate_hz) : 0;
}

int
dsd_if_audio_band_width_refusal(int am, int configured_hz, int rate_hz, uint32_t if_hz, char* why, size_t why_size) {
    const int kind = am ? DSD_ANALOG_DEMOD_AM : DSD_ANALOG_DEMOD_FM;
    int need_hz = 0;
    int at_least = 0;
    if (configured_hz > 0 || am) {
        need_hz = configured_hz > 0 ? configured_hz : dsd_analog_width_default_hz(kind); /* the filter runs it */
    } else if (rate_hz >= 20000) {
        need_hz = dsd_analog_width_default_hz(kind); /* the filtered 16 kHz default the rate turns the filter on for */
    } else {
        /* The older filter, or none, below 20 kHz: refused when even the narrower of the two cannot fit. */
        need_hz = rate_hz > 0 ? if_audio_low_rate_nfm_default_floor_hz(rate_hz) : 0;
        at_least = 1;
    }
    const int band_hz = (int)dsd_real_if_usable_hz(48000U, if_hz);
    if (need_hz <= band_hz) {
        return 0;
    }
    if (why != nullptr && why_size > 0U) {
        const char* which = configured_hz > 0 ? ""
                            : am              ? "the AM default "
                            : at_least        ? "the NFM monitor's default below a 20 kHz DSP bandwidth, at least "
                                              : "the NFM monitor's default ";
        DSD_SNPRINTF(why, why_size,
                     "%s%d Hz is wider than the %d Hz of channel an IF of %u Hz carries at the sound card's 48 kHz "
                     "([input] source = \"ifaudio\")%s",
                     which, need_hz, band_hz, (unsigned)if_hz, configured_hz > 0 ? "" : "; set a narrower width");
    }
    return 1;
}

/* The analog monitor a receiver's IF audio [input] runs (issue #947): under decode = analog or am, a width certain from
   the config alone (dsd_if_audio_band_width_refusal(): an explicit width, the AM default, the filtered NFM default at a
   planned DSP rate of 20 kHz and up, and below that the narrower of the older filter and none, issue #1027) wider than
   the channel its IF carries at 48 kHz is an error on the width. Whatever DSD_NEO_CHANNEL_LPF says (the environment is
   not read), a low-rate default that one of the two fits is left to the open. */
int
dsd_user_config_if_band_width_refused(const dsdneoUserConfig* cfg, char* why, size_t why_size) {
    if (cfg == nullptr || !cfg->has_input || cfg->input_source != DSDCFG_INPUT_IFAUDIO) {
        return 0;
    }
    const bool am = cfg->has_mode && cfg->decode_mode == DSDCFG_MODE_AM;
    if (!cfg->has_mode || (!am && cfg->decode_mode != DSDCFG_MODE_ANALOG)) {
        return 0;
    }
    const int configured_hz = cfg->has_analog ? (am ? cfg->analog_am_bandwidth_hz : cfg->analog_nfm_bandwidth_hz) : 0;
    const uint32_t if_hz = cfg->if_hz_is_set ? cfg->if_settings.if_hz : DSD_REAL_IF_SETTINGS_DEFAULT_HZ;
    return dsd_if_audio_band_width_refusal(am ? 1 : 0, configured_hz, validate_configured_width_rate_hz(cfg), if_hz,
                                           why, why_size)
               ? 1
               : 0;
}

int
dsd_user_config_if_monitor_refused(const dsdneoUserConfig* cfg, char* why, size_t why_size) {
    if (dsd_user_config_if_band_width_refused(cfg, why, why_size)) {
        return 1;
    }
    if (cfg == nullptr || !cfg->has_input || cfg->input_source != DSDCFG_INPUT_IFAUDIO) {
        return 0;
    }
    /* The ordinary rule (validate_composed_analog_width(), validate_composed_am_width()): a width the planned rate
       cannot realize, which the start refuses too. */
    int kind = DSD_ANALOG_DEMOD_FM;
    int width_hz = 0;
    if (validate_analog_width_rate_applies(cfg)) {
        width_hz = cfg->analog_nfm_bandwidth_hz;
    } else if (validate_am_width_rate_applies(cfg)) {
        kind = DSD_ANALOG_DEMOD_AM;
        const int configured_hz =
            (cfg->has_analog && dsd_analog_width_in_range(DSD_ANALOG_DEMOD_AM, cfg->analog_am_bandwidth_hz))
                ? cfg->analog_am_bandwidth_hz
                : 0;
        width_hz = dsd_analog_width_effective_hz(DSD_ANALOG_DEMOD_AM, configured_hz);
    } else {
        return 0;
    }
    const int rate_hz = validate_configured_width_rate_hz(cfg);
    char err[DSD_ANALOG_ERROR_TEXT_MAX];
    if (rate_hz <= 0
        || dsd_analog_width_check_at(kind, width_hz, rate_hz, validate_config_live_radio_source(cfg), err, sizeof err)
               == 0) {
        return 0;
    }
    if (why != nullptr && why_size > 0U) {
        DSD_SNPRINTF(why, why_size, "%s", err);
    }
    return 1;
}

static void
validate_composed_if_band_width(const dsdneoUserConfig* cfg, const char* section, const char* prefix,
                                dsdcfg_diagnostics_t* diags) {
    char msg[256];
    if (!dsd_user_config_if_band_width_refused(cfg, msg, sizeof msg)) {
        return;
    }
    const bool am = cfg->decode_mode == DSDCFG_MODE_AM;
    char diag_section[64];
    DSD_SNPRINTF(diag_section, sizeof diag_section, "%s", prefix[0] != '\0' ? section : "analog");
    char key[64];
    DSD_SNPRINTF(key, sizeof key, "%s%s", prefix[0] != '\0' ? "analog." : "",
                 am ? "am_bandwidth_hz" : "nfm_bandwidth_hz");
    dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, diag_section, key, msg);
}

/* A receiver's IF audio [input] (issue #947): an if_freq that is no frequency is an error on it, and so is an if_hz a
   sound card's 48 kHz cannot carry (the converter's reason). Returns false when its keys build no spec. */
static bool
validate_composed_if_audio(const dsdneoUserConfig* cfg, const char* section, const char* prefix,
                           dsdcfg_diagnostics_t* diags) {
    char spec[DSD_IF_AUDIO_SPEC_TEXT_MAX];
    char why[DSD_IF_AUDIO_SPEC_TEXT_MAX + 128];
    char key[64];
    if (dsd_user_config_if_audio_input_spec(cfg, spec, sizeof spec, why, sizeof why) != 0) {
        DSD_SNPRINTF(key, sizeof key, "%s%s", prefix, strncmp(why, "if_device", 9) == 0 ? "if_device" : "if_freq");
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, section, key, why);
        return false;
    }
    const dsd_real_if_status status = dsd_real_if_check(48000U, cfg->if_settings.if_hz);
    if (status != DSD_REAL_IF_OK) {
        char msg[256];
        DSD_SNPRINTF(msg, sizeof msg, "an IF of %u Hz at the sound card's 48 kHz cannot be converted: %s",
                     (unsigned)cfg->if_settings.if_hz, dsd_real_if_status_text(status));
        DSD_SNPRINTF(key, sizeof key, "%sif_hz", prefix);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, section, key, msg);
        return true;
    }
    validate_composed_if_band_width(cfg, section, prefix, diags);
    return true;
}

/* A fixed live stream [input] (issues #743, #947): its own kind's checks first (a raw I/Q stream's spec and rate), then
   the keys of the inputs DSD-neo tunes are a warning, unless its keys build no input at all. @p prefix is "" for the
   file's [input], "input." in a profile. */
static void
validate_composed_fixed_stream(const dsdneoUserConfig* cfg, const char* section, const char* prefix,
                               dsdcfg_diagnostics_t* diags) {
    if (!cfg || !diags) {
        return;
    }
    switch ((dsd_fixed_stream_kind)dsd_user_config_fixed_stream_kind(cfg)) {
        case DSD_FIXED_STREAM_NONE: return;
        case DSD_FIXED_STREAM_IQ:
            if (!validate_composed_iq_stream(cfg, section, prefix, diags)) {
                return;
            }
            break;
        case DSD_FIXED_STREAM_IF_AUDIO:
            if (!validate_composed_if_audio(cfg, section, prefix, diags)) {
                return;
            }
            break;
    }
    validate_fixed_stream_unused_keys(cfg, section, prefix, diags);
}

/* A list policy with nothing to list is refused (issue #527): the loader would apply it as off, which the operator did
   not ask for. A list refused on its own line has said so already. */
static void
validate_composed_tone_policy(const dsdneoUserConfig* cfg, const char* section, const char* key,
                              dsdcfg_diagnostics_t* diags) {
    if (!cfg || !diags || !cfg->has_analog || cfg->analog_tone_filter == DSD_TONE_FILTER_OFF
        || cfg->analog_tone_list_refused || dsd_tone_set_count(&cfg->analog_tone_set) > 0) {
        return;
    }
    char msg[128];
    DSD_SNPRINTF(msg, sizeof msg, "tone_filter = %s needs a tone_list of CTCSS tones or DCS codes (e.g. 100.0/D023N)",
                 dsd_tone_filter_mode_name(cfg->analog_tone_filter));
    dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, section ? section : "analog", key ? key : "tone_filter", msg);
}

/* A service name the receive or tone filters reject never shows (issue #637): kept, so a service can be blocked for a
   while, and warned about. */
static void
validate_composed_receive_names(const dsdneoUserConfig* cfg, const char* section, const char* key,
                                dsdcfg_diagnostics_t* diags) {
    if (!cfg || !diags || !cfg->has_receive || cfg->receive_refused) {
        return;
    }
    dsd_scan_option_baseline configured = {};
    configured.receive = cfg->receive;
    if (cfg->has_analog && !cfg->analog_tone_list_refused) {
        configured.tone_filter = cfg->analog_tone_filter;
        configured.tone_set = cfg->analog_tone_set;
    }
    char names[128];
    if (dsd_scan_option_unreachable_names(nullptr, &configured, names, sizeof names) > 0) {
        char msg[192];
        DSD_SNPRINTF(msg, sizeof msg, "service names never shown, the filters reject them: %s", names);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_WARNING, 0, section ? section : "receive", key ? key : "names", msg);
    }
}

/* An IF key in an [input] that does not name source = "ifaudio" itself (issue #947): the section is refused, naming the
   key, as the start and a live load refuse it (dsd_user_config_if_keys_refused_key()). @p prefix is "" for the root's
   [input], "input." for a profile's. */
static void
validate_composed_if_keys(const dsdneoUserConfig* cfg, const char* section, const char* prefix,
                          dsdcfg_diagnostics_t* diags) {
    const char* key = dsd_user_config_if_keys_refused_key(cfg);
    if (key == nullptr) {
        return;
    }
    char name[64];
    DSD_SNPRINTF(name, sizeof name, "%s%s", prefix, key);
    dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, section, name,
                     "an IF audio key belongs to source = \"ifaudio\"; name that source in the same section (a "
                     "profile names it again)");
}

static void
validate_composed_config_base(const dsdneoUserConfig* cfg, dsdcfg_diagnostics_t* diags) {
    validate_composed_trunk_scan_start(cfg, nullptr, diags);
    validate_composed_lrrp_ports(cfg, "mode", "dmr_lrrp_ports", diags);
    validate_composed_udp_comp_ports(cfg, "mode", "dmr_udp_comp_ports", diags);
    validate_composed_scan_max_visit_ms(cfg, "trunking", "scan_max_visit_ms", diags);
    validate_composed_analog_width(cfg, "analog", "nfm_bandwidth_hz", diags);
    validate_composed_am_width(cfg, "analog", "am_bandwidth_hz", diags);
    validate_composed_tone_policy(cfg, "analog", "tone_filter", diags);
    validate_composed_receive_names(cfg, "receive", "names", diags);
    validate_composed_file_path(cfg, "input", "file_path", diags);
    validate_composed_fixed_stream(cfg, "input", "", diags);
    validate_composed_if_keys(cfg, "input", "", diags);
}

/* @p root_if_refused: the root's [input] was refused for an IF key already, which every profile inherits. */
static void
validate_composed_profile_config(const char* profile_name, const dsdneoUserConfig* cfg, int root_if_refused,
                                 dsdcfg_diagnostics_t* diags) {
    char section[64];
    DSD_SNPRINTF(section, sizeof section, "profile.%s", profile_name ? profile_name : "");
    section[sizeof section - 1] = '\0';
    validate_composed_trunk_scan_start(cfg, section, diags);
    validate_composed_lrrp_ports(cfg, section, "mode.dmr_lrrp_ports", diags);
    validate_composed_udp_comp_ports(cfg, section, "mode.dmr_udp_comp_ports", diags);
    validate_composed_scan_max_visit_ms(cfg, section, "trunking.scan_max_visit_ms", diags);
    validate_composed_analog_width(cfg, section, "analog.nfm_bandwidth_hz", diags);
    validate_composed_am_width(cfg, section, "analog.am_bandwidth_hz", diags);
    validate_composed_tone_policy(cfg, section, "analog.tone_filter", diags);
    validate_composed_receive_names(cfg, section, "receive.names", diags);
    validate_composed_file_path(cfg, section, "input.file_path", diags);
    validate_composed_fixed_stream(cfg, section, "input.", diags);
    if (!root_if_refused) {
        validate_composed_if_keys(cfg, section, "input.", diags);
    }
}

static void
validate_composed_config_path(const char* path, dsdcfg_diagnostics_t* diags) {
    if (!path || !diags) {
        return;
    }

    /* The syntax pass reported each too-long section once; these composition loads say nothing of them again. */
    const int warned = user_config_set_section_warnings(0);

    struct restore_warnings {
        int on;

        ~restore_warnings() { (void)user_config_set_section_warnings(on); }
    } const restore{warned};

    dsdneoUserConfig cfg;
    int load_rc = dsd_user_config_load_profile(path, NULL, &cfg);
    if (load_rc != 0) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, "", "", "composed config or included file could not be loaded");
        return;
    }
    validate_composed_config_base(&cfg, diags);
    const int root_if_refused = dsd_user_config_if_keys_refused_key(&cfg) != nullptr;

    const char* names[DSD_CONFIG_VALIDATE_MAX_PROFILES];
    char names_buf[DSD_CONFIG_VALIDATE_PROFILE_BUF_SIZE];
    int omitted = 0;
    int count = dsd_user_config_list_profiles(path, names, names_buf, sizeof names_buf,
                                              DSD_CONFIG_VALIDATE_MAX_PROFILES, &omitted);
    if (count < 0) {
        /* Never OK with every profile's composed check skipped (issue #931). */
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, "", "", "Read error; the profiles could not be listed");
        return;
    }

    for (int i = 0; i < count; i++) {
        load_rc = dsd_user_config_load_profile(path, names[i], &cfg);
        if (load_rc != 0) {
            dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, "", "",
                             "composed profile or included file could not be loaded");
            return;
        }
        validate_composed_profile_config(names[i], &cfg, root_if_refused, diags);
    }
    /* Each composition reopens the file, so the check is bounded; never OK with a profile it did not check (#1043). */
    if (omitted > 0) {
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "%d profile section%s not checked: validation checks at most %d profiles",
                     omitted, omitted == 1 ? "" : "s", DSD_CONFIG_VALIDATE_MAX_PROFILES);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, "", "", msg);
    }
}

static int validate_config_stream_syntax_append(FILE* stream, const char* source_path, int depth,
                                                const char** include_stack, int include_stack_size,
                                                dsdcfg_diagnostics_t* diags);

static void
set_new_diagnostic_sources(dsdcfg_diagnostics_t* diags, int first_index, const char* source_path) {
    if (!diags || !source_path || source_path[0] == '\0') {
        return;
    }
    for (int i = first_index; i < diags->count; i++) {
        if (diags->items[i].source_path[0] == '\0') {
            DSD_SNPRINTF(diags->items[i].source_path, sizeof diags->items[i].source_path, "%s", source_path);
            diags->items[i].source_path[sizeof diags->items[i].source_path - 1] = '\0';
        }
    }
}

static int
validate_included_config_path(const char* path, int directive_line, int depth, const char** include_stack,
                              int include_stack_size, dsdcfg_diagnostics_t* diags) {
    /* @p path is resolved already (dsd_path_resolve_relative_to_file()): opened as named, as the loader opens it. */
    char opened_path[2048];
    FILE* fp = dsd_path_fopen_resolved_read_file(path, opened_path, sizeof opened_path);
    if (!fp) {
        char msg[256];
        DSD_SNPRINTF(msg, sizeof msg, "Cannot open included config '%s': %s", path, strerror(errno));
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, directive_line, "", "include", msg);
        return -1;
    }

    int rc = validate_config_stream_syntax_append(fp, opened_path, depth, include_stack, include_stack_size, diags);
    fclose(fp);
    return rc;
}

static void
validate_include_directive(const char* source_path, const char* requested_path, int directive_line, int depth,
                           const char** include_stack, int include_stack_size, dsdcfg_diagnostics_t* diags) {
    if (!requested_path || requested_path[0] == '\0') {
        return;
    }

    char resolved_path[USER_CONFIG_INCLUDE_PATH_SIZE];
    if (user_config_resolve_include_path(source_path, requested_path, resolved_path, sizeof resolved_path) != 0) {
        const int err = errno;
        char msg[256];
        DSD_SNPRINTF(msg, sizeof msg, "Cannot resolve include '%.128s': %s; the include is skipped", requested_path,
                     user_config_include_unresolved_reason(err));
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, directive_line, "", "include", msg);
        return;
    }
    if (user_config_include_stack_contains_path(include_stack, include_stack_size, resolved_path)) {
        return;
    }
    if (depth >= DSD_USER_CONFIG_MAX_INCLUDE_DEPTH) {
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "include nesting exceeds maximum depth %d", DSD_USER_CONFIG_MAX_INCLUDE_DEPTH);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, directive_line, "", "include", msg);
        return;
    }

    const char* nested_stack[DSD_USER_CONFIG_MAX_INCLUDE_DEPTH + 1];
    int nested_stack_size = 0;
    for (int i = 0; i < include_stack_size && i < DSD_USER_CONFIG_MAX_INCLUDE_DEPTH; i++) {
        nested_stack[nested_stack_size++] = include_stack[i];
    }
    nested_stack[nested_stack_size++] = resolved_path;
    (void)validate_included_config_path(resolved_path, directive_line, depth + 1, nested_stack, nested_stack_size,
                                        diags);
}

namespace {

struct config_validation_scan_t {
    const char* source_path;
    int depth;
    const char** include_stack;
    int include_stack_size;
    char current_section[USER_CONFIG_SECTION_BYTES];
    int is_profile_section;
    int section_ignored; /* under a header whose name is too long: its lines are no section's */
    int scan_includes;
};

} // namespace

static void
set_scan_diagnostic_sources(const config_validation_scan_t* scan, dsdcfg_diagnostics_t* diags, int first_index) {
    if (scan->depth > 0) {
        set_new_diagnostic_sources(diags, first_index, scan->source_path);
    }
}

static int
parse_validation_include(config_validation_scan_t* scan, const char* line, char* include_path,
                         size_t include_path_size) {
    if (!scan->scan_includes) {
        return 0;
    }
    /* The whole line the reader returned, as the loader parses it (process_includes_stream()): only the extracted path
       has a limit of its own (issue #931). */
    std::string include_line(line);
    int rc = user_config_parse_include_directive_line(&include_line[0], include_path, include_path_size);
    DSD_SECURE_ZERO(&include_line[0], include_line.size()); /* the line can hold a credential */
    if (rc == USER_CONFIG_INCLUDE_PATH_TOO_LONG) {
        return rc; /* reported by its line, and the includes after it are read on */
    }
    if (rc < 0) {
        scan->scan_includes = 0;
        return 0;
    }
    return rc;
}

static void
validate_config_stream_line(char* line, int line_num, config_validation_scan_t* scan, dsdcfg_diagnostics_t* diags) {
    char include_path[USER_CONFIG_INCLUDE_PATH_SIZE];
    int include_parse_rc = parse_validation_include(scan, line, include_path, sizeof include_path);
    char* p = user_config_trim_ascii_whitespace(line);
    if (p[0] == '\0' || p[0] == '#' || p[0] == ';') {
        return;
    }

    if (p[0] == '[') {
        int first_diag = diags->count;
        const int ignored = handle_section_header(p, line_num, scan->current_section, sizeof scan->current_section,
                                                  &scan->is_profile_section, diags);
        if (ignored >= 0) {
            scan->section_ignored = ignored;
        }
        set_scan_diagnostic_sources(scan, diags, first_diag);
        return;
    }

    user_config_strip_inline_comment(p);
    p = user_config_trim_ascii_whitespace(p);
    if (p[0] == '\0') {
        return;
    }

    int first_diag = diags->count;
    /* Under a section the loader ignores, a key is no section's. (An include there is read by neither: includes are
       read only before the first section header.) */
    if (!scan->section_ignored) {
        validate_config_line(p, line_num, scan->current_section, scan->is_profile_section, diags);
    }
    set_scan_diagnostic_sources(scan, diags, first_diag);
    if (include_parse_rc == USER_CONFIG_INCLUDE_PATH_TOO_LONG) {
        first_diag = diags->count;
        char msg[128];
        DSD_SNPRINTF(msg, sizeof msg, "Include path is longer than %zu bytes; the include is skipped",
                     sizeof include_path - 1U);
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, "", "include", msg);
        set_scan_diagnostic_sources(scan, diags, first_diag);
        return;
    }
    if (include_parse_rc <= 0) {
        return;
    }

    first_diag = diags->count;
    validate_include_directive(scan->source_path, include_path, line_num, scan->depth, scan->include_stack,
                               scan->include_stack_size, diags);
    set_scan_diagnostic_sources(scan, diags, first_diag);
}

static int
validate_config_stream_syntax_append(FILE* stream, const char* source_path, int depth, const char** include_stack,
                                     int include_stack_size, dsdcfg_diagnostics_t* diags) {
    if (!diags) {
        return -1;
    }
    int errors_before = diags->error_count;
    if (!stream) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, "", "", "No config stream provided");
        return -1;
    }

    if (fseek(stream, 0L, SEEK_SET) != 0) {
        int first_diag = diags->count;
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, "", "", "Cannot seek config stream");
        config_validation_scan_t scan = {};
        scan.source_path = source_path;
        scan.depth = depth;
        set_scan_diagnostic_sources(&scan, diags, first_diag);
        return -1;
    }

    user_config_line_buffer line_buffer;
    char* const line = line_buffer.text;
    config_validation_scan_t scan = {};
    scan.source_path = source_path;
    scan.depth = depth;
    scan.include_stack = include_stack;
    scan.include_stack_size = include_stack_size;
    scan.scan_includes = 1;
    int line_num = 0;

    int invalid = 0;
    int got = 0;
    while ((got = user_config_read_line(stream, line, sizeof line_buffer.text, &invalid)) > 0) {
        line_num++;
        if (invalid) {
            /* Never quoted, nor any part of it read as a key: it can be a credential (issue #931). Reported against
               the file it is in, an included one too. */
            char msg[256];
            DSD_SNPRINTF(msg, sizeof msg,
                         "Line is longer than %zu bytes or holds a NUL byte; the loader ignores it whole, but one of a "
                         "key it holds whole (an audio device, a host or address, a SoapySDR key, the DMR port lists, "
                         "the RadioReference account) fails the whole load",
                         sizeof line_buffer.text - 1U);
            const int first_diag = diags->count;
            dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num, "", "", msg);
            set_scan_diagnostic_sources(&scan, diags, first_diag);
            continue;
        }
        validate_config_stream_line(line, line_num, &scan, diags);
    }
    if (got < 0) {
        /* As the loader does, the file counts as unreadable: nothing of the partial line was checked. */
        const int first_diag = diags->count;
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, line_num + 1, "", "", "Read error; the file cannot be loaded");
        set_scan_diagnostic_sources(&scan, diags, first_diag);
    }

    return diags->error_count > errors_before ? -1 : 0;
}

int
dsd_user_config_validate(const char* path, dsdcfg_diagnostics_t* diags) {
    if (!diags) {
        return -1;
    }

    dsdcfg_diags_init(diags);

    if (!path || !*path) {
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, "", "", "No config path provided");
        return -1;
    }

    char opened_path[2048];
    FILE* fp = dsd_path_fopen_user_read_file(path, opened_path, sizeof opened_path);
    if (!fp) {
        char msg[256];
        DSD_SNPRINTF(msg, sizeof msg, "Cannot open file: %s", strerror(errno));
        dsdcfg_diags_add(diags, DSDCFG_DIAG_ERROR, 0, "", "", msg);
        return -1;
    }

    const char* include_stack[1] = {opened_path};
    int rc = validate_config_stream_syntax_append(fp, opened_path, 0, include_stack, 1, diags);
    fclose(fp);
    if (rc == 0) {
        validate_composed_config_path(path, diags);
    }
    /* A diagnostic that could not be kept fails the validation, whatever its level (issue #1043). */
    return (diags->error_count > 0 || diags->dropped > 0) ? -1 : rc;
}

int
dsd_user_config_fixed_stream_kind(const dsdneoUserConfig* cfg) {
    if (cfg == nullptr) {
        return DSD_FIXED_STREAM_NONE;
    }
    if (input_is_iq_stream(cfg)) {
        return DSD_FIXED_STREAM_IQ;
    }
    return input_is_if_audio(cfg) ? DSD_FIXED_STREAM_IF_AUDIO : DSD_FIXED_STREAM_NONE;
}

int
dsd_user_config_fixed_stream_refused_key(const dsdneoUserConfig* cfg, const char** section, const char** key) {
    if (cfg == nullptr) {
        return 0;
    }
    /* The fixed live stream rows are the ones with a turn_off, first broken in table order: trunking before the -Y
       scanner it outranks, then a trunk scan. */
    const trunk_scan_start_rule* broken =
        std::find_if(std::begin(k_trunk_scan_start_rules), std::end(k_trunk_scan_start_rules),
                     [cfg](const trunk_scan_start_rule& rule) { return rule.turn_off != nullptr && rule.breaks(cfg); });
    if (broken == std::end(k_trunk_scan_start_rules)) {
        return 0;
    }
    if (section != nullptr) {
        *section = broken->section;
    }
    if (key != nullptr) {
        *key = broken->key;
    }
    return 1;
}

void
dsd_user_config_turn_off_beside_fixed_stream(dsdneoUserConfig* cfg) {
    if (cfg == nullptr) {
        return;
    }
    /* Until no stream rule breaks: turning trunking off can leave the -Y scanner it outranked running. */
    bool turned = true;
    while (turned) {
        turned = false;
        for (const trunk_scan_start_rule& rule : k_trunk_scan_start_rules) {
            if (rule.turn_off != nullptr && rule.breaks(cfg)) {
                rule.turn_off(cfg);
                turned = true;
            }
        }
    }
}

int
dsd_user_config_check_trunk_scan_startable(const dsdneoUserConfig* cfg, const dsdneoUserConfig* before, char* why,
                                           size_t why_size) {
    if (why != nullptr && why_size > 0U) {
        why[0] = '\0';
    }
    if (cfg == nullptr) {
        return -1;
    }
    /* The first rule @p cfg breaks that @p before did not. */
    const trunk_scan_start_rule* broken =
        std::find_if(std::begin(k_trunk_scan_start_rules), std::end(k_trunk_scan_start_rules),
                     [cfg, before](const trunk_scan_start_rule& rule) {
                         return rule.breaks(cfg) && (before == nullptr || !rule.breaks(before));
                     });
    if (broken == std::end(k_trunk_scan_start_rules)) {
        return 0;
    }
    if (why != nullptr && why_size > 0U) {
        (void)trunk_scan_rule_message(*broken, cfg, why, why_size);
    }
    return -1;
}
