// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Which lists a run works on (library_start.h). Locks are asked for in one order: `library.takeover.lock`, then
   `library.lock`, then the mutex of managed_file.h. */

#include <dsd-neo/app_control/library_start.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/private_dir.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <type_traits>
#include <utility>

#include "library_files.h"
#include "library_start_steps.h"
#include "library_whole.h"

namespace dsd_library {

namespace {

constexpr std::uint64_t kMilliNs = 1000000;
/* For all waits for others that make a library or bring one back. */
constexpr std::uint64_t kWaitNs = 15000 * kMilliNs;
/* How long the lock is tried alone, again and again: who holds it shared for longer works on old lists. */
constexpr std::uint64_t kAloneTriesNs = 2000 * kMilliNs;
constexpr int kMostPauseMs = 40;

using Lock = std::unique_ptr<dsd_file_lock, decltype(&dsd_file_lock_release)>;

Lock
no_lock() {
    return Lock(nullptr, dsd_file_lock_release);
}

struct Decided {
    /* DSD_APP_LISTS_NONE until something else is decided. */
    Started what;
    /* What a program on old lists holds until it ends, when the system gives it back. */
    dsd_file_lock* held = nullptr;
    /* It did not get that lock, or never asked for it as it only joined, in the config folder @c dir. */
    bool lacks_lock = false;
    std::string dir;
};

/* For what was decided. The start is one thread's, and asks for it only once it is through. */
std::mutex g_mutex;
Decided g_decided;
std::atomic<int> g_source{DSD_APP_LISTS_OLD};
std::atomic<bool> g_has_asked{false};

/* What was decided goes in together with its lock. */
static_assert(std::is_nothrow_move_assignable<Started>::value, "nothing may fail between the two");

#ifdef DSD_NEO_TEST_HOOKS
void (*g_hook)(StartStep) = nullptr;
#endif

void
reached(StartStep step) {
#ifdef DSD_NEO_TEST_HOOKS
    if (g_hook != nullptr) {
        g_hook(step);
    }
#else
    (void)step;
#endif
}

enum class Found {
    /* There was none yet. */
    Nothing,
    /* `library.made` says that there was one. */
    Removed,
    Library,
    /* One that is to be brought back. */
    Before,
    /* Something of somebody else is where the programs keep theirs. */
    Foreign,
    Untold
};

/* What @p work says, and whatever it throws as an obstacle about @p name. */
template <typename Work>
Obstacle
obstacle_from(const Work& work, const std::string& name) {
    try {
        return work();
    } catch (const std::exception& error) {
        LOG_ERROR("Library: %s\n", error.what());
    } catch (...) {
        LOG_ERROR("Library: a step of the start failed\n");
    }
    return {DSD_APP_LISTS_NO_RIGHT, name};
}

using Whose = FolderOwner::Is;

/* Whose @p folder is, or where it is missing the nearest one above it that is there. */
Whose
whose(std::string folder) {
    if (!is_plain_path(folder) || is_out_of_reach(folder)) {
        return Whose::Untold;
    }
    for (;;) {
        const int own = dsd_path_is_own(folder.c_str());
        if (own >= 0) {
            return own > 0 ? Whose::Ours : Whose::Others;
        }
        const bool is_absent = errno == ENOENT || errno == ENOTDIR;
        if (!is_absent && is_root(folder)) {
            return Whose::Ours; /* the system can have an error for a share itself, and on Windows all is this user's */
        }
        const std::string above = without_end(folder.substr(0, folder.find_last_of(kSeparators) + 1).c_str());
        if (!is_absent || above.empty() || above == folder) {
            return Whose::Untold;
        }
        folder = above;
    }
}

/* Makes the config folder @p dir if it is missing. In the way for certain: it is missing and cannot be made. */
Trouble
ready_folder(const std::string& dir) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    const int there = dsd_path_type_nofollow(dir.c_str(), &type);
    if (there != 0) {
        return there < 0                    ? untold(errno, dir)
               : type == DSD_PATH_TYPE_FILE ? Trouble{obstacle_of(ENOTDIR, dir), false}
                                            : Trouble();
    }
    const int error = make_folders(dir);
    if (error != 0) {
        return error == ENOENT || error == ENOTDIR ? Trouble{obstacle_of(error, dir), false} : trouble_of(error, dir);
    }
    (void)dsd_managed_private_dir(dir.c_str());
    return Trouble();
}

/* One start. Each function that returns bool says whether it is decided; if not, it begins again. */
class Start {
  public:
    Start(const StartRequest& request, Library* library) : m_request(request), m_library(library) {
        m_request.config_dir = without_dots(request.config_dir);
        m_request.data_dir = without_dots(request.data_dir);
    }

    /* What is decided, with the lock to keep in @p kept. */
    Started
    run(Lock* kept) {
        m_until = dsd_realtime_mono_ns() + kWaitNs;
        bool decided = stays_out();
        if (!decided && !m_request.only_joins) {
            Trouble trouble = ready_folder(m_request.config_dir);
            decided = trouble && lacks_lock(std::move(trouble));
        }
        reached(StartStep::Folder);
        while (!decided) {
            const Found found = m_request.only_joins ? look_only() : look();
            reached(StartStep::Looked);
            decided = (found == Found::Library  ? use(no_lock())
                       : found == Found::Before ? recover()
                       : m_request.only_joins   ? join_nothing(found)
                                                : without())
                      || time_is_up();
        }
        *kept = std::move(m_kept);
        return std::move(m_out);
    }

    /* It is on old lists, without the lock that it needs to change them. */
    bool
    lacks_lock() const {
        return m_lacks_lock;
    }

  private:
    std::string
    at(const char* name) const {
        return beside(m_request.config_dir, name);
    }

    bool
    lacks_lock(Trouble why) {
        const bool decided = without_lock(std::move(why));
        m_lacks_lock = decided && m_out.source == DSD_APP_LISTS_OLD;
        return decided;
    }

    /* Where nothing may be made or shared. */
    bool
    stays_out() {
        const std::string& dir = m_request.config_dir;
        const std::string& data = m_request.data_dir;
        /* As if the program knew nothing of libraries. */
        if (!is_plain_path(dir) || m_request.data_dir_untold || (!data.empty() && !is_plain_path(data))) {
            return on_old_lists(obstacle_of(ENOENT, is_plain_path(dir) ? data : dir));
        }
        const FolderOwner owner = m_request.owner.is != Whose::NotAsked ? m_request.owner : find_owner(dir, data);
        if (owner.is == Whose::Others) {
            return on_old_lists({DSD_APP_LISTS_OTHER_OWNER, owner.folder});
        }
        return owner.is == Whose::Untold && stays_out_of({DSD_APP_LISTS_UNREADABLE, owner.folder});
    }

    /* Nobody can tell now whose a folder is. That says nothing of a library, so the old lists are for where none is or
       was for certain, and each change of them asks for the lock. */
    bool
    stays_out_of(Obstacle why) {
        if (probe(m_request.config_dir) != Present::Nothing) {
            return on_no_lists(std::move(why));
        }
        m_lacks_lock = true;
        return on_old_lists(std::move(why));
    }

    /* A run that only joins found no library, and nothing that becomes one again. If that is so no more, it begins
       again. It asks for no lock, which would be in the way of who makes one; each change of its lists does. */
    bool
    join_nothing(Found found) {
        if (found == Found::Untold) {
            return without_lock(m_trouble);
        }
        if (m_gave_up) {
            return without_lock({m_obstacle, false}); /* one is there, and could not be brought back */
        }
        const bool was_removed = found == Found::Removed;
        return probe(m_request.config_dir) == (was_removed ? Present::Made : Present::Nothing)
               && lacks_lock(was_removed ? Trouble{{DSD_APP_LISTS_GONE, at("library")}, true} : Trouble());
    }

    /* However things change between the turns, there is no other one after the end of all waiting. */
    bool
    time_is_up() {
        return dsd_realtime_mono_ns() >= m_until
               && without_lock(m_trouble.passes ? m_trouble : Trouble{{DSD_APP_LISTS_OTHERS_RUN, ""}, true});
    }

    /* The library first: with one there nothing else counts. What is in the way is in m_trouble until the next look. */
    Found
    look() {
        m_trouble = Trouble();
        const std::string library = at("library");
        const int there = dsd_path_exists_nofollow(library.c_str());
        if (there != 0) {
            return there > 0 ? Found::Library : in_the_way(untold(errno, library));
        }
        Trouble sessions = check_sessions(m_request.config_dir, false);
        if (sessions) {
            return in_the_way(std::move(sessions));
        }
        const std::string before = at("library.sessions/before");
        const int unfinished = m_before_stays ? 0 : dsd_path_exists_nofollow(before.c_str());
        if (unfinished != 0) {
            return unfinished > 0 ? Found::Before : in_the_way(untold(errno, before));
        }
        const std::string made = at("library.made");
        dsd_path_type type = DSD_PATH_TYPE_OTHER;
        const int noted = dsd_path_type_nofollow(made.c_str(), &type);
        if (noted < 0) {
            return in_the_way(untold(errno, made));
        }
        if (noted > 0 && type != DSD_PATH_TYPE_FILE) {
            LOG_ERROR("Library: %s is no file\n", made.c_str());
            return in_the_way({{DSD_APP_LISTS_NO_RIGHT, made}, false});
        }
        return noted > 0 ? Found::Removed : Found::Nothing;
    }

    /* The same for a run that makes none: nothing is another one after it. */
    Found
    look_only() {
        m_trouble = Trouble();
        switch (probe(m_request.config_dir)) {
            case Present::Library: return Found::Library;
            case Present::Before: return m_before_stays ? Found::Nothing : Found::Before;
            case Present::Made: return Found::Removed;
            case Present::Nothing: return Found::Nothing;
            case Present::Untold: break;
        }
        return in_the_way({{DSD_APP_LISTS_UNREADABLE, m_request.config_dir}, true});
    }

    Found
    in_the_way(Trouble trouble) {
        m_trouble = std::move(trouble);
        return m_trouble.passes ? Found::Untold : Found::Foreign;
    }

    dsd_file_lock_status
    take(bool shared, std::uint64_t deadline_ns, Lock* lock) {
        dsd_file_lock* taken = nullptr;
        const dsd_file_lock_status status =
            dsd_file_lock_take(at("library.takeover.lock").c_str(), shared ? 1 : 0, deadline_ns, &taken);
        const int error = errno;
        lock->reset(taken);
        m_had_lock = m_had_lock || status == DSD_FILE_LOCK_OK;
        errno = error;
        return status;
    }

    /* The lock was not to be had in time, or not at all. Where there can be none nobody else makes a library either.
       That is not certain after a look that failed, nor when this start had the lock before. */
    bool
    refused(dsd_file_lock_status status) {
        const int error = errno;
        if (status == DSD_FILE_LOCK_BUSY) {
            return without_lock({{DSD_APP_LISTS_OTHERS_RUN, ""}, true});
        }
        if (m_trouble.passes) {
            return without_lock(m_trouble);
        }
        if (m_had_lock) {
            return without_lock(untold(error, at("library.takeover.lock")));
        }
        const std::string& dir = m_request.config_dir;
        return status == DSD_FILE_LOCK_UNSUPPORTED ? without_lock({obstacle_of(error, dir), false})
                                                   : lacks_lock(trouble_of(error, dir));
    }

    bool
    ends(Source with, Obstacle why) {
        m_out.source = with;
        m_out.obstacle = std::move(why);
        m_out.made = DSD_APP_LISTS_NOT_MADE;
        m_out.loaded = Status::NotShared;
        return true;
    }

    bool
    on_old_lists(Obstacle why) {
        return ends(DSD_APP_LISTS_OLD, std::move(why));
    }

    bool
    on_no_lists(Obstacle why) {
        if (m_request.is_said) {
            LOG_DEBUG("Library: this run works on no lists (%s)\n", m_request.config_dir.c_str());
        } else {
            LOG_ERROR("Library: this run works on no lists: there is or was a library in %s, or that cannot be told "
                      "now\n",
                      m_request.config_dir.c_str());
        }
        if (why.reason == DSD_APP_LISTS_NO_REASON) {
            why.reason = DSD_APP_LISTS_THERE_NOW;
        }
        return ends(DSD_APP_LISTS_NONE, std::move(why));
    }

    /* Old lists, or none when it may be another answer the next time, and where a library was. With one that came since
       the last look it is not decided. */
    bool
    without_lock(Trouble why) {
        const Present now = why.passes ? Present::Untold : probe(m_request.config_dir);
        return now == Present::Nothing ? on_old_lists(std::move(why.what))
                                       : now != Present::Library && on_no_lists(std::move(why.what));
    }

    /* @p lock is held shared until the program ends, if that is on old lists. */
    bool
    old_lists(Obstacle why, Lock lock) {
        const bool decided = without_lock({std::move(why), false});
        if (decided && m_out.source == DSD_APP_LISTS_OLD) {
            m_kept = std::move(lock);
        }
        return decided;
    }

    /* Another program that is alone is waited for, and that time is none in which this one tried to be. */
    dsd_file_lock_status
    take_shared(Lock* lock) {
        const dsd_file_lock_status status = take(true, 0, lock);
        if (status != DSD_FILE_LOCK_BUSY) {
            return status;
        }
        m_tries_until = 0;
        return take(true, m_until, lock);
    }

    /* There is no library, so what comes of it is decided with the lock. */
    bool
    without() {
        Lock lock = no_lock();
        dsd_file_lock_status status = take_shared(&lock);
        if (status != DSD_FILE_LOCK_OK) {
            return refused(status);
        }
        reached(StartStep::Shared);
        const Found found = look();
        reached(StartStep::SharedLooked);
        if (found == Found::Library || found == Found::Before) {
            return false;
        }
        if (found == Found::Untold) {
            return without_lock(m_trouble);
        }
        if (found == Found::Foreign) {
            return old_lists(m_trouble.what, std::move(lock));
        }
        if (m_gave_up || (found == Found::Nothing && !may_make())) {
            return old_lists(m_obstacle, std::move(lock));
        }
        if (m_tries_until != 0 && dsd_realtime_mono_ns() >= m_tries_until) {
            return old_lists({DSD_APP_LISTS_OTHERS_RUN, ""}, std::move(lock));
        }
        lock.reset();
        reached(StartStep::LetGo);
        status = take(false, 0, &lock);
        if (status == DSD_FILE_LOCK_BUSY) {
            pause();
            return false;
        }
        if (status != DSD_FILE_LOCK_OK) {
            return refused(status);
        }
        reached(StartStep::Alone);
        return alone(std::move(lock));
    }

    /* Two that start at the same moment stand in each other's way, so each waits for a time of its own. */
    void
    pause() {
        if (m_tries_until == 0) {
            m_tries_until = std::min(dsd_realtime_mono_ns() + kAloneTriesNs, m_until);
        }
        std::random_device random;
        const int ms = std::uniform_int_distribution<int>(1, kMostPauseMs)(random);
        dsd_sleep_ns(static_cast<std::uint64_t>(ms) * kMilliNs);
    }

    /* Whether this program may make the first one. Asked once: what it looks at can be much. */
    bool
    may_make() {
        if (!m_asked) {
            m_asked = true;
            if (m_request.may_make) {
                m_obstacle = obstacle_from(m_request.may_make, m_request.config_dir);
                m_may = m_obstacle.reason == DSD_APP_LISTS_NO_REASON;
            }
        }
        return m_may;
    }

    /* Nobody works on old lists, and nobody makes a library but this program. */
    bool
    alone(Lock lock) {
        const Found found = look();
        reached(StartStep::AloneLooked);
        switch (found) {
            case Found::Library: return use(std::move(lock));
            case Found::Before: return bring_it_back(std::move(lock));
            case Found::Untold: return without_lock(m_trouble);
            case Found::Foreign: return false;
            case Found::Nothing: return may_make() && make(true, std::move(lock));
            case Found::Removed: break;
        }
        return make(false, std::move(lock));
    }

    /* Makes the first library, or an empty one where one was. */
    bool
    make(bool first, Lock lock) {
        Trouble trouble = check_sessions(m_request.config_dir, true);
        if (trouble.passes) {
            return without_lock(std::move(trouble));
        }
        if (!trouble) {
            trouble.what = obstacle_from(
                [&]() {
                    return !first           ? make_anew(m_request.config_dir)
                           : m_request.make ? m_request.make()
                                            : make_empty(m_request.config_dir);
                },
                m_request.config_dir);
        }
        reached(StartStep::Made);
        if (!trouble) {
            m_out.made = first ? DSD_APP_LISTS_MADE : DSD_APP_LISTS_EMPTIED;
            trouble = check_mark(at("library"));
        }
        if (trouble) {
            give_up(std::move(trouble.what));
            m_until = dsd_realtime_mono_ns() + kWaitNs; /* that can have taken long */
            return false;
        }
        return use(std::move(lock));
    }

    /* None is made in this run. */
    void
    give_up(Obstacle why) {
        m_gave_up = true;
        m_obstacle = std::move(why);
    }

    /* A replacement was not finished. */
    bool
    recover() {
        Lock lock = no_lock();
        const dsd_file_lock_status status = take(false, m_until, &lock);
        if (status == DSD_FILE_LOCK_BUSY && take(true, 0, &lock) == DSD_FILE_LOCK_OK) {
            return join_old_lists(std::move(lock));
        }
        if (status != DSD_FILE_LOCK_OK) {
            return refused(status);
        }
        reached(StartStep::Alone);
        const Found found = look();
        reached(StartStep::AloneLooked);
        return found == Found::Untold ? without_lock(m_trouble)
                                      : found == Found::Before && bring_it_back(std::move(lock));
    }

    /* Those who kept this program from being alone have the lock shared as well, so they work on old lists. */
    bool
    join_old_lists(Lock lock) {
        const Found found = look();
        return found == Found::Library  ? use(no_lock())
               : found == Found::Untold ? without_lock(m_trouble)
                                        : old_lists({DSD_APP_LISTS_OTHERS_RUN, ""}, std::move(lock));
    }

    bool
    bring_it_back(Lock lock) {
        Trouble trouble = bring_back(m_request.config_dir, m_until);
        reached(StartStep::BroughtBack);
        if (!trouble) {
            return use(std::move(lock));
        }
        if (trouble.passes) {
            return without_lock(std::move(trouble));
        }
        m_before_stays = true;
        give_up(std::move(trouble.what));
        return false;
    }

    /* The library is there. @p lock is held alone, or is none. */
    bool
    use(Lock lock) {
        const std::string& dir = m_request.config_dir;
        (void)dsd_managed_share(dir.c_str(), m_request.program.c_str());
        reached(StartStep::Shares);
        if (!check_mark(at("library"))) {
            note();
        }
        reached(StartStep::Noted);
        m_out.loaded = m_library != nullptr ? m_library->load() : Library().load();
        if (m_out.loaded == Status::Busy) {
            LOG_WARN("WARNING: Library: it was not read yet: another program holds the lock\n");
        }
        reached(StartStep::Loaded);
        if (m_out.loaded == Status::Absent) {
            return false; /* it went after the look */
        }
        if (lock || take(false, 0, &lock) == DSD_FILE_LOCK_OK) {
            remove_replaced(dir);
        }
        lock.reset();
        if (m_out.loaded == Status::Ok && !m_request.data_dir.empty()) {
            (void)pair_folder(m_request.data_dir, dir, WasLoaded::Yes);
        }
        m_out.source = DSD_APP_LISTS_LIBRARY;
        return true;
    }

    /* Leaves word that there was a library here. */
    void
    note() const {
        const std::string path = at("library.made");
        std::FILE* const fp = dsd_fopen_private(path.c_str(), "wbx");
        const int error = errno;
        if (fp != nullptr) {
            (void)std::fclose(fp);
            dsd_fsync_parent_dir(path.c_str());
        } else if (error != EEXIST) {
            LOG_WARN("WARNING: Library: %s cannot be made: %s\n", path.c_str(), std::strerror(error));
        }
    }

    StartRequest m_request;
    Library* m_library;
    Started m_out;
    /* The lock to keep. */
    Lock m_kept = no_lock();
    /* When waiting for others ends. */
    std::uint64_t m_until = 0;
    std::uint64_t m_tries_until = 0;
    bool m_asked = false;
    bool m_may = false;
    bool m_gave_up = false;
    bool m_lacks_lock = false;
    /* The lock was taken once, so it can be. */
    bool m_had_lock = false;
    /* Why no library is made. */
    Obstacle m_obstacle;
    /* What look() met. */
    Trouble m_trouble;
    /* `library.sessions/before` cannot be brought back in this run. */
    bool m_before_stays = false;
};

/* dsd_app_imports_guard_fn: an import is one of the old lists. */
const char*
imports_guard() {
    dsd_app_lists_reason why = DSD_APP_LISTS_NO_REASON;
    if (g_source.load() == DSD_APP_LISTS_LIBRARY || dsd_app_old_lists_may_change(&why) != 0) {
        return nullptr;
    }
    if (g_source.load() == DSD_APP_LISTS_NONE) {
        return "saved lists are unavailable";
    }
    return why == DSD_APP_LISTS_NO_ROOM      ? "free some space and try again"
           : why == DSD_APP_LISTS_OTHERS_RUN ? "another DSD-neo is at your lists; try again"
                                             : "start DSD-neo again, your lists may be shared";
}

/* The answer when it was not found out: what was decided before, if anything was. */
Source
undecided() {
    dsd_app_imports_set_guard(imports_guard); /* also for a start that did not come as far as decide() */
    if (g_decided.what.source == DSD_APP_LISTS_NONE) {
        g_source.store(DSD_APP_LISTS_NONE);
    }
    return static_cast<Source>(g_source.load());
}

/* start(), which may throw before anything is decided, and not after. */
Started
decide(const StartRequest& request, Library* library) {
    if (g_decided.what.source != DSD_APP_LISTS_NONE) {
        return g_decided.what;
    }
    dsd_app_imports_set_guard(imports_guard); /* whatever comes of it */
    Lock lock = no_lock();
    Start this_one(request, library);
    Started out = this_one.run(&lock);
    Started keep = out;
    std::string dir = without_dots(request.config_dir);
    const std::lock_guard<std::mutex> guard(g_mutex);
    g_decided.what = std::move(keep);
    g_decided.held = lock.release();
    g_decided.lacks_lock = this_one.lacks_lock();
    g_decided.dir = std::move(dir);
    g_source.store(out.source);
    return out;
}

/* Asks for the lock again that this run on old lists did not get, and keeps it. @return Why nothing may be changed. */
dsd_app_lists_reason
get_the_lock(Decided* decided) {
    const Whose owner = whose(decided->dir);
    if (owner != Whose::Ours) {
        return owner == Whose::Others ? DSD_APP_LISTS_NO_REASON : DSD_APP_LISTS_THERE_NOW;
    }
    const std::string path = beside(decided->dir, "library.takeover.lock");
    Lock lock = no_lock();
    dsd_file_lock_status status = DSD_FILE_LOCK_FAILED;
    Trouble trouble = ready_folder(decided->dir);
    if (!trouble) {
        dsd_file_lock* taken = nullptr;
        status = dsd_file_lock_take(path.c_str(), 1, 0, &taken);
        const int error = errno;
        lock.reset(taken);
        trouble = status == DSD_FILE_LOCK_FAILED ? trouble_of(error, path) : Trouble();
    }
    if (status == DSD_FILE_LOCK_BUSY) {
        return DSD_APP_LISTS_OTHERS_RUN;
    }
    if (probe(decided->dir) != Present::Nothing) {
        return DSD_APP_LISTS_THERE_NOW;
    }
    if (status == DSD_FILE_LOCK_OK) {
        decided->held = lock.release();
        decided->lacks_lock = false;
        return DSD_APP_LISTS_NO_REASON;
    }
    if (status == DSD_FILE_LOCK_UNSUPPORTED) {
        return DSD_APP_LISTS_NO_REASON;
    }
    return trouble.passes                                  ? DSD_APP_LISTS_THERE_NOW
           : trouble.what.reason == DSD_APP_LISTS_NO_RIGHT ? DSD_APP_LISTS_NO_REASON
                                                           : trouble.what.reason;
}

void
copy_obstacle(const Obstacle& from, dsd_app_lists_obstacle* to) {
    to->reason = from.reason;
    const std::size_t len = dsd_utf8_whole_prefix_len(from.name.c_str(), from.name.size(), sizeof to->name - 1);
    (void)DSD_SNPRINTF(to->name, sizeof to->name, "%.*s", static_cast<int>(len), from.name.c_str());
}

/* The step @p step of a caller in C. */
std::function<Obstacle()>
step_of(dsd_app_lists_step step, void* user) {
    if (step == nullptr) {
        return nullptr;
    }
    return [step, user]() {
        dsd_app_lists_obstacle obstacle = {};
        step(user, &obstacle);
        return Obstacle{obstacle.reason, obstacle.name};
    };
}

} // namespace

#ifdef DSD_NEO_TEST_HOOKS
void
start_hook_for_test(void (*hook)(StartStep step)) {
    g_hook = hook;
}

void
start_forget_for_test() {
    dsd_file_lock_release(g_decided.held);
    g_decided = Decided();
    g_source.store(DSD_APP_LISTS_OLD);
    g_has_asked.store(false);
}
#endif

Started
start(const StartRequest& request, Library* library) {
    Started out;
    g_has_asked.store(true);
    const Obstacle thrown = obstacle_from(
        [&]() {
            out = decide(request, library);
            return Obstacle();
        },
        std::string());
    if (thrown.reason != DSD_APP_LISTS_NO_REASON) {
        out = Started();
        out.source = undecided();
        out.obstacle.reason = thrown.reason;
    }
    reached(StartStep::Decided);
    return out;
}

Source
source() {
    return static_cast<Source>(g_source.load());
}

bool
has_asked() {
    return g_has_asked.load();
}

Obstacle
obstacle() {
    const std::lock_guard<std::mutex> guard(g_mutex);
    return g_decided.what.source == DSD_APP_LISTS_OLD ? g_decided.what.obstacle : Obstacle();
}

bool
is_other_users(const std::string& folder) {
    return whose(folder) != Whose::Ours;
}

FolderOwner
find_owner(const std::string& config_dir, const std::string& data_dir) {
    FolderOwner out;
    for (const std::string& folder : {config_dir, data_dir}) {
        if (out.is != Whose::NotAsked && (out.is != Whose::Ours || folder.empty())) {
            break;
        }
        out.folder = without_dots(folder);
        out.is = whose(out.folder);
    }
    if (out.is == Whose::Ours) {
        out.folder.clear();
    }
    return out;
}

Present
probe(const std::string& config_dir) {
    if (!is_plain_path(config_dir) || is_out_of_reach(config_dir)) {
        return Present::Untold;
    }
    /* As look() has it: what is somebody else's under these names says nothing of a library. */
    const int library = dsd_path_exists_nofollow(beside(config_dir, "library").c_str());
    if (library != 0) {
        return library > 0 ? Present::Library : Present::Untold;
    }
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    const int sessions = dsd_path_type_nofollow(beside(config_dir, "library.sessions").c_str(), &type);
    const int before = sessions > 0 && type == DSD_PATH_TYPE_DIR
                           ? dsd_path_exists_nofollow(beside(config_dir, "library.sessions/before").c_str())
                           : sessions;
    if (before < 0 || (before > 0 && type == DSD_PATH_TYPE_DIR)) {
        return before > 0 ? Present::Before : Present::Untold;
    }
    const int made = dsd_path_type_nofollow(beside(config_dir, "library.made").c_str(), &type);
    return made < 0 ? Present::Untold : made > 0 && type == DSD_PATH_TYPE_FILE ? Present::Made : Present::Nothing;
}

} // namespace dsd_library

dsd_app_library_started
dsd_library::start_in_c(const std::function<StartRequest()>& request, const std::function<void()>& with_library) {
    dsd_app_library_started out = {};
    const Obstacle thrown = obstacle_from(
        [&]() {
            const Started started = start(request(), nullptr);
            out.lists = started.source;
            out.made = started.made;
            out.readable = started.loaded == Status::Ok ? 1 : 0;
            copy_obstacle(started.obstacle, &out.obstacle);
            return Obstacle();
        },
        std::string());
    if (thrown.reason != DSD_APP_LISTS_NO_REASON) {
        out.lists = undecided();
        out.obstacle.reason = thrown.reason;
    }
    if (out.lists == DSD_APP_LISTS_LIBRARY && with_library) {
        (void)obstacle_from(/* which changes nothing of what was decided */
                            [&with_library]() {
                                with_library();
                                return Obstacle();
                            },
                            std::string());
    }
    return out;
}

dsd_app_library_started
dsd_app_library_start(const dsd_app_library_request* request) {
    return dsd_library::start_in_c([request]() {
        dsd_library::StartRequest asked;
        asked.config_dir = request->config_dir != nullptr ? request->config_dir : "";
        asked.data_dir = request->data_dir != nullptr ? request->data_dir : "";
        asked.data_dir_untold = request->data_dir != nullptr && request->data_dir[0] == '\0';
        asked.program = request->program != nullptr ? request->program : "";
        asked.only_joins = request->only_joins != 0;
        asked.may_make = dsd_library::step_of(request->may_make, request->user);
        asked.make = dsd_library::step_of(request->make, request->user);
        return asked;
    });
}

dsd_app_lists
dsd_app_library_source(void) {
    return dsd_library::source();
}

int
dsd_app_old_lists_may_change(dsd_app_lists_reason* why) {
    dsd_app_lists_reason reason = DSD_APP_LISTS_THERE_NOW;
    if (dsd_library::source() == DSD_APP_LISTS_OLD) {
        (void)dsd_library::obstacle_from(
            [&reason]() {
                const std::lock_guard<std::mutex> guard(dsd_library::g_mutex);
                reason = dsd_library::g_decided.lacks_lock ? dsd_library::get_the_lock(&dsd_library::g_decided)
                                                           : DSD_APP_LISTS_NO_REASON;
                return dsd_library::Obstacle();
            },
            std::string());
    }
    if (why != nullptr) {
        *why = reason;
    }
    return reason == DSD_APP_LISTS_NO_REASON ? 1 : 0;
}
