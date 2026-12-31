// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The Imported Systems browser when the files are shared between programs (rr_browse.h).
 *
 * The levels are those of rr_panel.c: the systems, what to do with one, the question before it is deleted. One context
 * goes from each to the next. Whatever looks at a file, reads the library or sends a command that puts a file on the
 * session's lease is a job (ui_job.h) and not done here on the UI thread. What was listed is what is meant: a file that
 * another program changed since is neither used (import_hold.h) nor deleted.
 */

#include <curses.h>
#include <dsd-neo/app_control/import_hold.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_imports.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/ui/ui_prims.h>
#include <stddef.h>
#include <stdlib.h>

#include "dsd-neo/core/opts_fwd.h"
#include "menu_prompts.h"
#include "rr_browse.h"
#include "rr_library.h"
#include "rr_shared_library.h"
#include "rr_wizard_core.h"
#include "ui_job.h"
#include "ui_refusal.h"

enum { ROW_MAX = 256, NAME_BYTES = 28, CHOOSER_CHROME = 6, TITLE_ROWS = 16, QUESTION_ROWS = 8 };

typedef enum { ACT_USE, ACT_REFRESH, ACT_DELETE, ACT_COUNT } BrowseAction;

typedef struct {
    RrSharedLibrary lib;
    dsd_app_imports_answer answer;
    const RrSharedRow* row;         /* in lib: what the action list is about */
    char named[RR_SHARED_NAME_MAX]; /* its name, for a title: no other row has it */
    char said[NAME_BYTES + 4];      /* its name in a sentence: with the site, and short */
    BrowseAction actions[ACT_COUNT];
    int action_count;

    /* The files the session names, as of the start of the job that asks. */
    char chan_in_force[sizeof(((const dsd_opts*)0)->chan_in_file)];
    char group_in_force[sizeof(((const dsd_opts*)0)->group_in_file)];

    RrBrowseUse use;
    dsd_app_import_hold_outcome held;
    char refusal[192];
    int refused; /* commands that the decoder did not take */

    dsd_app_library_removal* removal;
    dsd_app_library_outcome outcome;
} SharedBrowse;

#ifdef DSD_NEO_TEST_HOOKS
static int g_live_contexts;

int
rr_shared_browse_live_contexts_for_test(void) {
    return g_live_contexts;
}
#endif

static SharedBrowse*
browse_new(void) {
    SharedBrowse* b = (SharedBrowse*)calloc(1U, sizeof *b);
#ifdef DSD_NEO_TEST_HOOKS
    g_live_contexts += b != NULL ? 1 : 0;
#endif
    return b;
}

static void
browse_free(void* user) {
    SharedBrowse* b = (SharedBrowse*)user;
    if (b == NULL) {
        return;
    }
    dsd_app_library_removal_free(b->removal);
    rr_shared_library_free(&b->lib);
#ifdef DSD_NEO_TEST_HOOKS
    g_live_contexts--;
#endif
    free(b);
}

/* Start the job @p kind on @p b, which it owns then, with @p saying on the status line until it is done. */
static void
browse_start(const UiJobKind* kind, SharedBrowse* b, const char* saying) {
    const dsd_opts* opts = rr_panel_frame_opts();
    (void)DSD_SNPRINTF(b->chan_in_force, sizeof b->chan_in_force, "%s", opts != NULL ? opts->chan_in_file : "");
    (void)DSD_SNPRINTF(b->group_in_force, sizeof b->group_in_force, "%s", opts != NULL ? opts->group_in_file : "");
    ui_statusf("%s", saying);
    if (ui_job_start(kind, b) != 0) {
        ui_statusf("Out of memory");
        browse_free(b);
    }
}

/* The context of the chooser whose callback runs, to hand on; NULL when there is none any more. */
static SharedBrowse*
browse_take(void) {
    return (SharedBrowse*)ui_chooser_take_context();
}

/* ---- Using a system ---- */

static void
use_run(void* job) {
    SharedBrowse* b = (SharedBrowse*)job;
    const dsd_app_import_entry* files[RR_SHARED_ROW_FILES];
    dsd_app_import_use uses[RR_SHARED_ROW_FILES];
    const size_t count = rr_shared_row_files(b->row, files);
    for (size_t i = 0; i < count && i < RR_SHARED_ROW_FILES; i++) {
        uses[i].path = files[i]->path;
        uses[i].seen = &files[i]->seen;
    }
    dsd_managed_command* hold = NULL;
    b->held = dsd_app_import_hold(uses, count, &hold);
    if (b->held != DSD_APP_IMPORT_HELD) {
        (void)DSD_SNPRINTF(b->refusal, sizeof b->refusal, "%s", dsd_managed_refusal());
        return;
    }
    int sent = 0;
    ui_job_sends();
    b->refused = rr_browse_send(&b->use, &sent);
    dsd_app_import_hold_end(hold);
}

static void
use_done(void* job) {
    SharedBrowse* b = (SharedBrowse*)job;
    if (b->held == DSD_APP_IMPORT_HOLD_CHANGED) {
        ui_statusf("%s changed meanwhile. Open the list again.", b->said);
    } else if (b->held != DSD_APP_IMPORT_HELD) {
        ui_statusf("Nothing was loaded: a file is %s.", ui_refusal_said(b->refusal));
    } else if (b->refused != 0) {
        ui_statusf("The decoder is not accepting commands; not everything was loaded.");
    } else if (ui_job_was_answered()) {
        /* What the decoder made of it is on the status line already. */
    } else if (b->use.adopt) {
        ui_statusf("Applying %s to this session.", b->said);
    } else {
        ui_statusf("Loading %s.", b->said);
    }
    browse_free(b);
}

static void
browse_use(void) {
    static const UiJobKind kind = {use_run, use_done, browse_free};
    SharedBrowse* b = browse_take();
    if (b == NULL) {
        return;
    }
    if (!rr_browse_prepare(&b->row->system, &b->use)) {
        browse_free(b);
        return;
    }
    browse_start(&kind, b, "Loading the files...");
}

/* ---- Refreshing one ---- */

/* The wizard fetches the system once and hands the new files to a job of its own; what the user saw goes with it. */
static void
browse_refresh(const SharedBrowse* b) {
    const dsd_app_import_entry* files[RR_SHARED_ROW_FILES];
    const size_t count = rr_shared_row_files(b->row, files);
    RrWizardCore* core = rr_panel_seeded_core();
    dsd_app_import_entry* there = (dsd_app_import_entry*)calloc(RR_SHARED_ROW_FILES, sizeof *there);
    if (core == NULL || there == NULL) {
        ui_statusf("Out of memory");
        free(there);
        return;
    }
    for (size_t i = 0; i < count && i < RR_SHARED_ROW_FILES; i++) {
        there[i] = *files[i];
    }
    rr_panel_activate(); /* before the start, which can end in an error at once */
    (void)rr_wizard_core_begin_shared_refresh(core, there, count, b->named);
    free(there);
}

/* ---- Deleting one ---- */

static void browse_ask(SharedBrowse* b);

static void
remove_run(void* job) {
    SharedBrowse* b = (SharedBrowse*)job;
    b->outcome = dsd_app_library_removal_go(b->removal);
}

/* What came of the question who uses it, or of the removal: that is a question again when somebody new does. */
static void
removal_done(void* job) {
    SharedBrowse* b = (SharedBrowse*)job;
    char text[ROW_MAX];
    if (b->outcome == DSD_APP_LIBRARY_ASK) {
        browse_ask(b);
        return;
    }
    const dsd_app_import_entry* files[2];
    const RrSharedRemoval removal = {b->said, rr_shared_row_files(b->row, files),
                                     dsd_app_library_removal_refusal(b->removal),
                                     dsd_app_library_removal_left(b->removal)};
    rr_shared_removal_text(b->outcome, &removal, text, sizeof text);
    ui_statusf("%s", text);
    browse_free(b);
}

/* Index 0 is Cancel, so a stray Enter is safe. */
static void
question_done(void* user, int sel) {
    static const UiJobKind kind = {remove_run, removal_done, browse_free};
    (void)user;
    SharedBrowse* b = sel == 1 ? browse_take() : NULL;
    if (b != NULL) {
        browse_start(&kind, b, "Deleting the files...");
    }
}

/* Ask the user, naming who loses the files; or say who does not let go of them. */
static void
browse_ask(SharedBrowse* b) {
    const dsd_app_library_user* users = NULL;
    const size_t count = dsd_app_library_removal_users(b->removal, &users);
    if (count > 0U && users[0].hold != DSD_APP_LIBRARY_LETS_GO) {
        char text[ROW_MAX];
        rr_shared_hold_text(&users[0], text, sizeof text);
        ui_statusf("%s", text);
        browse_free(b);
        return;
    }
    char question[RR_SHARED_QUESTION_MAX];
    const char* const items[] = {"Cancel", count > 0U ? "Delete and clear it there" : "Delete permanently"};
    /* As many rows as the screen has beside the frame, the free row, one answer and the footer. */
    const int room = LINES - 7;
    rr_shared_question(b->named, users, count, COLS - CHOOSER_CHROME, room < QUESTION_ROWS ? room : QUESTION_ROWS,
                       question);
    ui_statusf("%s", "");
    /* Touched no more: a start can answer, and dispose of it, at once. */
    ui_chooser_start_owned(question, items, 2, 0, question_done, b, browse_free);
    ui_chooser_wrap_title(TITLE_ROWS);
}

static void
ask_run(void* job) {
    SharedBrowse* b = (SharedBrowse*)job;
    b->outcome = dsd_app_library_removal_ask(b->removal);
}

static void
browse_delete(void) {
    static const UiJobKind kind = {ask_run, removal_done, browse_free};
    SharedBrowse* b = browse_take();
    if (b == NULL) {
        return;
    }

    const dsd_app_import_entry* files[RR_SHARED_ROW_FILES];
    const size_t count = rr_shared_row_files(b->row, files);
    dsd_app_import_entry* entries = (dsd_app_import_entry*)calloc(RR_SHARED_ROW_FILES, sizeof *entries);
    for (size_t i = 0; entries != NULL && i < count && i < RR_SHARED_ROW_FILES; i++) {
        entries[i] = *files[i];
    }
    b->removal = entries != NULL ? dsd_app_library_removal_new(entries, count) : NULL;
    free(entries);
    if (b->removal == NULL) {
        ui_statusf("Out of memory");
        browse_free(b);
        return;
    }
    browse_start(&kind, b, "Looking up who uses the files...");
}

/* ---- The list and what to do with a system ---- */

static const SharedBrowse*
browse_of(void* user) {
    return (SharedBrowse*)user;
}

static void
action_done(void* user, int sel) {
    const SharedBrowse* b = browse_of(user);
    if (b == NULL || sel < 0 || sel >= b->action_count) {
        return; /* the chooser disposes of the context */
    }
    if (b->actions[sel] == ACT_USE) {
        browse_use();
    } else if (b->actions[sel] == ACT_REFRESH) {
        browse_refresh(b);
    } else {
        browse_delete();
    }
}

static void
system_done(void* user, int sel) {
    const SharedBrowse* listed = browse_of(user);
    if (listed == NULL || sel < 0 || (size_t)sel >= listed->lib.count) {
        return;
    }
    SharedBrowse* b = browse_take();
    if (b == NULL) {
        return;
    }
    b->row = &b->lib.rows[sel];
    char whole[RR_SHARED_NAME_MAX];
    rr_shared_row_name(b->row, b->named);
    rr_library_display_name(&b->row->system, whole, sizeof whole);
    (void)rr_shared_short(whole, NAME_BYTES, b->said, sizeof b->said);
    const char* items[ACT_COUNT];
    int count = 0;
    char title[RR_SHARED_NAME_MAX + 32];
    (void)DSD_SNPRINTF(title, sizeof title, "%s%s", b->named, b->row->unreadable != NULL ? " cannot be read" : "");
    if (b->row->unreadable == NULL) {
        b->actions[count] = ACT_USE;
        items[count++] = b->row->system.recipe.present ? "Use this system" : "Load these files";
        b->actions[count] = ACT_REFRESH;
        items[count++] = "Refresh from RadioReference";
    }
    b->actions[count] = ACT_DELETE;
    items[count++] = "Delete imported files";
    b->action_count = count;
    ui_chooser_start_owned(title, items, count, 0, action_done, b, browse_free);
    ui_chooser_wrap_title(TITLE_ROWS);
}

static void
list_run(void* job) {
    SharedBrowse* b = (SharedBrowse*)job;
    b->answer = rr_shared_library_read(&b->lib, b->chan_in_force, b->group_in_force);
}

static void
list_done(void* job) {
    SharedBrowse* b = (SharedBrowse*)job;
    ui_statusf("%s", b->answer != DSD_APP_IMPORTS_READ ? rr_shared_no_list_text(b->answer)
                     : b->lib.count == 0U ? "No imported systems yet; use Import from RadioReference... first."
                                          : "");
    char (*texts)[RR_SHARED_NAME_MAX] =
        b->lib.count > 0U ? (char (*)[RR_SHARED_NAME_MAX])calloc(b->lib.count, sizeof *texts) : NULL;
    const char** items = b->lib.count > 0U ? (const char**)calloc(b->lib.count, sizeof *items) : NULL;
    if (texts != NULL && items != NULL && rr_shared_library_show(&b->lib, COLS - CHOOSER_CHROME, texts) == 0) {
        for (size_t i = 0; i < b->lib.count; i++) {
            items[i] = texts[i];
        }
        ui_chooser_start_owned("Imported Systems", items, (int)b->lib.count, 0, system_done, b, browse_free);
    } else {
        if (b->lib.count > 0U) {
            ui_statusf("Out of memory");
        }
        browse_free(b);
    }
    free(texts);
    free((void*)items);
}

void
rr_shared_browse_open(void) {
    static const UiJobKind kind = {list_run, list_done, browse_free};
    SharedBrowse* b = browse_new();
    if (b == NULL) {
        ui_statusf("Out of memory");
        return;
    }
    browse_start(&kind, b, "Reading the imports folder...");
}
