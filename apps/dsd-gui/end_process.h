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

namespace dsd_gui {

/**
 * @brief End the process with @p code, from any thread. Nothing of it runs any more: no destructor, no handler, no library's
 * clean-up. What was printed and not flushed is lost.
 */
[[noreturn]] void end_process(int code);

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_END_PROCESS_H_ */
