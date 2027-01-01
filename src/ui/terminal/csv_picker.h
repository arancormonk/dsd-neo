// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Pick a generated CSV from the imports directory, or fall back to typing a path.
 *
 * The "Import Channel Map CSV" and "Import Group List CSV" menu items used to
 * ask only for a path. RadioReference-generated files carry spaces in their
 * names and are tedious to type, so these items now offer a chooser of the
 * imports directory's files of the requested kind, with an "Enter a path..." row
 * that falls back to the old prompt. When the directory holds no such file the
 * prompt opens directly, so a user with no imports sees no change.
 *
 * This header is internal to src/ui/terminal/ and should NOT be installed.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_CSV_PICKER_H_
#define DSD_NEO_SRC_UI_TERMINAL_CSV_PICKER_H_

#include <dsd-neo/app_control/import_list.h>
#include <stddef.h>
#include "menu_prompts.h"

/** @brief Longest path a picked file can carry. */
#define CSV_PICKER_PATH_MAX  1024
/** @brief Longest chooser label a picked file can carry. */
#define CSV_PICKER_LABEL_MAX 160
/** @brief Files a single collect can return. */
#define CSV_PICKER_MAX       128

/**
 * @brief Collect the imports directory's CSVs of one kind, newest name order.
 *
 * A file is included when it has a readable provenance sidecar whose `kind`
 * matches @p kind; sidecar-less files are skipped, as their kind is unknown.
 * Paths and labels are filled in lockstep and sorted by label.
 *
 * @param dir    Imports directory, or NULL/"" for none.
 * @param kind   "chan" or "group".
 * @param paths  [out] Absolute paths, one per file.
 * @param labels [out] Display labels, one per file.
 * @param max    Capacity of both arrays.
 * @return The number of files collected (0..max), or 0 for a NULL/empty dir.
 */
int ui_csv_picker_collect(const char* dir, const char* kind, char paths[][CSV_PICKER_PATH_MAX],
                          char labels[][CSV_PICKER_LABEL_MAX], int max);

/**
 * @brief Open the picker for one CSV kind.
 *
 * When the imports directory holds matching files, a chooser lists them with a
 * final "Enter a path..." row; otherwise the path prompt opens immediately.
 * Either way @p on_done is invoked once with the chosen path, "" on an explicit
 * empty submit, or NULL on cancel - exactly as ui_prompt_open_string_async().
 *
 * @param kind         "chan" or "group".
 * @param prompt_title Title for the fall-back path prompt.
 * @param prefill      Text the path prompt starts with (copied), or NULL/"" for none.
 * @param cap          Buffer capacity for a typed path.
 * @param on_done      Callback invoked with the result.
 * @param user_ctx     Context passed to @p on_done.
 */
void ui_csv_import_picker_open(const char* kind, const char* prompt_title, const char* prefill, size_t cap,
                               ui_prompt_string_done_fn on_done, void* user_ctx);

/** Receives the import that was picked, as it was listed, which is good for this call alone: @p picked is 0 when the user
 * left, else @p entry is NULL for "None". */
typedef void (*ui_csv_picker_entry_fn)(void* user, int picked, const dsd_app_import_entry* entry);

/** What ui_csv_import_picker_open() was asked for. The texts are copied. */
typedef struct {
    const char* kind;
    const char* prompt_title;
    const char* prefill;
    size_t cap;
    ui_prompt_string_done_fn on_done;
    void* user_ctx;
    /** For a record that is to name the import, in the place of @c on_done: the last row is "None" then and not "Enter a
     * path...", and nothing is held for the session. */
    ui_csv_picker_entry_fn on_entry;
    /** With @c on_entry: gets @c user_ctx when the terminal closes before there is an answer. */
    void (*drop)(void* user);
} UiCsvPickerRequest;

/**
 * @brief ui_csv_import_picker_open() when the files are shared between programs (DSD_MANAGED_SHARED).
 *
 * Lists all imports of the kind, whichever program made them, under the names the user gave them, and those that cannot
 * be read and may be of the kind; one of these cannot be picked. When the list cannot be read the chooser says so above
 * its "Enter a path..." row. Reading is a job (ui_job.h), and so is holding what was picked or typed for the session and
 * comparing it with what was listed: @c on_done gets a path only when that worked, and its command finds the file held.
 * It runs from a key or from ui_job_tick(), or before this returns when no job can be started
 * or there is too little memory: with NULL then, and the status line says so.
 */
void ui_csv_shared_picker_open(const UiCsvPickerRequest* request);

#ifdef DSD_NEO_TEST_HOOKS
/** @brief Test hook: contexts of ui_csv_shared_picker_open() that are not freed yet. */
int ui_csv_shared_picker_live_contexts_for_test(void);
/** @brief Test hook: there is no memory for the next one. */
void ui_csv_shared_picker_fail_next_for_test(void);
/** @brief Test hook: picker contexts allocated and not yet disposed. */
int ui_csv_picker_live_contexts_for_test(void);
#endif

#endif /* DSD_NEO_SRC_UI_TERMINAL_CSV_PICKER_H_ */
