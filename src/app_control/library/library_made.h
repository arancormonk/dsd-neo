// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the maker of the first library notes in its settings, for what the programs say once about it. The fields
 * begin with "made/" and are nobody's settings: no start, no backup and no other library takes them.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_MADE_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_MADE_H_

#include <cstdint>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>

namespace dsd_library {

struct Made {
    Program by = Program::Terminal;
    /** The saved systems that were made of the terminal's imports. */
    std::int64_t of_terminal = 0;
    /** The window's systems, scan lists and profiles. */
    std::int64_t of_window = 0;
    LeftOut left;
};

/** @brief Whether @p key is one of these fields. */
bool is_of_making(const Text& key);

void note_made(const Made& made, Fields* settings);

/** @brief What was noted in @p settings; false when nothing was. */
bool read_made(const Fields& settings, Made* out);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_MADE_H_ */
