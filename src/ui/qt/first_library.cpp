// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "first_library.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QVariant>
#include <QVariantMap>
#include <cstddef>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <new>
#include <string>
#include <utility>
#include <vector>
#include "app_prefs.h"
#include "settings_recovery.h"

namespace dsd_qt {

bool
settings_for_library(dsd_library::Fields* fields) {
    QVariantMap shared;
    if (!AppPrefs::readShared(&shared) || settings_recovery_scratch(settings_recovery_prefs_file_name())) {
        return false;
    }
    QByteArray text = QJsonDocument(QJsonObject::fromVariantMap(shared)).toJson(QJsonDocument::Compact);
    const auto size = static_cast<std::size_t>(text.size());
    dsd_library::StoredRows read =
        dsd_library::split_rows(dsd_library::Store::Settings, text.constData(), size, std::string());
    DSD_SECURE_ZERO(text.data(), size);
    if (read.rows.size() != 1) {
        throw std::bad_alloc();
    }
    *fields = std::move(read.rows.front().fields);
    return true;
}

} // namespace dsd_qt
