// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The small windows of a start, before the program's own one: a word to the user, a question, or that it takes a
 * while.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_STARTUP_MESSAGE_H_
#define DSD_NEO_APPS_DSD_GUI_STARTUP_MESSAGE_H_

#include <QString>
#include <memory>

class QQmlApplicationEngine;

namespace dsd_gui {

/** @brief Show @p text in a small window until the user closes it. Writes nothing and needs no store. */
void show_startup_message(const QString& text);

/**
 * @brief Show @p text, and under it @p reason unless that is empty, until the user wants to try again or closes the window.
 * @param appearance The user's choice, as AppPrefs::appearance() has it: 1 light, 2 dark, else as the desktop is.
 * @return Whether to try again.
 */
bool ask_to_try_again(const QString& text, const QString& reason, int appearance);

/** A word that stays on the screen, unmoved, while this thread works. Nothing in it can be pressed. */
class StillWindow {
  public:
    /** @brief Shows @p text and waits until it was drawn, half a second at most. @p appearance as in ask_to_try_again(). */
    StillWindow(const QString& text, int appearance);
    /** It goes. That the program has no other window then does not end it. */
    ~StillWindow();
    StillWindow(const StillWindow&) = delete;
    StillWindow& operator=(const StillWindow&) = delete;

    /** @brief Whether it was drawn in time. */
    bool
    drawn() const {
        return m_drawn;
    }

  private:
    std::unique_ptr<QQmlApplicationEngine> m_engine;
    bool m_drawn = false;
};

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_STARTUP_MESSAGE_H_ */
