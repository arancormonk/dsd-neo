// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Two programs of one user on the files dsd-neo keeps: who may change one, and who is using which.
 *
 * Managed files lie below `<config dir>/imports`, `<config dir>/library` and `<config dir>/library.sessions`, however a
 * path spells that, and those folders are managed themselves. Everything here is nothing until dsd_managed_share() was
 * called: a claim is granted, a use is not noted, no file is touched, and the mutex of <dsd-neo/core/managed_file.h>
 * alone orders this program's writers.
 *
 * A path is taken as it stands, as the functions that write a file take it; dsd_managed_use() and dsd_managed_reserve()
 * expand it (~, $NAME), as those that open one for the user do. One nobody can place, too long or behind a folder that
 * cannot be looked into, counts as managed and is refused.
 *
 * Shared, there is one lock file for all programs, and each program holds a numbered slot with its lease, the list of
 * the managed files its session uses:
 *
 *     <config dir>/library.lock              empty; whoever changes a managed file or a lease holds it
 *     <config dir>/library.sessions/07.lock  empty; held while program 7 runs
 *     <config dir>/library.sessions/07/files its lease: the program's name, the files, an empty name; each ends in
 *                                            NUL, and a file is named below the config folder, with '/'
 *     <config dir>/library.sessions/07/3/    files made for one start of its (dsd_managed_session_dir())
 *     <config dir>/library.sessions/new      and before, old-1: libraries on their way in or out, which nothing here
 *                                            touches (<dsd-neo/app_control/library_start.h>)
 *     <config dir>/imports/.staging/07-Ab3dE9/
 *                                            what a change of the imports needs until it is through
 *                                            (dsd_managed_staging_dir()); no import has a name that begins with a dot
 *
 * - Changing a file: dsd_managed_claim(), then the mutex, the change, the mutex, dsd_file_lock_release(). A claim is
 *   never asked for with the mutex held, so nobody waits for another program behind it. None is granted for library.lock
 *   and what lies in library.sessions or imports/.staging, which the programs keep themselves. An append needs no
 *   claim: the list appended to is on this program's lease, so no other program replaces it.
 * - Using a file: the session's thread calls dsd_managed_use() before it opens one. The file is on the lease then, or
 *   must not be opened. Files stay on it until the session ends.
 * - The thread that decodes never waits here: while dsd_managed_session_running() is on, everything asked on the
 *   session's thread is tried once. Everybody else waits up to a second.
 *
 * Two computers on one network folder are as safe as the server's locks.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_MANAGED_SHARE_H_
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_MANAGED_SHARE_H_

#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** How this program shares the managed files, for as long as it runs. */
typedef enum {
    DSD_MANAGED_UNSHARED = 0, /**< dsd_managed_share() was not called */
    DSD_MANAGED_SHARED,       /**< with the lock and a lease */
    DSD_MANAGED_NO_LOCKS, /**< the file system has no such locks, or this user may not write there: managed files are
                               read, without a lock, and none is changed */
    DSD_MANAGED_BROKEN,   /**< the lock fails otherwise: managed files are neither changed nor used */
} dsd_managed_mode;

/**
 * @brief Share the managed files of @p config_dir, a folder that is there, with the other programs of this user.
 *
 * A folder that this user may not write is shared all the same if the lock file and the folders in it are there and can
 * be written: locks and changes work then.
 *
 * Once, before the program starts threads. Takes a slot and publishes an empty lease; without a free slot (64 programs
 * run) managed files cannot be used, and the rest of the program runs on. When no other program runs, what a stopped one
 * left half written beside the library's stores is removed, and, by a program with a slot, what it left in
 * `imports/.staging`.
 *
 * @param program What the others call this one, to follow "in use by the": "terminal program".
 */
dsd_managed_mode dsd_managed_share(const char* config_dir, const char* program);

/** @brief Whether dsd_managed_share() was called, whatever came of it. */
int dsd_managed_is_shared(void);

/** @brief What dsd_managed_share() came to; DSD_MANAGED_UNSHARED before it. Who has a way of its own for shared files
 * goes by this, not by dsd_managed_is_shared(): that is also true without a lock that works. */
dsd_managed_mode dsd_managed_current_mode(void);

/** @brief The folder given to dsd_managed_share(), resolved; "" before that, and when it could not be resolved. */
const char* dsd_managed_config_dir(void);

/** @brief dsd_private_dir(), saying in the log, once in the life of the program, that a file system keeps no rights.
 * @return 0, that included; -1 when the folder is not private. */
int dsd_managed_private_dir(const char* path);

/** @brief The same with dsd_private_dir_there(), which makes no folder: for `library`, which appears whole or not at
 * all. */
int dsd_managed_private_dir_there(const char* path);

/** What became of dsd_managed_claim(). */
typedef enum {
    DSD_MANAGED_OK = 0,
    DSD_MANAGED_BUSY, /**< another program holds the lock: worth another try */
    DSD_MANAGED_IN_USE, /**< another program uses one of the files, or may be: it is starting, or its lease is unreadable */
    DSD_MANAGED_REFUSED, /**< the lock cannot be had at all */
} dsd_managed_status;

/**
 * @brief Ask to change @p paths: take the lock between the programs, and see that no other one uses any of them.
 *
 * Paths outside the managed folders are not looked at; with none inside, nothing is taken. A folder stands for all that
 * lies in it. A path that begins with DSD_MANAGED_PROFILE names a decryption profile.
 *
 * @param claim Receives what the caller gives to dsd_file_lock_release() once the change is done; NULL when nothing was
 *              taken, which that takes too.
 * @return DSD_MANAGED_OK, or why not, with dsd_managed_refusal() saying it.
 */
dsd_managed_status dsd_managed_claim(const char* const* paths, size_t count, dsd_file_lock** claim);

/**
 * @brief The lock between the programs alone, for the library's own stores: no session has one of those open, so no lease
 * is asked.
 * @param shared Nonzero: to read, beside other readers. Where no lock can be had at all (DSD_MANAGED_NO_LOCKS,
 *               DSD_MANAGED_BROKEN) reading goes without one: DSD_MANAGED_OK, and NULL.
 * @param deadline_ns When to give up, on dsd_realtime_mono_ns()'s clock. The thread that decodes tries once.
 * @param lock Receives what the caller gives to dsd_file_lock_release().
 * @return DSD_MANAGED_OK, _BUSY or _REFUSED, with dsd_managed_refusal() saying why not. Refused while nothing is shared.
 */
dsd_managed_status dsd_managed_lock(int shared, uint64_t deadline_ns, dsd_file_lock** lock);

/** @brief Whether this program holds a slot, so that others know it runs; else dsd_managed_refusal() says why not. Who has
 * none writes nothing beside a store: the next program to start would take that for a leftover. */
int dsd_managed_has_slot(void);

/** @brief Take a slot now if this program has none: another one held the lock when it started, or its last session could
 * not empty its lease. Waits for the lock until @p deadline_ns. @return dsd_managed_has_slot(). */
int dsd_managed_take_slot(uint64_t deadline_ns);

/** @brief Whether the calling thread is the one that decodes now, which waits for nothing. */
int dsd_managed_is_decoding(void);

/** @brief Whether a session of any program, this one included, uses one of @p paths or may, for one who holds the lock
 * between the programs (dsd_managed_lock(), not shared). Paths are taken as for dsd_managed_claim(). What nobody may
 * change counts as used. @return 1, with dsd_managed_refusal() saying who, or 0. */
int dsd_managed_in_use(const char* const* paths, size_t count);

/** @brief Whether a session of any program, this one included, uses anything at all: a managed file or a decryption
 * profile, or it starts and may. For one who holds the lock between the programs, not shared, and is about to put
 * another library in the place of the one that is there. @return As dsd_managed_in_use(); 1 also when this program does
 * not share with a lock that works. */
int dsd_managed_anybody_uses(void);

/** Where a path leads (dsd_managed_place_of()). */
typedef enum {
    DSD_MANAGED_ELSEWHERE = 0, /**< not managed */
    DSD_MANAGED_IMPORT,        /**< in `imports` */
    DSD_MANAGED_LIBRARY,       /**< in `library` */
    DSD_MANAGED_OWN,           /**< what the programs keep themselves, `imports/.staging` too, or one of the managed
                                    folders itself */
    DSD_MANAGED_UNTOLD,        /**< nobody can say */
} dsd_managed_place;

/** @brief Where @p path leads: with @p opened as a function that opens a file for the user takes it (~, $NAME, a link),
 * else as it stands. Before dsd_managed_share() nothing is managed. */
dsd_managed_place dsd_managed_place_of(const char* path, int opened);

/** @brief dsd_managed_place_of() for @p path as it stands, with the name of an import below the config folder in @p
 * name, "imports/bundles/b1/a.csv": with '/' on every system, and the folders that are there resolved, so that two
 * paths to one place get one name; "" for any other place. DSD_MANAGED_UNTOLD also when @p size is too small. */
dsd_managed_place dsd_managed_import_name(const char* path, char* name, size_t size);

/** @brief Why this thread's last call here said no, to follow "<the file> is": "in use by the terminal program". "" when
 * it did not. */
const char* dsd_managed_refusal(void);

/** @brief Has dsd_managed_refusal() say @p why on this thread, for who says no in the place of a call here. */
void dsd_managed_refuse_with(const char* why);

/** @brief After dsd_managed_in_use(), also as a step of a change: whether that refusal is about this program's own
 * session. The name in it does not tell, since two of one program can run. */
int dsd_managed_refused_by_own(void);

/**
 * @brief Put the staged file @p tmp at @p path if what is there is the file @p expected (zero-filled: nothing).
 * @param expected Receives the new file when it went in.
 * @return 0; 1 when something else is there, or nothing where a file was; -1 when the move failed.
 */
int dsd_managed_replace(const char* tmp, const char* path, dsd_file_object_t* expected);

/** @brief Remember what is at the managed file @p path, chosen for an export that is written later: nothing, or which
 * file with which size and time. Until the session ends or it is chosen again. */
void dsd_managed_choose(const char* path);

/** @brief dsd_managed_replace() with what dsd_managed_choose() saw at the managed @p path; when it was not chosen, only
 * where nothing is. Any other path is replaced. */
int dsd_managed_replace_chosen(const char* tmp, const char* path);

/** What a decryption profile's name begins with where a path is asked for. */
#define DSD_MANAGED_PROFILE "//profile/"

/**
 * @brief A session begins on the calling thread: until dsd_managed_session_narrow() every managed file counts as used.
 *
 * Before anything is read, copied or made for it. When that cannot be published, each file asks for its own place on
 * the lease from the start. Called again before the session ends, it only makes the calling thread the session's.
 * @return 0 when every file counts as used now, or there is nothing that could say so: the programs do not share, or
 *         have no locks that work. Else -1, with dsd_managed_refusal() saying why: a start that was worked out from the
 *         shared lists must be refused, for a file can become another one until it is opened.
 */
int dsd_managed_session_begin(void);

/** @brief dsd_managed_session_begin() for a thread that shows a screen: it waits @p wait_ns at most for the other
 * programs, and after -1 no session has begun, so there is nothing to end. */
int dsd_managed_session_try_begin(uint64_t wait_ns);

/** @brief From here on only the files used so far, and those used later, are on the lease. Before any question to the
 * user and any wait for a network peer. @return 0, or -1: the start must be refused, or every file would count as used
 * for as long as that takes. */
int dsd_managed_session_narrow(void);

/** @brief Whether the session decodes: its thread waits for nothing then. */
void dsd_managed_session_running(int on);

/** @brief The session is over and uses no file any more. When that cannot be published the slot is let go, which says the
 * same; the next session takes another. */
void dsd_managed_session_end(void);

/**
 * @brief A new private folder for files made for this session's start, @p out. Files only, no folders in it.
 *
 * It goes when the session ends, or, while another program's session still uses a file in it, when the slot is next
 * taken or its next session ends.
 * @return 0, or -1 when there is no slot or it could not be made.
 */
int dsd_managed_session_dir(char* out, size_t out_size);

/** A file of this name in a folder of dsd_managed_staging_dir() keeps the folder when the program is gone: something in
 * it is somebody's only copy. */
#define DSD_MANAGED_STAGING_KEEP "keep"

/**
 * @brief A new private folder for one change of the imports, on their disk, @p out.
 *
 * The caller removes it. After a program that was stopped it goes with all that is in it, unless it has a
 * DSD_MANAGED_STAGING_KEEP, when a program that has a slot starts and no other one has: that asks for slots, not for
 * programs. So the caller has one from before this until it is through (dsd_managed_take_slot()), and looks at the end
 * whether its files are still there: a session that ends and cannot publish that lets the slot go.
 * Where `imports` is a link it has its DSD_MANAGED_STAGING_KEEP from the start: a program with another config folder
 * can clean there, and does not know of this one. After a program that was stopped it stays then.
 * @return 0, or -1 with errno when it could not be made, or there is no slot (dsd_managed_refusal(), errno EBUSY).
 */
int dsd_managed_staging_dir(char* out, size_t out_size);

/** @brief Whether @p path lies among the files made for one start (dsd_managed_session_dir()), which do not last. */
int dsd_managed_is_session_file(const char* path);

/**
 * @brief The calling thread is about to open @p path: put it on the lease if it is a managed file and this is the
 * session's thread.
 * @return 1: a managed file, on the lease. 0: nothing to note. -1: it could not be protected and must not be opened;
 *         logged, errno EBUSY.
 */
int dsd_managed_use(const char* path);

/** @brief dsd_managed_use() for the decryption profile @p id ("" is none). */
int dsd_managed_use_profile(const char* id);

/** The managed files of one command on its way: held for the session it was given to, and what was where it exports. */
typedef struct dsd_managed_command dsd_managed_command;

/**
 * @brief Put @p paths on the running session's lease for a command that will use them, from any thread, and see what is
 * at @p export_path, NULL when it exports nothing.
 * @param out Receives what dsd_managed_unreserve() takes, once; NULL when no file of the command is managed.
 * @return 0, or -1 when they could not be protected: do not send the command.
 */
int dsd_managed_reserve(const char* const* paths, size_t count, const char* export_path, dsd_managed_command** out);

/** @brief Whether the session @p command was given to is still the one that runs. No file is asked for this, nor by the
 * two functions below, so a caller may hold a lock of its own. */
int dsd_managed_command_holds(const dsd_managed_command* command);

/** @brief The command runs now: what it saw where it exports is what its export may go over (dsd_managed_choose()). */
void dsd_managed_command_runs(const dsd_managed_command* command);

/** @brief The command is done or never ran: what it did not use leaves the lease, with the next dsd_managed_tidy(). */
void dsd_managed_unreserve(dsd_managed_command* command);

/**
 * @brief dsd_managed_use() for a file the session's thread is about to write, whose path is taken as it stands, until it
 * is known whether the session goes on with it: dsd_managed_keep() then, else dsd_managed_unreserve().
 * @param held Receives what those take; NULL unless this returns 1.
 * @return As dsd_managed_use(), nothing logged.
 */
int dsd_managed_hold_written(const char* path, dsd_managed_command** held);

/** @brief The session goes on with the file: it stays on the lease. */
void dsd_managed_keep(dsd_managed_command* held);

/** @brief Whether the mode alone forbids to add to the file at @p path: 1, with dsd_managed_refusal() saying why, for
 * every managed file unless the lock works. */
int dsd_managed_forbids(const char* path);

/** @brief Publish what dsd_managed_unreserve() let go of, if there is something: one try, on any thread. A lease that
 * could not be written now names the file until it is written next. */
void dsd_managed_tidy(void);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_MANAGED_SHARE_H_ */
