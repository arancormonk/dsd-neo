// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The end of the process while its other threads run.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_END_PROCESS_H_
#define DSD_NEO_APPS_DSD_GUI_END_PROCESS_H_

#include <string>

namespace dsd_gui {

/**
 * @brief End the process with @p code, from any thread. Nothing of it runs any more: no destructor, no handler, no library's
 * clean-up. What was printed and not flushed is lost.
 */
[[noreturn]] void end_process(int code);

/**
 * @brief end_process() after @p ms, unless the process has ended by then: the last resort for a disk or a reader that never
 * answers.
 * @param word What is written to stderr then, past its buffer and its lock, which a thread that hangs can have.
 * It ends at most a second later for that, also when nobody reads it.
 */
void end_within(int ms, int code, std::string word = {});

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_END_PROCESS_H_ */
