// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Pick a generated CSV from the imports directory. See csv_picker.h.
 */

#include "csv_picker.h"

#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/ui/ui_prims.h>

#include <stdlib.h>
#include <string.h>

typedef struct {
    const char* kind;
    char (*paths)[CSV_PICKER_PATH_MAX];
    char (*labels)[CSV_PICKER_LABEL_MAX];
    int max;
    int count;
} CsvCollectCtx;

/* dsd_app_imports_list() visitor: keep the imports of the kind asked for. */
static int
csv_collect_entry(const char* path, const char* name, const dsd_rr_provenance* prov, const dsd_app_import_marks* marks,
                  void* user) {
    (void)marks;
    CsvCollectCtx* ctx = (CsvCollectCtx*)user;
    if (ctx->count >= ctx->max) {
        return 1; /* full; stop the walk */
    }
    if (strcmp(prov->kind, ctx->kind) != 0) {
        return 0;
    }
    (void)DSD_SNPRINTF(ctx->paths[ctx->count], CSV_PICKER_PATH_MAX, "%s", path);
    (void)DSD_SNPRINTF(ctx->labels[ctx->count], CSV_PICKER_LABEL_MAX, "%s", name);
    ctx->count++;
    return 0;
}

/*
 * Sort the two arrays in lockstep, in place: sorting labels alone would open a
 * different file than the row shows.
 *
 * Deliberately a selection sort over the caller's arrays rather than a qsort
 * over an array of {path,label} pairs. qsort takes no context, so pairing means
 * materialising the pairs, and CSV_PICKER_MAX of them is 128 * (1024 + 160) =
 * ~148 KB - a stack frame this menu callback has no business taking on the
 * 1 MB-default stacks of the win-msvc-* and Android builds. One row-sized temp
 * (~1.2 KB) and at most 128 swaps cost nothing at this bound.
 */
static void
csv_rows_sort(char paths[][CSV_PICKER_PATH_MAX], char labels[][CSV_PICKER_LABEL_MAX], int count) {
    char tmp_path[CSV_PICKER_PATH_MAX];
    char tmp_label[CSV_PICKER_LABEL_MAX];

    for (int i = 0; i + 1 < count; i++) {
        int lo = i;
        for (int j = i + 1; j < count; j++) {
            if (strcmp(labels[j], labels[lo]) < 0) {
                lo = j;
            }
        }
        if (lo == i) {
            continue;
        }
        DSD_MEMCPY(tmp_path, paths[i], sizeof tmp_path);
        DSD_MEMCPY(tmp_label, labels[i], sizeof tmp_label);
        DSD_MEMCPY(paths[i], paths[lo], sizeof tmp_path);
        DSD_MEMCPY(labels[i], labels[lo], sizeof tmp_label);
        DSD_MEMCPY(paths[lo], tmp_path, sizeof tmp_path);
        DSD_MEMCPY(labels[lo], tmp_label, sizeof tmp_label);
    }
}

int
ui_csv_picker_collect(const char* dir, const char* kind, char paths[][CSV_PICKER_PATH_MAX],
                      char labels[][CSV_PICKER_LABEL_MAX], int max) {
    if (dir == NULL || dir[0] == '\0' || kind == NULL || paths == NULL || labels == NULL || max <= 0) {
        return 0;
    }
    CsvCollectCtx ctx;
    ctx.kind = kind;
    ctx.paths = paths;
    ctx.labels = labels;
    ctx.max = max;
    ctx.count = 0;
    /* The walk and the sidecar reads are app-control's; a directory missing or unreadable part-way keeps what it
       listed. */
    (void)dsd_app_imports_list(dir, csv_collect_entry, &ctx);
    csv_rows_sort(paths, labels, ctx.count);
    return ctx.count;
}

/* ---- The chooser-or-prompt flow ------------------------------------------ */

/* One heap context outlives the chooser, which borrows every string it holds, and then the fall-back prompt, which
   borrows its title. Each owns it in turn (issue #672, B8) and disposes it once. */
typedef struct {
    char paths[CSV_PICKER_MAX][CSV_PICKER_PATH_MAX];
    char labels[CSV_PICKER_MAX][CSV_PICKER_LABEL_MAX];
    const char* items[CSV_PICKER_MAX + 1]; /* +1 for the "Enter a path..." row */
    int count;                             /* files, not counting the escape row */
    char prompt_title[96];
    char prefill[CSV_PICKER_PATH_MAX]; /* the path prompt's starting text; "" for none */
    size_t cap;
    ui_prompt_string_done_fn on_done;
    void* user_ctx;
} CsvPickerCtx;

static const char k_csv_picker_enter_path[] = "Enter a path...";

#ifdef DSD_NEO_TEST_HOOKS
static int g_csv_picker_live_contexts;

int
ui_csv_picker_live_contexts_for_test(void) {
    return g_csv_picker_live_contexts;
}
#endif

static CsvPickerCtx*
csv_picker_ctx_new(void) {
    CsvPickerCtx* ctx = (CsvPickerCtx*)calloc(1U, sizeof(*ctx));
#ifdef DSD_NEO_TEST_HOOKS
    if (ctx != NULL) {
        g_csv_picker_live_contexts++;
    }
#endif
    return ctx;
}

/* The owned chooser's and prompt's dispose: runs once, after the widget holding the context stops reading it. */
static void
csv_picker_ctx_dispose(void* user) {
#ifdef DSD_NEO_TEST_HOOKS
    if (user != NULL) {
        g_csv_picker_live_contexts--;
    }
#endif
    free(user);
}

/* The context a chooser or prompt callback is handed; the callback only reads it, the widget's dispose frees it. */
static const CsvPickerCtx*
csv_picker_ctx_of(void* user) {
    return (CsvPickerCtx*)user;
}

/*
 * The prompt's own done-callback, forwarding to the caller's.
 *
 * ui_prompt_open_string_owned() keeps the title BY POINTER for the whole life of
 * the prompt (menu_prompts.c, `g_prompt.title = title;`) and ui_prompt_render()
 * dereferences it on every frame, so the context that owns the title must live
 * until the prompt is done with it: the prompt owns it and disposes it after
 * this callback returns (freeing it right after opening the prompt once left
 * that pointer dangling into a >128 KB block glibc returns to the OS).
 */
static void
csv_picker_prompt_done(void* user, const char* text) {
    const CsvPickerCtx* ctx = csv_picker_ctx_of(user);
    if (ctx != NULL && ctx->on_done != NULL) {
        ctx->on_done(ctx->user_ctx, text);
    }
}

/** @brief Open the fall-back path prompt. Takes ownership of @p ctx. */
static void
csv_picker_prompt(CsvPickerCtx* ctx) {
    /* On an allocation failure inside the prompt this answers cancel
       synchronously and then disposes ctx; nothing may touch ctx after this
       call either way. */
    ui_prompt_open_string_owned(ctx->prompt_title, ctx->prefill, ctx->cap, csv_picker_prompt_done, ctx,
                                csv_picker_ctx_dispose);
}

/* The chooser disposes the context after this returns, unless the path row hands it to the prompt. */
static void
csv_picker_chooser_done(void* user, int sel) {
    const CsvPickerCtx* ctx = csv_picker_ctx_of(user);
    if (ctx == NULL) {
        return;
    }
    if (sel < 0) {
        /* Cancel: report it to the caller as a cancelled prompt would. */
        if (ctx->on_done != NULL) {
            ctx->on_done(ctx->user_ctx, NULL);
        }
        return;
    }
    if (sel < ctx->count) {
        if (ctx->on_done != NULL) {
            ctx->on_done(ctx->user_ctx, ctx->paths[sel]);
        }
        return;
    }
    /* The final "Enter a path..." row: take the context from the chooser and
       hand it to the prompt, which disposes it when it completes. */
    CsvPickerCtx* owned = (CsvPickerCtx*)ui_chooser_take_context();
    if (owned != NULL) {
        csv_picker_prompt(owned);
    }
}

/* The imports folder that is listed; "" for none, which ui_csv_picker_collect() treats as "no candidates".
   Copied before anything else runs: dsd_user_imports_dir() has no latch and rewrites its internal static buffer on every
   call, so the returned pointer is only good until the next one - and it is held here across a directory walk that reads
   a sidecar per entry. rr_panel_open_library() and rr_import_resolve_dir() copy it first for the same reason. */
static void
csv_picker_dir(dsd_app_lists lists, char* dir, size_t size) {
    const char* resolved = lists == DSD_APP_LISTS_OLD ? dsd_user_imports_dir() : NULL;
    const int length = DSD_SNPRINTF(dir, size, "%s", resolved != NULL ? resolved : "");
    if (length < 0 || (size_t)length >= size) {
        dir[0] = '\0';
    }
}

/* cppcheck miscounts the parameters across the ui_prompt_string_done_fn callback
   typedef and reports arg 5 as unnamed in the declaration; menu_prompts.c
   suppresses the same false positive on its identical async signatures. */
// cppcheck-suppress-begin funcArgNamesDifferentUnnamed
void
ui_csv_import_picker_open(const char* kind, const char* prompt_title, const char* prefill, size_t cap,
                          ui_prompt_string_done_fn on_done, void* user_ctx) {
    const dsd_app_lists lists = dsd_app_library_source();
    if (lists == DSD_APP_LISTS_LIBRARY) {
        const UiCsvPickerRequest request = {kind, prompt_title, prefill, cap, on_done, user_ctx, NULL, NULL};
        ui_csv_shared_picker_open(&request);
        return;
    }
    if (lists == DSD_APP_LISTS_NONE) { /* a file that is typed goes all the same */
        ui_statusf("Saved lists are unavailable. Start DSD-neo again.");
    }
    char dir[CSV_PICKER_PATH_MAX];
    csv_picker_dir(lists, dir, sizeof dir);

    CsvPickerCtx* ctx = csv_picker_ctx_new();
    if (ctx == NULL) {
        /* Out of memory for the chooser context is not a reason to strand the
           user: fall back to the plain prompt. */
        ui_prompt_open_string_async(prompt_title, prefill, cap, on_done, user_ctx);
        return;
    }
    (void)DSD_SNPRINTF(ctx->prompt_title, sizeof ctx->prompt_title, "%s", (prompt_title != NULL) ? prompt_title : "");
    /* Held here, not borrowed: the prompt may open frames later, from the chooser's "Enter a path..." row, when the
       caller's text (a frame's snapshot) is gone. A path too long to hold whole starts the prompt empty. */
    const int prefill_n = DSD_SNPRINTF(ctx->prefill, sizeof ctx->prefill, "%s", (prefill != NULL) ? prefill : "");
    if (prefill_n < 0 || (size_t)prefill_n >= sizeof ctx->prefill) {
        ctx->prefill[0] = '\0';
    }
    ctx->cap = cap;
    ctx->on_done = on_done;
    ctx->user_ctx = user_ctx;
    ctx->count = ui_csv_picker_collect(dir, kind, ctx->paths, ctx->labels, CSV_PICKER_MAX);
    /* collect() never returns out of [0, CSV_PICKER_MAX], but bound it explicitly
       so the index into items[] below is provably in range. */
    if (ctx->count < 0) {
        ctx->count = 0;
    } else if (ctx->count > CSV_PICKER_MAX) {
        ctx->count = CSV_PICKER_MAX;
    }

    if (ctx->count == 0) {
        /* No imports of this kind: the picker adds nothing, so prompt directly.
           The prompt owns the context from here. */
        csv_picker_prompt(ctx);
        return;
    }

    for (int i = 0; i < ctx->count; i++) {
        ctx->items[i] = ctx->labels[i];
    }
    ctx->items[ctx->count] = k_csv_picker_enter_path;
    ui_chooser_start_owned(ctx->prompt_title, ctx->items, ctx->count + 1, 0, csv_picker_chooser_done, ctx,
                           csv_picker_ctx_dispose);
}

// cppcheck-suppress-end funcArgNamesDifferentUnnamed
