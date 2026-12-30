// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the two sources of APP_CONTROL_IMPORT_LIST_* share: a config folder with imports in it, and a second program. */
#ifndef DSD_NEO_TESTS_UI_IMPORT_LIST_CHECKS_H
#define DSD_NEO_TESTS_UI_IMPORT_LIST_CHECKS_H

#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/runtime/import_record.h>
#include <stddef.h>
#include <stdio.h>

/* What import_list.c calls for dsd_managed_import_name(), and import_naming.c for the other two (tests/CMakeLists.txt).
 */
dsd_managed_place test_managed_import_name(const char* path, char* name, size_t size);
int test_path_exists_nofollow(const char* path);
FILE* test_fopen_private(const char* path, const char* mode);

#define RECORD_SYSTEM "kind = group\nsid = 7\nsite_ids = 1\n"
#define RECORD_OWN    "kind = src\nsid = 0\n"

/** The path of @p name, written with '/', in the config folder; good for the next 63 calls. */
const char* here(const char* name);
/** The path of @p name in the folder around it. */
const char* beside(const char* name);
void put_file(const char* path, const char* text);
int file_is(const char* path, const char* text);
int is_there(const char* path);
void make_folder(const char* path);
/** Writes the import @p name of the config folder: its file and its record, each unless NULL. */
void put_import(const char* name, const char* text, const char* record);
void remove_import(const char* name);
/** dsd_managed_share() as the terminal program, with a slot. */
void share(void);
/** Loses the slot as a session does that ends while another program holds the lock. */
void lose_slot(void);
/** Has another program hold the lock between programs, @p how "shared" or "alone", from go_on() to let_go(). Started
 * before share(): a fork() would take the slot along. */
struct dsd_test_process* start_lock(const char* how);
void go_on(void);
void let_go(struct dsd_test_process* second);

/** Reads the list, which works. */
dsd_app_import_list listed(void);
/** The entry of @p name among those that are shown; NULL for none. */
const dsd_app_import_entry* entry_of(const dsd_app_import_list* list, const char* name);
/** The state of @p name alone. */
dsd_app_import_state state_of(const char* name);
/** The record that @p text is. */
dsd_import_record record_from(const char* text);
/** Puts @p wanted in at @p path in a change of its own, over @p there. */
dsd_app_import_outcome put_alone(const char* path, const dsd_app_import_entry* there, const char* text,
                                 const dsd_import_record* record, const char* revision);

/** The cases in test_app_control_import_list_names.c. */
int case_names_free(void);
int case_names_pairs(void);
int case_names_left_records(void);
int case_names_limits(void);
int case_names_cleaned(void);
int case_names_letters(void);
int case_names_all_taken(void);
int case_names_refused(void);
int case_names_opened(void);
int case_names_one_folder(void);
int case_names_no_folder(void);

#endif /* DSD_NEO_TESTS_UI_IMPORT_LIST_CHECKS_H */
