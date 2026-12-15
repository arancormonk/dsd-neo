// SPDX-License-Identifier: GPL-3.0-or-later
#include <ctype.h>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/freq_parse.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/squelch.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    const char* key;
    size_t offset;
    int maximum;
    int boolean;
} airspy_integer_setting;

#define AIRSPY_INT(name, max_value, is_bool) {"airspy_" #name, offsetof(dsd_airspy_config, name), max_value, is_bool}
static const airspy_integer_setting integer_settings[] = {
    AIRSPY_INT(sensitivity_gain, 21, 0), AIRSPY_INT(linearity_gain, 21, 0), AIRSPY_INT(lna_gain, 15, 0),
    AIRSPY_INT(mixer_gain, 15, 0),       AIRSPY_INT(vga_gain, 15, 0),       AIRSPY_INT(lna_agc, 1, 1),
    AIRSPY_INT(mixer_agc, 1, 1),         AIRSPY_INT(bias_tee, 1, 1)};
#undef AIRSPY_INT

static int
serial_valid(const char serial[17]) {
    if (serial[16] != '\0') {
        return 0;
    }
    size_t n = strlen(serial);
    if (n != 0 && n != 16) {
        return 0;
    }
    for (size_t i = 0; i < n; ++i) {
        if (!isxdigit((unsigned char)serial[i])) {
            return 0;
        }
    }
    return 1;
}

uint32_t
dsd_airspy_config_refused_keys(const dsd_airspy_config* c) {
    if (!c) {
        return 1U;
    }
    uint32_t refused = 0U;
    if (!serial_valid(c->serial)) {
        refused |= 1U;
    }
    if (c->gain_mode < 0 || c->gain_mode > 2) {
        refused |= 1U << 1;
    }
    if (c->sample_rate && (c->sample_rate < 225000 || c->sample_rate > DSD_AIRSPY_MAX_RATE)) {
        refused |= 1U << 2;
    }
    for (size_t i = 0; i < sizeof integer_settings / sizeof integer_settings[0]; ++i) {
        const int value = *(const int*)((const char*)c + integer_settings[i].offset);
        if (value < 0 || value > integer_settings[i].maximum) {
            refused |= 1U << (3U + i);
        }
    }
    return refused;
}

const char*
dsd_airspy_config_refused_key_name(uint32_t keys) {
    if (keys & 1U) {
        return "airspy_serial";
    }
    if (keys & (1U << 1)) {
        return "airspy_gain_mode";
    }
    if (keys & (1U << 2)) {
        return "airspy_sample_rate";
    }
    for (size_t i = 0; i < sizeof integer_settings / sizeof integer_settings[0]; ++i) {
        if (keys & (1U << (3U + i))) {
            return integer_settings[i].key;
        }
    }
    return NULL;
}

const char*
dsd_airspy_config_refused_key(const dsd_airspy_config* c) {
    return dsd_airspy_config_refused_key_name(dsd_airspy_config_refused_keys(c));
}

int
dsd_airspy_config_valid(const dsd_airspy_config* c) {
    return dsd_airspy_config_refused_key(c) == NULL;
}

int
dsd_airspy_config_serial_valid(const dsd_airspy_config* c) {
    return c != NULL && (dsd_airspy_config_refused_keys(c) & 1U) == 0U;
}

int
dsd_airspy_config_settings_valid(const dsd_airspy_config* c) {
    return c != NULL && (dsd_airspy_config_refused_keys(c) & ~1U) == 0U;
}

static int
set_integer(dsd_airspy_config* c, const char* key, const char* value) {
    for (size_t i = 0; i < sizeof integer_settings / sizeof integer_settings[0]; ++i) {
        const airspy_integer_setting* setting = &integer_settings[i];
        if (strcmp(setting->key, key) != 0) {
            continue;
        }
        int parsed = 0;
        if (setting->boolean
            && (dsd_strcasecmp(value, "true") == 0 || dsd_strcasecmp(value, "on") == 0
                || dsd_strcasecmp(value, "yes") == 0)) {
            parsed = 1;
        } else if (setting->boolean
                   && (dsd_strcasecmp(value, "false") == 0 || dsd_strcasecmp(value, "off") == 0
                       || dsd_strcasecmp(value, "no") == 0)) {
            parsed = 0;
        } else if (dsd_parse_int_strict(value, 10, 0, setting->maximum, &parsed) != 0) {
            return -1;
        }
        *(int*)((char*)c + setting->offset) = parsed;
        return 0;
    }
    return -1;
}

static int
set_mode(dsd_airspy_config* c, const char* value) {
    const char* modes[] = {"sensitivity", "linearity", "manual"};
    for (int i = 0; i < 3; ++i) {
        if (dsd_strcasecmp(value, modes[i]) == 0) {
            c->gain_mode = i;
            return 0;
        }
    }
    return -1;
}

int
dsd_airspy_config_set(dsd_airspy_config* cfg, const char* key, const char* value) {
    if (!cfg || !key || !value) {
        return -1;
    }
    dsd_airspy_config c = *cfg;
    if (strcmp(key, "airspy_serial") == 0) {
        if (strlen(value) > 16) {
            return -1;
        }
        DSD_SNPRINTF(c.serial, sizeof c.serial, "%s", value);
    } else if (strcmp(key, "airspy_gain_mode") == 0) {
        if (set_mode(&c, value) != 0) {
            return -1;
        }
    } else if (strcmp(key, "airspy_sample_rate") == 0) {
        int rate = 0;
        if (dsd_strcasecmp(value, "auto") != 0 && dsd_parse_int_strict(value, 10, 0, DSD_AIRSPY_MAX_RATE, &rate) != 0) {
            return -1;
        }
        c.sample_rate = (uint32_t)rate;
    } else if (set_integer(&c, key, value) != 0) {
        return -1;
    }
    if (!dsd_airspy_config_valid(&c)) {
        return -1;
    }
    *cfg = c;
    return 0;
}

/* @p c's keys, airspy_serial as @p serial. */
static void
render_airspy_keys(FILE* out, const dsd_airspy_config* c, const char* serial) {
    const char* modes[] = {"sensitivity", "linearity", "manual"};
    DSD_FPRINTF(out, "airspy_serial = \"%s\"\nairspy_sample_rate = %u\nairspy_gain_mode = \"%s\"\n", serial,
                c->sample_rate, modes[c->gain_mode]);
    DSD_FPRINTF(out,
                "airspy_sensitivity_gain = %d\nairspy_linearity_gain = %d\nairspy_lna_gain = %d\n"
                "airspy_mixer_gain = %d\nairspy_vga_gain = %d\nairspy_lna_agc = %s\n"
                "airspy_mixer_agc = %s\nairspy_bias_tee = %s\n",
                c->sensitivity_gain, c->linearity_gain, c->lna_gain, c->mixer_gain, c->vga_gain,
                c->lna_agc ? "true" : "false", c->mixer_agc ? "true" : "false", c->bias_tee ? "true" : "false");
}

void
dsd_airspy_config_render(FILE* out, const dsd_airspy_config* c) {
    if (!out || !dsd_airspy_config_valid(c)) {
        return;
    }
    render_airspy_keys(out, c, c->serial);
}

void
dsd_airspy_config_render_refused(FILE* out, const dsd_airspy_config* c, const char* serial_marker) {
    if (!out || !serial_marker) {
        return;
    }
    if (!dsd_airspy_config_valid(c)) {
        DSD_FPRINTF(out, "airspy_serial = \"%s\"\n", serial_marker);
        return;
    }
    render_airspy_keys(out, c, serial_marker);
}

typedef struct {
    uint32_t hz;
    int bw;
    dsd_squelch_setting squelch;
    int volume;
    int bw_set;           /* the spec carries a bandwidth field */
    int squelch_explicit; /* the spec carries a squelch field other than 0 (issue #899) */
} airspy_tuning;

/* The DSP bandwidth an Airspy runs @p bw at: @p bw when it is a selectable one, which an Airspy runs as an RTL-SDR does
   (the live rate step lands its capture rate on it exactly, issue #806), otherwise the default, with a warning. */
static int
airspy_dsp_bandwidth(int bw) {
    if (dsd_analog_rtl_dsp_bw_is_selectable(bw)) {
        return bw;
    }
    LOG_WARN("Airspy bandwidth %d kHz is unsupported; using %d kHz.\n", bw, DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ);
    return DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ;
}

static void
parse_airspy_bandwidth(const char* text, airspy_tuning* tuning) {
    int bw = 0;
    tuning->bw_set = 1;
    if (dsd_parse_int_strict(text, 10, INT_MIN, INT_MAX, &bw) != 0) {
        LOG_WARN("Airspy bandwidth '%s' is unsupported; using %d kHz.\n", text, DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ);
        tuning->bw = DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ;
        return;
    }
    tuning->bw = airspy_dsp_bandwidth(bw);
}

/* The squelch field as --squelch reads it (issue #899 B14: a linear power over 300 was refused, and a field it cannot
   read kept the squelch with a warning): one it refuses refuses the spec. An empty field leaves the squelch. */
static int
parse_airspy_squelch(const char* text, airspy_tuning* tuning) {
    if (text[0] == '\0') {
        return 0;
    }
    tuning->squelch_explicit = strcmp(text, "0") != 0;
    return dsd_spec_squelch_field_parse("airspy:", text, &tuning->squelch);
}

static void
parse_airspy_volume(const char* text, airspy_tuning* tuning) {
    int volume = 0;
    if (dsd_parse_int_strict(text, 10, INT_MIN, INT_MAX, &volume) != 0) {
        LOG_WARN("Invalid Airspy volume '%s'; keeping previous/default value.\n", text);
        return;
    }
    if (volume < 0 || volume > 3) {
        LOG_WARN("Airspy volume '%s' is outside 0–3; clamping.\n", text);
    }
    tuning->volume = volume < 0 ? 0 : (volume > 3 ? 3 : volume);
}

static int
parse_airspy_tuning(char* text, airspy_tuning* tuning) {
    char* fields[4];
    size_t count = 0;
    while (text) {
        if (count == 4) {
            return -1;
        }
        fields[count++] = text;
        text = strchr(text, ':');
        if (text) {
            *text++ = '\0';
        }
    }
    if (!count) {
        return -1;
    }
    tuning->hz = dsd_parse_freq_hz(fields[0]);
    if (tuning->hz < 24000000U || tuning->hz > 1700000000U) {
        LOG_ERROR("Invalid Airspy frequency '%s': expected 24–1700 MHz.\n", fields[0]);
        return -1;
    }
    if (count > 1) {
        parse_airspy_bandwidth(fields[1], tuning);
    }
    if (count > 2 && parse_airspy_squelch(fields[2], tuning) != 0) {
        return -1;
    }
    if (count > 3) {
        parse_airspy_volume(fields[3], tuning);
    }
    return 0;
}

/* The squelch the session runs apart from an analog default in force (issue #899): what a spec without a squelch field
   keeps. */
static dsd_squelch_setting
airspy_configured_squelch(const dsd_opts* opts) {
    double level = 0.0;
    int mode = DSD_SQUELCH_MODE_LEVEL;
    int margin_db = DSD_SQUELCH_MARGIN_DEFAULT_DB;
    dsd_squelch_configured_fields(opts, &level, &mode, &margin_db);
    return dsd_squelch_mode_is_dynamic(mode) ? dsd_squelch_setting_dynamic(mode, margin_db)
                                             : dsd_squelch_setting_of_level(level);
}

/* The spec's squelch, which --squelch wins over; as an rtl: spec's field, one other than 0 is a squelch someone chose
   (issue #899). */
static void
airspy_store_squelch(dsd_opts* opts, const airspy_tuning* tuning) {
    if (opts->rtl_squelch_cli_set) {
        return;
    }
    if (tuning->squelch_explicit) {
        dsd_squelch_analog_default_end(opts);
    }
    dsd_squelch_setting_store(opts, &tuning->squelch);
}

int
dsd_normalize_airspy_input_spec(dsd_opts* opts) {
    if (!opts || !dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)) {
        return 0;
    }
    int serial_error = opts->airspy_config_error;
    dsd_airspy_config cfg = opts->airspy;
    char spec[sizeof opts->audio_in_dev];
    DSD_SNPRINTF(spec, sizeof spec, "%s", opts->audio_in_dev);
    char* tail = strchr(spec, ':');
    airspy_tuning tuning = {opts->rtlsdr_center_freq,
                            opts->rtl_dsp_bw_khz,
                            airspy_configured_squelch(opts),
                            opts->rtl_volume_multiplier,
                            0,
                            0};
    if (tail) {
        ++tail;
        if (strncmp(tail, "serial=", 7) == 0) {
            char* freq = strchr(tail, ':');
            if (freq) {
                *freq++ = '\0';
            }
            if (dsd_airspy_config_set(&cfg, "airspy_serial", tail + 7) != 0 || !cfg.serial[0]) {
                LOG_ERROR("Invalid airspy_serial '%s': expected 16 hexadecimal digits.\n", tail + 7);
                return -1;
            }
            serial_error = 0;
            tail = freq;
        }
        if (tail) {
            if (parse_airspy_tuning(tail, &tuning) != 0) {
                return -1;
            }
        }
    }
    if (serial_error) {
        LOG_ERROR("Invalid airspy_serial in config; override with --airspy-serial or -i airspy:serial=... .\n");
        return -1;
    }
    if (!dsd_airspy_config_valid(&cfg)) {
        return -1;
    }
    opts->airspy_config_error = 0;
    opts->airspy = cfg;
    opts->rtlsdr_center_freq = tuning.hz;
    /* A spec without a bandwidth field runs the one in force: another input's, or a decode preset's (-fT's 72 kHz). */
    opts->rtl_dsp_bw_khz = airspy_dsp_bandwidth(tuning.bw);
    if (tuning.bw_set) {
        opts->rtl_dsp_bw_source = DSD_RTL_DSP_BW_SOURCE_EXPLICIT;
    }
    airspy_store_squelch(opts, &tuning);
    opts->rtl_volume_multiplier = tuning.volume;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtltcp_enabled = 0;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "airspy%s%s", cfg.serial[0] ? ":serial=" : "",
                 cfg.serial);
    return 0;
}
