// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Which lists a program works on in this run: the library that the programs share
 * (<dsd-neo/app_control/library.h>), or its own old stores. Decided once, when the program starts.
 *
 *     <config dir>/library.takeover.lock   empty; held shared by who works on old lists, as long as that runs, and
 *                                          alone by who puts a library in place or brings one back
 *     <config dir>/library                 there: it is the library, whatever else is
 *     <config dir>/library.made            a file: there was a library here, and one that is gone was removed by hand
 *     <config dir>/library.sessions/new    a library being made, which nobody reads
 *     <config dir>/library.sessions/before the old library while another one takes its place
 *     <config dir>/library.sessions/old-1  a replaced library, which is only ever removed
 *
 * There is no library, or there is a whole one: it appears by one rename. Without one a program is as if it knew
 * nothing of libraries, and shares nothing; but one whose maker shared before it failed, or that saw a library go,
 * goes on sharing, so who wants to know the lists asks dsd_app_library_source(), not dsd_managed_is_shared().
 *
 * A program never works on old lists while a library can appear. What it cannot find out it does not take for absent:
 * it works on no lists then. Nor does it where a library is or was, whatever stands in the way: the old lists are
 * those of the day on which that was made.
 *
 * Old lists without the lock, for which nothing is made and nobody is asked: no config folder or one that is no
 * absolute path; and a config or data folder of another user, as with `sudo`. Somebody else can make a library
 * meanwhile. A run that only joins, where there is no library, asks for the lock at its first change
 * (dsd_app_old_lists_may_change()), so that it is in nobody's way until then. Limits:
 * - Where the lock file cannot be made because there is no right, no such locks or no room, a program works on old
 *   lists without the lock. Nobody can make a library there; but when a full disk gets room again somebody can, so such
 *   a program asks before each change (dsd_app_old_lists_may_change()).
 * - The lock files belong to the programs. One that is removed or linked to the other by hand while programs run no
 *   longer keeps them apart (<dsd-neo/platform/file_lock.h>).
 * - When the config folder cannot be resolved at the very moment in which sharing begins, the library cannot be read in
 *   this run (DSD_MANAGED_BROKEN).
 *
 * What makes the first library is the caller's to bring along, and whether it may.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_START_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_START_H_

#ifdef __cplusplus
extern "C" {
#endif

/** What a run works on. */
typedef enum {
    DSD_APP_LISTS_OLD = 0, /**< the program's own stores and imports; also before the start was decided */
    DSD_APP_LISTS_LIBRARY, /**< the library, though it may be read-only or unreadable: its own answers say that */
    DSD_APP_LISTS_NONE,    /**< neither: another program is at making a library and does not get done, or it cannot be
                              found out now whether there is one. The start can be asked again */
} dsd_app_lists;

/** Why there is no library. */
typedef enum {
    DSD_APP_LISTS_NO_REASON = 0,
    DSD_APP_LISTS_WINDOW_STORES, /**< the window has old lists, or may have, and only the window can bring them along */
    DSD_APP_LISTS_OTHERS_RUN,    /**< another program works on old lists, or, without lists, is making a library */
    DSD_APP_LISTS_RESTORE_WAITS, /**< a restore waits, or is stuck */
    DSD_APP_LISTS_UNREADABLE,    /**< @c name cannot be read, or without lists, not even looked for or locked now */
    DSD_APP_LISTS_NO_ROOM,       /**< the disk is full */
    DSD_APP_LISTS_NO_RIGHT,      /**< @c name cannot be shared: no right to write there, no locks, something else is in
                                    its place, any other failure */
    DSD_APP_LISTS_TOO_MANY,      /**< more imported files than can be brought along at once */
    DSD_APP_LISTS_TOO_LARGE,     /**< the store @c name would be too large */
    DSD_APP_LISTS_OTHER_OWNER,   /**< the folder @c name is another user's */
    DSD_APP_LISTS_GONE,          /**< without lists: the library that was here was removed, and this run only joins */
    DSD_APP_LISTS_THERE_NOW,     /**< a library is or was there by now, or nobody can tell: for the next start */
} dsd_app_lists_reason;

/** Room for a name, terminator included; a longer one is cut between two letters. */
#define DSD_APP_LISTS_NAME_MAX 1024

/** What stands in the way of a library. */
typedef struct {
    dsd_app_lists_reason reason;
    char name[DSD_APP_LISTS_NAME_MAX]; /**< the file or folder it is about, in UTF-8; "" for none */
} dsd_app_lists_obstacle;

/** Whether the start put a library in place. */
typedef enum {
    DSD_APP_LISTS_NOT_MADE = 0,
    DSD_APP_LISTS_MADE,   /**< the first one, by the caller's maker */
    DSD_APP_LISTS_EMPTIED /**< an empty one: the one that was here is gone */
} dsd_app_lists_made;

/** Answers in @p obstacle, which comes with DSD_APP_LISTS_NO_REASON. */
typedef void (*dsd_app_lists_step)(void* user, dsd_app_lists_obstacle* obstacle);

/** What dsd_app_library_start() is given. */
typedef struct {
    const char* config_dir; /**< the folder of config.ini, which is made if it is missing */
    const char* data_dir;   /**< the window's data folder (dsd_user_data_dir()); "" when that cannot be told, which is
                               old lists and no library; NULL to leave it out.
                               A start on the library notes there whose it is (pair_folder()) */
    const char* program;    /**< as for dsd_managed_share(): "terminal program" */
    int only_joins;         /**< it uses a library that is there, and makes none, not even in the place of one that was
                               removed: for a run without a screen */
    /** Whether this program may make the first library: a reason why not, or none. Asked once at most, while no library
        can appear. NULL: it may not, and says no reason. An empty one in the place of one that was removed by hand
        everybody may make, so this is not asked then. */
    dsd_app_lists_step may_make;
    /** Makes the first library, while no other program works on lists or makes one. A reason when it could not. NULL:
        an empty one. */
    dsd_app_lists_step make;
    void* user; /**< for both */
} dsd_app_library_request;

/** What dsd_app_library_start() came to. */
typedef struct {
    dsd_app_lists lists;
    dsd_app_lists_obstacle obstacle; /**< why it is not the library */
    dsd_app_lists_made made;
    int readable; /**< the library could be read just now; why not is in the log */
} dsd_app_library_started;

/**
 * @brief Decide which lists this run works on. Before any thread of the program reads a list.
 *
 * With a library dsd_managed_share() is called; else it is not. The answer holds until the program ends, and to ask
 * again gives it again, but for DSD_APP_LISTS_NONE.
 *
 * All its waits for other programs that make or bring back a library end 15 seconds after it began. Only when this
 * program tried to make one itself, which takes as long as it takes, they may last 15 seconds from there. Within that
 * it tries for 2 seconds to be alone, not counting the time for which another one is. With a library, sharing it can
 * wait one second more and loading it as long as the Library says, a quarter of a second for one of its own.
 */
dsd_app_library_started dsd_app_library_start(const dsd_app_library_request* request);

/**
 * @brief dsd_app_library_start() for the terminal program, with its own folders (dsd_user_config_default_path(),
 * dsd_user_data_dir()).
 *
 * The first library is made of its imports and config.ini, and only where nothing says that the window was used here:
 * that one brings its lists along itself. On the library the records of imports whose files are gone are removed.
 * @param has_screen Whether somebody is there to see it; 0 only joins (dsd_app_library_request::only_joins).
 * @param makes_first Whether a first library may be made.
 */
dsd_app_library_started dsd_app_library_start_terminal(int has_screen, int makes_first);

/** @brief What the start decided, on any thread. */
dsd_app_lists dsd_app_library_source(void);

/**
 * @brief Whether the old lists may be changed now. To be asked right before each change, on any thread. It does not
 * wait.
 *
 * Yes before a start was decided, with the lock, without it where there can be none or none is needed, and where there
 * is no right to have it. A run that only joined, or did not get the lock for another reason, asks for it here: once
 * it has it and there still is no library, it keeps it and goes on. Else somebody can make a library of the old lists
 * as they are, and a change would stay behind.
 * @param why Receives why not: DSD_APP_LISTS_NO_ROOM ("free some space"), DSD_APP_LISTS_OTHERS_RUN for one who is
 *            making a library right now, DSD_APP_LISTS_THERE_NOW ("start again"). May be NULL.
 * @return 1 or 0. 0 on the library and on no lists, with DSD_APP_LISTS_THERE_NOW.
 */
int dsd_app_old_lists_may_change(dsd_app_lists_reason* why);

#ifdef __cplusplus
}

#include <dsd-neo/app_control/library.h>
#include <functional>
#include <string>

namespace dsd_library {

using Source = dsd_app_lists;

struct Obstacle {
    dsd_app_lists_reason reason = DSD_APP_LISTS_NO_REASON;
    std::string name;
};

/** Whose the two folders of a program are, the first that is not this user's. */
struct FolderOwner {
    enum class Is {
        /** Nobody has looked. */
        NotAsked,
        Ours,
        Others,
        /** It cannot be told now. So it is for a path that is not absolute, has ".." in it or leads over a link to
         * nothing. */
        Untold
    };

    Is is = Is::NotAsked;
    /** The one that is not ours, or of which it cannot be told. */
    std::string folder;
};

/** @brief Whose @p config_dir and @p data_dir ("" for none) are, by looks alone. Of one that is missing it is the
 * nearest folder above it that is there. */
FolderOwner find_owner(const std::string& config_dir, const std::string& data_dir);

/** dsd_app_library_request. What a step throws is an obstacle. */
struct StartRequest {
    std::string config_dir;
    std::string data_dir;
    /** It could not be looked up, which is not the same as none: nothing is made or shared then. */
    bool data_dir_untold = false;
    std::string program;
    bool only_joins = false;
    /** What find_owner() said, for a program that has made its folders since: one that it made is its own. The start goes
     * by it, and looks itself when nobody was asked. */
    FolderOwner owner;
    /** The caller says why there is no list; the log has it for who looks for an error (LOG_DEBUG()). */
    bool is_said = false;
    std::function<Obstacle()> may_make;
    std::function<Obstacle()> make;
};

/** dsd_app_library_started. */
struct Started {
    Source source = DSD_APP_LISTS_NONE;
    Obstacle obstacle;
    dsd_app_lists_made made = DSD_APP_LISTS_NOT_MADE;
    /** What Library::load() said; NotShared without a library. */
    Status loaded = Status::NotShared;
};

/** @brief dsd_app_library_start(). @p library, null for none, is loaded by the call that decides on the library, not by
 * one that only gets that answer again. */
Started start(const StartRequest& request, Library* library);

Source source();

/** @brief Whether this program has asked for the library at its start, whatever that came to. Without that it is as if it
 * knew nothing of libraries. */
bool has_asked();

/** @brief Why this run works on old lists, as its start decided it; no reason on the library, before a start, and for one
 * that only looked for a library and found none. */
Obstacle obstacle();

/** What probe() finds. */
enum class Present {
    Nothing,
    Library,
    /** One that the next start brings back (`library.sessions/before`). */
    Before,
    /** There was one (`library.made`). */
    Made,
    /** It cannot be told now. */
    Untold
};

/** @brief What is there of a library in @p config_dir, by looks alone: nothing is made, locked or changed. Only with
 * Nothing can a start make the first one. Untold as well for a path that is not absolute, has ".." in it or leads
 * over a link to nothing. Whose the folder is does not count here (is_other_users()). */
Present probe(const std::string& config_dir);

/** @brief Whether @p folder, or while it is missing the nearest one above it that is there, is another user's, or nobody
 * can tell: also for a path that is not absolute, has ".." in it or leads over a link to nothing. A start makes
 * nothing there: whoever makes folders before it asks first, for they would be its own then. */
bool is_other_users(const std::string& folder);

/** @brief Makes a library without records in @p config_dir, where none is: for a StartRequest::make. */
Obstacle make_empty(const std::string& config_dir);

} // namespace dsd_library
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_START_H_ */
