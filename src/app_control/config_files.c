// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/config_files.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_load_guard.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Whether @p path fits the autosave's path whole: a cut one names another file (issue #1024). */
static int
config_path_fits(const char* path) {
    return strlen(path) < sizeof(((dsd_app_config_metadata_payload*)0)->path);
}

/* A load of @p path that went no further than this side: its ticket stays unsettled (issue #1024). */
static void
config_load_refused(const char* path) {
    LOG_WARN("Config: %s did not load. The exit autosave is held, so no config file is written at exit, until a config "
             "file loads in full or Save as names a file.\n",
             path);
}

/* A loaded file's apply: the autosave it brings (@p autosave_enabled, @p path) is adopted by the decoder only once the
   config stays applied, so a refused load leaves the autosave where it was, and its @p ticket (taken before the read)
   unsettled, which holds the exit autosave (issue #1024). Heap: the config is tens of KB. NULL for a path or profile
   that does not fit whole. */
static dsd_app_config_load_payload*
config_load_new(int autosave_enabled, const char* path, const char* profile, uint64_t ticket) {
    if (!config_path_fits(path) || (profile && strlen(profile) >= sizeof(((dsd_app_config_load_payload*)0)->profile))) {
        return NULL;
    }
    dsd_app_config_load_payload* load = (dsd_app_config_load_payload*)calloc(1, sizeof *load);
    if (!load) {
        return NULL;
    }
    load->autosave.autosave_enabled = autosave_enabled ? 1 : 0;
    DSD_SNPRINTF(load->autosave.path, sizeof load->autosave.path, "%s", path);
    load->autosave.load_ticket = ticket;
    DSD_SNPRINTF(load->profile, sizeof load->profile, "%s", profile ? profile : "");
    return load;
}

int
dsd_app_config_load_submit(const char* path) {
    if (!path || !*path) {
        return -1;
    }
    /* Taken before anything can fail: a load that goes no further holds the exit autosave (issue #1024). */
    const uint64_t ticket = dsd_config_load_guard_begin();
    dsd_app_config_load_payload* load = config_load_new(1, path, NULL, ticket);
    if (!load) {
        config_load_refused(path);
        return -1;
    }
    if (dsd_user_config_load(path, &load->config) != 0) {
        free(load);
        config_load_refused(path);
        return -1;
    }
    /* The decoder says whether it loaded: "Config loaded from ..." or "Config not applied: ...". */
    const int submitted = dsd_app_command_load_config(load);
    free(load);
    if (submitted <= 0) {
        config_load_refused(path); /* no session took it */
        return -1;
    }
    return 0;
}

int
dsd_app_config_load_profile_submit(const char* path, const char* profile) {
    if (!path || !*path || !profile || !*profile) {
        return -1;
    }
    const uint64_t ticket = dsd_config_load_guard_begin();
    dsd_app_config_load_payload* load = config_load_new(0, path, profile, ticket);
    if (!load) {
        config_load_refused(path);
        return -1;
    }
    if (dsd_user_config_load_profile(path, profile, &load->config) != 0) {
        free(load);
        config_load_refused(path);
        return -1;
    }
    /* The decoder says whether it loaded: "Profile loaded: ..." or "Config not applied: ...". */
    const int submitted = dsd_app_command_load_config(load);
    free(load);
    if (submitted <= 0) {
        config_load_refused(path); /* no session took it */
        return -1;
    }
    return 0;
}

int
dsd_app_config_list_profiles(const char* path, const char** names, char* names_buf, size_t names_buf_size,
                             int max_names, int* out_omitted) {
    if (out_omitted != NULL) {
        *out_omitted = 0;
    }
    if (!path || !*path) {
        return -1;
    }
    const int count = dsd_user_config_list_profiles(path, names, names_buf, names_buf_size, max_names, out_omitted);
    if (count < 0) {
        /* The file a profile load reads did not read: a load that went no further (issue #1024). */
        (void)dsd_config_load_guard_begin();
        config_load_refused(path);
    }
    return count;
}

int
dsd_app_config_default_missing(char* path, size_t path_size) {
    if (!path || path_size == 0U) {
        return 0;
    }
    path[0] = '\0';
    const char* def = dsd_user_config_default_path();
    if (!def || !*def) {
        return 0;
    }
    dsd_stat_t st;
    if (dsd_stat_path(def, &st) == 0) {
        return 0;
    }
    const int n = DSD_SNPRINTF(path, path_size, "%s", def);
    if (n < 0 || (size_t)n >= path_size) {
        path[0] = '\0';
        return 0;
    }
    return 1;
}

/* Whether a session nobody typed leaves @p path as it is: the default config in any case, and every other place unless it
   is certain that nothing is there, where the writer would put the file. */
static int
config_save_is_kept(const char* path, const dsd_state* state) {
    if (state->config_start_kind == (int)DSD_START_TYPED) {
        return 0;
    }
    char place[DSD_PATH_USER_READ_MAX];
    const char* def = dsd_user_config_default_path();
    return (def != NULL && strcmp(path, def) == 0) || dsd_path_expand_user(path, place, sizeof place) != 0
           || dsd_path_exists_nofollow(place) != 0;
}

int
dsd_app_config_save(const char* path, const dsd_opts* opts, const dsd_state* state, int adopt_autosave) {
    if (!path || !*path || !opts || !state || (adopt_autosave && !config_path_fits(path))) {
        return -1;
    }
    if (config_save_is_kept(path, state)) {
        LOG_WARN("WARNING: Config not saved to %s: a session of a saved system or a listed config writes over no file, "
                 "and never makes the default one. Use a new name.\n",
                 path);
        return DSD_APP_CONFIG_SAVE_KEPT;
    }
    if (state->config_snapshot_unsavable) {
        /* The snapshot lost its copy of the retained [input] (issue #1027): the file is left as it was. */
        LOG_WARN("WARNING: Config not saved to %s: the session's [input] could not be copied (out of memory); the file "
                 "is left as it was. Try again.\n",
                 path);
        return -1;
    }
    /* The loads this save writes over: those before it began (issue #1024). */
    const uint64_t ticket = adopt_autosave ? dsd_config_load_guard_last() : 0U;
    dsdneoUserConfig* cfg = (dsdneoUserConfig*)calloc(1, sizeof *cfg);
    if (!cfg) {
        return -1;
    }
    dsd_snapshot_opts_to_user_config(opts, state, cfg);
    const int rc = dsd_user_config_save_atomic(path, cfg);
    free(cfg);
    if (rc != 0) {
        return -1;
    }
    if (adopt_autosave) {
        dsd_app_config_metadata_payload payload;
        DSD_MEMSET(&payload, 0, sizeof payload);
        payload.autosave_enabled = 1;
        DSD_SNPRINTF(payload.path, sizeof payload.path, "%s", path);
        payload.load_ticket = ticket;
        if (dsd_app_command_set_config_metadata(&payload) <= 0) {
            return 1; /* written, but the session's autosave does not name it */
        }
    }
    return 0;
}
