// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The CSV picker when the files are shared between programs. See csv_picker.h. */

#include <curses.h>
#include <dsd-neo/app_control/import_hold.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/ui/ui_prims.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "csv_picker.h"
#include "menu_prompts.h"
#include "rr_shared_library.h"
#include "ui_job.h"
#include "ui_refusal.h"

/* Bytes of a name in a sentence; the most of a row; the columns that a chooser needs besides its rows. */
enum { NAME_BYTES = 28, ROW_BYTES = 120, CHOOSER_CHROME = 6, TITLE_ROWS = 4 };

typedef struct {
    char kind[sizeof(((const dsd_rr_provenance*)0)->kind)];
    char title[96];
    char prefill[CSV_PICKER_PATH_MAX];
    size_t cap;
    ui_prompt_string_done_fn on_done;
    ui_csv_picker_entry_fn on_entry;
    void (*drop)(void* user);
    void* user_ctx;
    int answered;

    dsd_app_import_list list;
    dsd_app_imports_answer answer;
    const dsd_app_import_entry** rows; /* those of the kind, in list */
    size_t* numbers;                   /* of each: its place, when another looks the same (rr_shared_number_same()) */
    size_t count;
    const dsd_app_import_entry* picked; /* NULL: the path that was typed */
    char typed[CSV_PICKER_PATH_MAX];
    dsd_app_import_hold_outcome held;
    dsd_managed_command* hold; /* until the caller's command has its own */
    char refusal[192];
} SharedPicker;

static const char k_enter_path[] = "Enter a path...";
static const char k_none[] = "None";

#ifdef DSD_NEO_TEST_HOOKS
static int g_live_contexts;
static int g_fail_next;

void
ui_csv_shared_picker_fail_next_for_test(void) {
    g_fail_next = 1;
}

int
ui_csv_shared_picker_live_contexts_for_test(void) {
    return g_live_contexts;
}
#endif

static SharedPicker*
picker_new(void) {
#ifdef DSD_NEO_TEST_HOOKS
    if (g_fail_next) {
        g_fail_next = 0;
        return NULL;
    }
#endif
    SharedPicker* p = (SharedPicker*)calloc(1U, sizeof *p);
#ifdef DSD_NEO_TEST_HOOKS
    g_live_contexts += p != NULL ? 1 : 0;
#endif
    return p;
}

static void
picker_free(void* user) {
    SharedPicker* p = (SharedPicker*)user;
    if (p == NULL) {
        return;
    }
    if (!p->answered && p->drop != NULL) {
        p->drop(p->user_ctx); /* the terminal closes */
    }
    dsd_app_import_hold_end(p->hold); /* mostly done by now, by release_run() */
    dsd_app_import_list_free(&p->list);
    free(p->numbers);
    free((void*)p->rows);
#ifdef DSD_NEO_TEST_HOOKS
    g_live_contexts--;
#endif
    free(p);
}

/* The one answer: @p path, NULL for none. @p p is still its owner's. */
static void
picker_answer(SharedPicker* p, const char* path) {
    p->answered = 1;
    if (p->on_entry != NULL) {
        p->on_entry(p->user_ctx, 0, NULL);
    } else if (p->on_done != NULL) {
        p->on_done(p->user_ctx, path);
    }
}

/* ---- A file was picked, or a path typed ---- */

static void
hold_run(void* job) {
    SharedPicker* p = (SharedPicker*)job;
    const dsd_app_import_use use = {p->picked != NULL ? p->picked->path : p->typed,
                                    p->picked != NULL ? &p->picked->seen : NULL};
    p->held = dsd_app_import_hold(&use, 1U, &p->hold);
    (void)DSD_SNPRINTF(p->refusal, sizeof p->refusal, "%s", dsd_managed_refusal());
}

/* The caller's command has its own hold by now, or there is none: what is on the lease without a user leaves it. */
static void
release_run(void* job) {
    SharedPicker* p = (SharedPicker*)job;
    dsd_app_import_hold_end(p->hold);
    p->hold = NULL;
}

static void
hold_done(void* job) {
    static const UiJobKind release = {release_run, picker_free, picker_free};
    SharedPicker* p = (SharedPicker*)job;
    if (p->held == DSD_APP_IMPORT_HELD) {
        /* The caller's command finds the file on the lease, and waits for nobody. */
        picker_answer(p, p->picked != NULL ? p->picked->path : p->typed);
        if (p->hold == NULL || ui_job_start(&release, p) != 0) {
            picker_free(p);
        }
        return;
    }
    if (p->held == DSD_APP_IMPORT_HOLD_CHANGED) {
        char name[NAME_BYTES + 4];
        ui_statusf("%s changed meanwhile. Open the list again.",
                   rr_shared_short(dsd_app_import_shown_name(p->picked), NAME_BYTES, name, sizeof name));
    } else {
        ui_statusf("Nothing was imported: the file is %s.", ui_refusal_said(p->refusal));
    }
    picker_answer(p, NULL);
    picker_free(p);
}

/* Hold the file of @p p, which the job owns then, and hand it to the caller. */
static void
picker_hold(SharedPicker* p) {
    static const UiJobKind kind = {hold_run, hold_done, picker_free};
    if (ui_job_start(&kind, p) != 0) {
        ui_statusf("Out of memory");
        picker_answer(p, NULL);
        picker_free(p);
    }
}

static void
prompt_done(void* user, const char* text) {
    SharedPicker* asked = (SharedPicker*)user;
    if (asked == NULL) {
        return;
    }
    SharedPicker* p = text != NULL && text[0] != '\0' && strlen(text) < sizeof asked->typed
                          ? (SharedPicker*)ui_prompt_take_context()
                          : NULL;
    if (p == NULL) {
        picker_answer(asked, text);
        return;
    }
    p->picked = NULL;
    (void)DSD_SNPRINTF(p->typed, sizeof p->typed, "%s", text);
    picker_hold(p);
}

static void
picker_prompt(SharedPicker* p) {
    ui_prompt_open_string_owned(p->title, p->prefill, p->cap, prompt_done, p, picker_free);
}

static void
chooser_done(void* user, int sel) {
    SharedPicker* shown = (SharedPicker*)user;
    if (shown == NULL) {
        return;
    }
    if (sel < 0) {
        picker_answer(shown, NULL);
        return;
    }
    if ((size_t)sel < shown->count && shown->rows[sel]->state != DSD_APP_IMPORT_VALID) {
        char name[NAME_BYTES + 4];
        /* A build without RadioReference has no such browser in its menu. */
        ui_statusf("%s cannot be read.%s",
                   rr_shared_short(dsd_app_import_shown_name(shown->rows[sel]), NAME_BYTES, name, sizeof name),
                   dsd_rr_available() ? " Look at it in Imported Systems." : "");
        picker_answer(shown, NULL);
        return;
    }
    if (shown->on_entry != NULL) { /* nothing is held: a save looks at the file again */
        shown->answered = 1;
        shown->on_entry(shown->user_ctx, 1, (size_t)sel < shown->count ? shown->rows[sel] : NULL);
        return;
    }
    SharedPicker* p = (SharedPicker*)ui_chooser_take_context();
    if (p == NULL) {
        return;
    }
    if ((size_t)sel >= p->count) {
        picker_prompt(p);
        return;
    }
    p->picked = p->rows[sel];
    picker_hold(p);
}

/* ---- The list ---- */

/* Whether @p entry is one of the kind, or cannot be read and may be. */
static int
is_of_kind(const SharedPicker* p, const dsd_app_import_entry* entry) {
    const char* kind = entry->record.rr.kind;
    return strcmp(kind, p->kind) == 0 || (entry->state == DSD_APP_IMPORT_UNREADABLE && kind[0] == '\0');
}

static int
row_order(const void* lhs, const void* rhs) {
    const dsd_app_import_entry* a = *(const dsd_app_import_entry* const*)lhs;
    const dsd_app_import_entry* b = *(const dsd_app_import_entry* const*)rhs;
    if (a->state != b->state) {
        return a->state == DSD_APP_IMPORT_VALID ? -1 : 1; /* what cannot be read comes last */
    }
    const int order = strcmp(dsd_app_import_shown_name(a), dsd_app_import_shown_name(b));
    return order != 0 ? order : strcmp(a->path, b->path);
}

static void
list_run(void* job) {
    SharedPicker* p = (SharedPicker*)job;
    p->answer = dsd_app_import_list_read(&p->list);
    if (p->list.count == 0U) {
        return;
    }
    p->rows = (const dsd_app_import_entry**)calloc(p->list.count, sizeof *p->rows);
    p->numbers = (size_t*)calloc(p->list.count, sizeof *p->numbers);
    if (p->rows == NULL || p->numbers == NULL) {
        p->answer = DSD_APP_IMPORTS_FAILED;
        return;
    }
    for (size_t i = 0; i < p->list.count; i++) {
        if (is_of_kind(p, &p->list.entries[i])) {
            p->rows[p->count++] = &p->list.entries[i];
        }
    }
    qsort((void*)p->rows, p->count, sizeof *p->rows, row_order);
}

/* The text of row @p i in @p cols columns: its name, or its number and its path below the imports. */
static void
row_text(const SharedPicker* p, size_t i, int cols, char* out) {
    const dsd_app_import_entry* entry = p->rows[i];
    const char* says = entry->state != DSD_APP_IMPORT_VALID ? " cannot be read" : "";
    const size_t room = (size_t)(cols < ROW_BYTES ? (cols > 40 ? cols : 40) : ROW_BYTES) - strlen(says);
    char text[ROW_BYTES + 4];
    (void)DSD_SNPRINTF(out, RR_SHARED_NAME_MAX, "%s%s",
                       p->numbers[i] != 0U
                           ? rr_shared_numbered(p->numbers[i], rr_shared_below(entry->path), room, text, sizeof text)
                           : rr_shared_short(dsd_app_import_shown_name(entry), room, text, sizeof text),
                       says);
}

/* The texts of all rows, no two the same as far as the screen is wide enough. */
static int
rows_show(SharedPicker* p, char (*texts)[RR_SHARED_NAME_MAX]) {
    const int cols = COLS - CHOOSER_CHROME;
    for (size_t i = 0; i < p->count; i++) {
        row_text(p, i, cols, texts[i]);
    }
    if (rr_shared_number_same(texts, p->count, cols, p->numbers) != 0) {
        return -1;
    }
    for (size_t i = 0; i < p->count; i++) {
        p->numbers[i] = texts[i][0] == '#' ? i + 1U : p->numbers[i];
        row_text(p, i, cols, texts[i]);
    }
    return 0;
}

static void
list_done(void* job) {
    SharedPicker* p = (SharedPicker*)job;
    const size_t count = p->count;
    const char* error = rr_shared_no_list_text(p->answer);
    ui_statusf("%s", "");
    if (error[0] == '\0' && count == 0U && p->on_entry == NULL) {
        picker_prompt(p); /* there is nothing of the kind: the picker adds nothing */
        return;
    }
    char (*labels)[RR_SHARED_NAME_MAX] = (char (*)[RR_SHARED_NAME_MAX])calloc(count + 1U, sizeof *labels);
    const char** items = (const char**)calloc(count + 1U, sizeof *items);
    if (labels == NULL || items == NULL || (count > 0U && rows_show(p, labels) != 0)) {
        ui_statusf("Out of memory");
        picker_answer(p, NULL);
        picker_free(p);
    } else {
        for (size_t i = 0; i < count; i++) {
            items[i] = labels[i];
        }
        items[count] = p->on_entry != NULL ? k_none : k_enter_path;
        ui_chooser_start_owned(error[0] != '\0' ? error : p->title, items, (int)count + 1, 0, chooser_done, p,
                               picker_free);
        ui_chooser_wrap_title(TITLE_ROWS);
    }
    free(labels);
    free((void*)items);
}

void
ui_csv_shared_picker_open(const UiCsvPickerRequest* request) {
    static const UiJobKind kind = {list_run, list_done, picker_free};
    SharedPicker* p = picker_new();
    if (p == NULL) {
        /* Without a context nothing can be held for the caller, and an empty list would be another answer. */
        ui_statusf("Out of memory: the imports cannot be listed.");
        if (request->on_entry != NULL) {
            request->on_entry(request->user_ctx, 0, NULL);
        } else if (request->on_done != NULL) {
            request->on_done(request->user_ctx, NULL);
        }
        return;
    }
    (void)DSD_SNPRINTF(p->kind, sizeof p->kind, "%s", request->kind);
    (void)DSD_SNPRINTF(p->title, sizeof p->title, "%s", request->prompt_title != NULL ? request->prompt_title : "");
    /* The caller's text is a frame's: gone when the prompt opens. One that is too long starts the prompt empty. */
    const char* prefill = request->prefill != NULL ? request->prefill : "";
    if (strlen(prefill) < sizeof p->prefill) {
        (void)DSD_SNPRINTF(p->prefill, sizeof p->prefill, "%s", prefill);
    }
    p->cap = request->cap;
    p->on_done = request->on_done;
    p->on_entry = request->on_entry;
    p->drop = request->drop;
    p->user_ctx = request->user_ctx;
    ui_statusf("Reading the imports folder...");
    if (ui_job_start(&kind, p) != 0) {
        ui_statusf("Out of memory");
        picker_answer(p, NULL);
        picker_free(p);
    }
}
