// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The user config file's reads and writes a frontend asks for: load a file or one of its profiles, list its
 * profiles, save the session to a file (issue #672).
 *
 * A menu selects and calls these; it does no file I/O itself. Each runs on the caller's thread (the terminal's UI
 * thread) and hands the decoder what it read as a command, so the decoder's own structs are never touched here. A save
 * writes the config a frontend's published snapshot pair holds.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_CONFIG_FILES_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_CONFIG_FILES_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Read the config file @p path and submit it as a loaded file's apply (DSD_APP_CMD_CONFIG_APPLY with
 * dsd_app_config_load_payload): the session autosaves to @p path once the config stays applied. The decoder's status
 * line says whether it loaded.
 *
 * The load takes a ticket first (dsd_config_load_guard_begin(), issue #1024), settled only when the decoder adopts it:
 * a load that is not read, not taken by the queue, or not applied holds the exit autosave, so no config file is written
 * at exit until a later load applies or a save names a file.
 * @return 0 when the file was read and the queue took it; -1 when it was not read (missing, unreadable, malformed, a
 * path longer than the autosave holds, no memory: nothing submitted) or the queue refused it (no session).
 */
int dsd_app_config_load_submit(const char* path);

/**
 * @brief Read profile @p profile of the config file @p path (the base config with `[profile.NAME]` on top) and submit
 * it as a loaded file's apply, which leaves autosave off. It takes a ticket as dsd_app_config_load_submit() does.
 * @return 0 when the profile was read and the queue took it; -1 when it was not read (nothing submitted) or the queue
 * refused it.
 */
int dsd_app_config_load_profile_submit(const char* path, const char* profile);

/**
 * @brief The `[profile.NAME]` sections of the config file @p path, as dsd_user_config_list_profiles() lists them:
 * @p names point into @p names_buf. A file that does not read counts as a load that went no further: it holds the exit
 * autosave as a refused load does (issue #1024). *@p out_omitted (may be NULL) is how many profile sections the list
 * left out for want of room (issue #1043), 0 on every failure.
 * @return the number of names (0 for none), or -1 when the file was not read.
 */
int dsd_app_config_list_profiles(const char* path, const char** names, char* names_buf, size_t names_buf_size,
                                 int max_names, int* out_omitted);

/**
 * @brief Whether the default config file (dsd_user_config_default_path()) is still to be written: the menu's hint to
 * save one. Looks at the file system.
 * @return 1 with the default path in @p path when there is a default path and no file there; 0 when the file exists,
 * there is no default path, or @p path cannot hold it.
 */
int dsd_app_config_default_missing(char* path, size_t path_size);

/**
 * @brief Write the config @p opts and @p state hold (a frontend's published snapshot pair) to @p path, atomically.
 * With @p adopt_autosave set, a written file then becomes the session's autosave (DSD_APP_CMD_CONFIG_METADATA_SET:
 * on, @p path), which also releases an exit autosave held by the loads made before the save began (issue #1024).
 * @return 0 when written (with @p adopt_autosave, the autosave change is queued; the decoder names the file when it
 * runs the command, which a stop that discards the queue first never does); 1 when written but the queue did not take
 * the autosave change; -1 when not written (nothing submitted), also without a path or a snapshot, or with
 * @p adopt_autosave a path longer than the autosave holds; DSD_APP_CONFIG_SAVE_KEPT, with nothing submitted, in a
 * session of a listed config or of the shared library (dsd_runtime_bootstrap_as()) when something is at @p path
 * already, or may be, and for the default config's path in any case. One that is not there is made all the same when it
 * is spelled another way, and a file that appears right after that look, or that only a folder made for the save leads
 * to, is written over. In such a session neither this nor a load turns the autosave on: it takes the path alone.
 */
#define DSD_APP_CONFIG_SAVE_KEPT (-2)

int dsd_app_config_save(const char* path, const dsd_opts* opts, const dsd_state* state, int adopt_autosave);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_CONFIG_FILES_H_ */
