// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Curses-free model of the Imported Systems browser when the files are shared between programs
 * (DSD_MANAGED_SHARED): the systems of dsd_app_import_list_read(), as many as there are, and what cannot be read.
 *
 * rr_library.h is the model for everybody else; the rows are made of the same parts. Reading waits for the disk and for
 * other programs, so all but the texts belongs on a job (ui_job.h).
 *
 * This header is internal to src/ui/terminal/ and should NOT be installed.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_RR_SHARED_LIBRARY_H_
#define DSD_NEO_SRC_UI_TERMINAL_RR_SHARED_LIBRARY_H_

#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_imports.h>
#include <stddef.h>

#include "rr_library.h"

/** One row: a system with its files, or a file that cannot be read. The entries are the library's. */
typedef struct {
    RrLibrarySystem system; /**< the paths and marks in it are those of the entries; of an unreadable one, the name */
    const dsd_app_import_entry* group;      /**< NULL for none */
    const dsd_app_import_entry* chan;       /**< NULL for none */
    const dsd_app_import_entry* unreadable; /**< not NULL: there is nothing else, and it can only be deleted */
    int half;   /**< its first file has the ending of one of two, so that another can complete it */
    int in_use; /**< the session names one of its files */
    /** Its place in the list, when another looks the same on the screen or its own name begins with "#"; else 0. */
    size_t number;
} RrSharedRow;

typedef struct {
    dsd_app_import_list list;
    RrSharedRow* rows;
    size_t count;
} RrSharedLibrary;

/** Room for the name of a row, and for its text in the list. */
#define RR_SHARED_NAME_MAX 256

/**
 * @brief Read the imports from RadioReference, and those of any kind that cannot be read, in the browser's order.
 *
 * Two files are one system when one ends in " group.csv" and the other in " chan.csv", all before that is the same, and
 * they are from the same RadioReference system. Any other file from there is a row of its own.
 * @param chan_in_use  The session's channel map and talkgroup list, to mark the rows; "" for none.
 * @param group_in_use The same.
 * @return As dsd_app_import_list_read(); @p out is empty unless that is DSD_APP_IMPORTS_READ.
 */
dsd_app_imports_answer rr_shared_library_read(RrSharedLibrary* out, const char* chan_in_use, const char* group_in_use);

/** @brief Free what @p lib holds, and empty it. */
void rr_shared_library_free(RrSharedLibrary* lib);

/** The most files of a row. */
#define RR_SHARED_ROW_FILES 2U

/** @brief The files of @p row, for a hold or a removal. @return How many. */
size_t rr_shared_row_files(const RrSharedRow* row, const dsd_app_import_entry* files[RR_SHARED_ROW_FILES]);

/** @brief Work out the text of each row in @p avail_cols columns: that of rr_library_row_format(), or "<file> cannot be
 * read".
 *
 * With the screen's letters and cut to its width two rows can be the same, in the list or in rr_shared_row_name(), so
 * this comes before that. Each of them gets its place in the list, "#3 ", and its path below the imports as far as there
 * is room, instead of name and site. Where not even the number has room, below about 15 columns, rows can be the same
 * still. On a screen that is made narrower later the rows are only cut: two can be the same
 * then until the list is opened again, but not what is asked about one.
 * @param texts One for each row. @return 0, or -1 for too little memory. */
int rr_shared_library_show(RrSharedLibrary* lib, int avail_cols, char (*texts)[RR_SHARED_NAME_MAX]);

/** @brief What to call @p row in a title or a question, in @p out[RR_SHARED_NAME_MAX]: its name and site, or
 * "#3 <name and site> [<path>]" when it has a number. No other row is called that. */
void rr_shared_row_name(const RrSharedRow* row, char* out);

/* Names cut to their place, and the sentences. */

/** @brief The path of the import @p path below `imports`: "bundles/b1/map.csv". Points into it. */
const char* rr_shared_below(const char* path);

/** @brief Cut @p text to @p bytes for a sentence on the status line, which counts bytes when it wraps, between two
 * letters and with "...", if there are more than three. What the screen cannot show is a sign there already. @return @p out. */
const char* rr_shared_short(const char* text, size_t bytes, char* out, size_t out_sz);

/** @brief The same, cut in the middle: names that differ do so at an end mostly, by a folder or by a number. Without the
 * dots where there are three bytes or fewer. */
const char* rr_shared_middle(const char* text, size_t bytes, char* out, size_t out_sz);

/** @brief "#<number> ", which always is there, and @p path, cut to what is left of @p bytes; without the path when next to
 * nothing of it would be left. */
const char* rr_shared_numbered(size_t number, const char* path, size_t bytes, char* out, size_t out_sz);

/** @brief Draw each of the @p count texts at @p texts as the chooser does, with the screen's letters and in @p cols
 * columns, and give every one that is another's too its number in @p numbers: its place, from 1.
 * @return 0, or -1 for too little memory. */
int rr_shared_number_same(char (*texts)[RR_SHARED_NAME_MAX], size_t count, int cols, size_t* numbers);

/** Room for a question: as much as is drawn of a text (UI_TEXT_DRAW_MAX), so that none is longer than what is read. */
#define RR_SHARED_QUESTION_MAX 768

/** @brief "Delete <name> from disk? Used by: A, B, C and 2 more.", in @p out[RR_SHARED_QUESTION_MAX].
 *
 * It names all @p users if @p rows rows of @p width cells take them; else one, and more in turn, until one does not
 * fit. It says when one loses more than the file. */
void rr_shared_question(const char* name, const dsd_app_library_user* users, size_t count, int width, int rows,
                        char* out);

/** @brief Why an import stays that @p user holds, who does not let go when the user agrees. */
void rr_shared_hold_text(const dsd_app_library_user* user, char* out, size_t out_sz);

/** What the sentence about a removal is made of. */
typedef struct {
    const char* name;                /**< of the import */
    size_t files;                    /**< how many it has */
    const char* refusal;             /**< dsd_app_library_removal_refusal() */
    const dsd_app_import_left* left; /**< dsd_app_library_removal_left() */
} RrSharedRemoval;

/** @brief What became of a removal; not for DSD_APP_LIBRARY_ASK. */
void rr_shared_removal_text(dsd_app_library_outcome outcome, const RrSharedRemoval* removal, char* out, size_t out_sz);

/** @brief Why there is no list; "" for DSD_APP_IMPORTS_READ. */
const char* rr_shared_no_list_text(dsd_app_imports_answer answer);

#endif /* DSD_NEO_SRC_UI_TERMINAL_RR_SHARED_LIBRARY_H_ */
