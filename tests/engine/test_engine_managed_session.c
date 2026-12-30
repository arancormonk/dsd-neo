// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A whole session on managed files (dsd-neo/core/managed_share.h), beside another program: the real start, run, command
 * queue and remote API commands in one process, the importer of another program in a second one. One case per run, named
 * by the first argument; "--second <part> <folder>" is how a case starts this program again. No program calls
 * dsd_managed_share() yet, so this test is the host that does.
 *
 * command_files.c is built for this test to call test_managed_reserve() for dsd_managed_reserve() (tests/CMakeLists.txt),
 * so that something can happen between a command's reservation and its place in the queue.
 */

#include <assert.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/engine/p25_bandplan_export.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "managed_folder.h"
#include "managed_host.h"
#include "second_process.h"
#include "test_env.h"
#include "test_support.h"

#ifdef __linux__
#include <sys/inotify.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#undef dsd_managed_reserve
int dsd_managed_reserve(const char* const* paths, size_t count, const char* export_path, dsd_managed_command** out);

#define GROUPS "id,mode,name\n101,A,North\n102,A,South\n"
#define CHANS  "channel,frequency\n1,451000000\n2,452000000\n"
#define KEYS   "key id(hex),key value (hex)\n0010,0A0A0B0B0C0C0D0D\n"

static void (*g_after_reserve)(void);

int
test_managed_reserve(const char* const* paths, size_t count, const char* export_path, dsd_managed_command** out) {
    const int rc = dsd_managed_reserve(paths, count, export_path, out);
    if (g_after_reserve != NULL) {
        g_after_reserve();
    }
    return rc;
}

/* ---- importing, as another program does it ---- */

static int
install_pair(const char* group, const char* chan) {
    dsd_rr_provenance prov[2];
    DSD_MEMSET(prov, 0, sizeof prov);
    for (int i = 0; i < 2; i++) {
        prov[i].sid = 7;
        DSD_SNPRINTF(prov[i].site_ids, sizeof prov[i].site_ids, "%s", "11");
        DSD_SNPRINTF(prov[i].kind, sizeof prov[i].kind, "%s", i == 0 ? "group" : "chan");
    }
    const char* paths[2] = {in_dir("imports" SEP "site group.csv"), in_dir("imports" SEP "site chan.csv")};
    const dsd_app_import_file files[2] = {{paths[0], group, strlen(group), &prov[0], NULL},
                                          {paths[1], chan, strlen(chan), &prov[1], NULL}};
    dsd_app_import_left left;
    return dsd_app_import_install(files, 2U, &left);
}

/* The same while another program does so too. On a busy machine the lock can be out of reach for longer than an import
   waits for it; nobody waits for ever here either. */
static int
install_pair_in_turn(const char* group, const char* chan) {
    const uint64_t until_ms = dsd_realtime_mono_ms() + 120000U;
    int rc = install_pair(group, chan);
    while (rc == DSD_APP_IMPORT_NOT_NOW && dsd_realtime_mono_ms() < until_ms) {
        rc = install_pair(group, chan);
    }
    return rc;
}

static int
replace(const char* name, const char* text) {
    return dsd_app_import_replace_checked(in_dir(name), text, strlen(text), 0, NULL);
}

/* ---- the parts of the second process ---- */

/* A program that starts, runs and ends, waiting at each step until it is told to go on. */
static void
step(const char* name) {
    char go[64];
    DSD_SNPRINTF(go, sizeof go, "after-%s", name);
    assert(dsd_test_mark_set(g_marks, name) == 0);
    assert(dsd_test_mark_await(g_marks, go) == 0);
}

static int
step_running(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    (void)context;
    step("running");
    dsd_exitflag_store(1);
    return 0;
}

static int
second_steps(void) {
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    step("idle");
    session_open();
    dsd_managed_session_begin(); /* what a window does before it reads its lists */
    step("preparing");
    const char* const options[] = {"-G", in_dir("imports" SEP "group.csv"), NULL};
    assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
    step("started");
    const dsd_engine_lifecycle_hooks hooks = {.start = step_running};
    (void)dsd_engine_run_with_lifecycle(g_opts, g_state, &hooks);
    step("over");
    session_close();
    return 0;
}

enum { k_imports = 60 };

static int
second_imports(void) {
    assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED);
    assert(dsd_test_mark_set(g_marks, "ready") == 0);
    assert(dsd_test_mark_await(g_marks, "go") == 0);
    for (int i = 0; i < k_imports; i++) {
        assert(install_pair_in_turn("id,mode,name\n201,A,East\n", "channel,frequency\n3,453000000\n") == 0);
    }
    return 0;
}

static const named_case*
test_parts(void) {
    static const named_case k_parts[] = {{"steps", second_steps}, {"import", second_imports}, {NULL, NULL}};
    return k_parts;
}

/* ---- the cases ---- */

/* The list of a program that starts is replaced before it begins and after it ended, and at no step between. */
static int
case_start_against_replacement(void) {
    static const struct {
        const char* step;
        int answer;
        const char* why;
    } k_steps[] = {
        {"idle", 0, ""},
        {"preparing", DSD_APP_IMPORT_NOT_NOW, "in use by the terminal program, which is starting; try again"},
        {"started", DSD_APP_IMPORT_NOT_NOW, "in use by the terminal program"},
        {"running", DSD_APP_IMPORT_NOT_NOW, "in use by the terminal program"},
        {"over", 0, ""},
    };

    put(in_dir("imports" SEP "group.csv"), GROUPS);
    put(in_dir("imports" SEP "other.csv"), GROUPS);
    dsd_test_process* second = start_second("steps", "");
    for (size_t i = 0; i < sizeof k_steps / sizeof k_steps[0]; i++) {
        char go[64];
        char text[64];
        assert(dsd_test_mark_await(g_marks, k_steps[i].step) == 0);
        if (i == 0U) {
            assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED);
        }
        DSD_SNPRINTF(text, sizeof text, "id,mode,name\n30%zu,A,West\n", i);
        assert(replace("imports" SEP "group.csv", text) == k_steps[i].answer);
        assert(strcmp(dsd_managed_refusal(), k_steps[i].why) == 0);
        assert(holds(in_dir("imports" SEP "group.csv"), text) == (k_steps[i].answer == 0));
        /* Its other files are free as soon as it knows what it uses. */
        assert(replace("imports" SEP "other.csv", text) == (i == 1U ? DSD_APP_IMPORT_NOT_NOW : 0));
        DSD_SNPRINTF(go, sizeof go, "after-%s", k_steps[i].step);
        assert(dsd_test_mark_set(g_marks, go) == 0);
    }
    assert(dsd_test_process_wait(second) == 0);
    return 0;
}

/* Two programs import one site at once, over and over: always both files of one of them, and nothing left over. */
static int
no_leftover(const char* name, void* user) {
    (void)user;
    assert(strcmp(name, "site group.csv") == 0 || strcmp(name, "site chan.csv") == 0
           || strcmp(name, "site group.csv.rr") == 0 || strcmp(name, "site chan.csv.rr") == 0);
    return 0;
}

static int
case_two_imports(void) {
    dsd_test_process* second = start_second("import", "");
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    assert(dsd_test_mark_await(g_marks, "ready") == 0);
    assert(dsd_test_mark_set(g_marks, "go") == 0);
    for (int i = 0; i < k_imports; i++) {
        assert(install_pair_in_turn(GROUPS, CHANS) == 0);
        /* Read where nobody writes: the two files belong together. */
        const char* const paths[2] = {in_dir("imports" SEP "site group.csv"), in_dir("imports" SEP "site chan.csv")};
        dsd_file_lock* claim = NULL;
        const uint64_t until_ms = dsd_realtime_mono_ms() + 120000U;
        dsd_managed_status claimed = dsd_managed_claim(paths, 2U, &claim);
        while (claimed == DSD_MANAGED_BUSY && dsd_realtime_mono_ms() < until_ms) {
            claimed = dsd_managed_claim(paths, 2U, &claim);
        }
        assert(claimed == DSD_MANAGED_OK && claim != NULL);
        assert(holds(paths[0], GROUPS) == holds(paths[1], CHANS));
        dsd_file_lock_release(claim);
    }
    assert(dsd_test_process_wait(second) == 0);
    assert(dsd_dir_list(in_dir("imports"), no_leftover, NULL) == 0);
    return 0;
}

/* What another program uses is not imported over, refreshed, removed or exported over. */
static int
case_in_use(void) {
    p25_bandplan_row_t row;
    DSD_MEMSET(&row, 0, sizeof row);
    row.iden = 1;
    row.entry.base_freq = 1000;
    row.entry.chan_spac = 100;
    dsd_test_process* second = start_user("imports" SEP "site group.csv");
    user_goes_on();
    const char* group = in_dir("imports" SEP "site group.csv");
    assert(install_pair(GROUPS, CHANS) == 0); /* unshared: as ever */
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    assert(install_pair("id,mode,name\n1,A,No\n", "channel,frequency\n1,453000000\n") == DSD_APP_IMPORT_NOT_NOW);
    assert(strcmp(dsd_managed_refusal(), "in use by the desktop window") == 0);
    assert(holds(group, GROUPS) && holds(in_dir("imports" SEP "site chan.csv"), CHANS));
    assert(replace("imports" SEP "site group.csv", "id,mode,name\n1,A,No\n") == DSD_APP_IMPORT_NOT_NOW);
    assert(dsd_app_import_remove(group) == DSD_APP_IMPORT_KEPT && holds(group, GROUPS));
    assert(dsd_path_exists_nofollow(in_dir("imports" SEP "site group.csv.rr")) == 1);
    dsd_managed_choose(group);
    assert(csvP25BandplanExportRows(group, &row, 1) == -1 && holds(group, GROUPS));
    let_go(second);
    assert(csvP25BandplanExportRows(group, &row, 1) == 0 && !holds(group, GROUPS));
    assert(dsd_app_import_remove(group) == DSD_APP_IMPORT_REMOVED);
    assert(install_pair(GROUPS, CHANS) == 0);
    return 0;
}

static dsd_trunk_tune_result
tuned(dsd_opts* opts, dsd_state* state, long freq, int sps, uint64_t request_id) {
    (void)sps;
    (void)request_id;
    opts->rtlsdr_center_freq = (uint32_t)freq;
    state->trunk_cc_freq = freq;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

/* One command of a remote client, and what the decoder makes of it. */
static void
command(const char* name, int id, const char* path) {
    send_path(name, id, path);
    dsd_runtime_pump_controls(g_opts, g_state);
}

/* The browser asks to delete the import whose list or map is @p path: refused, whoever of the scan uses it. */
static void
expect_not_deleted(const char* path) {
    static dsd_app_import_delete_payload request;
    dsd_app_import_delete_result result;
    DSD_MEMSET(&request, 0, sizeof request);
    DSD_SNPRINTF(request.name, sizeof request.name, "%s", "Site");
    DSD_SNPRINTF(request.group.path, sizeof request.group.path, "%s", path);
    request.request = 7U;
    assert(dsd_app_command_import_delete(&request) == DSD_APP_COMMAND_SUBMIT_QUEUED);
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(dsd_app_import_delete_result_get(&result) == 1 && result.code == DSD_APP_IMPORT_DELETE_REFUSED);
    if (strcmp(result.text, "This session uses Site. Choose another system first, then delete it.") != 0
        || dsd_path_exists_nofollow(path) != 1) {
        DSD_FPRINTF(stderr, "%s: \"%s\"\n", path, result.text);
        assert(0);
    }
}

/* Every managed file a run opens is on its lease once that was narrowed: the ones the options name, the rows of scan
   targets and of a parked list, the files those name, and what commands bring. On Linux the opens are what the system
   saw. */
static int
case_every_file(void) {
    static const char* const k_files[] = {
        "imports/targets.csv",   "imports/parked.csv",      "imports/global.csv",       "imports/radios.csv",
        "imports/chans.csv",     "imports/keys.csv",        "imports/plan.csv",         "imports/row group.csv",
        "imports/map.csv",       "imports/parked keys.csv", "imports/parked group.csv", "//profile/prof_1",
        "imports/new group.csv", "imports/new keys.csv",
    };
    put(in_dir("imports" SEP "global.csv"), GROUPS);
    put(in_dir("imports" SEP "row group.csv"), GROUPS);
    put(in_dir("imports" SEP "parked group.csv"), GROUPS);
    put(in_dir("imports" SEP "new group.csv"), GROUPS);
    put(in_dir("imports" SEP "chans.csv"), CHANS);
    put(in_dir("imports" SEP "keys.csv"), KEYS);
    put(in_dir("imports" SEP "parked keys.csv"), KEYS);
    put(in_dir("imports" SEP "new keys.csv"), KEYS);
    put(in_dir("imports" SEP "radios.csv"), "id,name\n9001,Unit 1\n");
    put(in_dir("imports" SEP "map.csv"), "tg,keyid\n123,10\n");
    put(in_dir("imports" SEP "plan.csv"), "iden,base_hz,spacing_hz,type,tx_offset_hz,bandwidth_hz,wacn,sysid\n"
                                          "0,851006250,6250,1,-45000000,12500,,\n");
    /* Filled in once when the target list is read, and once more when the map is: both have a variable. */
    char map[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(map, sizeof map, "%s", in_dir("imports" SEP "$DSD_NEO_TEST_MAP_NAME.csv"));
    assert(dsd_test_setenv("DSD_NEO_TEST_MAP", map, 1) == 0
           && dsd_test_setenv("DSD_NEO_TEST_MAP_NAME", "chans", 1) == 0);
    put(in_dir("imports" SEP "targets.csv"),
        "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv,options,p25_bandplan_csv\n"
        "one,dmr-trunk,451000000,$DSD_NEO_TEST_MAP,250,1200,,keys.csv,,\n"
        "two,p25-trunk,851000000,,250,1200,,,-G \"row group.csv\" --key-profile-ref prof_1,plan.csv\n"
        "three,dmr-conventional,452000000,,250,1200,,,--dmr-tg-key-csv map.csv,\n");
    put(in_dir("imports" SEP "parked.csv"),
        "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv,options\n"
        "four,p25-trunk,852000000,,250,1200,,parked keys.csv,-G \"parked group.csv\"\n");
    session_open();
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
#ifdef __linux__
    const int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    assert(watch >= 0 && inotify_add_watch(watch, in_dir("imports"), IN_OPEN) >= 0);
#endif
    const char* const options[] = {"--trunk-scan",
                                   in_dir("imports" SEP "targets.csv"),
                                   "--trunk-scan-off",
                                   in_dir("imports" SEP "parked.csv"),
                                   "-G",
                                   in_dir("imports" SEP "global.csv"),
                                   "--src-csv",
                                   in_dir("imports" SEP "radios.csv"),
                                   NULL};
    assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
    assert(strstr(lease_of(1), "*|") == NULL);
    g_opts->use_rigctl = 1;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_freq_request = tuned, .tune_to_cc_request = tuned});
    char error[256] = "";
    if (dsd_engine_trunk_scan_init(g_opts, g_state, error, sizeof error) != 0) {
        DSD_FPRINTF(stderr, "scan: %s\n", error);
        assert(0);
    }
    dsd_app_frontend_runtime_start(g_opts, g_state);
    dsd_managed_session_running(1);
    command("import_group_list", DSD_APP_CMD_IMPORT_GROUP_LIST, in_dir("imports" SEP "new group.csv"));
    command("import_keys_hex", DSD_APP_CMD_IMPORT_KEYS_HEX, in_dir("imports" SEP "new keys.csv"));
    const char* const lease = lease_of(1);
    for (size_t i = 0; i < sizeof k_files / sizeof k_files[0]; i++) {
        char entry[128];
        DSD_SNPRINTF(entry, sizeof entry, "%s|", k_files[i]);
        if (strstr(lease, entry) == NULL) {
            DSD_FPRINTF(stderr, "%s is not on the lease \"%s\"\n", k_files[i], lease);
            assert(0);
        }
    }
#ifdef __linux__
    char events[65536] __attribute__((aligned(__alignof__(struct inotify_event))));
    const ssize_t got = read(watch, events, sizeof events);
    assert(got > 0 && close(watch) == 0);
    int opened = 0;
    for (const char* at = events; at < events + got;) {
        const struct inotify_event* event = (const struct inotify_event*)(const void*)at;
        at += sizeof *event + event->len;
        if (event->len == 0U || (event->mask & IN_ISDIR) != 0U) {
            continue;
        }
        char entry[320];
        DSD_SNPRINTF(entry, sizeof entry, "imports/%s|", event->name);
        if (strstr(lease, entry) == NULL) {
            DSD_FPRINTF(stderr, "%s was opened and is not on the lease \"%s\"\n", event->name, lease);
            assert(0);
        }
        opened++;
    }
    assert(opened >= 13);
#endif
    expect_not_deleted(in_dir("imports" SEP "new group.csv"));    /* the list in force */
    expect_not_deleted(in_dir("imports" SEP "chans.csv"));        /* the target's on air */
    expect_not_deleted(in_dir("imports" SEP "row group.csv"));    /* another target's */
    expect_not_deleted(in_dir("imports" SEP "parked group.csv")); /* of a target list that is switched off */
    dsd_app_frontend_runtime_stop();
    dsd_engine_cleanup(g_opts, g_state);
    assert(lease_is(1, ""));
    session_close();
    return 0;
}

/* A start that is refused uses nothing afterwards, and one whose lease cannot be narrowed is refused. */
static int
case_refused_start(void) {
    put(in_dir("imports" SEP "group.csv"), GROUPS);
    session_open();
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    const char* const wrong[] = {"-G", in_dir("imports" SEP "group.csv"), "-C", in_dir("imports" SEP "none.csv"), NULL};
    assert(start_with(wrong) != DSD_BOOTSTRAP_CONTINUE);
    assert(lease_is(1, ""));
    const char* const right[] = {"-G", in_dir("imports" SEP "group.csv"), NULL};
    assert(start_with(right) == DSD_BOOTSTRAP_CONTINUE);
    assert(lease_is(1, "imports/group.csv|"));
    dsd_engine_release_outputs(g_opts, g_state); /* a start that was given up before it ran */
    assert(lease_is(1, ""));
    dsd_managed_session_begin();
    assert(lease_is(1, "*|"));
    dsd_test_process* holder = start_holder();
    assert(start_with(right) == DSD_BOOTSTRAP_ERROR);
    let_go(holder);
    /* Its slot went with it, so the lease that still reads "*" keeps nobody out. */
    dsd_managed_session_begin();
    assert(dsd_managed_session_narrow() == 0 && lease_is(1, ""));
    session_close();
    return 0;
}

/* A command's files are on the lease from its submission on, and leave it when it is refused, dropped or done without
   them; a reload "if it is in use" puts nothing on it. */
static int
case_commands(void) {
    put(in_dir("imports" SEP "group.csv"), GROUPS);
    put(in_dir("imports" SEP "other.csv"), GROUPS);
    put(in_dir("imports" SEP "chans.csv"), CHANS);
    const char* other = in_dir("imports" SEP "other.csv");
    session_open();
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    const char* const options[] = {"-G", in_dir("imports" SEP "group.csv"), NULL};
    assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST, other) == DSD_APP_COMMAND_SUBMIT_REJECTED);
    assert(lease_is(1, "imports/group.csv|")); /* no session takes commands yet */
    dsd_app_frontend_runtime_start(g_opts, g_state);
    dsd_managed_session_running(1);
    /* Queued, then used. */
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP, in_dir("imports" SEP "chans.csv")) > 0);
    assert(lease_is(1, "imports/group.csv|imports/chans.csv|"));
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(lease_is(1, "imports/group.csv|imports/chans.csv|"));
    /* A map that names another managed file, found while it is loaded: registered with one try, and refused with the map
       when another program holds the lock. */
    put(in_dir("imports" SEP "row keys.csv"), KEYS);
    put(in_dir("imports" SEP "keyed.csv"), "channel,frequency,name,keys_hex_csv\n7,453000000,Seven,row keys.csv\n");
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP, in_dir("imports" SEP "keyed.csv")) > 0);
    dsd_test_process* busy = start_holder();
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(strcmp(g_opts->chan_in_file, in_dir("imports" SEP "chans.csv")) == 0);
    assert(strncmp(g_state->ui_msg, "Failed: Channel map import", 26) == 0);
    let_go(busy);
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP, in_dir("imports" SEP "keyed.csv")) > 0);
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(strcmp(g_opts->chan_in_file, in_dir("imports" SEP "keyed.csv")) == 0);
    static const char lease[] =
        "imports/group.csv|imports/chans.csv|imports/keyed.csv|imports/row keys.csv|"; /* what is used from here on */
    assert(lease_is(1, lease));
    /* A conditional reload of a file the session does not use. */
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD, other) > 0);
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP_RELOAD, other) > 0);
    assert(lease_is(1, lease));
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(lease_is(1, lease));
    /* Done without its file: a config that is not applied. */
    static dsdneoUserConfig cfg;
    cfg.has_trunking = 1;
    cfg.trunk_scanner = 1;
    DSD_SNPRINTF(cfg.trunk_group_csv, sizeof cfg.trunk_group_csv, "%s", other);
    g_opts->trunk_scan_enabled = 1; /* the conventional scanner is refused beside it */
    assert(dsd_app_command_apply_config(&cfg) > 0);
    assert(strstr(lease_of(1), "imports/other.csv|") != NULL);
    dsd_runtime_pump_controls(g_opts, g_state);
    g_opts->trunk_scan_enabled = 0;
    assert(lease_is(1, lease));
    /* Pushed out of the full queue by newer ones. */
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_KEYS_HEX, other) > 0);
    assert(strstr(lease_of(1), "imports/other.csv|") != NULL);
    for (int i = 0; i < 4096 && strstr(lease_of(1), "imports/other.csv|") != NULL; i++) {
        assert(dsd_app_command_action(DSD_APP_CMD_UI_MSG_CLEAR) > 0);
    }
    assert(lease_is(1, lease));
    /* Cancelled with the session's end. */
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_KEYS_HEX, other) > 0);
    assert(strstr(lease_of(1), "imports/other.csv|") != NULL);
    dsd_app_frontend_runtime_stop();
    assert(lease_is(1, lease));
    /* The lock busy: the command is not sent, once it has waited for it. */
    dsd_app_frontend_runtime_start(g_opts, g_state);
    dsd_managed_session_running(0);
    dsd_test_process* holder = start_holder();
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_KEYS_HEX, other) == DSD_APP_COMMAND_SUBMIT_REJECTED);
    let_go(holder);
    dsd_app_frontend_runtime_stop();
    dsd_engine_cleanup(g_opts, g_state);
    assert(lease_is(1, ""));
    session_close();
    return 0;
}

/* The session ends, and the next one takes commands. */
static void
next_session(void) {
    dsd_app_frontend_runtime_stop();
    dsd_managed_session_end();
    dsd_managed_session_begin();
    assert(dsd_managed_session_narrow() == 0);
    dsd_app_frontend_runtime_start(g_opts, g_state);
}

/* A command given to a session that ended before it was queued is not the next one's, whose lease lacks its file. */
static int
case_command_of_last_session(void) {
    const char* group = in_dir("imports" SEP "group.csv");
    put(group, GROUPS);
    session_open();
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    const char* const options[] = {NULL};
    assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
    dsd_app_frontend_runtime_start(g_opts, g_state);
    g_after_reserve = next_session;
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST, group) == DSD_APP_COMMAND_SUBMIT_REJECTED);
    assert(dsd_app_command_action(DSD_APP_CMD_UI_MSG_CLEAR) > 0); /* it names no file */
    g_after_reserve = NULL;
    assert(lease_is(1, ""));
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(g_opts->group_in_file[0] == '\0');
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST, group) > 0);
    assert(lease_is(1, "imports/group.csv|"));
    dsd_app_frontend_runtime_stop();
    dsd_engine_cleanup(g_opts, g_state);
    session_close();
    return 0;
}

/* A name without an end in its own field is not read on into the next one, which may be a key: the command is refused,
   and its other files are not protected either. */
static int
case_command_fields(void) {
    static dsd_app_decryption_payload keys;
    session_open();
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    const char* const options[] = {NULL};
    assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
    dsd_app_frontend_runtime_start(g_opts, g_state);
    DSD_SNPRINTF(keys.keys_hex, sizeof keys.keys_hex, "%s", in_dir("imports" SEP "keys.csv"));
    DSD_MEMSET(keys.profile_ref, 'p', sizeof keys.profile_ref);
    DSD_SNPRINTF(keys.value, sizeof keys.value, "%s", "0A0A0B0B0C0C");
    assert(dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &keys, sizeof keys) == DSD_APP_COMMAND_SUBMIT_REJECTED);
    assert(lease_is(1, ""));
    keys.profile_ref[sizeof keys.profile_ref - 1U] = '\0';
    assert(dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &keys, sizeof keys) > 0);
    char lease[256];
    DSD_SNPRINTF(lease, sizeof lease, "imports/keys.csv|%s%s|", DSD_MANAGED_PROFILE, keys.profile_ref);
    assert(lease_is(1, lease));
    /* Every other field, and a text that is a whole payload. */
    char* const fields[] = {keys.keys_hex, keys.keys_dec, keys.map_file};
    const size_t sizes[] = {sizeof keys.keys_hex, sizeof keys.keys_dec, sizeof keys.map_file};
    for (size_t i = 0; i < 3U; i++) {
        DSD_MEMSET(&keys, 0, sizeof keys);
        DSD_MEMSET(fields[i], 'x', sizes[i]);
        assert(dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &keys, sizeof keys)
               == DSD_APP_COMMAND_SUBMIT_REJECTED);
    }
    char list[sizeof(dsd_app_tg_export_payload) + 16U] = {0}; /* its path goes on to the payload's end */
    DSD_MEMSET(list + offsetof(dsd_app_tg_export_payload, path), 'x',
               sizeof list - offsetof(dsd_app_tg_export_payload, path));
    assert(dsd_app_command_submit(DSD_APP_CMD_TG_LIST_EXPORT, list, sizeof list) == DSD_APP_COMMAND_SUBMIT_REJECTED);
    list[sizeof list - 1U] = '\0';
    assert(dsd_app_command_submit(DSD_APP_CMD_TG_LIST_EXPORT, list, sizeof list) > 0);
    assert(dsd_app_command_submit(DSD_APP_CMD_IMPORT_KEYS_HEX, "keys", 4U) == DSD_APP_COMMAND_SUBMIT_REJECTED);
    /* One its handler would cut short, and so export over another file than the one that was looked at. */
    char longer[1025];
    DSD_MEMSET(longer, 'x', sizeof longer);
    longer[sizeof longer - 1U] = '\0';
    assert(dsd_app_command_submit(DSD_APP_CMD_EXPORT_P25_BANDPLAN, longer, sizeof longer)
           == DSD_APP_COMMAND_SUBMIT_REJECTED);
    assert(lease_is(1, lease));
    dsd_app_frontend_runtime_stop();
    assert(lease_is(1, ""));
    dsd_engine_cleanup(g_opts, g_state);
    session_close();
    return 0;
}

static void
know_a_plan(void) {
    g_state->p25_iden_fdma[1].populated = 1;
    g_state->p25_iden_fdma[1].base_freq = 170201250;
    g_state->p25_iden_fdma[1].chan_spac = 50;
    g_state->p25_iden_fdma[1].chan_type = 1;
    g_state->p25_iden_fdma[1].trust = 2;
}

/* An export goes over what was there when it was asked for, and one that was refused leaves no word on that. */
static int
case_export_command(void) {
    const char* plan = in_dir("imports" SEP "plan out.csv");
    session_open();
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    const char* const options[] = {NULL};
    assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
    know_a_plan();
    dsd_app_frontend_runtime_start(g_opts, g_state);
    assert(dsd_app_command_set_string(DSD_APP_CMD_EXPORT_P25_BANDPLAN, plan) > 0);
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(strncmp(g_state->ui_msg, "Applied: 1 P25 band plan", 24) == 0 && dsd_path_exists_nofollow(plan) == 1);
    /* Asked for while nothing was there. */
    assert(dsd_remove_file(plan) == 0);
    assert(dsd_app_command_set_string(DSD_APP_CMD_EXPORT_P25_BANDPLAN, plan) > 0);
    put(plan, "another program's\n");
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(strncmp(g_state->ui_msg, "Failed: P25 band plan", 21) == 0 && holds(plan, "another program's\n"));
    assert(dsd_app_command_set_string(DSD_APP_CMD_EXPORT_P25_BANDPLAN, plan) > 0);
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(!holds(plan, "another program's\n"));
    /* Refused before it runs. */
    put(plan, "another program's\n");
    assert(dsd_app_command_set_string(DSD_APP_CMD_EXPORT_P25_BANDPLAN, plan) > 0);
    g_opts->playfiles = 1;
    dsd_runtime_pump_controls(g_opts, g_state);
    g_opts->playfiles = 0;
    assert(strncmp(g_state->ui_msg, "Applied", 7) != 0 && holds(plan, "another program's\n"));
    assert(dsd_engine_p25_bandplan_export(g_opts, g_state, plan) < 0 && holds(plan, "another program's\n"));
    dsd_app_frontend_runtime_stop();
    dsd_engine_cleanup(g_opts, g_state);
    session_close();
    return 0;
}

/* A band plan exported when the session ends goes over what was there when its name was given, and over nothing else. */
static int
case_export_at_end(void) {
    const char* plan = in_dir("imports" SEP "plan out.csv");
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    for (int round = 0; round < 2; round++) {
        session_open();
        const char* const options[] = {"--p25-bandplan-export", plan, NULL};
        assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
        know_a_plan();
        if (round == 0) {
            put(plan, "another program's\n");
        }
        dsd_engine_cleanup(g_opts, g_state);
        assert(holds(plan, "another program's\n") == (round == 0)); /* the second round chose it as it was */
        session_close();
    }
    return 0;
}

/* A configuration never names a file made for one start, and is never saved among the managed files; unshared, nothing is
   asked. */
static int
case_config(void) {
    static dsdneoUserConfig cfg;
    char made[DSD_TEST_PATH_MAX];
    char list[DSD_TEST_PATH_MAX];
    const char* path = in_dir("saved.ini");
    const char* managed = in_dir("imports" SEP "saved.ini");
    assert(dsd_user_config_save_atomic(managed, &cfg) == 0 && dsd_remove_file(managed) == 0);
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_session_dir(made, sizeof made) == 0);
    assert(dsd_test_path_join(list, sizeof list, made, "targets.csv") == 0);
    put(list, "x\n");
    cfg.has_trunk_scan = 1;
    cfg.trunk_scan_list_count = 1;
    cfg.trunk_scan_lists_named = 1U;
    DSD_SNPRINTF(cfg.trunk_scan_lists[0].path, sizeof cfg.trunk_scan_lists[0].path, "%s", list);
    assert(dsd_user_config_save_atomic(path, &cfg) != 0 && dsd_path_exists_nofollow(path) == 0);
    DSD_SNPRINTF(cfg.trunk_scan_lists[0].path, sizeof cfg.trunk_scan_lists[0].path, "%s",
                 in_dir("imports" SEP "targets.csv"));
    cfg.has_trunking = 1;
    DSD_SNPRINTF(cfg.trunk_group_csv, sizeof cfg.trunk_group_csv, "%s", list);
    assert(dsd_user_config_save_atomic(path, &cfg) != 0 && dsd_path_exists_nofollow(path) == 0);
    cfg.trunk_group_csv[0] = '\0';
    assert(dsd_user_config_save_atomic(managed, &cfg) != 0 && dsd_path_exists_nofollow(managed) == 0);
    managed = in_dir("library" SEP "new" SEP "saved.ini"); /* no folder is made for it either */
    assert(dsd_user_config_save_atomic(managed, &cfg) != 0);
    assert(dsd_path_exists_nofollow(in_dir("library" SEP "new")) == 0);
    assert(dsd_user_config_save_atomic(path, &cfg) == 0 && dsd_path_exists_nofollow(path) == 1);
    dsd_managed_session_end();
    return 0;
}

/* A whole session of a program that does not share: the config folder gains no file, and nobody is asked. */
static int
nothing_new(const char* name, void* user) {
    (void)user;
    DSD_FPRINTF(stderr, "%s is new\n", name);
    assert(0);
    return 0;
}

static int
case_unshared(void) {
    put(in_dir("imports" SEP "site group.csv"), GROUPS);
    /* It uses the file, which is replaced and removed all the same. */
    dsd_test_process* second = start_user("imports" SEP "site group.csv");
    user_goes_on();
    session_open();
    const char* const options[] = {"-G", in_dir("imports" SEP "site group.csv"), NULL};
    assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
    dsd_app_frontend_runtime_start(g_opts, g_state);
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST, in_dir("imports" SEP "site group.csv")) > 0);
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(replace("imports" SEP "site group.csv", "id,mode,name\n5,A,New\n") == 0);
    assert(dsd_app_import_remove(in_dir("imports" SEP "site group.csv")) == DSD_APP_IMPORT_REMOVED);
    dsd_app_frontend_runtime_stop();
    dsd_engine_cleanup(g_opts, g_state);
    session_close();
    let_go(second);
    assert(dsd_path_exists_nofollow(in_dir("library.sessions" SEP "02.lock")) == 0);
    assert(dsd_dir_list(in_dir("imports"), nothing_new, NULL) == 0);
    return 0;
}

static const named_case*
test_cases(void) {
    static const named_case k_cases[] = {
        {"start_against_replacement", case_start_against_replacement},
        {"two_imports", case_two_imports},
        {"in_use", case_in_use},
        {"every_file", case_every_file},
        {"refused_start", case_refused_start},
        {"commands", case_commands},
        {"command_of_last_session", case_command_of_last_session},
        {"command_fields", case_command_fields},
        {"export_command", case_export_command},
        {"export_at_end", case_export_at_end},
        {"config", case_config},
        {"unshared", case_unshared},
        {NULL, NULL},
    };
    return k_cases;
}
