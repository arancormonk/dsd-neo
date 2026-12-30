// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The window's records as the session plan's input: each field read by QVariant's own conversion, so every Qt
 * version keeps its own answers. And the plan's sentences as the window shows them.
 */

#ifndef DSD_NEO_SRC_UI_QT_SESSION_INPUT_QT_H_
#define DSD_NEO_SRC_UI_QT_SESSION_INPUT_QT_H_

#include <QString>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <dsd-neo/app_control/session_input.h>
#include <vector>

namespace dsd_session {
struct Message;
}

namespace dsd_qt {

/** @brief @p text, unit for unit. */
dsd_session::Text to_text(const QString& text);

/** @brief @p text, unit for unit: a leading U+FEFF and half of a surrogate pair stay. */
QString to_qstring(const dsd_session::Text& text);

/** @brief @p message as the window shows it, in the running language; null for no sentence. */
QString session_sentence(const dsd_session::Message& message);

/** @brief The Airspy settings @p airspy. */
dsd_session::AirspyInput airspy_input(const QVariantMap& airspy);

/** @brief The confirmed radio settings @p stored, a saved system's "radioSettings". */
dsd_session::RadioInput radio_input(const QVariant& stored);

/** @brief The ranges of a Signal search. */
std::vector<dsd_session::SearchRange> search_ranges_input(const QVariantList& ranges);

/** @brief The saved system @p system, as a start has resolved it (receiver, search ranges, decryption profile). */
dsd_session::SystemInput system_input(const QVariantMap& system);

/** @brief The scan list @p list, as a start has resolved it (receiver). */
dsd_session::ScanListInput scan_list_input(const QVariantMap& list);

/** @brief The scan list @p list and the systems of @p systems that its entries name, for the file of its targets. An entry
 * holds the decryption it chooses as "decryptionConfiguration", a system its own among its fields. */
dsd_session::ScanTargetsInput scan_targets_input(const QVariantMap& list, const QVariantList& systems);

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_SESSION_INPUT_QT_H_ */
