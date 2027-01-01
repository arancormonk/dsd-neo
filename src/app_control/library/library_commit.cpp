// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_commit.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "library_files.h"
#include "library_merge.h"

namespace dsd_library {

namespace {

/* In the order of Store, and read in it. */
constexpr const char* kFiles[] = {"saved_systems.json", "scan_lists.json", "decryption_profiles.json", "settings.json"};
constexpr Store kStores[] = {Store::Systems, Store::ScanLists, Store::Profiles, Store::Settings};

std::string
path_in(const std::string& dir, const char* name) {
    return dir + "/" + name;
}

std::string
path_of(const std::string& dir, Store store) {
    return path_in(dir, kFiles[static_cast<std::size_t>(store)]);
}

std::string
library_dir() {
    const std::string config = dsd_managed_config_dir();
    return config.empty() ? config : config + "/library";
}

/* The lock between the programs, given back at the end at the latest. */
class ProgramLock {
  public:
    ProgramLock() = default;

    ~ProgramLock() { release(); }

    ProgramLock(const ProgramLock&) = delete;
    ProgramLock& operator=(const ProgramLock&) = delete;

    dsd_managed_status
    take(bool shared, std::uint64_t deadline_ns) {
        return dsd_managed_lock(shared ? 1 : 0, deadline_ns, &m_lock);
    }

    void
    release() {
        dsd_file_lock_release(m_lock);
        m_lock = nullptr;
    }

  private:
    dsd_file_lock* m_lock = nullptr;
};

/* All files of the library, read while the lock is held. */
struct LibraryText {
    /* Ok, Absent or CannotRead. The stores are read only when it is Ok. */
    Status status = Status::CannotRead;
    std::string mark;
    FileLook mark_look;
    std::vector<FileText> stores;
};

LibraryText
read_library(const std::string& dir) {
    LibraryText out;
    const FileText mark = read_file(path_in(dir, "mark"));
    out.mark_look = mark.look;
    if (mark.state == FileText::State::Missing && dsd_path_exists_nofollow(dir.c_str()) == 0) {
        out.status = Status::Absent;
        return out;
    }
    if (mark.state != FileText::State::Read || !is_mark(mark.text)) {
        LOG_ERROR("Library: %s has no mark that can be read, so nothing in it is used\n", dir.c_str());
        return out;
    }
    out.mark.assign(mark.text.begin(), mark.text.end());
    std::vector<std::string> paths;
    std::transform(std::begin(kFiles), std::end(kFiles), std::back_inserter(paths),
                   [&dir](const char* name) { return path_in(dir, name); });
    out.stores = read_files(paths);
    out.status = Status::Ok;
    return out;
}

/* Whether @p text is what @p loaded was made of. */
bool
same_content(const LibraryText& text, const Loaded& loaded) {
    return text.mark == loaded.mark
           && std::equal(text.stores.begin(), text.stores.end(), loaded.stores.begin(), loaded.stores.end(),
                         [](const FileText& now, const LoadedStore& then) {
                             return now.state == then.file && now.digest == then.digest;
                         });
}

/* The rows of the @p text of @p store's file. */
LoadedStore
split(Store store, const Json& text, const std::string& mark) {
    LoadedStore out;
    out.stored = split_rows(store, text.data(), text.size(), mark);
    out.file = FileText::State::Read;
    out.digest = digest_of(text);
    return out;
}

LoadedStore
load_store(Store store, const FileText& text, const std::string& mark) {
    LoadedStore out;
    if (text.state == FileText::State::Read) {
        out = split(store, text.text, mark);
    } else if (text.state == FileText::State::Missing) {
        out.stored.state = StoredRows::State::Whole;
        out.file = text.state;
    }
    out.look = text.look;
    if (store == Store::Settings && out.stored.rows.empty() && out.stored.state != StoredRows::State::CannotRead) {
        out.stored.rows.emplace_back();
        out.stored.rows.back().mark = mark;
    }
    return out;
}

/* Why the library in @p dir is not changed by this program, in the log; Ok when it can be. The lock between the
   programs is not held here, so the folder can go at any moment, and another program can be about to put a library
   there: it is never made. Gone is Absent. */
Status
may_change(const std::string& dir) {
    if (dsd_managed_forbids(dir.c_str()) != 0 || dsd_managed_has_slot() == 0) {
        LOG_ERROR("Library: nothing in %s is changed: it is %s\n", dir.c_str(), dsd_managed_refusal());
        return Status::ReadOnly;
    }
    if (dsd_managed_private_dir_there(dir.c_str()) != 0) {
        const int error = errno;
        if (error == ENOENT) {
            return Status::Absent;
        }
        LOG_ERROR("Library: nothing in %s is changed: it is not private (%s)\n", dir.c_str(), std::strerror(error));
        return Status::ReadOnly;
    }
    return Status::Ok;
}

/* Whether @p now is what the rows @p then were made of. */
bool
is_unchanged(const FileText& now, const LoadedStore& then) {
    return now.state == then.file && now.digest == then.digest && then.stored.state != StoredRows::State::CannotRead;
}

/* Puts what was read in the place of @p loaded. The rows of a store that is the same stay, and with them the ids that were
   given and could not be saved. */
void
adopt(const std::string& dir, const LibraryText& text, Loaded* loaded) {
    Loaded next;
    next.status = text.status;
    next.last = text.status;
    next.revision = loaded->revision + 1;
    next.dir = dir;
    next.mark_look = text.mark_look;
    if (text.status == Status::Ok) {
        next.mark = text.mark;
        next.read_only = may_change(dir) != Status::Ok;
        const auto stays = [&](Store store) {
            return text.mark == loaded->mark
                   && is_unchanged(text.stores[static_cast<std::size_t>(store)], loaded->at(store));
        };
        for (const Store store : kStores) {
            if (!stays(store)) {
                LoadedStore& read = next.at(store);
                read = load_store(store, text.stores[static_cast<std::size_t>(store)], text.mark);
                read.given = give_ids(store, &read.stored.rows, read.stored.rows.size());
            }
        }
        if (std::all_of(std::begin(kStores), std::end(kStores), stays)) {
            next.revision = loaded->revision;
        }
        for (const Store store : kStores) { /* once nothing can fail any more */
            if (stays(store)) {
                std::swap(next.at(store), loaded->at(store));
                next.at(store).look = text.stores[static_cast<std::size_t>(store)].look;
            }
        }
    }
    *loaded = std::move(next);
}

Saved
answer(Status status) {
    Saved out;
    out.status = status;
    return out;
}

/* A store on its way: its file written beside the old one, and its rows read back from that. */
struct StagedStore {
    Store store;
    LoadedStore content;
    StagedFile file;
};

/* Scan lists whose ids were given here are other lists than those a scan was started with, so what the settings remember
   of them goes first. False when that cannot be read: then they are not saved. */
bool
forget_companions(const Loaded& loaded, std::vector<Change::Write>* writes) {
    const Text key = u"listen/lastStartedCompanions";
    const bool lists = std::any_of(writes->begin(), writes->end(),
                                   [](const Change::Write& write) { return write.store == Store::ScanLists; });
    const std::vector<Row>& settings = loaded.at(Store::Settings).stored.rows;
    if (!lists || !loaded.at(Store::ScanLists).given.records) {
        return true;
    }
    if (!settings.empty() && settings.front().fields.count(key) != 0) {
        Change::Write write = {Store::Settings, settings};
        write.rows.front().fields.erase(key);
        writes->insert(writes->begin(), std::move(write));
    }
    return loaded.at(Store::Settings).stored.state != StoredRows::State::CannotRead;
}

/* What the errno @p error of a new file says of the library: the folder went, or takes no files from this user. */
Status
unwritten(int error) {
    switch (error) {
        case ENOENT:
        case ENOTDIR: return Status::Absent;
        case EACCES:
        case EPERM:
        case EROFS: return Status::ReadOnly;
        default: return Status::Failed;
    }
}

/* Writes the new files. When one could not be, or is not read again as what it was to be, none stays. */
Status
stage(const Loaded& loaded, std::vector<Change::Write> writes, std::vector<StagedStore>* staged) {
    if (!forget_companions(loaded, &writes)) {
        return Status::CannotRead;
    }
    staged->reserve(writes.size());
    for (const Change::Write& write : writes) {
        const std::string path = path_of(loaded.dir, write.store);
        const Json text = join_rows(write.store, write.rows);
        LoadedStore content = split(write.store, text, loaded.mark);
        if (!same_ids(content.stored, write.rows)) {
            LOG_ERROR("Library: %s would be too large, or hold what is not read again as it is\n", path.c_str());
            return Status::Failed;
        }
        staged->push_back({write.store, std::move(content), StagedFile(path, text)});
        if (!staged->back().file.written()) {
            return unwritten(staged->back().file.cause());
        }
    }
    return Status::Ok;
}

/* Keeps copies of the damaged stores that @p staged replaces. False when one could not be. */
bool
keep_damaged(const LibraryText& now, const std::vector<StagedStore>& staged, const Loaded& loaded,
             std::string* kept_as) {
    for (const StagedStore& next : staged) {
        if (loaded.at(next.store).stored.state == StoredRows::State::Damaged) {
            StagedFile copy(next.file.path(), now.stores[static_cast<std::size_t>(next.store)].text);
            *kept_as = copy.written() ? copy.keep_aside() : std::string();
            if (kept_as->empty()) {
                return false;
            }
        }
    }
    return true;
}

/* Puts the new files in place, one after the other, with the lock held. Nothing but a rename can fail here. */
Status
put(std::vector<StagedStore>* staged, std::uint64_t deadline_ns, Loaded* loaded) {
    for (StagedStore& next : *staged) {
        const StagedFile::Arrival arrived = next.file.replace(deadline_ns);
        if (arrived != StagedFile::Arrival::Yes) {
            return arrived == StagedFile::Arrival::No ? Status::Failed : Status::MaybeSaved;
        }
        next.content.look = look_at(next.file.path());
        ++loaded->revision;
        std::swap(loaded->at(next.store), next.content);
        (void)do_step(FileStep::Done, next.file.path(), []() { return true; });
    }
    return Status::Ok;
}

enum class Attempt {
    /* Change::saved is what became of it. */
    Answered,
    /* The rows are not what is stored. They are now. */
    Outdated,
    /* The folder was not there, for one who has no lock. */
    Gone
};

/* Writes what @p change comes to, and puts it in place if all stores still hold what it was worked out on. */
Attempt
try_once(Loaded* loaded, std::uint64_t deadline_ns, Change* change) {
    (void)dsd_managed_take_slot(deadline_ns);
    std::vector<StagedStore> staged;
    const Status may = may_change(loaded->dir);
    const Status ready = may == Status::Ok ? stage(*loaded, std::move(change->writes), &staged) : may;
    if (ready == Status::Absent) {
        return Attempt::Gone;
    }
    if (ready != Status::Ok) {
        change->saved = answer(ready);
        return Attempt::Answered;
    }
    (void)do_step(FileStep::Lock, loaded->dir, []() { return true; });
    ProgramLock lock;
    const dsd_managed_status locked = lock.take(false, deadline_ns);
    if (locked != DSD_MANAGED_OK) {
        if (locked != DSD_MANAGED_BUSY) {
            LOG_ERROR("Library: %s is %s\n", loaded->dir.c_str(), dsd_managed_refusal());
        }
        change->saved = answer(locked == DSD_MANAGED_BUSY ? Status::Busy : Status::Failed);
        return Attempt::Answered;
    }
    (void)do_step(FileStep::Locked, loaded->dir, []() { return true; });
    const LibraryText now = read_library(loaded->dir);
    if (!same_content(now, *loaded)) {
        lock.release();
        adopt(loaded->dir, now, loaded);
        return Attempt::Outdated;
    }
    if (change->condition && !change->condition(&change->saved)) {
        return Attempt::Answered;
    }
    if (!keep_damaged(now, staged, *loaded, &change->saved.kept_as)) {
        change->saved = answer(Status::Failed);
        return Attempt::Answered;
    }
    /* The record and what was kept are named also when nobody can tell. */
    change->saved.status = put(&staged, dsd_managed_is_decoding() != 0 ? 0 : deadline_ns, loaded);
    if (change->saved.status == Status::Ok && change->finish && !change->finish()) {
        change->saved.status = Status::Failed;
    }
    return Attempt::Answered;
}

/* How it goes on after the rows were found outdated: another try, unless the time is up. The thread that decodes has none. */
Status
after_outdated(const Loaded& loaded, std::uint64_t deadline_ns) {
    const bool enough = dsd_managed_is_decoding() != 0 || dsd_realtime_mono_ns() >= deadline_ns;
    return loaded.status == Status::Ok && enough ? Status::Busy : loaded.status;
}

} // namespace

bool
is_mark(const Json& text) {
    return text.size() == kMarkDigits && std::all_of(text.begin(), text.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

bool
same_ids(const StoredRows& stored, const std::vector<Row>& rows) {
    return stored.state == StoredRows::State::Whole
           && std::equal(stored.rows.begin(), stored.rows.end(), rows.begin(), rows.end(),
                         [](const Row& a, const Row& b) { return a.uid == b.uid; });
}

const char*
name_of(Store store) {
    return kFiles[static_cast<std::size_t>(store)];
}

Loaded
read_folder(const std::string& dir) {
    const LibraryText text = read_library(dir);
    Loaded out;
    out.status = text.status;
    out.last = text.status;
    out.dir = dir;
    out.mark = text.mark;
    out.mark_look = text.mark_look;
    for (const Store store : kStores) {
        if (text.status == Status::Ok) {
            out.at(store) = load_store(store, text.stores[static_cast<std::size_t>(store)], text.mark);
        }
    }
    return out;
}

void
forget(Loaded* loaded) {
    const std::uint64_t revision = loaded->revision + 1;
    *loaded = Loaded();
    loaded->revision = revision;
}

Status
refresh(Loaded* loaded, std::uint64_t deadline_ns) {
    const std::string dir = library_dir();
    if (dir.empty()) {
        forget(loaded);
        loaded->last = dsd_managed_is_shared() != 0 ? Status::CannotRead : Status::NotShared;
        return loaded->last;
    }
    (void)dsd_managed_take_slot(deadline_ns); /* without one it can be read all the same */
    ProgramLock lock;
    const dsd_managed_status locked = lock.take(true, deadline_ns);
    if (locked == DSD_MANAGED_BUSY) {
        loaded->last = Status::Busy;
        return Status::Busy;
    }
    if (locked != DSD_MANAGED_OK) {
        LOG_ERROR("Library: %s is %s\n", dir.c_str(), dsd_managed_refusal());
        forget(loaded);
        return Status::CannotRead;
    }
    const LibraryText text = read_library(dir);
    lock.release();
    adopt(dir, text, loaded);
    return text.status;
}

bool
files_changed(const Loaded& loaded, bool read_again) {
    if (loaded.dir.empty()) {
        return true;
    }
    if (!same_look(look_at(path_in(loaded.dir, "mark")), loaded.mark_look)) {
        return true;
    }
    if (loaded.status != Status::Ok) {
        return read_again;
    }
    if (std::any_of(std::begin(kStores), std::end(kStores), [&loaded, read_again](Store store) {
            return !same_look(look_at(path_of(loaded.dir, store)), loaded.at(store).look)
                   || (read_again && loaded.at(store).stored.state == StoredRows::State::CannotRead);
        })) {
        return true;
    }
    ProgramLock lock;
    /* Somebody who holds it now is about to change something: the next look shows it. */
    return read_again && lock.take(true, 0) == DSD_MANAGED_OK && !same_content(read_library(loaded.dir), loaded);
}

Saved
commit(Loaded* loaded, std::uint64_t deadline_ns, const std::string* mark, const Prepare& prepare) {
    std::string wanted;
    if (mark != nullptr) {
        wanted = *mark; /* it can be that of a row, which is replaced here */
    }
    bool fresh = false;
    Status status = Status::Ok;
    if (loaded->status != Status::Ok) {
        status = refresh(loaded, deadline_ns);
        fresh = true;
    }
    while (status == Status::Ok) {
        Change change;
        if (mark == nullptr || wanted == loaded->mark) {
            change = prepare(*loaded);
        } else {
            change.saved.status = Status::OtherLibrary;
        }
        if (!change.writes.empty() || change.finish) {
            const Attempt attempt = try_once(loaded, deadline_ns, &change);
            if (attempt == Attempt::Gone) {
                /* With the lock nobody is in the middle of putting another library there. */
                status = refresh(loaded, deadline_ns);
                fresh = true;
            }
            if (attempt != Attempt::Answered) {
                status = status == Status::Ok ? after_outdated(*loaded, deadline_ns) : status;
                continue;
            }
            if (change.saved.status != Status::CannotRead) {
                return std::move(change.saved);
            }
        }
        if (fresh) {
            return std::move(change.saved);
        }
        status = refresh(loaded, deadline_ns); /* what is wrong may be so no more */
        fresh = true;
    }
    return answer(status);
}

} // namespace dsd_library
