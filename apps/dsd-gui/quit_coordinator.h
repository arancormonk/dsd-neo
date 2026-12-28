// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The one way the desktop window closes: the session ends, what it left is saved, then the app quits.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_QUIT_COORDINATOR_H_
#define DSD_NEO_APPS_DSD_GUI_QUIT_COORDINATOR_H_

#include <QObject>
#include <QTimer>
#include <functional>

namespace dsd_gui {

/** What closing has to do, all on the UI's thread. */
struct QuitSteps {
    std::function<void()> refuseStarts;           /**< no session starts from here on */
    std::function<void(bool byUser)> stopSession; /**< ask the session, if one runs, to end */
    std::function<bool()> sessionRuns;            /**< whether it has not ended yet */
    std::function<bool(int ms)> waitForEnd;       /**< wait for its end without the event loop; whether it ended */
    std::function<void()> settle;                 /**< the UI takes in and saves what the session left */
    std::function<void(int ms)> waitForSaves;     /**< wait for what settle() saves, without the event loop */
    std::function<bool()> filesBusy;              /**< whether a file is being read in or written out */
    std::function<void()> quit;                   /**< leave the event loop */
    std::function<void(int ms)> endWithin;        /**< end the process after this time, whatever it then waits for */
    std::function<void()> endNow;                 /**< end the process here */
};

/**
 * Closing never blocks the UI: it asks the session to end and looks again every kPollMs. After kSlowMs taking() turns
 * TooLong and the UI offers to wait on (keepWaiting()) or to go at once (quitNow()).
 */
class QuitCoordinator : public QObject {
    Q_OBJECT

  public:
    enum class Taking { NotAsked, AMoment, TooLong };

    static constexpr int kPollMs = 50;
    static constexpr int kSlowMs = 10000;
    /** How long the end of the desktop's session waits for the decoder, then for the saves: Windows ends an app that
        takes 5 s. */
    static constexpr int kSessionEndMs = 2000;
    static constexpr int kSessionSaveMs = 1000;
    /** How long quitNow() takes at most, whatever hangs. */
    static constexpr int kNowMs = 3000;

    explicit QuitCoordinator(QuitSteps steps, int slowMs = kSlowMs, QObject* parent = nullptr);

    /**
     * @brief Close the app. A second call changes nothing. Always true: the app is closing.
     * @param byUser The user's own word, which gives up calls still queued for upload, as their Stop does.
     */
    bool request(bool byUser = true);
    /** @brief request() from a signal: the second one does not wait any longer. */
    void requestOrQuitNow(bool byUser);
    /** @brief Save what the UI has by now, within a moment, and change nothing else. */
    void saveNow();
    /** @brief The process is about to end: end the session and save, before this returns. Nothing once the app has left. */
    void endOfDesktopSession();

    void keepWaiting();
    /** @brief Save what the UI has and end the process, past anything that still waits: it does not return to the event
     *         loop, so nothing that hangs can hold it. */
    void quitNow();

    Taking
    taking() const {
        return m_taking;
    }

  Q_SIGNALS:
    void takingChanged();

  private:
    void look();
    void leave();
    void setTaking(Taking now);

    QuitSteps m_steps;
    QTimer m_poll;
    QTimer m_slow;
    Taking m_taking = Taking::NotAsked;
    bool m_settled = false;
    bool m_left = false;
};

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_QUIT_COORDINATOR_H_ */
