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
#include <dsd-neo/core/parse.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include "dsd-neo/core/safe_api.h"

static int
parse_int_with_default(const char* text, int defv) {
    if (!text || *text == '\0') {
        return defv;
    }
    int value = 0;
    if (dsd_parse_int_strict(text, 10, INT_MIN, INT_MAX, &value) != 0) {
        return 0;
    }
    return value;
}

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

int
env_get_int(const char* name, int defv) {
    char text[64];
    const char* v = dsd_env_read(name, text, sizeof text);
    return parse_int_with_default(v, defv);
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
   options it owns when the command reaches it, so the menu never writes them. */
void
env_reparse_runtime_cfg(void) {
    dsd_neo_config_init();
    (void)dsd_app_command_action(DSD_APP_CMD_RUNTIME_CONFIG_APPLY);
}
