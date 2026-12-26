// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file The Signal search history for a C++ frontend: shared rows, and what goes with them, as of one moment (issue
 * #1052). */
#ifndef DSD_NEO_APP_CONTROL_SIGNAL_SEARCH_ROWS_H
#define DSD_NEO_APP_CONTROL_SIGNAL_SEARCH_ROWS_H
#include <cstddef>
#include <dsd-neo/runtime/signal_search.h>
#include <memory>
#include <stdint.h>
#include <vector>

/** One stored detection. It never changes: an update of the detection is another row. */
using dsd_app_signal_search_row = std::shared_ptr<const dsd_signal_search_hit>;

struct dsd_app_signal_search_view {
    /** The newest detections, newest first: pointers to the history's rows, not copies of them, which any thread may read
     * for as long as it holds them. */
    std::vector<dsd_app_signal_search_row> rows;
    /** Every stored detection, in `rows` or not. */
    std::size_t count = 0;
    /** dsd_app_signal_search_history_revision() */
    uint64_t revision = 0;
    /** dsd_app_signal_search_history_loading(): the rest is then only what was published since the open. */
    bool loading = false;
};

/** The history as it is now, its rows at most the newest @p most, all of it taken together. */
dsd_app_signal_search_view dsd_app_signal_search_history_view(std::size_t most);
#endif
