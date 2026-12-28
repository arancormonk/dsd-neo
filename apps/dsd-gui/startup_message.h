// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A word to the user when the window itself cannot open.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_STARTUP_MESSAGE_H_
#define DSD_NEO_APPS_DSD_GUI_STARTUP_MESSAGE_H_

#include <QString>

namespace dsd_gui {

/** @brief Show @p text in a small window of its own until it is closed: started from a desktop, the app has no console. */
void show_startup_message(const QString& text);

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_STARTUP_MESSAGE_H_ */
