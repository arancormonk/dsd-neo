// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The one word this program owes a dsd-neo that started it (apps/dsd-cli/launch_window.h).
 */

#ifndef DSD_NEO_APPS_DSD_GUI_LAUNCH_WORD_H_
#define DSD_NEO_APPS_DSD_GUI_LAUNCH_WORD_H_

#include <QString>
#include <QtGlobal>

namespace dsd_gui {

/**
 * The pipe a dsd-neo waits on. Without one, as when the program was started by itself, saying a word does nothing. The
 * pipe is closed with the first word or with this object, and no process this one starts inherits it.
 */
class LaunchWord {
  public:
    LaunchWord(int argc, const char* const* argv);
    ~LaunchWord();
    LaunchWord(const LaunchWord&) = delete;
    LaunchWord& operator=(const LaunchWord&) = delete;

    /** @brief Whether a dsd-neo waits for a word. */
    bool
    awaited() const {
        return m_pipe != kNone;
    }

    /** @brief Say @p word, "raised" or "busy"; the first is the only one heard. @return false when it could not be said. */
    bool say(const char* word);
    /**
     * @brief Say "open": from here the start is this program's.
     * @return false when it has been called off meanwhile, or dsd-neo could not be told and may start in its terminal.
     */
    bool open();

  private:
    static constexpr qintptr kNone = -1;
    void close();
    qintptr m_pipe = kNone;
#ifdef _WIN32
    qintptr m_start = kNone; // the semaphore whose taker has the start
#endif
};

/** @brief Whether the platform plugin @p name shows windows to a user, not only draws them. */
bool shows_windows(const QString& name);

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_LAUNCH_WORD_H_ */
