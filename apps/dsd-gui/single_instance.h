// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief One window per user's data: a lock over the app's folders, and how a second start brings the first forward.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_SINGLE_INSTANCE_H_
#define DSD_NEO_APPS_DSD_GUI_SINGLE_INSTANCE_H_

#include <QByteArray>
#include <QList>
#include <QLocalServer>
#include <QLockFile>
#include <QObject>
#include <QString>
#include <QStringList>
#include <functional>
#include <memory>
#include <vector>

class QLocalSocket;

namespace dsd_gui {

/**
 * The stores have one writer. Whoever holds the lock is it, from before the first store is read until the process ends; a
 * lock whose process is gone is taken over. The lock decides alone: the local socket only carries the request to come
 * forward, so without one a second start still never opens the stores.
 */
class SingleInstance : public QObject {
    Q_OBJECT

  public:
    enum class Claim {
        Owner,     /**< this process has the stores */
        Raised,    /**< another has them, and its window comes forward */
        Elsewhere, /**< another has them, on another desktop session or with other settings, or nobody can be asked */
        Starting, /**< another has them and can be asked, but did not answer in all that time: it is busy, as with a start
                        that takes long */
        NoStores, /**< the folder cannot be made or locked */
    };

    /**
     * @param folders The folders whose files have one writer; made when they are missing. All are held, or none.
     * @param setting  What tells two starts apart that must not stand in for each other (place_of_start()).
     */
    SingleInstance(QStringList folders, QByteArray setting, QObject* parent = nullptr);
    ~SingleInstance() override;

    /**
     * @brief Take the lock, or ask its holder to come forward.
     *
     * Waits up to @p waitMs for a holder that does not answer yet (it is starting) or that is closing, whose lock is then
     * taken.
     */
    Claim claim(int waitMs = 15000);

    /** @brief Whether this process is closing: a second start then waits for the lock instead of being answered. */
    void setClosing(std::function<bool()> closing);

    /** @brief Where the first folder's holder listens. */
    QString
    nameForTest() const {
        return m_places.empty() ? QString() : m_places.front().name;
    }

    /** @brief The first step of claim(): make the folders, and see that each can have a lock. */
    bool
    findPlacesForTest() {
        return findPlaces();
    }

  Q_SIGNALS:
    /** @brief A second start asked for this window. */
    void raiseRequested();

  private:
    /* One folder: its lock, and where its holder listens. */
    struct Place {
        QString name;
        std::unique_ptr<QLockFile> lock;
        std::unique_ptr<QLocalServer> server;
    };

    static QString makeFolder(const QString& folder);
    bool findPlaces();
    const Place* takeAll();
    void listen(Place& place);
    void answer(QLocalSocket* socket);
    QByteArray ask(const QString& name, bool* reached) const;

    QStringList m_folders;
    QByteArray m_setting;
    std::vector<Place> m_places;
    std::function<bool()> m_closing;
};

/** @brief The desktop session and the settings file this process was started with, as one short text. */
QByteArray place_of_start();

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_SINGLE_INSTANCE_H_ */
