// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* "What was left out...", the last row of "Systems..." (systems_menu.h): what did not become a part of the library, what
 * it lost, and going on with what is here. All of it is said by <dsd-neo/app_control/library_left.h>. Reading and going on
 * are jobs (ui_job.h). */

#include <curses.h>
#include <dsd-neo/app_control/library_left.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/ui/ui_prims.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "menu_prompts.h"
#include "rr_shared_library.h"
#include "systems_menu.h"
#include "ui_job.h"

/* The cells that a chooser needs besides its rows; the most rows of a question, which names every folder in full: one that
   does not fit the screen takes no answer but Esc (ui_chooser_wrap_title()). */
enum { CHOOSER_CHROME = 6, TITLE_ROWS = 64 };

typedef struct {
    dsd_app_left* left;
    int was_read;
    int has_gone_on;
    int row; /* where the list opens */
} LeftMenu;

static const char k_reading[] = "Reading what was left out...";
static const char k_failed[] = "That did not work. The log says why.";

#ifdef DSD_NEO_TEST_HOOKS
static int g_live_contexts;

int
ui_systems_live_left_for_test(void) {
    return g_live_contexts;
}
#endif

static void
left_free(void* user) {
    LeftMenu* m = (LeftMenu*)user;
    if (m == NULL) {
        return;
    }
    dsd_app_left_free(m->left);
#ifdef DSD_NEO_TEST_HOOKS
    g_live_contexts--;
#endif
    free(m);
}

/* Start the job @p kind on @p m, which it owns then. */
static void
left_start(const UiJobKind* kind, LeftMenu* m, const char* saying) {
    ui_statusf("%s", saying);
    if (ui_job_start(kind, m) != 0) {
        ui_statusf("Out of memory");
        left_free(m);
    }
}

int
systems_left_is_there(void) {
    dsd_app_left* left = dsd_app_left_new();
    const int is_there = left != NULL && dsd_app_left_read(left) != 0
                         && (dsd_app_left_count(left) > 0U || dsd_app_left_question(left)[0] != '\0');
    dsd_app_left_free(left);
    return is_there;
}

static void left_show(LeftMenu* m);

/* ---- Going on with what is here ---- */

static void
go_on_run(void* job) {
    LeftMenu* m = (LeftMenu*)job;
    m->has_gone_on = dsd_app_left_accept(m->left);
}

/* When it is not done there is something else to agree to by now, which the list has. */
static void
go_on_done(void* job) {
    LeftMenu* m = (LeftMenu*)job;
    const char* said = dsd_app_left_said(m->left);
    if (m->has_gone_on) {
        ui_statusf("Your lists are settled.");
        left_free(m);
        systems_reopen("", SYSTEMS_FOR_ALL, 1);
        return;
    }
    ui_statusf("%s", said[0] != '\0' ? said : k_failed);
    left_show(m);
}

/* The context of the chooser whose answer it was, taken from it; NULL for none. */
static LeftMenu*
taken(void* user) {
    return ui_chooser_take_context() == user ? (LeftMenu*)user : NULL;
}

/* Back to the list, whatever was picked. */
static void
row_done(void* user, int sel) {
    (void)sel;
    LeftMenu* m = taken(user);
    if (m != NULL) {
        left_show(m);
    }
}

/* Index 0 is Cancel, so a stray Enter is safe. */
static void
question_done(void* user, int sel) {
    static const UiJobKind kind = {go_on_run, go_on_done, left_free};
    if (sel != 1) {
        row_done(user, sel);
        return;
    }
    LeftMenu* m = taken(user);
    if (m != NULL) {
        left_start(&kind, m, "Going on with what is here...");
    }
}

/* ---- The list ---- */

static void
list_done(void* user, int sel) {
    static const char* const k_close[] = {"Close"};
    static const char* const k_answers[] = {"Cancel", "Go on"};
    if (sel < 0) { /* the chooser disposes of the context */
        systems_reopen("", SYSTEMS_LEFT_OUT, 0);
        return;
    }
    LeftMenu* m = taken(user);
    if (m == NULL) {
        return;
    }
    m->row = sel;
    if ((size_t)sel < dsd_app_left_count(m->left)) { /* all of it: a row can be cut */
        ui_chooser_start_owned(dsd_app_left_row(m->left, (size_t)sel), k_close, 1, 0, row_done, m, left_free);
    } else {
        ui_chooser_start_owned(dsd_app_left_question(m->left), k_answers, 2, 0, question_done, m, left_free);
    }
    ui_chooser_wrap_title(TITLE_ROWS);
}

/* Shows what @p m has; it goes on to the chooser, or back to "Systems..." with nothing to show. */
static void
left_show(LeftMenu* m) {
    const size_t count = dsd_app_left_count(m->left);
    const int asks = dsd_app_left_question(m->left)[0] != '\0';
    const size_t rows = count + (asks ? 1U : 0U);
    if (rows == 0U) {
        left_free(m);
        systems_reopen("", SYSTEMS_FOR_ALL, 1);
        return;
    }
    char (*texts)[RR_SHARED_NAME_MAX] = (char (*)[RR_SHARED_NAME_MAX])calloc(rows, sizeof *texts);
    const char** items = (const char**)calloc(rows, sizeof *items);
    if (texts == NULL || items == NULL) {
        ui_statusf("Out of memory");
        left_free(m);
    } else {
        for (size_t i = 0; i < count; i++) {
            systems_put_cells(dsd_app_left_row(m->left, i), COLS - CHOOSER_CHROME, 0, texts[i], sizeof texts[i]);
            items[i] = texts[i];
        }
        if (asks) {
            items[count] = "Go on with what is here...";
        }
        ui_chooser_start_owned("What was left out", items, (int)rows, m->row < (int)rows ? m->row : 0, list_done, m,
                               left_free);
    }
    free(texts);
    free((void*)items);
}

static void
read_run(void* job) {
    LeftMenu* m = (LeftMenu*)job;
    m->was_read = dsd_app_left_read(m->left);
}

static void
read_done(void* job) {
    LeftMenu* m = (LeftMenu*)job;
    if (!m->was_read) {
        const char* said = dsd_app_left_said(m->left);
        ui_statusf("%s", said[0] != '\0' ? said : k_failed);
        left_free(m);
        systems_reopen("", SYSTEMS_LEFT_OUT, 1);
        return;
    }
    char said[sizeof k_reading + 1U]; /* something else can have come meanwhile, which stays */
    if (ui_status_peek(said, sizeof said, dsd_realtime_time()) && strcmp(said, k_reading) == 0) {
        ui_statusf("%s", "");
    }
    left_show(m);
}

void
systems_left_open(void) {
    static const UiJobKind kind = {read_run, read_done, left_free};
    LeftMenu* m = (LeftMenu*)calloc(1U, sizeof *m);
#ifdef DSD_NEO_TEST_HOOKS
    g_live_contexts += m != NULL ? 1 : 0;
#endif
    if (m != NULL) {
        m->left = dsd_app_left_new();
    }
    if (m == NULL || m->left == NULL) {
        ui_statusf("Out of memory");
        left_free(m);
        return;
    }
    left_start(&kind, m, k_reading);
}
