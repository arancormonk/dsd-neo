// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief dsd_managed_refusal() in a sentence of the status line, which has two rows.
 *
 * This header is internal to src/ui/terminal/ and should NOT be installed.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_UI_REFUSAL_H_
#define DSD_NEO_SRC_UI_TERMINAL_UI_REFUSAL_H_

#include <dsd-neo/runtime/log.h>
#include <string.h>

/** @brief @p refusal when it is short enough for that. A long one goes to the log, and the sentence says so. */
static inline const char*
ui_refusal_said(const char* refusal) {
    if (strlen(refusal) <= 40U) {
        return refusal;
    }
    LOG_WARN("WARNING: Imports: a file is %s.\n", refusal);
    return "not to be used now; the log says why";
}

#endif /* DSD_NEO_SRC_UI_TERMINAL_UI_REFUSAL_H_ */
