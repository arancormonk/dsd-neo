// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The protocols a scan list scans (issue #890) with Qt's types: the table and its look-ups are the session plan's
 * (session_scan_protocols.h), the list the editor's screens read is made here.
 *
 * ScanListScreen.qml and ScanEntryRow.qml read it through ScanListsModel::protocols, in picker order: P25, DMR, NXDN96,
 * NXDN48, dPMR, D-STAR, YSF, M17, TETRA DMO, then NFM and AM.
 */

#ifndef DSD_NEO_SRC_UI_QT_SCAN_PROTOCOL_CATALOG_H_
#define DSD_NEO_SRC_UI_QT_SCAN_PROTOCOL_CATALOG_H_

#include <QList> // IWYU pragma: keep -- QVariantList is a QList; IWYU asks for it in some units only.
#include <QMap>
#include <QString>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <array>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <string>
#include <utility>

#include "session_input_qt.h"

namespace dsd_qt {

using dsd_session::ScanProtocol;
using dsd_session::ScanProtocolKeys;

/** The protocol frequency-entry id @p id names, or nullptr. */
inline const ScanProtocol*
scan_protocol_by_id(const QString& id) {
    return dsd_session::scan_protocol_by_id(to_text(id));
}

/** The protocol a saved system's decode flags select, or nullptr. */
inline const ScanProtocol*
scan_protocol_for_flag(const QString& decodeFlag) {
    return dsd_session::scan_protocol_for_flag(to_text(decodeFlag));
}

/** The protocol engine target type @p type names, or nullptr. */
inline const ScanProtocol*
scan_protocol_for_type(const QString& type) {
    return dsd_session::scan_protocol_for_type(to_text(type));
}

/** The protocol @p mode names wherever a channel's mode is written, or nullptr. */
inline const ScanProtocol*
scan_protocol_for_mode(const QString& mode) {
    return dsd_session::scan_protocol_for_mode(to_text(mode));
}

/** @p keys as QML reads it: "full", "scrambler", "session" or "none". */
inline QString
scan_protocol_keys_name(ScanProtocolKeys keys) {
    switch (keys) {
        case ScanProtocolKeys::Full: return QStringLiteral("full");
        case ScanProtocolKeys::Scrambler: return QStringLiteral("scrambler");
        case ScanProtocolKeys::Session: return QStringLiteral("session");
        case ScanProtocolKeys::None: break;
    }
    return QStringLiteral("none");
}

/** @p p as QML reads it: {id, label, decodeFlag, type (its conventional type), trunking, modulation, analog, keys
    (scan_protocol_keys_name()), profileProtocol, widthHz}. */
inline QVariantMap
scan_protocol_variant(const ScanProtocol& p) {
    return QVariantMap{{QStringLiteral("id"), to_qstring(p.id)},
                       {QStringLiteral("label"), to_qstring(p.label)},
                       {QStringLiteral("decodeFlag"), to_qstring(p.decode_flag)},
                       {QStringLiteral("type"), to_qstring(dsd_session::scan_protocol_type(p, false))},
                       {QStringLiteral("trunking"), p.trunking},
                       {QStringLiteral("modulation"), p.modulation},
                       {QStringLiteral("analog"), p.analog_kind >= 0},
                       {QStringLiteral("keys"), scan_protocol_keys_name(p.keys)},
                       {QStringLiteral("profileProtocol"), to_qstring(p.profile_protocol)},
                       {QStringLiteral("widthHz"), p.width_hz}};
}

/** The table as QML reads it (ScanListsModel::protocols), in picker order: scan_protocol_variant() of each. */
inline QVariantList
scan_protocols_variant() {
    QVariantList out;
    for (const ScanProtocol& protocol : dsd_session::scan_protocols()) {
        out.append(scan_protocol_variant(protocol));
    }
    return out;
}

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_SCAN_PROTOCOL_CATALOG_H_ */
