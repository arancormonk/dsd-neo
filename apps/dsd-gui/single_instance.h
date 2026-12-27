// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief One window per user's data: a lock over the app data folder, and how a second start brings the first forward.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_SINGLE_INSTANCE_H_
#define DSD_NEO_APPS_DSD_GUI_SINGLE_INSTANCE_H_

#include <QByteArray>
#include <QLocalServer>
#include <QObject>
#include <QString>
#include <functional>
#include <memory>

class QLocalSocket;
class QLockFile;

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
        Elsewhere, /**< another has them, on another desktop session, with other settings, or without an answer */
        NoStores,  /**< the folder cannot be made or locked */
    };

    /**
     * @param dataRoot The app data folder; made when it is missing.
     * @param setting  What tells two starts apart that must not stand in for each other (place_of_start()).
     */
    SingleInstance(QString dataRoot, QByteArray setting, QObject* parent = nullptr);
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

  Q_SIGNALS:
    /** @brief A second start asked for this window. */
    void raiseRequested();

  private:
    void listen();
    void answer(QLocalSocket* socket);
    QByteArray ask() const;

    QString m_root;
    QString m_name;
    QByteArray m_setting;
    std::unique_ptr<QLockFile> m_lock;
    QLocalServer m_server;
    std::function<bool()> m_closing;
};

/** @brief The desktop session and the settings file this process was started with, as one short text. */
QByteArray place_of_start();

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_SINGLE_INSTANCE_H_ */
