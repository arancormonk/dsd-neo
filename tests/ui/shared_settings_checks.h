// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The settings of a library as another program has them: OtherProgram of shared_models_checks.h is for records. */
#ifndef DSD_NEO_TESTS_UI_SHARED_SETTINGS_CHECKS_H
#define DSD_NEO_TESTS_UI_SHARED_SETTINGS_CHECKS_H

#include <QJsonObject>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>

#include "shared_lists.h"
#include "shared_settings.h"

class OtherSettings {
  public:
    dsd_library::Status
    change(const QJsonObject& fields) {
        (void)m_library.load();
        const dsd_library::Row row = m_library.rows(dsd_library::Store::Settings).front();
        dsd_library::Fields draft;
        return dsd_qt::shared_fields(dsd_library::Store::Settings, fields, &draft)
                   ? m_library.save(dsd_library::Store::Settings, row, draft).status
                   : dsd_library::Status::Failed;
    }

    QJsonObject
    stored() {
        (void)m_library.load();
        return dsd_qt::settings_object(m_library.rows(dsd_library::Store::Settings).front());
    }

  private:
    dsd_library::Library m_library;
};

#endif
