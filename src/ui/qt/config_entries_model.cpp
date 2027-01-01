// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "config_entries_model.h"

#include <QByteArray>
#include <QHash>
#include <QLatin1String>
#include <QList>
#include <QVariant>
#include <Qt>
#include <algorithm>
#include <cstddef>
#include <dsd-neo/app_control/config_entries.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/start_list.h>
#include <dsd-neo/runtime/config.h>
#include <iterator>
#include <string>
#include <utility>

namespace dsd_qt {

namespace {

constexpr const char* kRoles[] = {"id", "name", "detail", "refusal"};

QString
line_of(const dsd_session::Text& text) {
    return QString::fromUtf8(dsd_library::shown_text(text).c_str());
}

/* The receiver of @p config, where the terminal's word for it is short. */
QString
receiver_of(const dsd_session::ConfigEntry& config, const QString& word) {
    switch (config.source) {
        case DSDCFG_INPUT_PULSE: return QStringLiteral("Sound card");
        case DSDCFG_INPUT_IFAUDIO: return QStringLiteral("Sound card (IF)");
        case DSDCFG_INPUT_SOAPY: return QStringLiteral("SoapySDR");
        case DSDCFG_INPUT_FILE: return QStringLiteral("File");
        default: return word;
    }
}

} // namespace

ConfigEntriesModel::ConfigEntriesModel(Read read, QObject* parent)
    : QAbstractListModel(parent), m_read(std::move(read)) {
    m_pool.setMaxThreadCount(1);
}

ConfigEntriesModel::~ConfigEntriesModel() { m_pool.waitForDone(); }

int
ConfigEntriesModel::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : count();
}

QVariant
ConfigEntriesModel::data(const QModelIndex& index, int role) const {
    const int name = role - Qt::UserRole - 1;
    if (index.row() < 0 || index.row() >= count() || name < 0 || name >= static_cast<int>(std::size(kRoles))) {
        return {};
    }
    return m_rows[static_cast<std::size_t>(index.row())].shown.value(QLatin1String(kRoles[name]));
}

QHash<int, QByteArray>
ConfigEntriesModel::roleNames() const {
    return {{Qt::UserRole + 1, "entryId"},
            {Qt::UserRole + 2, "name"},
            {Qt::UserRole + 3, "detail"},
            {Qt::UserRole + 4, "refusal"}};
}

QStringList
ConfigEntriesModel::names() const {
    QStringList out;
    for (const Row& row : m_rows) {
        out.append(row.shown.value(QStringLiteral("name")).toString());
    }
    return out;
}

QString
ConfigEntriesModel::fileName() const {
    dsd_session::ConfigEntry file; /* without the profile that the first row can have */
    file.path = m_rows.empty() ? std::string() : m_rows.front().config.path;
    return line_of(dsd_library::config_start_entry(file).name);
}

ConfigEntriesModel::Row
ConfigEntriesModel::rowOf(dsd_session::ConfigEntry config) {
    const dsd_library::StartEntry entry = dsd_library::config_start_entry(config);
    QStringList detail{line_of(entry.mode), receiver_of(config, line_of(entry.receiver)),
                       config.silent ? QStringLiteral("No sound") : QString()};
    detail.removeAll(QString());
    return {std::move(config),
            {{QStringLiteral("id"), line_of(entry.id)},
             {QStringLiteral("name"), line_of(entry.name)},
             {QStringLiteral("detail"), detail.join(QStringLiteral(" \u00b7 "))},
             {QStringLiteral("refusal"), line_of(entry.obstacle)}}};
}

void
ConfigEntriesModel::refresh() {
    if (!m_read) {
        return;
    }
    if (m_reading) {
        m_again = true;
        return;
    }
    m_reading = true;
    m_pool.start([this] {
        std::vector<dsd_session::ConfigEntry> configs = m_read();
        QMetaObject::invokeMethod(
            this, [this, configs = std::move(configs)]() mutable { take(std::move(configs)); }, Qt::QueuedConnection);
    });
}

void
ConfigEntriesModel::take(std::vector<dsd_session::ConfigEntry> configs) {
    m_reading = false;
    std::vector<Row> rows;
    std::transform(std::make_move_iterator(configs.begin()), std::make_move_iterator(configs.end()),
                   std::back_inserter(rows), &ConfigEntriesModel::rowOf);
    const bool same =
        std::equal(rows.begin(), rows.end(), m_rows.begin(), m_rows.end(), [](const Row& a, const Row& b) {
            return a.config.path == b.config.path && a.config.profile == b.config.profile;
        });
    if (same) {
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].shown != m_rows[i].shown) {
                m_rows[i] = std::move(rows[i]);
                const QModelIndex row = index(static_cast<int>(i));
                Q_EMIT dataChanged(row, row);
            }
        }
    } else {
        beginResetModel();
        m_rows = std::move(rows);
        endResetModel();
        Q_EMIT countChanged();
    }
    if (std::exchange(m_again, false)) {
        refresh();
    }
}

const ConfigEntriesModel::Row*
ConfigEntriesModel::find(const QString& id) const {
    const auto row = std::find_if(m_rows.begin(), m_rows.end(),
                                  [&id](const Row& one) { return one.shown.value(QStringLiteral("id")) == id; });
    return row != m_rows.end() ? &*row : nullptr;
}

QVariantMap
ConfigEntriesModel::entry(const QString& id) const {
    const Row* const row = find(id);
    return row != nullptr ? row->shown : QVariantMap();
}

bool
ConfigEntriesModel::start(const QString& id, DecoderHost* host) const {
    const Row* const row = find(id);
    return row != nullptr && host != nullptr && host->startConfig(row->config.path, row->config.profile);
}

} // namespace dsd_qt
