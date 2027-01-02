// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_TESTS_UI_SHARED_IMPORTS_HOST_H_
#define DSD_NEO_TESTS_UI_SHARED_IMPORTS_HOST_H_

/*
 * What the tests of the terminal's imports with shared files have in common (UI_SHARED_IMPORTS_*, UI_SHARED_WIZARD_*):
 * the program of managed_host.h with the terminal's panel, browser, picker, choosers, prompts and jobs, which are the
 * real ones, on a screen that shows nothing. The status line is kept, and a chooser's title and rows are read from it.
 * The library's stores are written as another program would.
 */

#include <assert.h>
#include <curses.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_imports.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/ui/menu_core.h>
#include <dsd-neo/ui/menu_defs.h>
#include <dsd-neo/ui/ui_prims.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "csv_picker.h"
#include "managed_folder.h"
#include "managed_host.h"
#include "menu_internal.h"
#include "menu_prompts.h"
#include "rr_browse.h"
#include "rr_panel.h"
#include "scan_list_modal.h"
#include "second_process.h"
#include "test_env.h"
#include "test_support.h"
#include "ui_job.h"
#include "ui_text.h"

/* ---- A screen that shows nothing ---- */

WINDOW*
ui_make_window(int h, int w, int y, int x) {
    (void)h;
    (void)w;
    (void)y;
    (void)x;
    return NULL;
}

static char g_status[256];

void
ui_statusf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    (void)DSD_VSNPRINTF(g_status, sizeof g_status, fmt, ap);
    va_end(ap);
}

void
ui_status_expire_by(time_t until) {
    (void)until;
}

int
ui_status_peek(char* buf, size_t n, time_t now) {
    (void)now;
    (void)DSD_SNPRINTF(buf, n, "%s", g_status);
    return g_status[0] != '\0';
}

void
ui_status_clear_if_expired(time_t now) {
    (void)now;
}

int
scan_list_modal_active(void) {
    return 0;
}

int
scan_list_modal_handle_key(int ch) {
    (void)ch;
    return 0;
}

void
scan_list_modal_render(void) {}

void
scan_list_modal_tick(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
}

void
scan_list_modal_close(void) {}

/* The menu around it: two rows that do nothing. */
static void
no_action(void* v) {
    (void)v;
}

void
ui_menu_get_main_items(const NcMenuItem** out_items, size_t* out_n, UiCtx* ctx) {
    static const NcMenuItem k_items[] = {
        {.id = "one", .label = "One", .help = "One.", .on_select = no_action},
        {.id = "two", .label = "Two", .help = "Two.", .on_select = no_action},
    };
    (void)ctx;
    *out_items = k_items;
    *out_n = sizeof k_items / sizeof k_items[0];
}

int
ui_is_enabled(const NcMenuItem* it, const void* ctx) {
    (void)ctx;
    return it != NULL;
}

int
ui_is_selectable(const NcMenuItem* it, const void* ctx) {
    (void)ctx;
    return it != NULL;
}

int
ui_submenu_has_visible(const NcMenuItem* items, size_t n, const void* ctx) {
    (void)ctx;
    return items != NULL && n > 0U;
}

int
ui_next_selectable(const NcMenuItem* items, size_t n, const void* ctx, int from, int dir) {
    (void)items;
    (void)ctx;
    return (from + dir + (int)n) % (int)n;
}

int
ui_visible_index_for_item(const NcMenuItem* items, size_t n, const void* ctx, int idx) {
    (void)items;
    (void)n;
    (void)ctx;
    return idx;
}

int
ui_visible_count_and_maxlab(const NcMenuItem* items, size_t n, const void* ctx, int* out_maxlab) {
    (void)items;
    (void)ctx;
    if (out_maxlab != NULL) {
        *out_maxlab = 3;
    }
    return (int)n;
}

void
ui_overlay_layout(UiMenuFrame* f, const void* ctx) {
    (void)ctx;
    f->h = 10;
    f->w = 30;
}

void
ui_overlay_ensure_window(UiMenuFrame* f) {
    (void)f;
}

void
ui_overlay_recreate_if_needed(UiMenuFrame* f) {
    (void)f;
}

void
ui_draw_menu(WINDOW* menu_win, const NcMenuItem* items, size_t n, int hi, int* top_io, const char* title,
             const void* ctx) {
    (void)menu_win;
    (void)items;
    (void)n;
    (void)hi;
    (void)top_io;
    (void)title;
    (void)ctx;
}

/* ---- What the user does and sees ---- */

static inline void
expect_status(const char* want) {
    if (strcmp(g_status, want) != 0) {
        DSD_FPRINTF(stderr, "status: \"%s\"\n   not: \"%s\"\n", g_status, want);
        assert(0);
    }
}

/* Whether @p got is the file @p want, however its path is spelled: the programs resolve the folder, a test does not. */
static inline void
expect_file(const char* got, const char* want) {
    int same = 0;
    if (dsd_path_same_file(got, want, &same) != 0 || !same) {
        DSD_FPRINTF(stderr, "file: \"%s\"\n not: \"%s\"\n", got, want);
        assert(0);
    }
}

/* Frames until no job runs. */
static inline void
let_it_finish(void) {
    const uint64_t until_ms = dsd_realtime_mono_ms() + DSD_TEST_TURN_LIMIT_MS;
    while (ui_job_active()) {
        assert(dsd_realtime_mono_ms() < until_ms);
        ui_job_tick();
        rr_panel_tick(g_opts, g_state);
        dsd_sleep_ms(1);
    }
}

static inline void
expect_text(const char* got, const char* want) {
    if (got == NULL || strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "text: \"%s\"\n not: \"%s\"\n", got != NULL ? got : "(none)", want);
        assert(0);
    }
}

/* The chooser that is open: its title, and its rows up to NULL. */
static inline void
expect_chooser(const char* title, const char* const* rows) {
    expect_text(ui_chooser_test_title(), title);
    int count = 0;
    for (; rows[count] != NULL; count++) {
        expect_text(ui_chooser_test_item(count), rows[count]);
    }
    assert(ui_chooser_test_snapshot().count == count);
}

/* What the status line shows of the decoder's message, whose time does not run out on a slow machine. */
static inline void
keep_toast(void) {
    g_state->ui_msg_expire = dsd_realtime_time() + (time_t)(DSD_TEST_TURN_LIMIT_MS / 500);
}

static inline void
expect_toast(void) {
    char shown[sizeof g_state->ui_msg];
    assert(g_state->ui_msg[0] != '\0');
    (void)ui_text_sanitize(ui_text_unicode_output(), g_state->ui_msg, strlen(g_state->ui_msg), shown, sizeof shown);
    expect_status(shown);
}

/* Pick row @p row of the chooser, which opens with the first one. */
static inline void
pick(int row) {
    assert(ui_chooser_active());
    for (int i = 0; i < row; i++) {
        assert(ui_chooser_handle_key(KEY_DOWN) == 1);
    }
    ui_chooser_test_drawn(); /* there is no screen */
    assert(ui_chooser_handle_key('\n') == 1);
}

static inline void
expect_nothing_open(void) {
    assert(!ui_chooser_active() && !ui_prompt_active() && !ui_job_active());
    assert(rr_shared_browse_live_contexts_for_test() == 0);
    assert(ui_csv_shared_picker_live_contexts_for_test() == 0);
}

/* ---- The files ---- */

#define GROUPS "id,mode,name\n101,A,North\n"
#define CHANS  "channel,frequency\n1,451000000\n"

/* The path of the import @p name; good for as long as the test runs. */
static inline const char*
import_path(const char* name) {
    char at[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(at, sizeof at, "imports" SEP "%s", name);
    return in_dir(at);
}

/* Write @p text at @p path as a program does: as another file, moved over the old one. */
static inline void
put_new(const char* path, const char* text) {
    char staged[DSD_TEST_PATH_MAX + 8];
    DSD_SNPRINTF(staged, sizeof staged, "%s.put", path);
    put(staged, text);
    assert(dsd_replace_file_with_temp(staged, path) == 0);
}

/* A folder of a bundle, for the imports in it; terminal_end() removes it. */
static inline void
make_bundle(const char* name) {
    char at[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(at, sizeof at, "bundles" SEP "%s", name);
    (void)dsd_mkdir(import_path("bundles"), 0700);
    assert(dsd_mkdir(import_path(at), 0700) == 0);
}

static inline void
put_import(const char* name, const char* text, const char* record) {
    char side[DSD_TEST_PATH_MAX + 4];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", import_path(name));
    put_new(import_path(name), text);
    put_new(side, record);
}

/* The record of a file that came from RadioReference. */
static inline const char*
rr_record(const char* kind, int sid, const char* system, const char* site, const char* more) {
    static char text[1024];
    DSD_SNPRINTF(text, sizeof text,
                 "kind = %s\nsid = %d\nsite_ids = 11\nsystem_name = %s\nsite_label = %s\nimported_at = 1755500000\n%s",
                 kind, sid, system, site, more);
    return text;
}

static inline int
is_there(const char* path) {
    return dsd_path_exists_nofollow(path) == 1;
}

/* ---- What a pair reads and looks up (tests/CMakeLists.txt) ---- */

static int g_installed_untold;   /* the look-up of what was put in fails */
static const char* g_copy_fails; /* the end of the path that cannot be opened for its copy */
static int g_copy_gone;          /* and is not there then, for once */

int test_import_installed(const dsd_app_import_change* change, const char* path, dsd_app_import_seen* seen);
FILE* test_open_for_copy(const char* path, const char* mode);

int
test_import_installed(const dsd_app_import_change* change, const char* path, dsd_app_import_seen* seen) {
    return g_installed_untold ? -1 : dsd_app_import_installed(change, path, seen);
}

FILE*
test_open_for_copy(const char* path, const char* mode) {
    if (g_copy_fails != NULL) {
        const size_t len = strlen(path);
        const size_t end = strlen(g_copy_fails);
        if (end <= len && strcmp(path + len - end, g_copy_fails) == 0) {
            errno = g_copy_gone ? ENOENT : EACCES;
            g_copy_fails = g_copy_gone ? NULL : g_copy_fails;
            return NULL;
        }
    }
    return dsd_fopen_existing_regular_file(path, mode);
}

/* ---- The lock, taken from it ---- */

static int g_no_locks; /* as on a file system that has none */

/* The sharing takes its locks through this (tests/CMakeLists.txt). */
dsd_file_lock_status test_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out);

dsd_file_lock_status
test_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out) {
    if (g_no_locks) {
        *out = NULL;
        errno = ENOTSUP;
        return DSD_FILE_LOCK_UNSUPPORTED;
    }
    return dsd_file_lock_take(path, shared, deadline_ns, out);
}

/* The part of another program that takes the lock when it is told to: for a test that has other threads by then, and so
   cannot start one any more. */
static inline int
second_holds_when_told(void) {
    assert(dsd_test_mark_await(g_marks, "take") == 0);
    return second_holds_lock();
}

static inline dsd_test_process*
start_waiting_holder(void) {
    dsd_test_mark_clear(g_marks, "held");
    dsd_test_mark_clear(g_marks, "take");
    return start_second("hold-when-told", "");
}

/* It has the lock from here until let_go(). */
static inline void
holder_takes_lock(void) {
    assert(dsd_test_mark_set(g_marks, "take") == 0);
    assert(dsd_test_mark_await(g_marks, "held") == 0);
}

/* Whether the import @p name is there with its record (1), not at all (0), or anything else (-1). */
static inline int
import_is_there(const char* name) {
    char side[DSD_TEST_PATH_MAX + 4];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", import_path(name));
    const int file = is_there(import_path(name));
    return file == is_there(side) ? file : -1;
}

/* Add @p text to @p out as the inside of a JSON text. */
static inline void
json_add(char* out, size_t size, const char* text) {
    size_t n = strlen(out);
    for (const char* c = text; *c != '\0'; c++) {
        assert(n + 8U < size);
        if ((unsigned char)*c < 0x20U) {
            n += (size_t)DSD_SNPRINTF(out + n, size - n, "\\u%04x", (unsigned)(unsigned char)*c);
            continue;
        }
        if (*c == '\\' || *c == '"') {
            out[n++] = '\\';
        }
        out[n++] = *c;
    }
    out[n] = '\0';
}

/* One record of a store: its id, its name, and a field that names the file @p path. */
static inline void
record_add(char* out, size_t size, const char* uid, const char* name, const char* key, const char* path) {
    const size_t n = strlen(out);
    /* A decryption profile, which is told by its file here, has its name in a field of its own. */
    const char* name_key = strcmp(key, "legacyCsvPath") == 0 ? "label" : "name";
    DSD_SNPRINTF(out + n, size - n, "%s{\"uid\":\"%s\",\"%s\":\"", n > 1U ? "," : "", uid, name_key);
    json_add(out, size, name);
    DSD_SNPRINTF(out + strlen(out), size - strlen(out), "\",\"%s\":\"", key);
    json_add(out, size, path);
    DSD_SNPRINTF(out + strlen(out), size - strlen(out), "\"}");
}

/* The systems @p names, up to NULL, each naming the file @p path in the field @p key, as the store's text. */
static inline const char*
systems_naming(const char* const* names, const char* key, const char* path) {
    static char text[65536];
    char uid[64];
    DSD_SNPRINTF(text, sizeof text, "[");
    for (int i = 0; names[i] != NULL; i++) {
        DSD_SNPRINTF(uid, sizeof uid, "0a0b0c0d-0000-4000-8000-%012d", i + 1);
        record_add(text, sizeof text, uid, names[i], key, path);
    }
    DSD_SNPRINTF(text + strlen(text), sizeof text - strlen(text), "]");
    return text;
}

/* One more member for the last record of @p text, which ends in "}]": a field that names the file @p path. */
static inline void
last_names_too(char* text, size_t size, const char* key, const char* path) {
    text[strlen(text) - 2U] = '\0';
    DSD_SNPRINTF(text + strlen(text), size - strlen(text), ",\"%s\":\"", key);
    json_add(text, size, path);
    DSD_SNPRINTF(text + strlen(text), size - strlen(text), "\"}]");
}

/* What the file @p path has in it; good until the next call. */
static inline const char*
text_of_file(const char* path) {
    static char text[65536];
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    assert(fp != NULL);
    text[fread(text, 1U, sizeof text - 1U, fp)] = '\0';
    assert(fclose(fp) == 0);
    return text;
}

static inline void
make_library(void) {
    put(in_dir("library" SEP "saved_systems.json"), "[]");
    put(in_dir("library" SEP "scan_lists.json"), "[]");
    put(in_dir("library" SEP "decryption_profiles.json"), "[]");
    put(in_dir("library" SEP "settings.json"), "{}");
    put(in_dir("library" SEP "mark"), "0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0d");
}

static inline const char*
store_path(const char* name) {
    char at[64];
    DSD_SNPRINTF(at, sizeof at, "library" SEP "%s", name);
    return in_dir(at);
}

/* The other program saves a store: with the lock, as a program that shares does. */
static inline int
second_saves(void) {
    char staged[DSD_TEST_PATH_MAX];
    dsd_file_lock* lock = NULL;
    assert(dsd_test_path_join(staged, sizeof staged, g_marks, g_word) == 0);
    assert(dsd_file_lock_take(in_dir("library.lock"), 0, dsd_realtime_mono_ns() + UINT64_C(60000000000), &lock)
           == DSD_FILE_LOCK_OK);
    assert(dsd_replace_file_with_temp(staged, store_path(g_word)) == 0);
    dsd_file_lock_release(lock);
    return 0;
}

static inline void
other_program_saves(const char* store, const char* text) {
    char staged[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(staged, sizeof staged, g_marks, store) == 0);
    put(staged, text);
    assert(dsd_test_process_wait(start_second("save", store)) == 0);
}

/* ---- The program ---- */

/* What the terminal's files call for dsd_app_library_source() (tests/CMakeLists.txt): this program shares without a start
   of the library. Where there are no locks it is on a library that is only read. */
dsd_app_lists
test_library_source(void) {
    return dsd_managed_is_shared() ? DSD_APP_LISTS_LIBRARY : DSD_APP_LISTS_OLD;
}

/* The data folder of this test, for library_left.cpp (tests/CMakeLists.txt): the system's own can be that of whoever
   runs it. */
int test_user_data_dir(char* out, size_t out_size);

int
test_user_data_dir(char* out, size_t out_size) {
    return dsd_test_path_join(out, out_size, g_marks, "data");
}

/* Shares the files as the terminal program, with a session that has begun and takes commands. */
static inline void
terminal_begin(void) {
    static const char* const options[] = {NULL};
    assert(dsd_test_isolate_env(g_marks) == 0);
    /* The same marker after a cut in every locale, and on every curses. */
    assert(dsd_test_setenv("DSD_FORCE_ASCII", "1", 1) == 0);
    COLS = 80; /* there is no screen that says it */
    LINES = 24;
    session_open();
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    assert(dsd_managed_has_slot());
    assert(start_with(options) == DSD_BOOTSTRAP_CONTINUE);
    dsd_app_frontend_runtime_start(g_opts, g_state);
    dsd_app_library_wait_for_test(DSD_TEST_TURN_LIMIT_MS);
}

/* Its end. The folder is left as it is, for another program. */
static inline void
terminal_leave(void) {
    rr_panel_shutdown();
    ui_overlays_shutdown();
    expect_nothing_open();
    dsd_app_frontend_runtime_stop();
    dsd_managed_session_end();
    session_close();
}

static inline void
terminal_end(void) {
    terminal_leave();
    managed_folder_empty(in_dir("imports" SEP ".staging"));
    (void)dsd_remove_tree(import_path("bundles"));
}

#endif /* DSD_NEO_TESTS_UI_SHARED_IMPORTS_HOST_H_ */
