// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The session's talkgroup list in a managed file another program may hold up, use or replace: what is written, what is
 * owed, and what the user is told. The real start, command queue, drain and clean-up in one process, the other program
 * in a second one. One case per run, named by the first argument.
 *
 * "Written once" is told by the file itself: every write puts another file at the path.
 *
 * managed_share.c is built for this test to call test_lock_take() for dsd_file_lock_take() (tests/CMakeLists.txt), which
 * plays a file system without locks.
 */

#include <assert.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/core/alias_learn.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/scan_options.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/app_control/commands_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "file_system_probe.h"
#include "managed_folder.h"
#include "managed_host.h"
#include "managed_lock_seam.h"
#include "second_process.h"
#include "test_env.h"
#include "test_support.h"

#if !DSD_PLATFORM_WIN_NATIVE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#undef dsd_file_lock_take
dsd_file_lock_status dsd_file_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out);

static int g_no_locks;

dsd_file_lock_status
test_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out) {
    if (g_no_locks) {
        *out = NULL;
        errno = ENOTSUP;
        return DSD_FILE_LOCK_UNSUPPORTED;
    }
    return dsd_file_lock_take(path, shared, deadline_ns, out);
}

#define LIST    "imports" SEP "group.csv"
#define OTHER   "imports" SEP "other.csv"
#define BEFORE  "id,mode,name\n101,A,North\n102,A,South\n"
#define EDITED  "id,mode,name\n101,B,North\n102,A,South\n"
#define EDITED2 "id,mode,name\n101,B,North\n102,B,South\n"

/* ---- what a case does and looks at ---- */

/* A session that runs on the list at @p path and takes commands; @p mode is what sharing comes to. */
static void
begin_on(const char* path, dsd_managed_mode mode) {
    session_open();
    if (mode != DSD_MANAGED_UNSHARED) {
        assert(dsd_managed_share(g_dir, "terminal program") == mode);
    }
    const char* const options[] = {"-G", path, NULL};
    assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
    dsd_app_frontend_runtime_start(g_opts, g_state);
    dsd_managed_session_running(1);
}

static void
begin(int shared) {
    put(in_dir(LIST), BEFORE);
    put(in_dir(OTHER), "id,mode,name\n201,A,East\n");
    begin_on(in_dir(LIST), shared ? DSD_MANAGED_SHARED : DSD_MANAGED_UNSHARED);
}

/* Put another file at @p path. */
static void
put_another(const char* path, const char* text) {
    put(in_dir("imports" SEP "new"), text);
    assert(dsd_replace_file_with_temp(in_dir("imports" SEP "new"), path) == 0);
}

static void
end(void) {
    dsd_app_frontend_runtime_stop();
    dsd_engine_cleanup(g_opts, g_state);
    session_close();
}

static void
drain(void) {
    dsd_runtime_pump_controls(g_opts, g_state);
}

/* The user switches a talkgroup off, from a remote client where there is one. */
static void
send_off(uint32_t id) {
#ifdef DSD_TEST_HAS_API
    char params[96];
    DSD_SNPRINTF(params, sizeof params, "{\"id_start\":%u,\"id_end\":%u,\"listen\":false}", (unsigned)id, (unsigned)id);
    api_send("tg_listen_set", params);
#else
    dsd_app_tg_listen_payload payload;
    DSD_MEMSET(&payload, 0, sizeof payload);
    payload.id_start = payload.id_end = id;
    payload.table_index = -1;
    assert(dsd_app_command_set_tg_listen(&payload) > 0);
#endif
}

static void
switch_off(uint32_t id) {
    g_state->ui_msg[0] = '\0';
    send_off(id);
    drain();
}

static int
told(const char* part) {
    if (strstr(g_state->ui_msg, part) == NULL) {
        DSD_FPRINTF(stderr, "told \"%s\", not \"%s\"\n", g_state->ui_msg, part);
        return 0;
    }
    return 1;
}

/* Send an export of the list in force to @p path. */
static void
export_to(const char* path) {
    const size_t size = offsetof(dsd_app_tg_export_payload, path) + strlen(path) + 1U;
    dsd_app_tg_export_payload* payload = (dsd_app_tg_export_payload*)calloc(1, size + sizeof *payload);
    assert(payload != NULL);
    dsd_tg_policy_table_version(g_state, &payload->policy_context, &payload->policy_generation);
    DSD_MEMCPY(payload->path, path, strlen(path) + 1U);
    assert(dsd_app_command_submit(DSD_APP_CMD_TG_LIST_EXPORT, payload, size) > 0);
    free(payload);
}

static void
export_now(const char* path) {
    g_state->ui_msg[0] = '\0';
    export_to(path);
    drain();
}

static dsd_file_object_t
object_of(const char* path) {
    dsd_file_object_t file;
    assert(dsd_path_object(path, &file) == 0);
    return file;
}

static int
still(const char* path, const dsd_file_object_t* file) {
    const dsd_file_object_t now = object_of(path);
    return dsd_file_object_same(&now, file) == 1;
}

/* Wait until the owed write is to be tried again, however long the machine takes. */
static void
await_due(void) {
    const uint64_t limit = dsd_time_monotonic_ms() + DSD_TEST_TURN_LIMIT_MS;
    while (!dsd_app_tg_save_due()) {
        assert(dsd_time_monotonic_ms() < limit);
        dsd_sleep_ms(10U);
    }
}

/* Drain until the owed write was tried again. */
static void
await_try(void) {
    await_due();
    drain();
}

static int
learn(uint32_t radio, const char* name) {
    return dsd_alias_learn_radio(g_opts, g_state, NULL, radio, name, "");
}

/* ---- the cases ---- */

/* Every save goes in, each over the file the last one put there, and learned names go to it in between. */
static int
case_saved(void) {
    begin(1);
    switch_off(101);
    assert(holds(in_dir(LIST), EDITED) && dsd_tg_policy_owed_path(g_state) == NULL);
    assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED);
    assert(holds(in_dir(LIST), EDITED "9001,D,Unit 1\n"));
    switch_off(102);
    assert(holds(in_dir(LIST), EDITED2 "9001,D,Unit 1\n"));
    const dsd_file_object_t file = object_of(in_dir(LIST));
    drain();
    assert(still(in_dir(LIST), &file));
    end();
    return 0;
}

/* The list is named by "~", as a quoted -G has it: what is read, appended to and written is one file, and the name stays
   as it was typed. */
static int
case_named_by_home(void) {
#if DSD_PLATFORM_WIN_NATIVE
    static const char k_home[] = "USERPROFILE";
#else
    static const char k_home[] = "HOME";
#endif
    static const char k_named[] = "~/imports/group.csv";
    put(in_dir(LIST), BEFORE);
    assert(dsd_test_setenv(k_home, g_dir, 1) == 0);
    begin_on(k_named, DSD_MANAGED_SHARED);
    assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED);
    assert(holds(in_dir(LIST), BEFORE "9001,D,Unit 1\n") && g_state->ui_msg[0] == '\0');
    switch_off(101);
    assert(holds(in_dir(LIST), EDITED "9001,D,Unit 1\n") && g_state->ui_msg[0] == '\0');
    assert(strcmp(g_opts->group_in_file, k_named) == 0);
    end();
    return 0;
}

/* Another program holds the lock: the save is owed, made up once when it can be, and never again. */
static int
case_owed(void) {
    begin(1);
    dsd_test_process* holder = start_holder();
    switch_off(101);
    assert(holds(in_dir(LIST), BEFORE) && g_state->ui_msg[0] == '\0'); /* nothing is lost: nothing to tell */
    assert(strcmp(dsd_tg_policy_owed_path(g_state), in_dir(LIST)) == 0);
    /* A name learned meanwhile needs no lock, and the table still matches the file afterwards. */
    assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED);
    assert(holds(in_dir(LIST), BEFORE "9001,D,Unit 1\n"));
    await_try();
    assert(holds(in_dir(LIST), BEFORE "9001,D,Unit 1\n") && dsd_tg_policy_owed_path(g_state) != NULL);
    let_go(holder);
    await_try();
    assert(holds(in_dir(LIST), EDITED "9001,D,Unit 1\n"));
    assert(dsd_tg_policy_owed_path(g_state) == NULL && !dsd_app_tg_save_due() && g_state->ui_msg[0] == '\0');
    const dsd_file_object_t file = object_of(in_dir(LIST));
    drain();
    assert(still(in_dir(LIST), &file));
    end();
    assert(still(in_dir(LIST), &file));
    return 0;
}

/* An owed save whose file another program has begun to use, or has replaced, is given up, said once, and not tried
   again: neither by itself, nor by the next change, nor when the session ends. */
static int
case_owed_then_refused(void) {
    begin(1);
    dsd_test_process* holder = start_holder();
    switch_off(101);
    let_go(holder);
    put(in_dir("imports" SEP "new"), BEFORE); /* the same rows, but another file */
    assert(dsd_replace_file_with_temp(in_dir("imports" SEP "new"), in_dir(LIST)) == 0);
    const dsd_file_object_t file = object_of(in_dir(LIST));
    await_try();
    assert(told("group list changed on disk, reload it"));
    assert(still(in_dir(LIST), &file) && dsd_tg_policy_owed_path(g_state) == NULL && !dsd_app_tg_save_due());
    switch_off(102);
    assert(told("reload the talkgroup list, or export it") && still(in_dir(LIST), &file));
    assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED && holds(in_dir(LIST), BEFORE));
    assert(told("Learned names kept for this session only"));
    g_state->ui_msg[0] = '\0';
    assert(learn(9002, "Unit 2") == DSD_TG_POLICY_LEARN_ADDED && holds(in_dir(LIST), BEFORE));
    assert(g_state->ui_msg[0] == '\0'); /* said once */
    /* The user reloads: the list is the file's again. */
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD, in_dir(LIST)) > 0);
    drain();
    switch_off(101);
    assert(holds(in_dir(LIST), EDITED));
    end();
    assert(holds(in_dir(LIST), EDITED));
    return 0;
}

/* The list is in use by another program: the change stays in this session, and does not slip into the file with the
   next one once that program is gone. An export saves it. */
static int
case_in_use(void) {
    dsd_test_process* user = start_user(LIST);
    begin(1);
    user_goes_on();
    switch_off(101);
    assert(told("Kept for this session only: the talkgroup list is in use by the desktop window"));
    assert(holds(in_dir(LIST), BEFORE) && dsd_tg_policy_owed_path(g_state) == NULL);
    assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED); /* two sessions add to each other */
    assert(holds(in_dir(LIST), BEFORE "9001,D,Unit 1\n"));
    export_now(in_dir(LIST));
    assert(told("Talkgroup export refused: the file is in use by the desktop window"));
    let_go(user);
    switch_off(102);
    assert(told("reload the talkgroup list, or export it") && holds(in_dir(LIST), BEFORE "9001,D,Unit 1\n"));
    export_now(in_dir(LIST));
    assert(told("Applied: Talkgroup list exported") && holds(in_dir(LIST), EDITED2 "9001,D,Unit 1\n"));
    switch_off(9001); /* a save of its own again */
    assert(!holds(in_dir(LIST), EDITED2 "9001,D,Unit 1\n"));
    end();
    return 0;
}

static void
send_import(void) {
    send_path("import_group_list", DSD_APP_CMD_IMPORT_GROUP_LIST, in_dir(OTHER));
}

static void
send_reload(void) {
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD, in_dir(LIST)) > 0);
}

static void
send_clear(void) {
    assert(dsd_app_command_action(DSD_APP_CMD_IMPORT_GROUP_LIST_CLEAR) > 0);
}

static void
send_config(void) {
    static dsdneoUserConfig cfg;
    dsd_snapshot_opts_to_user_config(g_opts, g_state, &cfg);
    cfg.has_input = cfg.has_output = 0;
    cfg.has_trunking = 1;
    DSD_SNPRINTF(cfg.trunk_group_csv, sizeof cfg.trunk_group_csv, "%s", in_dir(OTHER));
    assert(dsd_app_command_apply_config(&cfg) > 0);
}

static void
send_system(int with_groups) {
    dsd_app_rr_apply_payload payload;
    DSD_MEMSET(&payload, 0, sizeof payload);
    payload.decode_mode = (int32_t)DSDCFG_MODE_P25P1;
    payload.has_group = with_groups ? 1U : 0U;
    if (with_groups) {
        DSD_SNPRINTF(payload.group_path, sizeof payload.group_path, "%s", in_dir(OTHER));
    }
    assert(dsd_app_command_submit(DSD_APP_CMD_RR_APPLY_IMPORT, &payload, sizeof payload) > 0);
}

static void
send_other_system(void) {
    send_system(1);
}

static void
send_system_without_groups(void) {
    send_system(0);
}

/* Whatever replaces or clears the list writes what it owes first; when that cannot be, the user hears it with the
   command's own answer, and nothing is written afterwards. */
static int
case_list_switch(void) {
    static const struct {
        void (*send)(void);
        size_t rows; /* the list then */
    } k_ways[] = {{send_import, 1U}, {send_reload, 2U},       {send_clear, 0U},
                  {send_config, 1U}, {send_other_system, 1U}, {send_system_without_groups, 0U}};

    begin(1);
    for (size_t i = 0; i < 2U * (sizeof k_ways / sizeof k_ways[0]); i++) {
        const int free_again = i % 2U == 0U;
        put(in_dir("imports" SEP "new"), BEFORE);
        assert(dsd_replace_file_with_temp(in_dir("imports" SEP "new"), in_dir(LIST)) == 0);
        assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST, in_dir(LIST)) > 0);
        drain();
        dsd_test_process* holder = start_holder();
        switch_off(101);
        assert(dsd_tg_policy_owed_path(g_state) != NULL);
        if (free_again) {
            let_go(holder);
        }
        g_state->ui_msg[0] = '\0';
        dsd_managed_session_running(free_again); /* a client may wait for the lock; the file is on the lease already */
        const int reload = k_ways[i / 2U].send == send_reload;
        if (!free_again && !reload) {
            /* Its file was on the lease before the lock was taken. */
            assert(dsd_managed_use(in_dir(OTHER)) == 1);
        }
        dsd_managed_session_running(1);
        k_ways[i / 2U].send();
        drain();
        if (!free_again) {
            assert(told("n earlier talkgroup change was not saved"));
            let_go(holder);
        } else {
            assert(strstr(g_state->ui_msg, "not saved") == NULL);
        }
        assert(holds(in_dir(LIST), free_again ? EDITED : BEFORE));
        assert(dsd_tg_policy_entry_count(g_state) == k_ways[i / 2U].rows);
        assert(dsd_tg_policy_owed_path(g_state) == NULL && !dsd_app_tg_save_due());
        assert(holds(in_dir(OTHER), "id,mode,name\n201,A,East\n"));
        if (i + 1U == 2U * (sizeof k_ways / sizeof k_ways[0])) {
            /* The list that owed is gone: no input leaves its wait for it when its next try would have been due. */
            const uint64_t past = dsd_time_monotonic_ms() + 1500U;
            while (dsd_time_monotonic_ms() < past) {
                assert(!dsd_app_tg_save_due() && dsd_runtime_publish_pending() == 0);
                dsd_sleep_ms(50U);
            }
        }
        if (reload && free_again) { /* it read what was written first */
            dsd_tg_policy_entry row;
            assert(dsd_tg_policy_entry_at(g_state, 0U, &row) == 1 && strcmp(row.mode, "B") == 0);
        }
    }
    end();
    return 0;
}

/* A scan row's own list is in force: the session's list is held aside, and gets its write there; the row's file never
   gets the session's table. */
static int
case_scan_row(void) {
    begin(1);
    dsd_scan_row_profile row;
    DSD_MEMSET(&row, 0, sizeof row);
    row.values.present = DSD_SCAN_OPT_GROUP;
    assert(dsd_tg_policy_load(in_dir(OTHER), &row.groups) == 0);
    assert(dsd_scan_groups_begin(g_state) == 0);
    dsd_test_process* holder = start_holder();
    switch_off(101);
    dsd_scan_groups_enter(g_state, &row);
    DSD_SNPRINTF(g_opts->group_in_file, sizeof g_opts->group_in_file, "%s", in_dir(OTHER));
    assert(strcmp(dsd_tg_policy_owed_path(g_state), in_dir(LIST)) == 0);
    let_go(holder);
    await_try();
    assert(holds(in_dir(LIST), EDITED) && holds(in_dir(OTHER), "id,mode,name\n201,A,East\n"));
    assert(dsd_tg_policy_owed_path(g_state) == NULL);
    /* Both lists go on: each learned name to its own. */
    assert(learn(9002, "Unit 2") == DSD_TG_POLICY_LEARN_ADDED);
    assert(holds(in_dir(OTHER), "id,mode,name\n201,A,East\n9002,D,Unit 2\n"));
    dsd_scan_groups_leave(g_state);
    DSD_SNPRINTF(g_opts->group_in_file, sizeof g_opts->group_in_file, "%s", in_dir(LIST));
    switch_off(102);
    assert(holds(in_dir(LIST), EDITED2));
    dsd_tg_policy_release(row.groups);
    end();
    return 0;
}

/* A row's own list that names the session's file: after the session rewrote it, the row still appends to it. */
static int
case_one_file_two_lists(void) {
    begin(1);
    dsd_scan_row_profile row;
    DSD_MEMSET(&row, 0, sizeof row);
    row.values.present = DSD_SCAN_OPT_GROUP;
    assert(dsd_tg_policy_load(in_dir(LIST), &row.groups) == 0);
    assert(dsd_scan_groups_begin(g_state) == 0);
    switch_off(101);
    assert(holds(in_dir(LIST), EDITED));
    dsd_scan_groups_enter(g_state, &row);
    assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED && holds(in_dir(LIST), EDITED "9001,D,Unit 1\n"));
    dsd_scan_groups_leave(g_state);
    dsd_tg_policy_release(row.groups);
    end();
    return 0;
}

/* The file was replaced or removed behind the session: a learned name goes to neither the new one nor a file begun
   anew. A file that was not there yet is made, and one that turned up meanwhile is not taken for it. */
static int
case_other_file(void) {
    begin(1);
    put(in_dir("imports" SEP "new"), "id,mode,name\n1,A,Another list\n");
    assert(dsd_replace_file_with_temp(in_dir("imports" SEP "new"), in_dir(LIST)) == 0);
    assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED);
    assert(holds(in_dir(LIST), "id,mode,name\n1,A,Another list\n"));
    assert(told("Learned names kept for this session only; group list changed on disk, reload it"));
    switch_off(101);
    assert(told("reload the talkgroup list, or export it")); /* the reason was said */
    assert(holds(in_dir(LIST), "id,mode,name\n1,A,Another list\n"));
    send_reload();
    drain();
    assert(dsd_remove_file(in_dir(LIST)) == 0);
    assert(learn(9002, "Unit 2") == DSD_TG_POLICY_LEARN_ADDED);
    switch_off(1);
    assert(told("reload the talkgroup list, or export it") && dsd_path_exists_nofollow(in_dir(LIST)) == 0);
    end();
    /* The start looks for a list without rows once more, and it is gone by then. */
    put(in_dir(LIST), "id,mode,name\n");
    begin_on(in_dir(LIST), DSD_MANAGED_SHARED);
    assert(dsd_remove_file(in_dir(LIST)) == 0);
    assert(csvGroupImportPathReported(g_opts->group_in_file, g_state, 1, NULL) == -1);
    g_state->ui_msg[0] = '\0';
    assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED && dsd_path_exists_nofollow(in_dir(LIST)) == 0);
    assert(told("Learned names kept for this session only; group list changed on disk, reload it"));
    end();
    /* A list whose file is not there yet. */
    for (int round = 0; round < 3; round++) {
        (void)dsd_remove_file(in_dir(LIST));
        session_open();
        const char* const options[] = {NULL};
        assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
        /* As the engine loads a configured list, whose file may be missing. */
        DSD_SNPRINTF(g_opts->group_in_file, sizeof g_opts->group_in_file, "%s", in_dir(LIST));
        assert(csvGroupImportPathReported(g_opts->group_in_file, g_state, 1, NULL) == -1);
        dsd_app_frontend_runtime_start(g_opts, g_state);
        dsd_managed_session_running(1);
        if (round == 2) {
            put(in_dir(LIST), "id,mode,name\n1,A,Another list\n");
        }
        if (round == 1) {
            switch_off(77);
        } else {
            assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED);
        }
        assert(holds(in_dir(LIST), round == 0   ? "id,mode,name\n9001,D,Unit 1\n"
                                   : round == 1 ? "id,mode,name\n77,B,\n"
                                                : "id,mode,name\n1,A,Another list\n"));
        assert(learn(9003, "Unit 3") == DSD_TG_POLICY_LEARN_ADDED);
        assert(holds(in_dir(LIST), round == 0   ? "id,mode,name\n9001,D,Unit 1\n9003,D,Unit 3\n"
                                   : round == 1 ? "id,mode,name\n77,B,\n9003,D,Unit 3\n"
                                                : "id,mode,name\n1,A,Another list\n"));
        end();
    }
    return 0;
}

/* A learned name was refused because another file is there: the user knows that it stays in this session, so the next
   change does not go in by itself, though the list's own file is back. One that was owed before does: it was not given
   up. */
static int
case_name_refused(void) {
    const char* aside = in_dir("imports" SEP "aside.csv");
    begin(1);
    for (int owed = 0; owed < 2; owed++) {
        dsd_test_process* holder = NULL;
        if (owed) {
            holder = start_holder();
            switch_off(101);
        }
        assert(rename(in_dir(LIST), aside) == 0);
        put(in_dir(LIST), "id,mode,name\n1,A,Another list\n");
        assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED);
        assert(told("Learned names kept for this session only; group list changed on disk, reload it"));
        assert(dsd_remove_file(in_dir(LIST)) == 0 && rename(aside, in_dir(LIST)) == 0);
        assert((dsd_tg_policy_owed_path(g_state) != NULL) == owed);
        if (owed) {
            let_go(holder);
            await_try();
            assert(holds(in_dir(LIST), EDITED "9001,D,Unit 1\n") && dsd_tg_policy_owed_path(g_state) == NULL);
        } else {
            switch_off(102);
            assert(told("reload the talkgroup list, or export it") && holds(in_dir(LIST), BEFORE));
        }
        send_reload();
        drain();
    }
    end();
    return 0;
}

/* A learned name that cannot be added, since no plain file is there, is said once for each list. */
static int
case_name_not_added(void) {
    const char* aside = in_dir("imports" SEP "aside.csv");
    begin(1);
    assert(rename(in_dir(LIST), aside) == 0);
    for (int link = 0; link < 2; link++) {
        if (link && !dsd_test_make_link(aside, in_dir(LIST), 0)) {
            break; /* none can be made here */
        }
        assert(link || dsd_mkdir(in_dir(LIST), 0700) == 0);
        g_state->ui_msg[0] = '\0';
        assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED);
        assert(told("Learned names kept for this session only; group list cannot be written, reload it"));
        g_state->ui_msg[0] = '\0';
        assert(learn(9002, "Unit 2") == DSD_TG_POLICY_LEARN_ADDED && g_state->ui_msg[0] == '\0');
        assert(holds(aside, BEFORE));
        managed_folder_empty(in_dir(LIST));
        assert(rename(aside, in_dir(LIST)) == 0);
        send_reload();
        drain();
        assert(rename(in_dir(LIST), aside) == 0);
    }
    end();
    return 0;
}

/* The list was read through a folder that has become another one: its table is not written there. */
static int
case_other_place(void) {
    char place[DSD_TEST_PATH_MAX];
    char elsewhere[DSD_TEST_PATH_MAX];
    char list[DSD_TEST_PATH_MAX];
    char twin[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(place, sizeof place, g_marks, "other-name") == 0);
    assert(dsd_test_path_join(elsewhere, sizeof elsewhere, g_marks, "elsewhere") == 0);
    assert(dsd_test_path_join(list, sizeof list, place, "group.csv") == 0);
    assert(dsd_test_path_join(twin, sizeof twin, elsewhere, "group.csv") == 0);
    put(in_dir(LIST), BEFORE);
    assert(dsd_mkdir(elsewhere, 0700) == 0);
    put(twin, BEFORE);
    if (!dsd_test_make_link(in_dir("imports"), place, 1)) {
        return dsd_test_not_checked("a folder that becomes another one: no link can be made here");
    }
    begin_on(list, DSD_MANAGED_SHARED);
    managed_folder_empty(place);
    assert(dsd_test_make_link(elsewhere, place, 1));
    switch_off(101);
    assert(told("group list changed on disk, reload it") && holds(twin, BEFORE) && holds(in_dir(LIST), BEFORE));
    end();
    return 0;
}

/* Without locks managed files are read-only: no learned name goes into one. */
static int
case_no_locks(void) {
    static const char* const k_lists[] = {"library" SEP "group.csv", LIST};
    g_no_locks = 1;
    for (size_t i = 0; i < 2U; i++) {
        put(in_dir(k_lists[i]), BEFORE);
        begin_on(in_dir(k_lists[i]), DSD_MANAGED_NO_LOCKS);
        g_state->ui_msg[0] = '\0';
        assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED);
        assert(told("Learned names kept for this session only; group list cannot be written, reload it"));
        assert(holds(in_dir(k_lists[i]), BEFORE));
        end();
        assert(dsd_remove_file(in_dir(k_lists[i])) == 0);
    }
    return 0;
}

/* An export whose list could not save what it owed its own file says that as well; and it begins anew: a learned name
   that cannot go to the export's file is said again. */
static int
case_export_after_refusal(void) {
    const char* out = in_dir("imports" SEP "out.csv");
    begin(1);
    dsd_test_process* holder = start_holder();
    switch_off(101);
    let_go(holder);
    put_another(in_dir(LIST), BEFORE);
    /* A frontend that comes anew: the export's own try is the first since. */
    dsd_app_frontend_runtime_stop();
    dsd_app_frontend_runtime_start(g_opts, g_state);
    assert(dsd_tg_policy_owed_path(g_state) != NULL);
    export_now(out);
    assert(told("Applied: Talkgroup list exported") && told("an earlier talkgroup change was not saved"));
    assert(holds(in_dir(LIST), BEFORE) && holds(out, EDITED));
    /* The same when the try that was due came first, in the drain that then ran the export. */
    holder = start_holder();
    switch_off(102);
    let_go(holder);
    put_another(out, EDITED);
    await_due();
    export_now(in_dir(OTHER));
    assert(told("Applied: Talkgroup list exported") && told("an earlier talkgroup change was not saved"));
    export_now(out);
    for (int i = 0; i < 2; i++) {
        put_another(i == 0 ? out : in_dir(OTHER), "id,mode,name\n1,A,Another list\n");
        g_state->ui_msg[0] = '\0';
        assert(learn(9001U + (uint32_t)i, "Unit") == DSD_TG_POLICY_LEARN_ADDED);
        assert(told("Learned names kept for this session only; group list changed on disk, reload it"));
        if (i == 0) {
            export_now(in_dir(OTHER));
            assert(told("Applied: Talkgroup list exported"));
        }
    }
    end();
    return 0;
}

/* An export goes over what was there when it was asked for, after what the list owes its own file. */
static int
case_export(void) {
    const char* out = in_dir("imports" SEP "out.csv");
    begin(1);
    export_to(out);
    put(out, "somebody else's\n"); /* between the user's choice and the write */
    g_state->ui_msg[0] = '\0';
    drain();
    assert(told("the file there is not the one you chose") && holds(out, "somebody else's\n"));
    assert(strcmp(g_opts->group_in_file, in_dir(LIST)) == 0);
    assert(strstr(lease_of(1), "imports/out.csv|") == NULL); /* it is not the session's */
    dsd_managed_choose(out);
    put(out, "somebody else's again\n");
    int refused_own = -1;
    assert(dsd_tg_policy_export_group_file(out, g_state, &refused_own) != 0 && refused_own == 0);
    assert(strstr(lease_of(1), "imports/out.csv|") == NULL); /* also for a caller that is no command */
    put(out, "somebody else's\n");
    /* One the session uses anyway stays on the lease. */
    assert(dsd_managed_use(in_dir(OTHER)) == 1);
    export_to(in_dir(OTHER));
    put(in_dir(OTHER), "somebody else's\n");
    drain();
    assert(told("the file there is not the one you chose") && strstr(lease_of(1), "imports/other.csv|") != NULL);
    dsd_test_process* holder = start_holder();
    switch_off(101);
    dsd_managed_session_running(0);
    dsd_managed_session_running(1);
    export_now(out);
    assert(told("Talkgroup export refused: the file is locked by another program; try again"));
    assert(holds(in_dir(LIST), BEFORE) && holds(out, "somebody else's\n"));
    assert(dsd_tg_policy_owed_path(g_state) != NULL);
    let_go(holder);
    /* Whoever exports: the list's own file gets its change first. */
    int own = -1;
    assert(dsd_tg_policy_export_group_file(in_dir("imports" SEP "copy.csv"), g_state, &own) == 0 && own == 0);
    assert(holds(in_dir(LIST), EDITED) && holds(in_dir("imports" SEP "copy.csv"), EDITED));
    export_now(out);
    assert(told("Applied: Talkgroup list exported"));
    assert(holds(in_dir(LIST), EDITED) && holds(out, EDITED));
    /* The export is the list's file now, and on the lease. */
    assert(strstr(lease_of(1), "imports/out.csv|") != NULL);
    switch_off(102);
    assert(holds(out, EDITED2) && holds(in_dir(LIST), EDITED));
    /* A name that would mean another file if it were expanded is the file it says: put on the lease and guarded. */
    const char* odd = in_dir("imports" SEP "$DSD_TEST_PLACE.csv");
    assert(dsd_test_setenv("DSD_TEST_PLACE", ".." SEP ".." SEP "outside", 1) == 0);
    put(odd, "as chosen\n");
    export_to(odd);
    put(odd, "changed where it is\n");
    drain();
    assert(told("the file there is not the one you chose") && holds(odd, "changed where it is\n"));
    export_now(odd);
    assert(holds(odd, EDITED2) && strstr(lease_of(1), "imports/$DSD_TEST_PLACE.csv|") != NULL);
    assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED && holds(odd, EDITED2 "9001,D,Unit 1\n"));
    /* And the one whose rows are looked at before it is written over. */
    put(odd, "id,mode,name\n1,A,Edited where it is\n");
    switch_off(103);
    assert(told("group list changed on disk, reload it") && holds(odd, "id,mode,name\n1,A,Edited where it is\n"));
    end();
    return 0;
}

/* What is owed when the session ends is made up in its clean-up, which waits for the lock; else the log says so. */
static char g_log[4096];

static int
case_shutdown(void) {
    for (int round = 0; round < 2; round++) {
        if (round == 0) {
            begin(1);
        } else {
            put(in_dir(LIST), BEFORE);
            session_open();
            const char* const options[] = {"-G", in_dir(LIST), NULL};
            assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
            dsd_app_frontend_runtime_start(g_opts, g_state);
            dsd_managed_session_running(1);
        }
        dsd_test_process* holder = start_holder();
        switch_off(101);
        if (round == 0) {
            let_go(holder);
        }
        dsd_app_frontend_runtime_stop();
        FILE* log = dsd_fopen_private(in_dir("log"), "w+b");
        assert(log != NULL);
        const int saved = dsd_dup(DSD_STDERR_FILENO);
        assert(saved >= 0 && fflush(stderr) == 0 && dsd_dup2(dsd_fileno(log), DSD_STDERR_FILENO) >= 0);
        dsd_engine_cleanup(g_opts, g_state);
        assert(fflush(stderr) == 0 && dsd_dup2(saved, DSD_STDERR_FILENO) >= 0 && dsd_close(saved) == 0);
        assert(dsd_fseek64(log, 0, SEEK_SET) == 0);
        const size_t logged = fread(g_log, 1U, sizeof g_log - 1U, log);
        assert(ferror(log) == 0 && fclose(log) == 0);
        g_log[logged] = '\0';
        session_close();
        const int said = strstr(g_log, "Talkgroup changes of this session were not saved") != NULL
                         && strstr(g_log, "locked by another program") != NULL;
        assert(said == (round == 1));
        if (round == 1) {
            let_go(holder);
        }
        assert(holds(in_dir(LIST), round == 0 ? EDITED : BEFORE));
    }
    return 0;
}

/* ---- a decoder that waits for its input ---- */

typedef struct {
    dsd_socket_t listener; /* the server of a TCP input, gone after one connection */
    int leave;             /* the server goes away */
    int in_time;           /* the write came while the session ran */
    atomic_int running;
    atomic_int written; /* the list owes nothing any more */
} remote;

static remote g_remote;

static int
started(dsd_opts* opts, dsd_state* state, void* context) {
    (void)context;
    dsd_app_frontend_runtime_start(opts, state);
    atomic_store(&g_remote.running, 1);
    return 0;
}

/* Not by the file itself: on Windows one that is open for reading cannot be replaced. */
static int
await_written(void) {
    const uint64_t limit = dsd_time_monotonic_ms() + DSD_TEST_TURN_LIMIT_MS;
    while (atomic_load(&g_remote.written) == 0 && dsd_time_monotonic_ms() < limit) {
        dsd_sleep_ms(10U);
    }
    return atomic_load(&g_remote.written) != 0;
}

/* A client that changes the list once, while another program holds the lock, and then sends nothing more. */
static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    client_main(void* arg) {
    (void)arg;
    while (atomic_load(&g_remote.running) == 0) {
        dsd_sleep_ms(5U);
    }
    if (g_remote.leave) {
        const dsd_socket_t input = dsd_socket_accept(g_remote.listener, NULL, NULL);
        assert(input != DSD_INVALID_SOCKET);
        (void)dsd_socket_close(input);
        (void)dsd_socket_close(g_remote.listener);
    }
    send_off(101);
    assert(dsd_test_mark_await(g_marks, "tried") == 0); /* see below */
    assert(dsd_test_mark_set(g_marks, "let-go") == 0);
    /* While the session runs: its clean-up would make it up too. */
    g_remote.in_time = await_written() && holds(in_dir(LIST), EDITED);
    dsd_exitflag_store(1);
    DSD_THREAD_RETURN;
}

/* Sees, on the decoder's thread, that the list owes its file a write, and then that it does not, and says so. */
static void
pump_and_see(dsd_opts* opts, dsd_state* state) {
    (void)dsd_app_drain_cmds(opts, state);
    if (dsd_tg_policy_owed_path(state) != NULL && !dsd_test_mark_is_set(g_marks, "tried")) {
        assert(dsd_test_mark_set(g_marks, "tried") == 0);
    } else if (dsd_tg_policy_owed_path(state) == NULL && dsd_test_mark_is_set(g_marks, "tried")) {
        atomic_store(&g_remote.written, 1);
    }
}

static int
started_and_seen(dsd_opts* opts, dsd_state* state, void* context) {
    const int rc = started(opts, state, context);
    dsd_runtime_set_control_pump(pump_and_see);
    return rc;
}

/* Run a whole headless session on @p input; the only thing that can bring the owed write in is the decoder leaving
   its wait for it, since no command, sample or connection ever comes. */
static int
waits_on(const char* input, const char* mode) {
    put(in_dir(LIST), BEFORE);
    session_open();
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    const char* const options[] = {mode, "-G", in_dir(LIST), NULL};
    assert(start_on(input, options) == DSD_BOOTSTRAP_CONTINUE);
    dsd_test_process* holder = start_holder();
    dsd_thread_t client;
    assert(dsd_thread_create(&client, client_main, NULL) == 0);
    const dsd_engine_lifecycle_hooks hooks = {.start = started_and_seen};
    (void)dsd_engine_run_with_lifecycle(g_opts, g_state, &hooks);
    assert(dsd_thread_join(client) == 0);
    dsd_app_frontend_runtime_stop();
    assert(dsd_test_process_wait(holder) == 0);
    assert(g_remote.in_time);
    session_close();
    return 0;
}

static int
local_port(dsd_socket_t sock) {
    struct sockaddr_in address;
    socklen_t size = sizeof address;
    DSD_MEMSET(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(dsd_socket_bind(sock, (const struct sockaddr*)&address, (int)sizeof address) == 0);
    assert(getsockname(sock, (struct sockaddr*)&address, &size) == 0);
    return ntohs(address.sin_port);
}

static int
case_silent_input(void) {
    char input[64];
    assert(dsd_socket_init() == 0);
    const dsd_socket_t sock = dsd_socket_create(AF_INET, SOCK_DGRAM, 0);
    assert(sock != DSD_INVALID_SOCKET);
    DSD_SNPRINTF(input, sizeof input, "udp:127.0.0.1:%d", local_port(sock));
    (void)dsd_socket_close(sock); /* the session takes the port that was free */
    return waits_on(input, "-f1");
}

static int
case_reconnect(void) {
    char input[64];
    assert(dsd_socket_init() == 0);
    g_remote.leave = 1;
    g_remote.listener = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    assert(g_remote.listener != DSD_INVALID_SOCKET);
    DSD_SNPRINTF(input, sizeof input, "tcp:127.0.0.1:%d", local_port(g_remote.listener));
    assert(dsd_socket_listen(g_remote.listener, 1) == 0);
    return waits_on(input, "-fz");
}

/* A program that does not share: the same changes while the lock is held and the file is in use, written and refused as
   ever, with nothing owed. */
static int
case_unshared(void) {
    dsd_test_process* user = start_user(LIST);
    user_goes_on();
    dsd_test_process* holder = start_holder();
    begin(0);
    switch_off(101);
    assert(holds(in_dir(LIST), EDITED) && g_state->ui_msg[0] == '\0');
    assert(learn(9001, "Unit 1") == DSD_TG_POLICY_LEARN_ADDED && holds(in_dir(LIST), EDITED "9001,D,Unit 1\n"));
    /* Another file with the same rows is the same list, and one that is gone is not begun again with a name alone. */
    put(in_dir("imports" SEP "new"), EDITED "9001,D,Unit 1\n");
    assert(dsd_replace_file_with_temp(in_dir("imports" SEP "new"), in_dir(LIST)) == 0);
    switch_off(102);
    assert(holds(in_dir(LIST), EDITED2 "9001,D,Unit 1\n"));
    assert(dsd_remove_file(in_dir(LIST)) == 0);
    assert(learn(9002, "Unit 2") == DSD_TG_POLICY_LEARN_ADDED);
    assert(told("group list changed on disk, reload it") && dsd_path_exists_nofollow(in_dir(LIST)) == 0);
    /* A refusal is asked again with every change, as it is told. */
    put(in_dir(LIST), BEFORE);
    switch_off(103);
    assert(told("group list changed on disk, reload it") && holds(in_dir(LIST), BEFORE));
    switch_off(104);
    assert(told("group list changed on disk, reload it") && holds(in_dir(LIST), BEFORE));
    /* An export goes over whatever is there when it is written. */
    export_to(in_dir("imports" SEP "out.csv"));
    put(in_dir("imports" SEP "out.csv"), "somebody else's\n");
    drain();
    assert(told("Applied: Talkgroup list exported") && !holds(in_dir("imports" SEP "out.csv"), "somebody else's\n"));
    assert(dsd_tg_policy_owed_path(g_state) == NULL && !dsd_app_tg_save_due() && dsd_runtime_publish_pending() == 0);
    end();
    assert(dsd_test_mark_set(g_marks, "let-go") == 0);
    assert(dsd_test_process_wait(user) == 0 && dsd_test_process_wait(holder) == 0);
    return 0;
}

static const named_case*
test_parts(void) {
    static const named_case k_parts[] = {{NULL, NULL}};
    return k_parts;
}

static const named_case*
test_cases(void) {
    static const named_case k_cases[] = {
        {"saved", case_saved},
        {"named_by_home", case_named_by_home},
        {"owed", case_owed},
        {"owed_then_refused", case_owed_then_refused},
        {"in_use", case_in_use},
        {"list_switch", case_list_switch},
        {"scan_row", case_scan_row},
        {"one_file_two_lists", case_one_file_two_lists},
        {"other_file", case_other_file},
        {"name_refused", case_name_refused},
        {"name_not_added", case_name_not_added},
        {"other_place", case_other_place},
        {"no_locks", case_no_locks},
        {"export", case_export},
        {"export_after_refusal", case_export_after_refusal},
        {"shutdown", case_shutdown},
        {"silent_input", case_silent_input},
        {"reconnect", case_reconnect},
        {"unshared", case_unshared},
        {NULL, NULL},
    };
    return k_cases;
}
