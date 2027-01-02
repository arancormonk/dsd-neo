// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* "Systems...". See systems_menu.h.
 *
 * The list, what to do with a system, the question before it is removed. Each list has a context of its own, which goes
 * on to the chooser or the job that comes next; whatever closes comes back to a new list, with the same row under the
 * bar. Whatever reads or changes the library is a job (ui_job.h). */

#include <curses.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_systems.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/ui/ui_async.h>
#include <dsd-neo/ui/ui_prims.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "menu_prompts.h"
#include "rr_shared_library.h"
#include "systems_menu.h"
#include "ui_job.h"
#include "ui_text.h"

/* The cells that a chooser needs besides its rows; the least and the most of a name, so that the bytes of a row are enough
   for the other columns; the most of a receiver and of a frequency; the cells of a name in a sentence. */
enum {
    CHOOSER_CHROME = 6,
    NAME_LEAST = 14,
    RECEIVER_MOST = 24,
    FREQUENCY_MOST = 12,
    NAME_MOST = 60,
    NAME_CELLS = 40,
    TITLE_ROWS = 16,
    QUESTION_MAX = 1536
};

enum { UID_MAX = 64 };

/* What the status line says while the list is read: that, nothing, or what the user's last answer came to. */
typedef enum { LIST_OPENED, LIST_BACK, LIST_ANSWERED } ListReason;

typedef struct {
    dsd_app_systems* systems;
    int listed;
    int has_left; /* something was left out of the library (systems_left_open()) */
    ListReason reason;
    size_t row;                    /* what was picked; where the list opens when that system is gone */
    char uid[UID_MAX];             /* its id, "" for none */
    size_t* numbers;               /* of each: its place, when another looks the same (rr_shared_number_same()) */
    char name[RR_SHARED_NAME_MAX]; /* the picked one's in a sentence; no other row is called that */
    dsd_app_systems_outcome outcome;
} SystemsMenu;

static const char k_failed[] = "That did not work. The log says why.";

#ifdef DSD_NEO_TEST_HOOKS
static int g_live_contexts;

int
ui_systems_live_contexts_for_test(void) {
    return g_live_contexts;
}
#endif

static void
menu_free(void* user) {
    SystemsMenu* m = (SystemsMenu*)user;
    if (m == NULL) {
        return;
    }
    dsd_app_systems_free(m->systems);
    free(m->numbers);
#ifdef DSD_NEO_TEST_HOOKS
    g_live_contexts--;
#endif
    free(m);
}

static const SystemsMenu*
menu_of(void* user) {
    return (SystemsMenu*)user;
}

/* Start the job @p kind on @p m, which it owns then. */
static void
menu_start(const UiJobKind* kind, SystemsMenu* m, const char* saying) {
    if (saying != NULL) {
        ui_statusf("%s", saying);
    }
    if (ui_job_start(kind, m) != 0) {
        ui_statusf("Out of memory");
        menu_free(m);
    }
}

static void menu_list(const char* uid, size_t row, ListReason reason);

/* The system whose line is printed at the end. */
static char g_start_uid[UID_MAX];

/* ---- The rows ---- */

void
systems_put_cells(const char* text, int width, int fill, char* out, size_t out_sz) {
    const int unicode = ui_text_unicode_output();
    char shown[RR_SHARED_NAME_MAX];
    const size_t len = ui_text_sanitize(unicode, text, strlen(text), shown, sizeof shown);
    int cells = ui_text_cells(unicode, shown, len);
    if (cells <= width) {
        (void)DSD_SNPRINTF(out, out_sz, "%s%*s", shown, fill ? width - cells : 0, "");
        return;
    }
    const int room = width - ui_text_marker_cells(unicode);
    const size_t head = ui_text_cut(unicode, shown, len, (room + 1) / 2);
    size_t tail = head;
    while (tail < len && ui_text_cells(unicode, shown + tail, len - tail) > room / 2) {
        do {
            tail++;
        } while (tail < len && ((unsigned char)shown[tail] & 0xC0U) == 0x80U);
    }
    cells = ui_text_cells(unicode, shown, head) + ui_text_marker_cells(unicode)
            + ui_text_cells(unicode, shown + tail, len - tail);
    (void)DSD_SNPRINTF(out, out_sz, "%.*s%s%s%*s", (int)head, shown, ui_text_marker(unicode), shown + tail,
                       fill && cells < width ? width - cells : 0, "");
}

/* How long ago @p when was. */
static void
heard_text(int64_t when, int64_t now, char* out, size_t out_sz) {
    if (when <= 0) {
        (void)DSD_SNPRINTF(out, out_sz, "never");
        return;
    }
    const int64_t ago = now > when ? now - when : 0;
    if (ago < 60) {
        (void)DSD_SNPRINTF(out, out_sz, "just now");
    } else if (ago < 3600) {
        (void)DSD_SNPRINTF(out, out_sz, "%d min ago", (int)(ago / 60));
    } else if (ago < 86400) {
        (void)DSD_SNPRINTF(out, out_sz, "%d hour%s ago", (int)(ago / 3600), ago < 7200 ? "" : "s");
    } else {
        (void)DSD_SNPRINTF(out, out_sz, "%lld day%s ago", (long long)(ago / 86400), ago < 172800 ? "" : "s");
    }
}

enum { COL_MODE, COL_FREQUENCY, COL_RECEIVER, COL_HEARD, COL_COUNT };

static void
column_text(const dsd_app_system_row* row, int column, int64_t now, char* out, size_t out_sz) {
    switch (column) {
        case COL_MODE: (void)DSD_SNPRINTF(out, out_sz, "%s", row->mode); break;
        case COL_FREQUENCY: (void)DSD_SNPRINTF(out, out_sz, "%s", row->frequency); break;
        case COL_RECEIVER: (void)DSD_SNPRINTF(out, out_sz, "%s", row->receiver); break;
        default: heard_text(row->last_heard, now, out, out_sz); break;
    }
}

typedef struct {
    int name;
    int columns[COL_COUNT]; /* 0: there is no room for it */
    int64_t now;
} SystemsLayout;

/* The widths in @p cols cells. Where there is little room the last columns go first, but never the frequency. */
static SystemsLayout
layout_for(const SystemsMenu* m, int cols) {
    static const int k_goes[] = {COL_HEARD, COL_RECEIVER, COL_MODE};
    const int unicode = ui_text_unicode_output();
    SystemsLayout layout = {cols, {0}, (int64_t)dsd_realtime_time()};
    for (size_t i = 0; i < dsd_app_systems_count(m->systems); i++) {
        for (int column = 0; column < COL_COUNT; column++) {
            char text[RR_SHARED_NAME_MAX];
            column_text(dsd_app_systems_row(m->systems, i), column, layout.now, text, sizeof text);
            int cells = ui_text_cells(unicode, text, strlen(text));
            cells = column == COL_RECEIVER && cells > RECEIVER_MOST ? RECEIVER_MOST : cells;
            cells = column == COL_FREQUENCY && cells > FREQUENCY_MOST ? FREQUENCY_MOST : cells;
            layout.columns[column] = cells > layout.columns[column] ? cells : layout.columns[column];
        }
    }
    for (int column = 0; column < COL_COUNT; column++) {
        layout.name -= layout.columns[column] > 0 ? layout.columns[column] + 2 : 0;
    }
    for (size_t i = 0; i < sizeof k_goes / sizeof k_goes[0] && layout.name < NAME_LEAST; i++) {
        int* const width = &layout.columns[k_goes[i]];
        layout.name += *width > 0 ? *width + 2 : 0;
        *width = 0;
    }
    layout.name = layout.name < 4 ? 4 : layout.name > NAME_MOST ? NAME_MOST : layout.name;
    return layout;
}

/* The name of row @p i, with what tells it from another of that name; with its number, when another looks the same. */
static void
numbered_name(const SystemsMenu* m, size_t i, char* out, size_t out_sz) {
    const dsd_app_system_row* row = dsd_app_systems_row(m->systems, i);
    const char* name = row->name[0] != '\0' ? row->name : "(no name)";
    const int is_told = row->apart[0] != '\0';
    char number[24] = "";
    if (m->numbers[i] != 0U) {
        (void)DSD_SNPRINTF(number, sizeof number, "#%zu ", m->numbers[i]);
    }
    (void)DSD_SNPRINTF(out, out_sz, "%s%s%s%s%s", number, name, is_told ? " (" : "", row->apart, is_told ? ")" : "");
}

static void
row_text(const SystemsMenu* m, size_t i, const SystemsLayout* layout, char* out) {
    char text[RR_SHARED_NAME_MAX];
    char cells[RR_SHARED_NAME_MAX];
    numbered_name(m, i, text, sizeof text);
    systems_put_cells(text, layout->name, 1, out, RR_SHARED_NAME_MAX);
    for (int column = 0; column < COL_COUNT; column++) {
        if (layout->columns[column] > 0) {
            const size_t len = strlen(out);
            column_text(dsd_app_systems_row(m->systems, i), column, layout->now, text, sizeof text);
            systems_put_cells(text, layout->columns[column], 1, cells, sizeof cells);
            (void)DSD_SNPRINTF(out + len, RR_SHARED_NAME_MAX - len, "  %s", cells);
        }
    }
}

/* What to call row @p i in a title or a sentence. */
static void
row_name(const SystemsMenu* m, size_t i, char* out) {
    char whole[RR_SHARED_NAME_MAX];
    numbered_name(m, i, whole, sizeof whole);
    systems_put_cells(whole, NAME_CELLS, 0, out, RR_SHARED_NAME_MAX);
}

/* The texts of all rows. No two are the same, nor are two names (row_name()). */
static int
rows_show(SystemsMenu* m, size_t count, char (*texts)[RR_SHARED_NAME_MAX]) {
    const int cols = COLS - CHOOSER_CHROME;
    const SystemsLayout layout = layout_for(m, cols);
    for (size_t i = 0; i < count; i++) {
        row_text(m, i, &layout, texts[i]);
    }
    int rc = rr_shared_number_same(texts, count, cols, m->numbers);
    for (size_t i = 0; i < count; i++) {
        row_name(m, i, texts[i]);
    }
    rc = rc == 0 ? rr_shared_number_same(texts, count, NAME_CELLS, m->numbers) : rc;
    for (size_t i = 0; i < count; i++) {
        m->numbers[i] = texts[i][0] == '#' ? i + 1U : m->numbers[i]; /* or it could be another's number */
        row_text(m, i, &layout, texts[i]);
    }
    return rc;
}

/* ---- How to start one ---- */

/* Back to the list, whatever was picked: the chooser disposes of the context. */
static void
back_done(void* user, int sel) {
    (void)sel;
    const SystemsMenu* m = menu_of(user);
    if (m != NULL) {
        menu_list(m->uid, m->row, LIST_BACK);
    }
}

static void
show_start(SystemsMenu* m) {
    static const char* const items[] = {"Close"};
    char text[QUESTION_MAX];
    const char* line = dsd_app_systems_start_line(m->systems, m->row);
    (void)DSD_SNPRINTF(text, sizeof text,
                       "To start %s, end this session with q on the main screen and type this line, which is printed "
                       "again then: %s",
                       m->name, line);
    ui_say_at_end(line);
    (void)DSD_SNPRINTF(g_start_uid, sizeof g_start_uid, "%s", m->uid);
    ui_chooser_start_owned(text, items, 1, 0, back_done, m, menu_free);
    ui_chooser_wrap_title(TITLE_ROWS);
}

void
systems_forget_line(void) {
    ui_say_at_end("");
}

/* ---- Removing one ---- */

static void removal_done(void* job);

static void
remove_run(void* job) {
    SystemsMenu* m = (SystemsMenu*)job;
    m->outcome = dsd_app_systems_remove(m->systems, m->row, m->name);
}

/* Index 0 is Cancel, so a stray Enter is safe. */
static void
question_done(void* user, int sel) {
    static const UiJobKind kind = {remove_run, removal_done, menu_free};
    if (sel != 1) {
        back_done(user, sel);
        return;
    }
    SystemsMenu* m = (SystemsMenu*)ui_chooser_take_context();
    if (m != NULL) {
        menu_start(&kind, m, "Removing the system...");
    }
}

/* What came of the question who needs it, or of the removal: that is a question again when somebody new does. */
static void
removal_done(void* job) {
    static const char* const items[] = {"Cancel", "Remove"};
    SystemsMenu* m = (SystemsMenu*)job;
    const char* said = dsd_app_systems_said(m->systems);
    if (m->outcome == DSD_APP_SYSTEMS_ASK) {
        char text[QUESTION_MAX];
        (void)DSD_SNPRINTF(text, sizeof text,
                           "Remove %s? This deletes the saved system and its settings. Imported files stay.%s%s",
                           m->name, said[0] != '\0' ? " " : "", said);
        ui_statusf("%s", "");
        ui_chooser_start_owned(text, items, 2, 0, question_done, m, menu_free);
        ui_chooser_wrap_title(TITLE_ROWS);
        return;
    }
    if (m->outcome == DSD_APP_SYSTEMS_REMOVED) {
        ui_statusf("Removed %s.", m->name);
        if (strcmp(g_start_uid, m->uid) == 0) {
            systems_forget_line();
        }
    } else {
        ui_statusf("%s", said[0] != '\0' ? said : k_failed);
    }
    menu_list(m->uid, m->row, LIST_ANSWERED);
    menu_free(m);
}

static void
ask_run(void* job) {
    SystemsMenu* m = (SystemsMenu*)job;
    m->outcome = dsd_app_systems_ask(m->systems, m->row, m->name);
}

/* ---- The list and what to do with a system ---- */

enum { ACT_EDIT, ACT_START, ACT_REMOVE };

static void
action_done(void* user, int sel) {
    static const UiJobKind ask = {ask_run, removal_done, menu_free};
    if (sel < 0) {
        back_done(user, sel);
        return;
    }
    SystemsMenu* m = (SystemsMenu*)ui_chooser_take_context();
    if (m == NULL) {
        return;
    }
    if (sel == ACT_EDIT) {
        systems_edit(m->systems, m->row, m->name);
        menu_free(m);
    } else if (sel == ACT_START) {
        show_start(m);
    } else {
        menu_start(&ask, m, "Looking up what needs the system...");
    }
}

static void
system_done(void* user, int sel) {
    static const char* const items[] = {"Edit...", "Start...", "Remove..."};
    const SystemsMenu* listed = menu_of(user);
    if (listed == NULL || sel < 0) {
        return; /* the chooser disposes of the context */
    }
    if ((size_t)sel > dsd_app_systems_count(listed->systems)) {
        systems_left_open();
        return;
    }
    if ((size_t)sel == dsd_app_systems_count(listed->systems)) {
        systems_edit(listed->systems, (size_t)sel, "");
        return;
    }
    SystemsMenu* m = (SystemsMenu*)ui_chooser_take_context();
    if (m == NULL) {
        return;
    }
    m->row = (size_t)sel;
    (void)DSD_SNPRINTF(m->uid, sizeof m->uid, "%s", dsd_app_systems_row(m->systems, m->row)->uid);
    row_name(m, m->row, m->name);
    ui_chooser_start_owned(m->name, items, 3, 0, action_done, m, menu_free);
}

static void
list_run(void* job) {
    SystemsMenu* m = (SystemsMenu*)job;
    m->listed = dsd_app_systems_read(m->systems);
    m->has_left = m->listed && systems_left_is_there();
}

/* Where the system is now that the list opens on. */
static size_t
row_to_open(const SystemsMenu* m, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(dsd_app_systems_row(m->systems, i)->uid, m->uid) == 0) {
            return i;
        }
    }
    if (m->row == SYSTEMS_LEFT_OUT) {
        return m->has_left ? count + 1U : count;
    }
    const size_t last = m->row == SYSTEMS_FOR_ALL || count == 0U ? count : count - 1U;
    return m->row < count ? m->row : last;
}

/* The line for the end is that of the system as it is listed now, by another name too. One that is gone has none. */
static void
renew_start_line(const SystemsMenu* m, size_t count) {
    if (g_start_uid[0] == '\0') {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        if (strcmp(dsd_app_systems_row(m->systems, i)->uid, g_start_uid) == 0) {
            ui_say_at_end(dsd_app_systems_start_line(m->systems, i));
            return;
        }
    }
    ui_say_at_end("");
}

/* What the status line says of the list. */
static void
say_listed(const SystemsMenu* m, size_t count) {
    const char* said = dsd_app_systems_said(m->systems);
    if (m->reason == LIST_ANSWERED) {
        /* What that came to is not to be read as if nothing had been changed. */
    } else if (!m->listed) {
        ui_statusf("%s", said[0] != '\0' ? said : k_failed);
    } else if (said[0] != '\0') {
        ui_statusf("%s", said);
    } else if (m->reason == LIST_OPENED) {
        ui_statusf("%s", count == 0U ? "No saved systems yet. Add them in the desktop window." : "");
    }
}

static void
list_done(void* job) {
    SystemsMenu* m = (SystemsMenu*)job;
    const char* said = dsd_app_systems_said(m->systems);
    const size_t count = m->listed ? dsd_app_systems_count(m->systems) : 0U;
    /* Also without a system there is what is set for all: a scan list takes it too. */
    const int has_left = m->has_left;
    const size_t rows = count + (has_left ? 2U : 1U);
    if (m->listed && said[0] == '\0') { /* whole */
        renew_start_line(m, count);
    }
    say_listed(m, count);
    if (!m->listed) {
        menu_free(m);
        return;
    }
    char (*texts)[RR_SHARED_NAME_MAX] = (char (*)[RR_SHARED_NAME_MAX])calloc(rows, sizeof *texts);
    const char** items = (const char**)calloc(rows, sizeof *items);
    m->numbers = (size_t*)calloc(rows, sizeof *m->numbers);
    if (texts == NULL || items == NULL || m->numbers == NULL || rows_show(m, count, texts) != 0) {
        ui_statusf("Out of memory");
        menu_free(m);
    } else {
        for (size_t i = 0; i < count; i++) {
            items[i] = texts[i];
        }
        items[count] = "For all systems...";
        if (has_left) {
            items[count + 1U] = "What was left out...";
        }
        ui_chooser_start_owned("Systems", items, (int)rows, (int)row_to_open(m, count), system_done, m, menu_free);
    }
    free(texts);
    free((void*)items);
}

/* Open the list on the system @p uid, or on row @p row where that is gone. */
static void
menu_list(const char* uid, size_t row, ListReason reason) {
    static const UiJobKind kind = {list_run, list_done, menu_free};
    SystemsMenu* m = (SystemsMenu*)calloc(1U, sizeof *m);
#ifdef DSD_NEO_TEST_HOOKS
    g_live_contexts += m != NULL ? 1 : 0;
#endif
    if (m != NULL) {
        m->systems = dsd_app_systems_new();
    }
    if (m == NULL || m->systems == NULL) {
        ui_statusf("Out of memory");
        menu_free(m);
        return;
    }
    m->row = row;
    (void)DSD_SNPRINTF(m->uid, sizeof m->uid, "%s", uid);
    m->reason = reason;
    menu_start(&kind, m, reason == LIST_OPENED ? "Reading the saved systems..." : NULL);
}

void
systems_reopen(const char* uid, size_t row, int answered) {
    menu_list(uid, row, answered ? LIST_ANSWERED : LIST_BACK);
}

bool
systems_offered(const void* ctx) {
    (void)ctx;
    return dsd_app_library_source() == DSD_APP_LISTS_LIBRARY;
}

void
act_systems(void* v) {
    (void)v;
    menu_list("", 0U, LIST_OPENED);
}
