// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A shown action's target (issue #1086) as the text QML carries from the metrics model to the command bridge.
 *
 * The payload's bytes in hex. A screen compares it (a press that ends on another call or channel than it began on is
 * dropped) and hands it back; it never reads what is in it. An empty string names nothing.
 */

#ifndef DSD_NEO_SRC_UI_QT_SHOWN_ACTION_TOKEN_H_
#define DSD_NEO_SRC_UI_QT_SHOWN_ACTION_TOKEN_H_

#include <QByteArray>
#include <QString>
#include <QtGlobal>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/core/safe_api.h>
#include <type_traits>

namespace dsd_qt {

template <typename Payload>
QString
shownActionToken(const Payload& payload) {
    static_assert(std::is_trivially_copyable<Payload>::value, "a command payload is copied as bytes");
    QByteArray bytes(static_cast<qsizetype>(sizeof payload), '\0');
    DSD_MEMCPY(bytes.data(), &payload, sizeof payload);
    return QString::fromLatin1(bytes.toHex());
}

/** @brief @p token back as @p out; false, with @p out untouched, for a text no model published. */
template <typename Payload>
bool
shownActionFromToken(const QString& token, Payload* out) {
    static_assert(std::is_trivially_copyable<Payload>::value, "a command payload is copied as bytes");
    const QByteArray bytes = QByteArray::fromHex(token.toLatin1());
    /* fromHex() passes over what is no digit, so the text must also be the one these bytes make. */
    if (bytes.size() != static_cast<qsizetype>(sizeof(Payload)) || QString::fromLatin1(bytes.toHex()) != token) {
        return false;
    }
    DSD_MEMCPY(out, bytes.constData(), sizeof(Payload));
    return true;
}

} // namespace dsd_qt

#endif // DSD_NEO_SRC_UI_QT_SHOWN_ACTION_TOKEN_H_
