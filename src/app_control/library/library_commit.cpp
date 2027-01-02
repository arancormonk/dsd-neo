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
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "library_files.h"
#include "library_merge.h"

namespace dsd_library {

namespace {

/* Before the number of a note that was moved aside. */
constexpr const char* kAside = ".unreadable-";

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
    FileText note;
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
    const std::string note = path_in(dir, kLossNoteName);
    out.note = read_file(note);
    if (out.note.state == FileText::State::Missing
        && dsd_path_exists_nofollow((note + kAside + "1").c_str()) != 0) { /* move_aside() got no further */
        out.note.state = FileText::State::Unreadable;
    }
    out.status = Status::Ok;
    return out;
}

/* Whether @p text is what @p loaded was made of. */
bool
same_content(const LibraryText& text, const Loaded& loaded) {
    return text.mark == loaded.mark && loss_note(text.note).id == loaded.note.id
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

/* The rows of @p store, each with an id. */
LoadedStore
load_store(Store store, const FileText& text, const std::string& mark) {
    LoadedStore out;
    if (text.state == FileText::State::Read) {
        out = split(store, text.text, mark);
    } else if (text.state == FileText::State::Missing) {
        LOG_ERROR("Library: %s is gone\n", kFiles[static_cast<std::size_t>(store)]);
        out.stored.state = StoredRows::State::Missing;
        out.file = text.state;
    }
    out.look = text.look;
    if (store == Store::Settings && out.stored.rows.empty() && out.stored.state != StoredRows::State::CannotRead) {
        out.stored.rows.emplace_back();
        out.stored.rows.back().mark = mark;
    }
    out.given = give_ids(store, &out.stored.rows, out.stored.rows.size());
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
        next.note = loss_note(text.note);
        const auto stays = [&](Store store) {
            return text.mark == loaded->mark
                   && is_unchanged(text.stores[static_cast<std::size_t>(store)], loaded->at(store));
        };
        for (const Store store : kStores) {
            if (!stays(store)) {
                next.at(store) = load_store(store, text.stores[static_cast<std::size_t>(store)], text.mark);
            }
        }
        if (next.note.id == loaded->note.id && std::all_of(std::begin(kStores), std::end(kStores), stays)) {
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
stage(const Loaded& loaded, const std::vector<Change::Write>& writes, std::vector<StagedStore>* staged) {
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

/* Copies of damaged stores. They go again with this object, unless the stores were replaced. */
class Copies {
  public:
    Copies() = default;

    ~Copies() {
        for (const std::string& path : m_paths) {
            (void)dsd_remove_file(path.c_str());
        }
    }

    Copies(const Copies&) = delete;
    Copies& operator=(const Copies&) = delete;

    /* Keeps one of @p text, which is what is at @p store now. @return Its name, empty when it could not be kept. */
    std::string
    add(const std::string& store, const Json& text) {
        m_paths.reserve(m_paths.size() + 1); /* so that none is there which nobody knows */
        StagedFile copy(store, text);
        std::string kept = copy.written() ? copy.keep_aside() : std::string();
        if (kept.empty()) {
            return kept;
        }
        m_paths.push_back(std::move(kept));
        return m_paths.back().substr(m_paths.back().find_last_of("/\\") + 1);
    }

    void
    stay() {
        m_paths.clear();
    }

  private:
    std::vector<std::string> m_paths;
};

/* A note on its way: its file, written beside the old one, and what it says. */
struct NextNote {
    NextNote(const std::string& path, const std::vector<Damage::One>& lost) : NextNote(path, loss_text(lost)) {}

    NextNote(const std::string& path, const Json& text) : file(path, text) {
        FileText read;
        read.state = FileText::State::Read;
        read.text = text;
        note = loss_note(read);
    }

    StagedFile file;
    LossNote note;
};

/* Puts @p next in place. What was put there counts, also when it cannot be read again. Asks for no memory. */
bool
put_note(NextNote* next, std::uint64_t deadline_ns, Loaded* loaded) {
    if (!next->file.written() || next->file.replace(deadline_ns) != StagedFile::Arrival::Yes) {
        LOG_ERROR("Library: what was lost cannot be noted in %s\n", next->file.path().c_str());
        return false;
    }
    next->note.look = look_at(next->file.path());
    loaded->note = std::move(next->note);
    return true;
}

/* What goes with stores that show a loss, or with an approval. */
struct Losses {
    Copies copies;
    /* The name of the last one. */
    std::string kept_as;
    /* The note for when the stores are in place: with the names of the copies, or without anything lost. */
    std::unique_ptr<NextNote> after;
};

/* Keeps copies of the damaged stores that @p staged replaces, and puts their names into @p lost. */
bool
keep_damaged(const LibraryText& now, const std::vector<StagedStore>& staged, const Loaded& loaded, Losses* out,
             std::vector<Damage::One>* lost) {
    for (const StagedStore& next : staged) {
        if (loaded.at(next.store).stored.state != StoredRows::State::Damaged) {
            continue;
        }
        const std::string name =
            out->copies.add(next.file.path(), now.stores[static_cast<std::size_t>(next.store)].text);
        if (name.empty()) {
            return false;
        }
        /* A copy that had this name is not there any more, and so nothing of that loss. */
        lost->erase(std::remove_if(lost->begin(), lost->end(),
                                   [&next, &name](const Damage::One& one) {
                                       return one.store == next.store && one.why == Damage::Why::Damaged
                                              && one.kept == name;
                                   }),
                    lost->end());
        const auto known = std::find_if(lost->begin(), lost->end(), [&next](const Damage::One& one) {
            return one.store == next.store && one.why == Damage::Why::Damaged && one.kept.empty();
        });
        if (known != lost->end()) {
            known->kept = name;
        }
        out->kept_as = name;
    }
    return true;
}

/* Gives what is at the name @p path of the note, and cannot be read as one, the first free name beside it: it can be
   somebody's. Until the new note is there that name stands for it (read_library()). */
bool
move_aside(const std::string& path) {
    constexpr int kMost = 99;
    dsd_path_type type = DSD_PATH_TYPE_FILE;
    int error = EEXIST;
    if (dsd_path_type_nofollow(path.c_str(), &type) == 0) {
        return true;
    }
    for (int n = 1; n <= kMost && error == EEXIST; ++n) {
        const std::string aside = path + kAside + std::to_string(n);
        error = dsd_move_to_free(path.c_str(), aside.c_str(),
                                 type == DSD_PATH_TYPE_DIR ? DSD_PATH_TYPE_DIR : DSD_PATH_TYPE_FILE)
                        == 0
                    ? 0
                    : errno;
    }
    if (error != 0) {
        LOG_ERROR("Library: %s cannot be moved: %s\n", path.c_str(), std::strerror(error));
    }
    return error == 0;
}

/* Writes the note @p next anew, before a store is replaced: it outlives what follows, and no approval of before fits
   it. One that cannot be read is moved out of its way, once it is written and only needs its name. */
bool
note_anew(const std::string& path, LossNote* next, std::uint64_t deadline_ns, Loaded* loaded) {
    const bool is_in_the_way = next->is_unknown;
    take_over(next);
    NextNote first(path, next->lost);
    return first.file.written() && (!is_in_the_way || move_aside(path)) && put_note(&first, deadline_ns, loaded);
}

/* All that comes before stores are replaced that show a loss, or before an approval: the new note of all that is lost,
   and copies of the damaged ones. Nothing of a store is kept aside while there is no room for the note, or each try
   would leave another copy. A note that cannot be read says as well that something was lost, and only @p accepts goes
   over such stores beside it, or over it. */
bool
prepare_losses(const LibraryText& now, const std::vector<StagedStore>& staged, std::uint64_t deadline_ns, bool accepts,
               Loaded* loaded, Losses* out) {
    const std::string path = path_in(loaded->dir, kLossNoteName);
    LossNote note = loaded->note;
    bool any = false;
    for (const StagedStore& next : staged) {
        any = add_losses_of(next.store, loaded->at(next.store), true, &note) || any;
    }
    if (!any && (!accepts || note.lost.empty())) {
        return true;
    }
    if (note.is_unknown && !accepts) {
        LOG_ERROR("Library: nothing is saved over what was lost while the note of earlier losses cannot be read\n");
        return false;
    }
    if (!note_anew(path, &note, deadline_ns, loaded) || !keep_damaged(now, staged, *loaded, out, &note.lost)) {
        return false;
    }
    if (accepts || !out->kept_as.empty()) {
        out->after.reset(new NextNote(path, accepts ? std::vector<Damage::One>() : note.lost));
    }
    return !accepts || out->after->file.written();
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

/* Puts @p staged and what goes with it in place, with the lock held, and says in Change::saved what became of it. Once
   a store is in place nothing is asked for that could fail for want of memory. */
void
put_change(const LibraryText& now, std::vector<StagedStore>* staged, std::uint64_t deadline_ns, Loaded* loaded,
           Change* change) {
    Losses losses;
    if (!prepare_losses(now, *staged, deadline_ns, change->accepts, loaded, &losses)) {
        change->saved = answer(Status::Failed);
        return;
    }
    const std::uint64_t before = loaded->revision;
    change->saved.status = put(staged, deadline_ns, loaded);
    if (change->saved.status == Status::Failed && loaded->revision == before) {
        return;
    }
    losses.copies.stay();
    /* The record and what was kept are named also when nobody can tell. */
    change->saved.kept_as = std::move(losses.kept_as);
    if (change->saved.status == Status::Ok && change->finish && !change->finish()) {
        change->saved.status = Status::Failed;
    }
    const bool is_noted = losses.after == nullptr || (change->accepts && change->saved.status != Status::Ok)
                          || put_note(losses.after.get(), deadline_ns, loaded);
    if (!is_noted && change->accepts) {
        change->saved.status = Status::Failed;
    }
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
    const Status ready = may == Status::Ok ? stage(*loaded, change->writes, &staged) : may;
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
        loaded->last = locked == DSD_MANAGED_BUSY ? Status::Busy : Status::CannotRead;
        return Attempt::Answered;
    }
    (void)do_step(FileStep::Locked, loaded->dir, []() { return true; });
    const LibraryText now = read_library(loaded->dir);
    if (!same_content(now, *loaded)) {
        lock.release();
        adopt(loaded->dir, now, loaded);
        return Attempt::Outdated;
    }
    loaded->last = now.status;
    if (change->condition && !change->condition(&change->saved)) {
        return Attempt::Answered;
    }
    put_change(now, &staged, dsd_managed_is_decoding() != 0 ? 0 : deadline_ns, loaded, change);
    return Attempt::Answered;
}

/* How it goes on after the rows were found outdated: another try, unless the time is up. After the @p is_first time there
   is one in any case: nobody holds the lists then, they have only changed. The thread that decodes has none. */
Status
after_outdated(const Loaded& loaded, std::uint64_t deadline_ns, bool is_first) {
    const bool enough = dsd_managed_is_decoding() != 0 || (!is_first && dsd_realtime_mono_ns() >= deadline_ns);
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
    out.note = loss_note(text.note);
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
    if (!same_look(look_at(path_in(loaded.dir, kLossNoteName)), loaded.note.look)) {
        return true;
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
    bool is_first = true;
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
        if (!change.writes.empty() || change.finish || change.accepts) {
            const Attempt attempt = try_once(loaded, deadline_ns, &change);
            if (attempt == Attempt::Gone) {
                /* With the lock nobody is in the middle of putting another library there. */
                status = refresh(loaded, deadline_ns);
                fresh = true;
            }
            if (attempt != Attempt::Answered) {
                status = status == Status::Ok ? after_outdated(*loaded, deadline_ns, is_first) : status;
                is_first = false;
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
