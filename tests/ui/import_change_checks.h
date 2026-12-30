// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the two sources of APP_CONTROL_IMPORT_CHANGE_* share: a config folder with imports in it, what lies there, a
   second program, and the steps of a change counted, failed or stopped. */
#ifndef DSD_NEO_TESTS_UI_IMPORT_CHANGE_CHECKS_H
#define DSD_NEO_TESTS_UI_IMPORT_CHANGE_CHECKS_H

#include <dsd-neo/app_control/import_change.h>
#include <stddef.h>
#include <stdint.h>

/* The records of a list from RadioReference, before and after a change, and of a file of the user's own. */
#define RECORD_SYSTEM  "kind = group\nsid = 7\nsite_ids =\nsystem_name = "
#define RECORD_OLD     RECORD_SYSTEM "old\n"
#define RECORD_NEW     RECORD_SYSTEM "new\n"
/* The one it had before. */
#define RECORD_OWN_OLD "kind = group\nsid = 0\nsite_ids =\nsystem_name =\nbundle = b1\nrows = 1 0\n"
#define RECORD_OWN     "kind = group\nsid = 0\nsite_ids =\nsystem_name =\nbundle = b1\n"

/** The path of @p name, written with '/', in the config folder; good for the next 63 calls. */
const char* here(const char* name);
/** The path of @p name in the temporary folder, where the marks are. */
const char* beside(const char* name);
const char* marks(void);

/** Whether @p path is @p ours, one of here()'s: the code names a place by the folders themselves, with one separator. */
int same_place(const char* path, const char* ours);

/** Writes the file @p path anew. */
void put_file(const char* path, const char* text);
/** Whether the file at @p path is @p text to the byte. */
int file_is(const char* path, const char* text);
int is_there(const char* path);
/** Makes the folder @p path if it is not there. */
void make_folder(const char* path);
/** How many files and folders are in the folder @p path; 0 without one. */
int entries_in(const char* path);
/** The number of changes that have a folder in imports/.staging. */
int changes_left(void);

/** Writes an import: its file and, unless NULL, its record. */
void put_import(const char* path, const char* text, const char* record);
/** Whether the import @p path is @p text with @p record; NULL is nothing. */
int import_is(const char* path, const char* text, const char* record);
/** Removes the import and what was kept of it. */
void clear_import(const char* path);
dsd_app_import_seen seen_at(const char* path);
/** The same with its bundle. */
dsd_app_import_seen seen_with(const char* path, const char* bundle);
/** What nobody has seen anything at. */
dsd_app_import_seen nothing_seen(void);
dsd_app_import_outcome put_in(dsd_app_import_change* change, const char* path, const dsd_app_import_seen* seen,
                              const char* text, const char* record, const char* bundle);

/** dsd_managed_use() for @p name in the config folder, named from there: a folder above it can have a '$' in its name,
 * which that would expand. */
int use_file(const char* name);

/** dsd_managed_share() as the terminal program, with a slot. */
void share(void);
/** Loses the slot as a session does that ends while another program holds the lock. */
void lose_slot(void);
/** Waits until the first slots are free: a program that has ended may hold its locks for a moment longer. */
void await_slots(void);

/** Starts the part @p part of the second program. */
struct dsd_test_process* start_part(const char* part, const char* word);
/** Runs it to its end. @return Its exit code. */
int run_part(const char* part, const char* word);
/** Starts a part that does something once go_on() tells it to, which waits until it did, and ends with let_go(). */
struct dsd_test_process* start_waiting(const char* part, const char* word);
void go_on(void);
void let_go(struct dsd_test_process* second);

/** Begins the only change there is. */
dsd_app_import_change* begun(void);
/** Commits it, ends it, and sees that nothing of it is left, nor said to be. */
dsd_app_import_outcome finish(dsd_app_import_change* change);

/** The code of a part that was stopped on purpose. */
#define STOPPED 9

/** Has the lock between programs fail as on a file system without locks (1) or otherwise (2). */
void break_locks(int how);
/** How often a lock was asked for that could be waited for. */
int lock_waits(void);

/** Has the next @p count looks at a file fail, and each one at @p path, "" for none: nobody can tell what is there. */
void fail_looks(int count, const char* path);
/** Has the next @p count looks at which folder something is fail. */
void fail_folder_looks(int count);

/** How many files and folders were synced since the last call, and has the @p fail_at th from now on fail, 0 for none.
 * */
int syncs_since(int fail_at);

/** Whether this program holds the mutex of the managed files; how often, how long at most and how long in all it did
 * since the last reset. */
int mutex_held(void);
int mutex_holds(void);
uint64_t mutex_longest_ns(void);
uint64_t mutex_all_ns(void);
void mutex_reset(void);

/* The cases in test_app_control_import_change_faults.c, and the parts of the second program they need: -1 for none of
   them. */
int case_stops_one(void);
int case_stops_two(void);
int case_stops_many(void);
int case_stops_bundle(void);
int case_killed(void);
int case_failures(void);
int case_failures_many(void);
int case_untold(void);
int case_outcomes(void);
int case_undo_failures(void);
/* Those in test_app_control_import_change_races.c. */
int case_bundle_places(void);
int case_overlaps(void);
int case_bundle_seen(void);
int case_whole_touched(void);
int case_whole_staged(void);
int case_looked_at_whole(void);
int case_newcomer(void);
int case_literal_record(void);
int case_moved_away(void);
int case_records_in_use(void);
int case_records_in_use_elsewhere(void);
int case_changed_first(void);
int case_staging_lost(void);
int case_untold_bundles(void);
int case_most_imports(void);
int case_bundle_synced(void);
int case_links_on_the_way(void);
int case_bundle_look_fails(void);
int case_old_vanished(void);
int case_revision_undone(void);
int case_record_replaced(void);
int case_record_out_untold(void);
int case_newcomer_untold(void);
int case_kept_stays(void);
int faults_part(const char* part, const char* word);

#endif /* DSD_NEO_TESTS_UI_IMPORT_CHANGE_CHECKS_H */
