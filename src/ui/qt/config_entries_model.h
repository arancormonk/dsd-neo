// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The user's config file and its profiles as rows to start from (<dsd-neo/app_control/config_entries.h>), for the
 * window that works on the library which the programs share. On its own lists, and on Android, there are none.
 */
#ifndef DSD_NEO_SRC_UI_QT_CONFIG_ENTRIES_MODEL_H_
#define DSD_NEO_SRC_UI_QT_CONFIG_ENTRIES_MODEL_H_

#include <QAbstractListModel>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QVariant> // IWYU pragma: keep -- what data() gives.
#include <QVariantMap>
#include <dsd-neo/app_control/config_entries.h>
#include <functional>
#include <vector>

#include "decoder_host.h" // IWYU pragma: keep -- what moc makes of start() asks for the whole type.

namespace dsd_qt {

/** A row has its "id", which is that of the terminal program's list ("config.ini", "config.ini:PROFILE"), its "name" there,
 * "detail", what it decodes, with which receiver and that it makes no sound, and "refusal", why it cannot start; empty
 * when it can be tried. */
class ConfigEntriesModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    /* Their names in order. */
    Q_PROPERTY(QStringList names READ names NOTIFY countChanged)
    /* The name of the file they are from; empty for none. */
    Q_PROPERTY(QString fileName READ fileName NOTIFY countChanged)

  public:
    using Read = std::function<std::vector<dsd_session::ConfigEntry>()>;

    /** @param read What reads the file, on a thread of its own; empty for no rows at any time. */
    explicit ConfigEntriesModel(Read read, QObject* parent = nullptr);
    /** Waits for a look that has begun. */
    ~ConfigEntriesModel() override;

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int
    count() const {
        return static_cast<int>(m_rows.size());
    }

    QStringList names() const;
    QString fileName() const;

    /** @brief Has the file read anew. The rows stay as they are until then, and those that did not change after it too. */
    Q_INVOKABLE void refresh();

    /** @brief The row with the id @p id, by the names of the roles; empty for none. */
    Q_INVOKABLE QVariantMap entry(const QString& id) const;

    /** @brief Has @p host start the entry @p id, as the file is then. @return False when there is no such row, or the host
     * did not take it. */
    Q_INVOKABLE bool start(const QString& id, dsd_qt::DecoderHost* host) const;

  Q_SIGNALS:
    void countChanged();

  private:
    struct Row {
        dsd_session::ConfigEntry config;
        QVariantMap shown;
    };

    static Row rowOf(dsd_session::ConfigEntry config);
    void take(std::vector<dsd_session::ConfigEntry> configs);
    const Row* find(const QString& id) const;

    Read m_read;
    std::vector<Row> m_rows;
    bool m_reading = false;
    bool m_again = false; /* asked for while it was read */
    QThreadPool m_pool;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_CONFIG_ENTRIES_MODEL_H_ */
