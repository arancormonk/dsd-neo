// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Who has no need of the welcome pages.
 */
#ifndef DSD_NEO_SRC_UI_QT_WELCOME_H_
#define DSD_NEO_SRC_UI_QT_WELCOME_H_

namespace dsd_qt {

/**
 * @brief Whether the library has something for the user to start, so that nobody has to be shown how to begin: a saved
 * system, a draft too, a scan list, or an entry of config.ini that can start, which is read only when it has neither.
 *
 * Also when that cannot be told, for then there may be something. False on the window's own lists. The file is read on
 * this thread, so this is for the start, before there is a window.
 */
bool has_something_to_start();

/** @brief Whether the library has scan lists and surely no saved system: Listen opens on them then. */
bool has_scan_lists_alone();

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_WELCOME_H_ */
