// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The window's records as the session plan's input: each field read by the expression session_args.cpp uses for
 * it, so every Qt version keeps its own answers.
 */

#ifndef DSD_NEO_SRC_UI_QT_SESSION_INPUT_QT_H_
#define DSD_NEO_SRC_UI_QT_SESSION_INPUT_QT_H_

#include <QString>
#include <QVariantMap>
#include <dsd-neo/app_control/session_input.h>

namespace dsd_qt {

/** @brief @p text, unit for unit. */
dsd_session::Text to_text(const QString& text);

/** @brief @p text, unit for unit: a leading U+FEFF and half of a surrogate pair stay. */
QString to_qstring(const dsd_session::Text& text);

/** @brief The saved system @p system, as a start has resolved it (receiver, search ranges, decryption profile). */
dsd_session::SystemInput system_input(const QVariantMap& system);

/** @brief The scan list @p list, as a start has resolved it (receiver). */
dsd_session::ScanListInput scan_list_input(const QVariantMap& list);

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_SESSION_INPUT_QT_H_ */
