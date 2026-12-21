// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The names of a dsd-neo I/Q capture's two files (issue #940): its data and its sidecar.
 */

#ifndef DSD_NEO_SRC_UI_QT_IQ_CAPTURE_NAME_H_
#define DSD_NEO_SRC_UI_QT_IQ_CAPTURE_NAME_H_

#include <QLatin1Char>
#include <QLatin1String>
#include <QString>
#include <QtGlobal>

namespace dsd_qt {

/**
 * @brief Whether @p path names a dsd-neo I/Q capture file (B6): its file name, after the last '/' or '\\', ends ".iq"
 * (the data) or ".iq.json" (the sidecar), in any case. A File source never reads one: -i would play the samples, or
 * the JSON text, as raw audio.
 */
inline bool
is_iq_capture_name(const QString& path) {
    QString name = path;
    name.replace(QLatin1Char('\\'), QLatin1Char('/'));
    name = name.mid(name.lastIndexOf(QLatin1Char('/')) + 1);
    return name.endsWith(QLatin1String(".iq"), Qt::CaseInsensitive)
           || name.endsWith(QLatin1String(".iq.json"), Qt::CaseInsensitive);
}

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_IQ_CAPTURE_NAME_H_ */
