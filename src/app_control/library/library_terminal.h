// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The first library, made by the terminal program of its own imports and config.ini: what it gives to start()
 * (library_start.h) as StartRequest::may_make and StartRequest::make.
 *
 * Only while the desktop window has no old lists on this computer: those the window alone can bring along.
 *
 * A library is made once, so it is made only of what could be read. When config.ini, the list of the imports or one of
 * them cannot be read now for a reason that lies outside of it (no right, a disk error, too little memory), none is made,
 * and the next start tries again. What is wrong in itself keeps nobody waiting: the imports it is about stay files. The
 * file of an import is looked at and not opened: one that nobody may read makes a system all the same, which works once
 * it can be read.
 *
 * Nothing here shares, and start() does so only once a library is in its place. So a start that comes to old lists after
 * this could not make one has changed nothing for this program. The imports, their records and config.ini are only read.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_TERMINAL_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_TERMINAL_H_

#include <array>
#include <cstddef>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_window.h>
#include <string>
#include <vector>

namespace dsd_library {

/** What went into the library, to be told to the user once start() says DSD_APP_LISTS_MADE. */
struct TerminalBrought {
    std::size_t systems = 0;
    /** TerminalSystems::staying */
    std::array<std::size_t, kStaysFileReasons> staying{};
};

/**
 * @brief Whether the terminal may make the first library: nothing says that the window was used on this computer.
 *
 * That is, in @p window_dir, one of its stores or the copy of an unreadable one, a restore that waits, a note that old
 * lists were not brought (`shared-with`), and its `window.lock`; and in @p config_dir, and where the system puts them
 * (dsd_user_settings_dir()), its settings or a copy of them, and `window.lock`. When the note names another config
 * folder, that one's library has what is in @p window_dir, and only the settings count.
 * @param window_dir The window's data folder (dsd_user_data_dir()), which need not be there. It may not when that could
 *                   not be told: "", a path that is not absolute or has ".." in it, which the window can take for
 *                   another folder, or one behind a link that leads nowhere now. The reason is DSD_APP_LISTS_WINDOW_STORES then, without a name.
 */
Obstacle terminal_may_make(const std::string& window_dir, const std::string& config_dir);

/** @brief The same with the window's settings looked for in @p settings_dirs, and nowhere else. */
Obstacle sign_of_window(const std::string& window_dir, const std::string& config_dir,
                        const std::vector<std::string>& settings_dirs);

/**
 * @brief Makes the library of the terminal's imports in @p config_dir, which has to be the folder of the config.ini at
 * dsd_user_config_default_path(): the systems and settings of terminal_systems(), and no scan list or profile.
 *
 * `library.lock` is held from before the first import is read until the library is in its place, so that nobody who
 * shares the folder changes an import meanwhile. It is waited for 5 seconds. Right before the rename
 * terminal_may_make() is asked again. The lock of `shared-with` in @p window_dir is held all that time. That
 * this library is being made is noted there as the last thing before the rename, or none is made, and after it that the
 * folder is used with it.
 * @param brought Set only when there is no obstacle.
 */
Obstacle make_of_terminal(const std::string& config_dir, const std::string& window_dir, TerminalBrought* brought);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_TERMINAL_H_ */
