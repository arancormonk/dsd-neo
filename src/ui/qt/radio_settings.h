// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_UI_QT_RADIO_SETTINGS_H_
#define DSD_NEO_SRC_UI_QT_RADIO_SETTINGS_H_

#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>

namespace dsd_qt {

/** @brief Whether @p text is a squelch setting, and a single safe token in a generated scan CSV's options cell. */
bool radio_squelch_valid(const QString& text);

/** Only typed Radio controls belong here; never interpret this map as arbitrary CLI options. */
bool radio_settings_valid(const QVariant& value);

/** Append after advanced options: a confirmed live choice is the latest explicit setting. */
void radio_settings_append(QStringList& args, const QVariantMap& settings);

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_RADIO_SETTINGS_H_ */
