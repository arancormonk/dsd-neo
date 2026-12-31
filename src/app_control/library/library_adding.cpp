// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A backup added to the library.
 *
 * What is here is read and what comes in is worked out before the lock is asked for, as every change is
 * (library_commit.h), and so are the new files staged. With the lock each import here that this was worked out on is
 * looked at again; then the files go in, in one change of <dsd-neo/app_control/import_change.h>, and then the stores:
 * profiles, systems, lists. So a program that is stopped leaves files that nobody names, or records whose references
 * are all there, and adding again finds both.
 */

#include <dsd-neo/app_control/library_backup.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/import_name.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "backup_content.h"
#include "backup_plan.h"
#include "import_entries.h"
#include "library_change.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_merge.h"
#include "library_namings.h"
#include "library_references.h"

namespace dsd_library {

namespace {

/* A program that is just starting counts as using every file. */
constexpr unsigned kAddingWaitMs = 5000;
/* Between two tries, each of which writes all the files once more. */
constexpr std::uint64_t kPauseNs = 250000000;

/* The order in which the stores go in: what names something after it. */
constexpr Store kOrder[] = {Store::Profiles, Store::Systems, Store::ScanLists};

#ifdef _WIN32
constexpr const char* kSeparators = "/\\";
constexpr const char* kSeparator = "\\";
#else
constexpr const char* kSeparators = "/";
constexpr const char* kSeparator = "/";
#endif

/* The folder of @p path, with the separator at its end. */
std::string
folder_of(const std::string& path) {
    return path.substr(0, path.find_last_of(kSeparators) + 1);
}

std::string
leaf_of(const std::string& path) {
    return path.substr(path.find_last_of(kSeparators) + 1);
}

/* @p path as a record has it: with '/' on every system. */
Text
stored_path(const std::string& path) {
#ifdef _WIN32
    std::string out = path;
    std::replace(out.begin(), out.end(), '\\', '/');
    return dsd_session::from_c_text(out);
#else
    return dsd_session::from_c_text(path);
#endif
}

/* The folder of all bundles, with the separator at its end. */
std::string
bundles_folder() {
    return std::string(dsd_managed_config_dir()) + kSeparator + "imports" + kSeparator + "bundles" + kSeparator;
}

/* ---- What is here ---- */

class Ours {
  public:
    const Holding&
    holding() const {
        return m_holding;
    }

    /* The import with the number @p i as it was seen. */
    const dsd_app_import_entry&
    seen(std::size_t i) const {
        return m_entries[i].entry;
    }

    /* The paths in `imports` that somebody names and where nothing is. */
    const std::vector<std::string>&
    missing() const {
        return m_missing;
    }

    Status read(const Loaded& now);
    bool is_as_seen(const std::set<std::size_t>& relied_on) const;

  private:
    struct Entry {
        dsd_app_import_entry entry = {};
        /* The folder of its bundle with its links resolved and a separator at its end; empty for none. */
        std::string bundle;
        /* The files in it as they were before they were compared, by their names. */
        std::vector<std::pair<std::string, FileLook>> files;
    };

    static bool look_into(const std::string& folder, std::vector<std::pair<std::string, FileLook>>* files);

    void add(const dsd_app_import_entry& entry);
    bool find(const NamedPlace& where, ImportPlace* out) const;
    void place(Store store, const Row& row);
    void note_named(const Loaded& now);

    Holding m_holding;
    std::vector<Entry> m_entries;
    std::vector<std::string> m_missing;
    Namings m_namings;
};

/* What is in the folder @p folder of a bundle now. */
bool
Ours::look_into(const std::string& folder, std::vector<std::pair<std::string, FileLook>>* files) {
    std::vector<std::string> names;
    if (!list_files(folder, &names)) {
        if (errno == ENOMEM) {
            throw std::bad_alloc();
        }
        return false;
    }
    std::transform(names.begin(), names.end(), std::back_inserter(*files),
                   [&folder](const std::string& name) { return std::make_pair(name, look_at(folder + "/" + name)); });
    return true;
}

/* Adds @p entry with the files of its bundle. One whose bundle cannot be read is like none in the backup. */
void
Ours::add(const dsd_app_import_entry& entry) {
    ImportCopy copy = import_copy(entry.record, dsd_app_import_shown_name(&entry));
    Entry next;
    copy.file = entry.path;
    next.entry = entry;
    if (entry.seen.bundle.kind != 0) {
        const std::string leaf = leaf_of(entry.path);
        const std::string id = entry.record.bundle;
        const std::string folder = bundles_folder() + id;
        const bool inside = folder_of(entry.path) == folder + kSeparator;
        if (!look_into(folder, &next.files)) {
            LOG_WARN("WARNING: Library: the files that belong to %s cannot be listed\n", entry.path);
            return;
        }
        const std::string record = leaf + ".rr";
        const std::string from = inside ? std::string() : "bundles/" + id + "/";
        for (const auto& file : next.files) {
            if (!inside || (file.first != leaf && file.first != record)) {
                copy.companions.push_back({from + file.first, folder + kSeparator + file.first});
            }
        }
        next.bundle = canonical(folder); /* without a separator: Windows would keep that */
        next.bundle += next.bundle.empty() ? "" : kSeparator;
    }
    m_holding.imports.push_back(std::move(copy));
    m_entries.push_back(std::move(next));
}

/* The import, or the file of a bundle, at @p where. */
bool
Ours::find(const NamedPlace& where, ImportPlace* out) const {
    if (where.there != NamedPlace::There::Yes) {
        return false;
    }
    for (std::size_t i = 0; i < m_entries.size(); ++i) {
        const Entry& one = m_entries[i];
        if (dsd_file_object_same(&one.entry.seen.file.object, &where.object) == 1) {
            *out = {i, std::string()};
            return true;
        }
        if (!one.bundle.empty() && where.path.compare(0, one.bundle.size(), one.bundle) == 0) {
            const std::vector<Companion>& files = m_holding.imports[i].companions;
            const auto file = std::find_if(files.begin(), files.end(), [&where](const Companion& companion) {
                return canonical(companion.file) == where.path;
            });
            *out = {i, file != files.end() ? file->name : where.path.substr(one.bundle.size())};
            return true;
        }
    }
    return false;
}

/* Whether @p opened, a path as somebody opens it, and what it leads to are outside of the programs' folders. */
bool
is_elsewhere(const char* opened) {
    return dsd_managed_place_of(opened, 0) == DSD_MANAGED_ELSEWHERE
           && dsd_managed_place_of(opened, 1) == DSD_MANAGED_ELSEWHERE;
}

/* Finds what @p row names. A file in `imports` without a record is taken for an import as one in a backup is. */
void
Ours::place(Store store, const Row& row) {
    for (const NamedFile& file : files_of(store, row.fields)) {
        if (file.key == u"compiled" || m_holding.places.count(file.path) != 0) {
            continue;
        }
        const std::string path = dsd_session::c_text(file.path);
        ImportPlace at;
        char opened[4096] = "";
        dsd_app_import_entry entry = {};
        if (find(place_named(path, true), &at)) {
            m_holding.places[file.path] = at;
        } else if (dsd_path_expand_user(path.c_str(), opened, sizeof opened) != 0) {
            continue;
        } else if (is_elsewhere(opened)) {
            m_holding.elsewhere.insert(file.path);
        } else if (dsd_app_import_read(opened, &entry) == DSD_APP_IMPORT_NO_RECORD && entry.seen.file.object.kind != 0
                   && entry.seen.bundle.kind == 0) { /* else a bundle's */
            entry.record = record_by_field(store, row.fields, file.key);
            add(entry);
            m_holding.places[file.path] = {m_entries.size() - 1, std::string()};
        }
    }
}

/* Notes which imports have somebody who names them, in a field or in a list; all, when nobody can tell which one is named.
   And what is named and not there. */
void
Ours::note_named(const Loaded& now) {
    std::set<const NamedPlace*> done;
    std::vector<ImportCopy>& imports = m_holding.imports;
    m_namings.read(
        now, [](const NamedPlace& /*list*/) { return false; },
        [&](const Naming& naming) {
            ImportPlace at;
            if (!done.insert(naming.place).second) {
                return;
            }
            if (naming.place->there == NamedPlace::There::Unknown) {
                std::for_each(imports.begin(), imports.end(), [](ImportCopy& copy) { copy.named = true; });
            } else if (naming.place->there == NamedPlace::There::No) {
                m_missing.push_back(naming.place->path);
            } else if (find(*naming.place, &at)) {
                imports[at.import].named = true;
            }
        });
}

Status
Ours::read(const Loaded& now) {
    ImportList all;
    const Status read = all.read();
    if (read != Status::Ok) {
        return read;
    }
    std::for_each(all.begin(), all.gone(), [this](const dsd_app_import_entry& entry) {
        if (entry.state == DSD_APP_IMPORT_VALID) {
            add(entry);
        }
    });
    for (const Store store : kOrder) {
        m_holding.of(store) = now.at(store).stored.rows;
        for (const Row& row : m_holding.of(store)) {
            place(store, row);
        }
    }
    note_named(now);
    return Status::Ok;
}

/* Whether the imports @p relied_on with all in their bundles, and the lists that name files, are what they were. */
bool
Ours::is_as_seen(const std::set<std::size_t>& relied_on) const {
    return m_namings.lists_same() && std::all_of(relied_on.begin(), relied_on.end(), [this](std::size_t i) {
               const Entry& then = m_entries[i];
               dsd_app_import_entry now = {};
               std::vector<std::pair<std::string, FileLook>> files;
               (void)dsd_app_import_read(then.entry.path, &now);
               return same_seen(now.seen, then.entry.seen)
                      && (then.entry.seen.bundle.kind == 0
                          || look_into(bundles_folder() + then.entry.record.bundle, &files))
                      && std::equal(files.begin(), files.end(), then.files.begin(), then.files.end(),
                                    [](const auto& a, const auto& b) {
                                        return a.first == b.first && same_look(a.second, b.second);
                                    });
           });
}

/* ---- What comes in ---- */

using ChangePtr = std::unique_ptr<dsd_app_import_change, decltype(&dsd_app_import_change_free)>;
using NamesPtr = std::unique_ptr<dsd_app_import_names, decltype(&dsd_app_import_names_free)>;

/* The files of the backup that come in: their names here, and the change that has them. */
class Arrivals {
  public:
    Arrivals(const Holding& backup, const Adding& adding, const Ours& ours)
        : m_imports(backup.imports), m_other_half(adding.other_half), m_missing(ours.missing()),
          m_paths(m_imports.size()) {
        for (std::size_t i = 0; i < m_imports.size(); ++i) {
            if (adding.imports[i].from == ImportSource::From::Backup) {
                m_which.push_back(i);
            }
        }
    }

    Status stage(const Library& library);
    dsd_app_import_outcome commit(dsd_app_import_left* left);

    const std::string&
    path_of(std::size_t i) const {
        return m_paths[i];
    }

  private:
    Status name(const Library& library);
    bool name_one(dsd_app_import_names* names, std::size_t i);
    Status bring(std::size_t i);
    bool put_companions(const ImportCopy& copy) const;

    const std::vector<ImportCopy>& m_imports;
    const std::vector<std::size_t>& m_other_half;
    const std::vector<std::string>& m_missing;
    std::vector<std::size_t> m_which;
    std::vector<std::string> m_paths;
    ChangePtr m_change{nullptr, dsd_app_import_change_free};
};

/* The name of @p copy in a bundle of its own, where nothing but it looks for it: its own, if every system takes that. */
std::string
name_in_bundle(const ImportCopy& copy) {
    char clean[DSD_APP_IMPORT_PATH_MAX] = "";
    dsd_app_import_names_clean(leaf_of(copy.file).c_str(), clean);
    std::string name = clean;
    if (name.size() > DSD_APP_IMPORT_NAME_MAX || dsd_import_name_has_bad_end(name.c_str())) {
        name = "import.csv";
    }
    const auto is_taken = [&copy](const std::string& leaf) {
        return std::any_of(copy.companions.begin(), copy.companions.end(), [&leaf](const Companion& companion) {
            const std::string first = companion.name.substr(0, companion.name.find('/'));
            return dsd_strcasecmp(first.c_str(), leaf.c_str()) == 0
                   || dsd_strcasecmp(first.c_str(), (leaf + ".rr").c_str()) == 0;
        });
    };
    for (int number = 2; is_taken(name); ++number) {
        name = "import-" + std::to_string(number) + ".csv";
    }
    return name;
}

/* Gives the import @p i its place: a bundle of its own, where no name of anybody leads, but for RadioReference's files,
   which the terminal looks for right in `imports`. There a pair is told by the name that both halves have in common: also
   one half alone gets one of which the other is free, or it would make a pair with a stranger. */
bool
Arrivals::name_one(dsd_app_import_names* names, std::size_t i) {
    char stem[DSD_APP_IMPORT_STEM_MAX] = "";
    char paths[2][DSD_APP_IMPORT_PATH_MAX] = {"",
                                              ""}; /* of the talkgroup list, or a file that is no half, and the map */
    int is_chan = 0;
    const ImportCopy& copy = m_imports[i];
    if (copy.record.rr.sid <= 0) {
        m_paths[i] = bundles_folder() + dsd_session::c_text(new_id()) + kSeparator + name_in_bundle(copy);
        return true;
    }
    const bool is_half = dsd_app_import_half_of(copy.file.c_str(), &copy.record.rr, &is_chan, stem, sizeof stem) == 0;
    const int named = is_half ? dsd_app_import_names_pair(names, stem, paths[0], paths[1])
                              : dsd_app_import_names_file(names, leaf_of(copy.file).c_str(), 0, paths[0]);
    m_paths[i] = paths[is_chan];
    if (m_other_half[i] != i) {
        m_paths[m_other_half[i]] = paths[1 - is_chan];
    }
    return named == 0;
}

/* Gives each its place here. What it is called stays in its record. */
Status
Arrivals::name(const Library& library) {
    dsd_app_import_names* read = nullptr;
    const dsd_app_imports_answer answer = dsd_app_import_names_read(&read);
    const NamesPtr names(read, dsd_app_import_names_free);
    if (answer != DSD_APP_IMPORTS_READ) {
        return answer == DSD_APP_IMPORTS_BUSY ? Status::Busy : Status::CannotRead;
    }
    /* A damaged store hands over what could be read of it. And what lists name: a new file there would be theirs. */
    if (library.add_names(names.get()) == Status::Failed
        || !std::all_of(m_missing.begin(), m_missing.end(), [&names](const std::string& path) {
               return dsd_app_import_names_add(names.get(), path.c_str()) == 0;
           })) {
        return Status::Failed;
    }
    if (!std::all_of(m_which.begin(), m_which.end(), [this, &names](std::size_t i) {
            return !m_paths[i].empty()
                   || name_one(names.get(), i); /* the other half of its pair may have had it named */
        })) {
        LOG_ERROR("Library: there is no free name for an imported file of the backup\n");
        return Status::Failed;
    }
    return Status::Ok;
}

/* Writes the companions of the import that was put into the change last. */
bool
Arrivals::put_companions(const ImportCopy& copy) const {
    char folder[2 * DSD_APP_IMPORT_PATH_MAX] = "";
    if (dsd_app_import_bundle_dir(m_change.get(), folder, sizeof folder) != 0) {
        return false;
    }
    return std::all_of(copy.companions.begin(), copy.companions.end(), [&folder](const Companion& companion) {
        const std::string to = std::string(folder) + "/" + companion.name;
        const FileText file = read_file(companion.file, kMostImportBytes);
        return file.state == FileText::State::Read && make_folders(to.substr(0, to.rfind('/'))) == 0
               && write_new_file(to, file.text);
    });
}

/* Busy: somebody was faster, and other names, or the same a moment later, may do. */
Status
status_of(dsd_app_import_outcome outcome) {
    return outcome == DSD_APP_IMPORT_CHANGE_DONE     ? Status::Ok
           : outcome == DSD_APP_IMPORT_CHANGE_FAILED ? Status::Failed
                                                     : Status::Busy;
}

Status
Arrivals::bring(std::size_t i) {
    const ImportCopy& copy = m_imports[i];
    const std::string& path = m_paths[i];
    const FileText file = read_file(copy.file, kMostImportBytes);
    if (file.state != FileText::State::Read) {
        return Status::Failed;
    }
    dsd_import_record record = copy.record;
    dsd_import_record_set_name(&record, copy.name.c_str());
    if (copy.record.rr.sid <= 0) {
        const std::string bundle = folder_of(path).substr(0, folder_of(path).size() - 1);
        (void)DSD_SNPRINTF(record.bundle, sizeof record.bundle, "%s", leaf_of(bundle).c_str());
    }
    /* The record that was left of an import whose file went. */
    dsd_app_import_entry left = {};
    const bool over = dsd_app_import_read(path.c_str(), &left) == DSD_APP_IMPORT_FILE_GONE;
    const dsd_app_import_wanted wanted = {file.text.empty() ? "" : file.text.data(), file.text.size(), &record,
                                          nullptr};
    const Status put =
        status_of(dsd_app_import_put_record(m_change.get(), path.c_str(), over ? &left : nullptr, &wanted));
    if (put != Status::Ok) {
        return put;
    }
    return copy.companions.empty() || put_companions(copy) ? Status::Ok : Status::Failed;
}

/* Has the change ready. Busy is worth another try. */
Status
Arrivals::stage(const Library& library) {
    if (m_which.empty()) {
        return Status::Ok;
    }
    Status status = name(library);
    if (status != Status::Ok) {
        return status;
    }
    m_change.reset(dsd_app_import_change_new());
    if (!m_change) {
        LOG_ERROR("Library: no imported file can be brought: %s\n", dsd_managed_refusal());
        return dsd_managed_has_slot() != 0 ? Status::Failed : Status::ReadOnly;
    }
    for (auto i = m_which.begin(); status == Status::Ok && i != m_which.end(); ++i) {
        status = bring(*i);
    }
    return status == Status::Ok ? status_of(dsd_app_import_prepare(m_change.get())) : status;
}

/* Puts them in place, with the lock. */
dsd_app_import_outcome
Arrivals::commit(dsd_app_import_left* left) {
    return m_change ? dsd_app_import_commit_locked(m_change.get(), left) : DSD_APP_IMPORT_CHANGE_DONE;
}

/* ---- The change ---- */

struct Work {
    explicit Work(const Holding& b) : backup(b) {}

    const Holding& backup;
    /* What was agreed to; null for a question. */
    const AddPlan* agreed = nullptr;
    /* What follows is made anew for each try. */
    Ours ours;
    Adding adding;
    std::unique_ptr<Arrivals> arrivals;
    dsd_app_import_left left = {};
    /* The files are in place. */
    bool arrived = false;
};

bool
same_plan(const AddPlan& a, const AddPlan& b) {
    return a.systems == b.systems && a.scan_lists == b.scan_lists && a.profiles == b.profiles && a.files == b.files;
}

/* The path that a record gets for a file of the backup. */
Text
path_here(const Work& work, const ImportPlace& place) {
    const ImportSource& source = work.adding.imports[place.import];
    const std::string path = source.from == ImportSource::From::Here ? std::string(work.ours.seen(source.ours).path)
                                                                     : work.arrivals->path_of(place.import);
    return stored_path(place.companion.empty() ? path : folder_of(path) + place.companion);
}

std::vector<Change::Write>
writes_of(const Loaded& now, const Work& work) {
    std::vector<Change::Write> out;
    for (const Store store : kOrder) {
        std::vector<Row> added = added_rows(work.backup, work.adding, store, now.mark,
                                            [&work](const ImportPlace& place) { return path_here(work, place); });
        if (!added.empty()) {
            std::vector<Row> rows = now.at(store).stored.rows;
            std::move(added.begin(), added.end(), std::back_inserter(rows));
            (void)give_ids(store, &rows, rows.size() - 1);
            out.push_back({store, std::move(rows)});
        }
    }
    return out;
}

/* With the lock: whether all is as it was when this was worked out, and the files are in place. */
bool
arrive(Work* work, Saved* saved) {
    saved->status = Status::Busy; /* another program came in between: worth another try */
    if (!work->ours.is_as_seen(work->adding.relied_on)) {
        return false;
    }
    saved->status = status_of(work->arrivals->commit(&work->left));
    work->arrived = saved->status == Status::Ok;
    if (work->left.count != 0U) { /* something was not put back: the user has to hear of it */
        saved->status = Status::Failed;
    }
    return work->arrived;
}

Change
worked_out(const Library& library, const Loaded& now, const std::shared_ptr<Work>& work) {
    work->arrivals.reset();
    work->ours = Ours();
    work->left = dsd_app_import_left();
    if (std::any_of(std::begin(kOrder), std::end(kOrder), [&now](Store store) { return unreadable(now, store); })) {
        return only(Status::CannotRead);
    }
    Status status = work->ours.read(now);
    if (status == Status::Ok) {
        work->adding = work_out(work->backup, work->ours.holding());
        work->adding.told.mark = now.mark;
        if (work->agreed == nullptr || work->adding.told.status != Status::Ok) {
            return only(work->adding.told.status);
        }
        if (!same_plan(*work->agreed, work->adding.told)) {
            return only(Status::Clash);
        }
        work->arrivals.reset(new Arrivals(work->backup, work->adding, work->ours));
        status = work->arrivals->stage(library);
    }
    if (status != Status::Ok) {
        return only(status);
    }
    Change out = only(Status::Ok);
    out.writes = writes_of(now, *work);
    if (!work->adding.told.is_empty()) {
        out.condition = [work](Saved* saved) { return arrive(work.get(), saved); };
        out.finish = []() { return true; }; /* also when there are only files */
    }
    return out;
}

/* Waits a moment for another try. False when the time is up by then. */
bool
has_paused(std::uint64_t until_ns) {
    const std::uint64_t now_ns = dsd_realtime_mono_ns();
    if (now_ns < until_ns) {
        dsd_sleep_ns(std::min(kPauseNs, until_ns - now_ns));
    }
    return dsd_realtime_mono_ns() < until_ns;
}

/* How many records that came in are among the rows of @p store: one that is in place has them all, any other none. */
std::size_t
count_in(const Loaded& now, const Work& work, Store store) {
    const std::vector<Fate>& fates = work.adding.of(store);
    const auto first = std::find_if(fates.begin(), fates.end(), [](Fate fate) { return fate != Fate::Here; });
    if (first == fates.end()) {
        return 0;
    }
    const Row& row = work.backup.of(store)[static_cast<std::size_t>(first - fates.begin())];
    const Text& uid = work.adding.ids[static_cast<std::size_t>(store)].at(row.uid);
    return find_row(now.at(store).stored.rows, store, uid) != nullptr ? AddPlan::added(fates) : 0;
}

} // namespace

AddPlan
Library::plan_add(const Backup& backup) {
    AddPlan out;
    out.status = may_change_imports();
    if (out.status != Status::Ok) {
        return out;
    }
    const Saved asked = guarded([&]() {
        const std::uint64_t until = deadline_in(std::max(m_wait_ms, kAddingWaitMs));
        const std::shared_ptr<Work> work = std::make_shared<Work>(backup.holding);
        Saved done;
        do {
            done.status = refresh(m_loaded.get(), until); /* not load(), which saves missing ids */
            if (done.status == Status::Ok) {
                done = worked_out(*this, *m_loaded, work).saved;
            }
        } while (done.status == Status::Busy && has_paused(until));
        if (done.status == Status::Ok) {
            out = std::move(work->adding.told);
        }
        return done;
    });
    out.status = asked.status;
    return out;
}

AddedAll
Library::add_all(const Backup& backup, const AddPlan& agreed) {
    AddedAll out;
    out.status = may_change_imports();
    if (out.status != Status::Ok) {
        return out;
    }
    std::shared_ptr<Work> work;
    Saved saved = guarded([&]() {
        work = std::make_shared<Work>(backup.holding);
        work->agreed = &agreed;
        const std::string mark = agreed.mark;
        const std::uint64_t until = deadline_in(std::max(m_wait_ms, kAddingWaitMs));
        Saved done;
        do {
            done = Saved();
            done.status = load(); /* which saves the ids that records here lack: what comes in can name them */
            if (done.status == Status::Ok) {
                done = commit(m_loaded.get(), until, &mark,
                              [this, &work](const Loaded& now) { return worked_out(*this, now, work); });
            }
        } while (done.status == Status::Busy && has_paused(until));
        return done;
    });
    /* Nothing from here on asks for memory: what is in is said in any case. */
    out.status = saved.status;
    out.kept_as = std::move(saved.kept_as);
    if (!work) {
        return out;
    }
    out.left = work->left;
    if (work->arrived) {
        out.profiles = count_in(*m_loaded, *work, Store::Profiles);
        out.systems = count_in(*m_loaded, *work, Store::Systems);
        out.scan_lists = count_in(*m_loaded, *work, Store::ScanLists);
    }
    if (work->arrived || out.status == Status::Ok || out.status == Status::Clash) {
        out.plan = std::move(work->adding.told);
    }
    return out;
}

} // namespace dsd_library
