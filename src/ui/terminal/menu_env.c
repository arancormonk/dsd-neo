// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Environment variable helpers for menu subsystem.
 */

#include "menu_env.h"
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"

static double
parse_double_with_default(const char* text, double defv) {
    if (!text || *text == '\0') {
        return defv;
    }
    /* The "C" locale's '.', as the runtime reads its overrides (issue #1037); the whole text, zero or normal. */
    char* end = NULL;
    errno = 0;
    const double value = dsd_strtod_c(text, &end);
    const dsd_double_kind kind = dsd_double_kind_of(value, NULL);
    if (errno != 0 || end == text || *end != '\0' || (kind != DSD_DOUBLE_ZERO && kind != DSD_DOUBLE_NORMAL)) {
        return 0.0;
    }
    return value;
}

double
env_get_double(const char* name, double defv) {
    char text[64];
    const char* v = dsd_env_read(name, text, sizeof text);
    return parse_double_with_default(v, defv);
}

void
env_set_int(const char* name, int v) {
    char buf[64];
    DSD_SNPRINTF(buf, sizeof buf, "%d", v);
    if (dsd_env_set(DSD_ENV_LAYER_SESSION, name, buf) != 0) {
        LOG_WARN("Could not set %s: too many variables changed\n", name);
    }
}

void
env_set_double(const char* name, double v) {
    char buf[64];
    /* The text the runtime reads back as @p v, in the "C" locale whatever the host's (issue #1037). */
    if (dsd_format_double_round_trip_c(buf, sizeof buf, v) < 0) {
        LOG_WARN("Could not set %s: the value cannot be written as a number here\n", name);
        return;
    }
    if (dsd_env_set(DSD_ENV_LAYER_SESSION, name, buf) != 0) {
        LOG_WARN("Could not set %s: too many variables changed\n", name);
    }
}

/* The re-parse publishes an immutable config (safe on this thread); the decoder applies its options fields to the
   options it owns when the command reaches it, so the menu never writes them. A refresh that cannot publish asks the
   decoder for nothing: the config in force is still the earlier one. */
int
env_reparse_runtime_cfg(void) {
    if (dsd_neo_config_init_checked() != 0) {
        return -1;
    }
    (void)dsd_app_command_action(DSD_APP_CMD_RUNTIME_CONFIG_APPLY);
    return 0;
}

/* The terminal's numeric rows and the range src/runtime/config.cpp reads each variable with: a value outside it would
   be written, then read back as the default with no word (issue #1037). UI_MENU_ENV checks each row's bounds against
   the runtime config. Each row also names the config field that holds the setting and its _is_set flag, so accepting
   the default a prompt opened on leaves an unset variable unset. */
#define ENV_EDIT_FIELD(value, set) offsetof(dsdneoRuntimeConfig, value), offsetof(dsdneoRuntimeConfig, set)

static const struct {
    const char* name;
    const char* what;  /* the row, as the status line names it */
    const char* range; /* the range, as the status line states it */
    double lo;
    double hi;
    int zero_clears; /* 0 drops the session's value, so the variable reads unset and the default applies */
    int is_int;      /* the field is an int, not a double */
    size_t value_at; /* the field in dsdneoRuntimeConfig */
    size_t set_at;   /* its _is_set flag */
} k_env_edit_rows[] = {
    {"DSD_NEO_P25_VC_GRACE", "VC grace", "0..10 s", 0.0, 10.0, 0, 0,
     ENV_EDIT_FIELD(p25_vc_grace_s, p25_vc_grace_is_set)},
    {"DSD_NEO_P25P1_ERR_HOLD_PCT", "Phase 1 error hold", "0..100%", 0.0, 100.0, 0, 0,
     ENV_EDIT_FIELD(p25p1_err_hold_pct, p25p1_err_hold_pct_is_set)},
    {"DSD_NEO_P25P1_ERR_HOLD_S", "Phase 1 error hold time", "0..120 s", 0.0, 120.0, 0, 0,
     ENV_EDIT_FIELD(p25p1_err_hold_s, p25p1_err_hold_s_is_set)},
    {"DSD_NEO_AUTO_PPM_SNR_DB", "Auto-PPM SNR threshold", "0..60 dB", 0.0, 60.0, 0, 0,
     ENV_EDIT_FIELD(auto_ppm_snr_db, auto_ppm_snr_db_is_set)},
    {"DSD_NEO_AUTO_PPM_PWR_DB", "Auto-PPM minimum power", "0 dB or less", -DBL_MAX, 0.0, 0, 0,
     ENV_EDIT_FIELD(auto_ppm_pwr_db, auto_ppm_pwr_db_is_set)},
    {"DSD_NEO_AUTO_PPM_ZEROLOCK_PPM", "Auto-PPM zero-lock PPM", "0..2", 0.0, 2.0, 0, 0,
     ENV_EDIT_FIELD(auto_ppm_zerolock_ppm, auto_ppm_zerolock_ppm_is_set)},
    {"DSD_NEO_AUTO_PPM_ZEROLOCK_HZ", "Auto-PPM zero-lock Hz", "10..500 Hz", 10.0, 500.0, 0, 1,
     ENV_EDIT_FIELD(auto_ppm_zerolock_hz, auto_ppm_zerolock_hz_is_set)},
    {"DSD_NEO_TCP_PREBUF_MS", "rtl_tcp prebuffer", "5..1000 ms", 5.0, 1000.0, 0, 1,
     ENV_EDIT_FIELD(tcp_prebuf_ms, tcp_prebuf_ms_is_set)},
    {"DSD_NEO_TCP_RCVBUF", "rtl_tcp SO_RCVBUF", "0 (default) or a positive byte count", 1.0, (double)INT_MAX, 1, 1,
     ENV_EDIT_FIELD(tcp_rcvbuf_bytes, tcp_rcvbuf_is_set)},
    {"DSD_NEO_TCP_RCVTIMEO", "rtl_tcp SO_RCVTIMEO", "0 (default) or 100..60000 ms", 100.0, 60000.0, 1, 1,
     ENV_EDIT_FIELD(tcp_rcvtimeo_ms, tcp_rcvtimeo_is_set)},
};

#undef ENV_EDIT_FIELD

/* Whether the row's variable is unset (or holds a value the runtime refused) and @p v is the default the runtime uses
   for it: the value its prompt opened on. Writing it would set the variable, which another reader can tell from the
   default (an explicit DSD_NEO_TCP_RCVTIMEO also sets rigctl's timeout, whose own default is 1500 ms). */
static int
env_edit_is_unset_default(int row, double v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (cfg == NULL) {
        return 0;
    }
    const unsigned char* base = (const unsigned char*)cfg;
    int set = 0;
    DSD_MEMCPY(&set, base + k_env_edit_rows[row].set_at, sizeof set);
    if (set) {
        return 0;
    }
    double in_force = 0.0;
    if (k_env_edit_rows[row].is_int) {
        int iv = 0;
        DSD_MEMCPY(&iv, base + k_env_edit_rows[row].value_at, sizeof iv);
        in_force = (double)iv;
    } else {
        DSD_MEMCPY(&in_force, base + k_env_edit_rows[row].value_at, sizeof in_force);
    }
    return dsd_double_same_bits(in_force, v);
}

static int
env_edit_row(const char* name) {
    for (size_t i = 0; name != NULL && i < sizeof k_env_edit_rows / sizeof k_env_edit_rows[0]; i++) {
        if (strcmp(k_env_edit_rows[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* Whether @p v is a value the row takes. Infinities, NaN and subnormals (which the runtime's reader refuses) are told
   by their bits, never by a comparison, which fast-math may fold; the range test is written so NaN would fail it as
   well. */
static int
env_edit_in_range(int row, double v) {
    const dsd_double_kind kind = dsd_double_kind_of(v, NULL);
    if (kind != DSD_DOUBLE_ZERO && kind != DSD_DOUBLE_NORMAL) {
        return 0;
    }
    return v >= k_env_edit_rows[row].lo && v <= k_env_edit_rows[row].hi;
}

/* The status line's sentences lead with what happened, so the menu's two status rows at its narrowest keep it all. */
static env_edit_result
env_edit_text(int row, const char* text, char* why, size_t why_size) {
    const char* name = k_env_edit_rows[row].name;
    if (dsd_env_set(DSD_ENV_LAYER_SESSION, name, text) != 0) {
        /* EINVAL: a name the store refuses; ENOMEM: a full table or no memory. */
        DSD_SNPRINTF(why, why_size, "Not set (%s): %s",
                     errno == EINVAL ? "invalid variable name" : "too many variables changed",
                     k_env_edit_rows[row].what);
        return ENV_EDIT_NOT_WRITTEN;
    }
    if (env_reparse_runtime_cfg() != 0) {
        DSD_SNPRINTF(why, why_size, "Not applied (out of memory): %s", k_env_edit_rows[row].what);
        return ENV_EDIT_NOT_PUBLISHED;
    }
    return ENV_EDIT_APPLIED;
}

static env_edit_result
env_edit_refuse(int row, const char* name, char* why, size_t why_size) {
    if (row < 0) {
        DSD_SNPRINTF(why, why_size, "Refused: %s has no terminal range", name ? name : "(null)");
    } else {
        DSD_SNPRINTF(why, why_size, "Refused: %s must be %s", k_env_edit_rows[row].what, k_env_edit_rows[row].range);
    }
    return ENV_EDIT_OUT_OF_RANGE;
}

env_edit_result
env_edit_double(const char* name, double v, char* why, size_t why_size) {
    const int row = env_edit_row(name);
    if (row < 0 || !env_edit_in_range(row, v)) {
        return env_edit_refuse(row, name, why, why_size);
    }
    if (env_edit_is_unset_default(row, v)) {
        return ENV_EDIT_UNCHANGED;
    }
    char text[40];
    /* The text the runtime reads back as @p v, in the "C" locale (issue #1037). */
    if (dsd_format_double_round_trip_c(text, sizeof text, v) < 0) {
        DSD_SNPRINTF(why, why_size, "Not set (no number text for it here): %s", k_env_edit_rows[row].what);
        return ENV_EDIT_NOT_WRITTEN;
    }
    return env_edit_text(row, text, why, why_size);
}

env_edit_result
env_edit_int(const char* name, int v, char* why, size_t why_size) {
    const int row = env_edit_row(name);
    if (row >= 0 && v == 0 && k_env_edit_rows[row].zero_clears) {
        return env_edit_text(row, "", why, why_size); /* an empty value reads as unset */
    }
    if (row < 0 || !env_edit_in_range(row, (double)v)) {
        return env_edit_refuse(row, name, why, why_size);
    }
    if (env_edit_is_unset_default(row, (double)v)) {
        return ENV_EDIT_UNCHANGED;
    }
    char text[16];
    DSD_SNPRINTF(text, sizeof text, "%d", v);
    return env_edit_text(row, text, why, why_size);
}
