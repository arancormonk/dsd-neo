// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The folder of managed_folder.h and the answers of file_system_probe.h, both C, for the C++ of APP_CONTROL_LIBRARY_*. */
#ifndef DSD_NEO_TESTS_UI_LIBRARY_FOLDER_H
#define DSD_NEO_TESTS_UI_LIBRARY_FOLDER_H

#include <dsd-neo/platform/file_compat.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What library_references.cpp calls for dsd_path_canonical() and dsd_path_object() (tests/CMakeLists.txt). */
int test_path_canonical(const char* path, char* out, size_t out_size);
int test_path_object(const char* path, dsd_file_object_t* out);

/* What library_start.cpp and library_whole.cpp call for dsd_path_exists_nofollow(), dsd_path_type_nofollow() and
   dsd_move_to_free(). */
int test_path_exists(const char* path);
int test_path_is_own(const char* path);
int test_path_type(const char* path, dsd_path_type* out_type);
int test_move_to_free(const char* from, const char* to, dsd_path_type type);

/** Makes a temporary folder with a config folder in it, or, given one, goes on in that. */
void library_folder_make(const char* prefix);
void library_folder_in(const char* temporary);
/** Lets go of the slot of a program that shares there, before its folder is removed: on Windows its file is open. */
void library_folder_leave(void);
/* The same when the program shares in another folder, whose library.lock that is. */
void library_folder_leave_by(const char* library_lock);
/** Removes all of it. */
void library_folder_wipe(void);
/** Removes @p path, a folder with files in it, a link or nothing. */
void library_folder_empty(const char* path);
/** The temporary folder, for marks, and the config folder in it. */
const char* library_folder_marks(void);
const char* library_folder_config(void);

/** Whether files there can be locked against other programs. */
int library_folder_has_locks(void);
/** Takes the right to write from the folder @p path, or gives it back. Whether it takes no new file now: 0 on Windows, for
    root and where an access list or the file system goes past the mode, and then it is as before. */
int library_folder_read_only(const char* path, int on);
/** Whether folders there keep the mode they are given. */
int library_folder_keeps_modes(void);
/** Makes the link @p name to @p target; 0 when there can be none. */
int library_folder_link(const char* target, const char* name);
/** Waits until the first two slots are free: a program that has ended may hold its locks for a moment longer. */
void library_folder_await_slots(void);
/** Says what is left out. @return CTest's code for that. */
int library_folder_not_checked(const char* what);

/** Has the folder @p path, and what is in it, be another user's; "" ends that. */
void library_folder_give_away(const char* path);
/** Has nobody be able to tell whose the folder @p path and what is in it is; "" ends that. */
void library_folder_hide_owner(const char* path);

/** Has every lock between programs fail as on a file system without locks (1), where this user may not write (3), on a
    full disk (4) or otherwise (2); 0 ends that. */
void library_folder_break_locks(int how);
/** Has the check of a private folder answer @p rc instead of what is true (dsd_private_dir()); 0 ends that. */
void library_folder_private_answer(int rc);
/** Has @p then happen once, right before a folder that has to be there is checked (dsd_private_dir_there()); NULL for
    nothing. */
void library_folder_before_check(void (*then)(void));
/** Has @p then happen once, right before the lock between the programs is asked for. */
void library_folder_before_lock(void (*then)(void));
/** Has nobody wait longer than @p ms for a lock, whatever is asked: for one that is not given back; 0 ends that. */
void library_folder_limit_waits(unsigned ms);
/** How long was to be waited for `library.takeover.lock` the last time that was asked for with a wait. */
uint64_t library_folder_takeover_wait_ns(void);
/** Whether that wait was to end when the first one for `library.lock` was (library_folder_forget_waits()). */
int library_folder_one_end(void);
/** Has @p then happen once, right before `library.takeover.lock` is asked for with a wait. */
void library_folder_before_takeover_wait(void (*then)(void));
/** Has nobody be able to tell what is at a path whose end is @p end, but for the first @p after looks; "" for none. */
void library_folder_fail_look(const char* end, int after);
/** Has @p answer say what the @p nth look from now on at a path whose end is @p end gives: 1 what is there, 0 nothing,
    -1 that nobody can tell; NULL ends it. */
void library_folder_answer_looks(const char* end, int (*answer)(int nth));
/** Has a move of a folder do nothing and say that it is done. */
void library_folder_lie_about_moves(int on);
/** Has the @p nth read from now on fail, the first being 1; 0 for none. */
void library_folder_fail_read(int nth);
/** What library_window.cpp calls for dsd_path_free_bytes(); and has that answer @p bytes, below 0 what is true. */
int64_t test_path_free_bytes(const char* path);

/** What the clock shows where the library asks how old a key file is: @p seconds later than it is. */
void library_folder_later(int64_t seconds);
time_t test_time(void);
void library_folder_free_bytes(int64_t bytes);
/** Has nobody be able to tell which file a path whose end is @p end leads to; "" for none. */
void library_folder_fail_object(const char* end);
/** How many paths of records were resolved so far. */
int library_folder_resolved(void);
/** Has @p then happen once, right after nothing was found at a path whose end is @p end; NULL for nothing. */
void library_folder_after_absence(const char* end, void (*then)(void));
/** How long the lock between the programs was held alone the last time, by this program, and how often it was so far.
    */
uint64_t library_folder_held_ns(void);
int library_folder_holds(void);
/** Forgets until when was waited for that lock so far. */
void library_folder_forget_waits(void);
/** Whether there was more than one wait for it since then, and all were to end at one time. */
int library_folder_waited_once(void);
/** Stops the clock of the code under test, which then moves by what is slept alone, without a wait; 0 lets it go on. */
void library_folder_stop_clock(int on);
/** How often was slept on the stopped clock, and how long in all. */
int library_folder_sleeps(uint64_t* total_ns);
/** How often a lock was asked for that could be waited for. */
int library_folder_waits(void);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_TESTS_UI_LIBRARY_FOLDER_H */
