// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Environment variable helpers for menu subsystem.
 *
 * This header is internal to src/ui/terminal/ and should NOT be installed.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_MENU_ENV_H_
#define DSD_NEO_SRC_UI_TERMINAL_MENU_ENV_H_

#include <dsd-neo/platform/c_numeric.h>
#include <stddef.h>

// Common helpers to get/set numeric env values with defaults.
double env_get_double(const char* name, double defv);
void env_set_int(const char* name, int v);
/* Writes the shortest text that reads back as the same double, in the "C" locale. */
void env_set_double(const char* name, double v);

/* After changing env-backed runtime config, re-parse it and ask the decoder to apply it to its options: 0, or -1 when
   no new runtime config could be published (the one in force stays, and the decoder is asked for nothing). */
int env_reparse_runtime_cfg(void);

/* What a checked edit of a numeric row did (issue #1037). */
typedef enum {
    ENV_EDIT_APPLIED = 0,   /* written and published: the runtime config in force holds it */
    ENV_EDIT_OUT_OF_RANGE,  /* refused before writing (or a name with no range): the setting is unchanged */
    ENV_EDIT_NOT_WRITTEN,   /* the session store refused the write: the setting is unchanged */
    ENV_EDIT_NOT_PUBLISHED, /* written, but no new runtime config could be published: the one in force stays */
    ENV_EDIT_UNCHANGED,     /* the default an unset variable already gives: nothing written, the variable stays unset */
} env_edit_result;

/* Whether the setting in force is the value edited: written and published, or the unchanged default. */
static inline int
env_edit_took(env_edit_result r) {
    return r == ENV_EDIT_APPLIED || r == ENV_EDIT_UNCHANGED;
}

/*
 * The edit of a terminal numeric row backed by @p name (DSD_NEO_P25_VC_GRACE, DSD_NEO_P25P1_ERR_HOLD_PCT,
 * DSD_NEO_P25P1_ERR_HOLD_S, DSD_NEO_AUTO_PPM_SNR_DB, DSD_NEO_AUTO_PPM_PWR_DB, DSD_NEO_AUTO_PPM_ZEROLOCK_PPM): checked
 * against the range the runtime config reads the variable with before anything is written, written as text that reads
 * back as the same double, then published at once (env_reparse_runtime_cfg()). The default an unset variable gives
 * (the value its prompt opened on) is not written: ENV_EDIT_UNCHANGED. Any result env_edit_took() refuses leaves a
 * sentence for the status line in @p why.
 */
env_edit_result env_edit_double(const char* name, double v, char* why, size_t why_size);
/* As env_edit_double(), for DSD_NEO_AUTO_PPM_ZEROLOCK_HZ, DSD_NEO_TCP_PREBUF_MS, DSD_NEO_TCP_RCVBUF and
   DSD_NEO_TCP_RCVTIMEO; for the last two, 0 drops the session's value, so the default applies. */
env_edit_result env_edit_int(const char* name, int v, char* why, size_t why_size);

/*
 * @p value for the labels of env-backed rows: dsd_format_double_round_trip_c()'s text, which reads back as the same
 * double in the "C" locale, with either zero as "0" (issue #669: no negative zero). Header-only so that the labels,
 * which are built and tested without this module, use it.
 */
static inline void
env_number_text(char* out, size_t out_size, double value) {
    if (out == NULL || out_size == 0U) {
        return;
    }
    if (dsd_double_kind_of(value, NULL) == DSD_DOUBLE_ZERO) {
        out[0] = '0';
        out[out_size > 1U ? 1U : 0U] = '\0';
        return;
    }
    if (dsd_format_double_round_trip_c(out, out_size, value) < 0) {
        out[0] = '\0';
    }
}

#endif /* DSD_NEO_SRC_UI_TERMINAL_MENU_ENV_H_ */
