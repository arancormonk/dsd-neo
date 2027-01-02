// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_whole.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <iterator>
#include <new>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "library_commit.h"
#include "library_files.h"
#include "library_losses.h"

#ifdef _WIN32
#include <dsd-neo/runtime/path_policy.h>
#endif

namespace dsd_library {

namespace {

constexpr std::uint64_t kSecondNs = 1000000000;
constexpr std::uint64_t kPauseNs = 10000000;

constexpr const char* kNew = "library.sessions/new";
constexpr const char* kBefore = "library.sessions/before";

/* Whether the folder is at @p to and gone from @p from, by a clear answer to both. */
bool
has_moved(const std::string& from, const std::string& to) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    return dsd_path_type_nofollow(to.c_str(), &type) == 1 && type == DSD_PATH_TYPE_DIR
           && dsd_path_exists_nofollow(from.c_str()) == 0;
}

/* Renames the folder @p from to @p to, where nothing may be. Windows refuses that while somebody has a file in it open,
   so it is tried again for a second. What counts is where the folder is then: a network folder can report a move that
   happened as failed. 0, or the errno. */
int
move_folder(const std::string& from, const std::string& to) {
    const std::uint64_t until = dsd_realtime_mono_ns() + kSecondNs;
    for (;;) {
        const auto move = [&]() { return dsd_move_to_free(from.c_str(), to.c_str(), DSD_PATH_TYPE_DIR) == 0; };
        const int error = do_step(FileStep::Replace, to, move) ? EIO : errno;
        if (has_moved(from, to)) {
            dsd_fsync_parent_dir(from.c_str());
            dsd_fsync_parent_dir(to.c_str());
            return 0;
        }
        if (!passes(error) || dsd_realtime_mono_ns() >= until) {
            return error;
        }
        dsd_sleep_ns(kPauseNs);
    }
}

Json
new_mark() {
    static const char kDigits[] = "0123456789abcdef";
    std::random_device random;
    std::uniform_int_distribution<int> digit(0, 15);
    Json out(kMarkDigits);
    std::generate(out.begin(), out.end(), [&]() { return kDigits[digit(random)]; });
    return out;
}

Obstacle
write_file(const std::string& path, const Json& text) {
    StagedFile file(path, text);
    const bool there = file.written() && file.replace(dsd_realtime_mono_ns() + kSecondNs) == StagedFile::Arrival::Yes;
    return there ? Obstacle() : obstacle_of(file.cause(), path);
}

/* @p stores, and the others with nothing in them. */
std::vector<Change::Write>
with_all_stores(std::vector<Change::Write> stores) {
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles, Store::Settings}) {
        if (std::none_of(stores.begin(), stores.end(),
                         [store](const Change::Write& write) { return write.store == store; })) {
            stores.push_back({store, std::vector<Row>(store == Store::Settings ? 1 : 0)});
        }
    }
    return stores;
}

/* The stores first, then @p note, if there is one, and the mark, without which nobody takes the folder for a library,
   last. */
Obstacle
write_all(const std::string& dir, const std::vector<Change::Write>& stores, const Json& note, const Json& mark) {
    for (const Change::Write& write : stores) {
        const Json text = join_rows(write.store, write.rows);
        if (split_rows(write.store, text.data(), text.size(), "").state == StoredRows::State::CannotRead) {
            return {DSD_APP_LISTS_TOO_LARGE, name_of(write.store)};
        }
        Obstacle failed = write_file(dir + "/" + name_of(write.store), text);
        if (failed.reason != DSD_APP_LISTS_NO_REASON) {
            return failed;
        }
    }
    Obstacle failed = note.empty() ? Obstacle() : write_file(dir + "/" + kLossNoteName, note);
    return failed.reason != DSD_APP_LISTS_NO_REASON ? failed : write_file(dir + "/mark", mark);
}

std::string
note_id(const Json& note) {
    FileText text;
    text.state = note.empty() ? FileText::State::Missing : FileText::State::Read;
    text.text = note;
    return loss_note(text).id;
}

/* Reads what was written in @p dir. */
Obstacle
read_back(const std::string& dir, const std::vector<Change::Write>& stores, const Json& note, const Json& mark) {
    const Loaded now = read_folder(dir);
    if (now.status != Status::Ok || now.mark != std::string(mark.begin(), mark.end()) || now.note.id != note_id(note)) {
        return {DSD_APP_LISTS_UNREADABLE, dir};
    }
    const auto other = std::find_if_not(stores.begin(), stores.end(), [&now](const Change::Write& write) {
        const LoadedStore& read = now.at(write.store);
        return read.file == FileText::State::Read && same_ids(read.stored, write.rows);
    });
    return other == stores.end() ? Obstacle() : Obstacle{DSD_APP_LISTS_UNREADABLE, dir + "/" + name_of(other->store)};
}

bool
is_full(int error) {
#ifdef EDQUOT
    if (error == EDQUOT) {
        return true;
    }
#endif
    return error == ENOSPC;
}

/* A folder that is being made, or is about to be, which goes with this object unless it is kept. */
class Unfinished {
  public:
    explicit Unfinished(std::string dir) : m_dir(std::move(dir)) {}

    ~Unfinished() {
        if (!m_kept && dsd_remove_tree(m_dir.c_str()) != 0 && errno != ENOENT) {
            LOG_WARN("WARNING: Library: %s was not finished and could not be removed: %s\n", m_dir.c_str(),
                     std::strerror(errno));
        }
    }

    Unfinished(const Unfinished&) = delete;
    Unfinished& operator=(const Unfinished&) = delete;

    void
    keep() {
        m_kept = true;
    }

  private:
    std::string m_dir;
    bool m_kept = false;
};

/* Whether @p name is "old-" and digits. */
bool
is_replaced(const char* name) {
    return std::strncmp(name, "old-", 4) == 0 && name[4] != '\0'
           && std::strspn(name + 4, "0123456789") == std::strlen(name + 4);
}

std::string
replaced_name(const std::string& config_dir, int n) {
    return beside(config_dir, "library.sessions/old-") + std::to_string(n);
}

std::vector<std::string>
replaced_in(const std::string& sessions) {
    std::vector<std::string> out;
    const auto keep = [](const char* name, void* user) {
        try {
            if (is_replaced(name)) {
                static_cast<std::vector<std::string>*>(user)->emplace_back(name);
            }
        } catch (const std::bad_alloc&) {
            return 1; /* nothing may be thrown through the C function that lists: the rest is for the next time */
        }
        return 0;
    };
    (void)dsd_dir_list_folders(sessions.c_str(), keep, &out);
    return out;
}

/* Gives `before`, if it is there, the first free name of those. False when it is still there. */
bool
put_away_before(const std::string& config_dir) {
    constexpr int kMostNames = 99;
    const std::string before = beside(config_dir, kBefore);
    if (dsd_path_exists_nofollow(before.c_str()) == 0) {
        return true;
    }
    int n = 1;
    while (n < kMostNames && dsd_path_exists_nofollow(replaced_name(config_dir, n).c_str()) != 0) {
        ++n;
    }
    const int error = move_folder(before, replaced_name(config_dir, n));
    if (error != 0) {
        LOG_WARN("WARNING: Library: %s could not be put away: %s\n", before.c_str(), std::strerror(error));
    }
    return error == 0;
}

/* `before` beside a library that can be read whole is what a finished replacement left, and is put away. Beside any
   other library it stays, and may be all there is. */
void
retire_before(const std::string& config_dir) {
    if (dsd_path_exists_nofollow(beside(config_dir, kBefore).c_str()) != 1) {
        return;
    }
    const Loaded now = read_folder(beside(config_dir, "library"));
    if (now.status == Status::Ok && std::all_of(now.stores.begin(), now.stores.end(), [](const LoadedStore& store) {
            return store.stored.state == StoredRows::State::Whole;
        })) {
        (void)put_away_before(config_dir);
    }
}

} // namespace

std::string
beside(const std::string& config_dir, const char* name) {
    return config_dir + "/" + name;
}

std::vector<std::string>
kept_copies(const std::string& dir, const char* name) {
    constexpr int kMost = 99;
    std::vector<std::string> out;
    for (int n = 1; n <= kMost; ++n) {
        std::string copy = std::string(name) + ".unreadable-" + std::to_string(n);
        if (dsd_path_exists_nofollow(beside(dir, copy.c_str()).c_str()) != 0) {
            out.push_back(std::move(copy));
        }
    }
    return out;
}

bool
has_old_lists(const std::string& data_dir) {
    return std::any_of(std::begin(kWindowStores), std::end(kWindowStores), [&data_dir](const char* name) {
        return dsd_path_exists_nofollow(beside(data_dir, name).c_str()) != 0 || !kept_copies(data_dir, name).empty();
    });
}

std::string
without_dots(const std::string& path) {
    std::string out;
    for (std::size_t from = 0; from < path.size();) {
        const std::size_t end = std::min(path.find_first_of(kSeparators, from), path.size());
        if (path.compare(from, end - from, ".") != 0) {
            out.append(path, from, end - from + 1);
        }
        from = end + 1;
    }
    return out;
}

namespace {

/* Where the path after the root of @p path begins: that of the system, or on Windows of a drive or a share. npos for a
   path without one. */
std::size_t
after_root(const std::string& path) {
#ifdef _WIN32
    if (path.find_first_of(kSeparators) != 0) {
        return dsd_path_is_absolute(path.c_str()) != 0 ? 3 : std::string::npos;
    }
    const std::size_t server = path.find_first_not_of(kSeparators);
    const std::size_t server_end = path.find_first_of(kSeparators, server);
    const std::size_t share = path.find_first_not_of(kSeparators, server_end);
    if (server != 2 || share == std::string::npos) {
        return std::string::npos; /* relative to the drive, or no share is named */
    }
    return std::min(path.find_first_of(kSeparators, share), path.size());
#else
    return path.compare(0, 1, "/") == 0 ? 1 : std::string::npos;
#endif
}

} // namespace

bool
is_root(const std::string& path) {
    const std::size_t after = after_root(path + "/"); /* a drive is named without one too */
    return after != std::string::npos && path.find_first_not_of(kSeparators, after) == std::string::npos;
}

bool
is_plain_path(const std::string& path) {
    for (std::size_t from = 0; from < path.size();) {
        const std::size_t end = std::min(path.find_first_of(kSeparators, from), path.size());
        if (path.compare(from, end - from, "..") == 0) {
            return false;
        }
        from = end + 1;
    }
    return after_root(path) != std::string::npos;
}

bool
is_out_of_reach(std::string path) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    int there = dsd_path_type_nofollow(path.c_str(), &type);
    while (there == 0) {
        const std::size_t end = path.find_last_of(kSeparators);
        if (end == std::string::npos || end == 0) {
            return false;
        }
        path.resize(end);
        if (is_root(path)) {
            return false; /* the system can have an error for a share itself; what is in it was asked for */
        }
        there = dsd_path_type_nofollow(path.c_str(), &type);
    }
    dsd_file_object_t target;
    return there < 0 || (type == DSD_PATH_TYPE_LINK && dsd_path_object(path.c_str(), &target) != 0);
}

Obstacle
obstacle_of(int error, const std::string& name) {
    LOG_ERROR("Library: %s: %s\n", name.c_str(), std::strerror(error));
    return is_full(error) ? Obstacle{DSD_APP_LISTS_NO_ROOM, ""} : Obstacle{DSD_APP_LISTS_NO_RIGHT, name};
}

Trouble
untold(int error, const std::string& name) {
    LOG_ERROR("Library: %s: %s\n", name.c_str(), std::strerror(error));
    return {{DSD_APP_LISTS_UNREADABLE, name}, true};
}

Trouble
trouble_of(int error, const std::string& name) {
    const bool certain = is_full(error) || error == EACCES || error == EPERM || error == EROFS;
    return certain ? Trouble{obstacle_of(error, name), false} : untold(error, name);
}

Trouble
check_sessions(const std::string& config_dir, bool make) {
    const std::string dir = beside(config_dir, "library.sessions");
    if ((make ? dsd_managed_private_dir(dir.c_str()) : dsd_managed_private_dir_there(dir.c_str())) == 0) {
        return Trouble();
    }
    const int error = errno;
    if (error == ENOENT && !make) {
        return Trouble();
    }
    /* A link, or a file. */
    return error == ELOOP || error == ENOTDIR ? Trouble{obstacle_of(error, dir), false} : trouble_of(error, dir);
}

Trouble
check_mark(const std::string& dir) {
    const FileText mark = read_file(beside(dir, "mark"));
    if (mark.state == FileText::State::Read && is_mark(mark.text)) {
        return Trouble();
    }
    LOG_ERROR("Library: %s has no mark that can be read\n", dir.c_str());
    return {{DSD_APP_LISTS_UNREADABLE, dir}, mark.state == FileText::State::Unreadable};
}

Obstacle
build_new(const std::string& config_dir, const std::vector<Change::Write>& stores,
          const std::vector<Damage::One>& lost) {
    const std::vector<Change::Write> all = with_all_stores(stores);
    Trouble sessions = check_sessions(config_dir, true); /* or what is removed here can be somebody else's */
    if (sessions) {
        return std::move(sessions.what);
    }
    const std::string dir = beside(config_dir, kNew);
    Unfinished made(dir);
    if ((dsd_path_exists_nofollow(dir.c_str()) != 0 && dsd_remove_tree(dir.c_str()) != 0)
        || dsd_managed_private_dir(dir.c_str()) != 0) {
        return obstacle_of(errno, dir);
    }
    const Json mark = new_mark();
    const Json note = lost.empty() ? Json() : loss_text(lost);
    Obstacle failed = write_all(dir, all, note, mark);
    if (failed.reason == DSD_APP_LISTS_NO_REASON) {
        failed = dsd_sync_tree(dir.c_str()) == 0 ? read_back(dir, all, note, mark) : obstacle_of(errno, dir);
    }
    if (failed.reason == DSD_APP_LISTS_NO_REASON) {
        made.keep();
    }
    return failed;
}

Obstacle
put_new(const std::string& config_dir) {
    const std::string dir = beside(config_dir, kNew);
    const int error = move_folder(dir, beside(config_dir, "library"));
    return error == 0 ? Obstacle() : obstacle_of(error, dir);
}

Obstacle
make_whole(const std::string& config_dir, const std::vector<Change::Write>& stores,
           const std::vector<Damage::One>& lost, const MakerLook& last_look) {
    std::string dir = beside(config_dir, kNew);
    Obstacle failed = build_new(config_dir, stores, lost);
    if (failed.reason != DSD_APP_LISTS_NO_REASON) {
        return failed;
    }
    Unfinished made(std::move(dir)); /* before anything that can throw */
    if (last_look) {
        const std::string name = beside(beside(config_dir, kNew), "mark");
        const FileText mark = read_file(name);
        failed = mark.state == FileText::State::Read ? last_look(mark.text) : Obstacle{DSD_APP_LISTS_UNREADABLE, name};
    }
    if (failed.reason == DSD_APP_LISTS_NO_REASON) {
        failed = put_new(config_dir);
    }
    if (failed.reason == DSD_APP_LISTS_NO_REASON) {
        made.keep(); /* it has another name by now */
    }
    return failed;
}

Obstacle
make_empty(const std::string& config_dir) {
    return make_whole(config_dir, {}, {}, nullptr);
}

Obstacle
make_anew(const std::string& config_dir) {
    std::vector<Damage::One> lost;
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles, Store::Settings}) {
        add_loss(store, Damage::Why::BeganEmpty, std::string(), &lost);
    }
    return make_whole(config_dir, {}, lost, nullptr);
}

ProgramsLock
no_programs_lock() {
    return ProgramsLock(nullptr, dsd_file_lock_release);
}

Trouble
lock_programs(const std::string& config_dir, std::uint64_t until_ns, ProgramsLock* lock) {
    /* Not by dsd_managed_lock(): that is for a program that shares, and this one does once the library is there. */
    const std::string path = beside(config_dir, "library.lock");
    (void)do_step(FileStep::Lock, path, []() { return true; });
    dsd_file_lock* taken = nullptr;
    const dsd_file_lock_status status = dsd_file_lock_take(path.c_str(), 0, until_ns, &taken);
    const int refused = errno;
    lock->reset(taken);
    if (status == DSD_FILE_LOCK_BUSY) {
        return {{DSD_APP_LISTS_OTHERS_RUN, ""}, true};
    }
    if (status != DSD_FILE_LOCK_OK) {
        return status == DSD_FILE_LOCK_UNSUPPORTED ? Trouble{obstacle_of(refused, path), false}
                                                   : trouble_of(refused, path);
    }
    (void)do_step(FileStep::Locked, path, []() { return true; });
    return Trouble();
}

Trouble
bring_back(const std::string& config_dir, std::uint64_t until_ns) {
    ProgramsLock lock = no_programs_lock();
    Trouble locked = lock_programs(config_dir, until_ns, &lock);
    if (locked) {
        return locked;
    }
    const std::string library = beside(config_dir, "library");
    const int there = dsd_path_exists_nofollow(library.c_str());
    if (there != 0) {
        return there > 0 ? Trouble() : untold(errno, library);
    }
    const std::string before = beside(config_dir, kBefore);
    Trouble trouble = check_mark(before);
    if (trouble) {
        return trouble;
    }
    const int error = move_folder(before, library);
    if (error != 0) {
        return {obstacle_of(error, before), false};
    }
    LOG_WARN("WARNING: Library: a replacement was not finished, so the library before it is back\n");
    return check_mark(library);
}

Swapped
swap_new(const std::string& config_dir) {
    const std::string library = beside(config_dir, "library");
    const std::string before = beside(config_dir, kBefore);
    const std::string mark = library + "/mark"; /* made now: later there can be too little memory for it */
    const std::string made = beside(config_dir, kNew);
    const FileText wanted = read_file(made + "/mark");
    if (wanted.state != FileText::State::Read || !put_away_before(config_dir)) {
        return Swapped::Old;
    }
    int error = move_folder(library, before);
    error = error == 0 ? move_folder(made, library) : error;
    if (error != 0) {
        LOG_ERROR("Library: the new library cannot take the place of the old one: %s\n", std::strerror(error));
        if (dsd_path_exists_nofollow(library.c_str()) == 0) {
            (void)move_folder(before, library);
        }
    }
    const FileText now = read_file(mark); /* Unreadable also with too little memory: the answer is Untold then */
    return now.state != FileText::State::Read ? Swapped::Untold : now.text == wanted.text ? Swapped::New : Swapped::Old;
}

void
remove_replaced(const std::string& config_dir) {
    if (check_sessions(config_dir, false)) {
        return;
    }
    const std::string sessions = beside(config_dir, "library.sessions");
    retire_before(config_dir);
    for (const std::string& name : replaced_in(sessions)) {
        const std::string dir = beside(sessions, name.c_str());
        if (dsd_remove_tree(dir.c_str()) != 0) {
            LOG_WARN("WARNING: Library: %s, a library that was replaced, could not be removed: %s\n", dir.c_str(),
                     std::strerror(errno));
        }
    }
}

} // namespace dsd_library
