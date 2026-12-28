// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The words the UI's C++ says otherwise on a computer than on a phone, as Desktop.qml's text() does for QML.
 */

#ifndef DSD_NEO_SRC_UI_QT_UI_WORDS_H_
#define DSD_NEO_SRC_UI_QT_UI_WORDS_H_

#include <QString>
#include <atomic>

namespace dsd_qt {

inline std::atomic<bool>&
computer_words_flag() {
    static std::atomic<bool> computer{false};
    return computer;
}

/** @brief Speak of a computer from now on. The desktop program calls it before it loads the UI; any thread may read. */
inline void
use_computer_words(bool computer = true) {
    computer_words_flag().store(computer);
}

/** @brief @p computer in a desktop window, @p phone otherwise: two whole texts, so each can be translated. */
inline QString
ui_words(const QString& phone, const QString& computer) {
    return computer_words_flag().load() ? computer : phone;
}

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_UI_WORDS_H_ */
