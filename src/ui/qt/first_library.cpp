// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "first_library.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QSettings>
#include <QString>
#include <QVariant>
#include <QVariantMap>
#include <cstddef>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <functional>
#include <new>
#include <string>
#include <utility>
#include <vector>
#include "app_prefs.h"
#include "backup_apply.h"
#include "json_store.h"
#include "settings_path.h"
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

dsd_library::StartRequest
first_library_request(const std::string& config_dir, bool makes_first, backup::ApplyOutcome restore, bool brings_own,
                      bool mended, dsd_library::WindowBrought* brought) {
    const std::string program = "desktop window";
    dsd_library::StartRequest out;
    out.config_dir = config_dir;
    out.data_dir = json_store_root().toStdString();
    out.data_dir_untold = out.data_dir.empty();
    out.program = program;
    if (!makes_first) {
        return out;
    }
    out.may_make = [restore]() {
        return dsd_library::Obstacle{
            backup::restore_settled(restore) ? DSD_APP_LISTS_NO_REASON : DSD_APP_LISTS_RESTORE_WAITS, ""};
    };
    out.make = [config_dir, program, brings_own, mended, brought]() {
        dsd_library::WindowSource lists;
        lists.data_dir = json_store_root().toStdString();
        lists.have_to_come = brings_own;
        lists.settings_mended = mended;
        lists.settings_file =
            settings_file_path(QSettings::IniFormat, AppPrefs::settingsOrganization(), AppPrefs::settingsApplication())
                .toStdString();
        return settings_for_library(&lists.settings)
                   ? dsd_library::make_of_window(config_dir, program, lists, brought)
                   : dsd_library::Obstacle{DSD_APP_LISTS_UNREADABLE, settings_recovery_prefs_file_name().toStdString()};
    };
    return out;
}

} // namespace dsd_qt
