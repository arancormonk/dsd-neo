// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief SIGINT, SIGTERM and SIGHUP as a call on the UI's thread.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_QUIT_SIGNALS_H_
#define DSD_NEO_APPS_DSD_GUI_QUIT_SIGNALS_H_

#include <cstdint>
#include <functional>

class QObject;

namespace dsd_gui {

/**
 * How soon the same signal again is still the one before. A terminal's Ctrl+C reaches the window twice when dsd-neo
 * started it, once by itself and once passed on (apps/dsd-cli/launch_window_posix.c); a second one a user means comes later.
 */
constexpr uint64_t kOneSignalMs = 400;

/**
 * @brief Call @p onSignal from @p owner's event loop for each of the three signals.
 *
 * A signal ignored when the app started stays ignored, as `nohup` asks. Once per process. Does nothing on Windows, where
 * a window has no such signals. @return false when the handlers could not be set up; the signals then end the process.
 */
bool watch_quit_signals(QObject* owner, std::function<void(int number)> onSignal);

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_QUIT_SIGNALS_H_ */
