// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The app-wide default squelch's value and grammar (issue #899).
 *
 * The preferences and the session builder share one reading of it, the session plan's (session_args_bridge.cpp).
 */

#ifndef DSD_NEO_SRC_UI_QT_APP_SQUELCH_DEFAULT_H_
#define DSD_NEO_SRC_UI_QT_APP_SQUELCH_DEFAULT_H_

#include <QString>

namespace dsd_qt {

/** @brief The squelch analog sessions start with when nothing else names one (issue #899, D1). */
inline constexpr char kAppSquelchDefault[] = "noise+10";

/**
 * @brief Whether @p setting is a squelch the app-wide default can hold (issue #899): exactly "off", "auto+N" or
 * "noise+N", N a whole number of dB from DSD_SQUELCH_MARGIN_MIN_DB to DSD_SQUELCH_MARGIN_MAX_DB written without a
 * sign or leading zero, and nothing after it (not even a newline). A fixed level is never one: levels stay a session's
 * or a saved system's.
 */
bool app_squelch_default_valid(const QString& setting);

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_APP_SQUELCH_DEFAULT_H_ */
