// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_USER_DATA_DIR_H_
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_USER_DATA_DIR_H_

/**
 * @file
 * @brief The folder the desktop window keeps its data in, for programs without Qt.
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The window's data folder (QStandardPaths::AppDataLocation with the names apps/dsd-gui/main.cpp sets).
 *
 * - Linux and the like: `$XDG_DATA_HOME/dsd-neo/DSD-neo`, with `$HOME/.local/share` for a variable that is unset, empty
 *   or no absolute path. Without HOME, or with an empty one, that is `/.local/share`; a HOME that is no absolute path
 *   is taken as it is, from the working folder.
 * - macOS: `~/Library/Application Support/dsd-neo/DSD-neo` in the home folder of the user's account. HOME does not
 *   count.
 * - Windows: `dsd-neo/DSD-neo` in the user's roaming application data, as the system says and not the environment, in
 *   UTF-8 with '/'.
 * - Android: none. The app's folder is known to its Java side alone.
 *
 * The variables are read as the program was given them (dsd_env_set() does not count), which is what Qt reads. Nothing
 * is made or looked for: the folder need not be there.
 *
 * @return 0, or -1 with errno set and @p out empty: ENAMETOOLONG when it does not fit, ENOTSUP on Android, ENOENT when
 *         the system names no folder.
 */
int dsd_user_data_dir(char* out, size_t out_size);

/**
 * @brief The folder with the desktop window's settings file as the system names it, whatever the environment says:
 * where a window has them that was not started from the same console.
 *
 * Windows: `dsd-neo` in the user's roaming application data, which APPDATA does not move. macOS: `~/.config/dsd-neo` in
 * the home folder of the user's account, where a program that was started in the Finder looks. Elsewhere both programs
 * go by the same variables, so it is the folder of config.ini (ENOTSUP).
 * @return As dsd_user_data_dir().
 */
int dsd_user_settings_dir(char* out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_USER_DATA_DIR_H_ */
