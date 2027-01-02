// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_owners.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_change.h"
#include "library_commit.h"
#include "library_made.h"
#include "library_merge.h"
#include "library_references.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

constexpr const char* kProfilePrefix = DSD_MANAGED_PROFILE;

/* @p change of the record @p uid from @p before to @p next, unless that does not go together with others or with its
   files. */
Change
checked(const Loaded& now, Store store, const Text& uid, const Fields& before, const Fields& next,
        const std::shared_ptr<Picks>& files, Change change) {
    const Verdict verdict = judge(now, store, uid, before, next);
    if (verdict.status != Status::Ok) {
        Change out = only(verdict.status, uid);
        out.saved.message = verdict.message;
        return out;
    }
    change.condition = files_as_picked(store, before, next, files);
    return change;
}

/* @p present is not what an edit began with. */
Change
clash_with(const Row& present, std::vector<Clash> clashes) {
    Change out = only_clashes(std::move(clashes), present.uid);
    out.saved.present = present;
    return out;
}

/* A record on its way, with the id it is to have. */
struct Draft {
    Text uid;
    Fields fields;
};

/* Whether all of @p drafts are there already, as they would be saved: an add that is said again. */
bool
all_there(const Loaded& now, Store store, const std::vector<Draft>& drafts) {
    for (const Draft& draft : drafts) {
        const Row* const present = find_row(now.at(store).stored.rows, store, draft.uid);
        Fields fields = draft.fields;
        settle(store, Fields(), draft.fields, &fields);
        if (present == nullptr || !differing_fields(store, fields, present->fields).empty()) {
            return false;
        }
    }
    return true;
}

Change
added(const Loaded& now, Store store, const std::vector<Draft>& drafts, const std::vector<PickedFile>& files) {
    if (unreadable(now, store)) {
        return only(Status::CannotRead);
    }
    const std::shared_ptr<Picks> picks = std::make_shared<Picks>(files);
    std::vector<Row> rows = now.at(store).stored.rows;
    std::vector<std::pair<Text, std::function<bool(Saved*)>>> conditions;
    for (const Draft& draft : drafts) {
        const Row* const present = find_row(now.at(store).stored.rows, store, draft.uid);
        if (present != nullptr) {
            return clash_with(*present, clashes_of(store, {u"uid"}, Fields()));
        }
        Row row;
        row.mark = now.mark;
        row.uid = draft.uid;
        row.fields = draft.fields;
        settle(store, Fields(), draft.fields, &row.fields);
        row.fields[u"uid"] = text_json(draft.uid);
        const Change change = checked(now, store, draft.uid, Fields(), row.fields, picks, only(Status::Ok));
        if (change.saved.status != Status::Ok) {
            return change;
        }
        if (change.condition) {
            conditions.emplace_back(draft.uid, change.condition);
        }
        rows.push_back(std::move(row));
    }
    (void)give_ids(store, &rows, rows.size() - 1); /* what comes last gives way */
    Change out = write_rows(store, std::move(rows), drafts.size() == 1 ? drafts.front().uid : Text());
    if (!conditions.empty()) {
        out.condition = [conditions](Saved* saved) {
            return std::all_of(conditions.begin(), conditions.end(), [saved](const auto& condition) {
                const bool holds = condition.second(saved);
                saved->uid = holds ? saved->uid : condition.first;
                return holds;
            });
        };
    }
    return out;
}

/* What an edit makes of the record that is stored now. */
struct Edited {
    /* Not Ok, or without a record: there is nothing to write. */
    Saved saved;
    const Row* present = nullptr;
    Fields fields;
    std::function<bool(Saved*)> condition;
};

Edited
edited(const Loaded& now, Store store, const Row& opened, const Fields& draft, const std::vector<PickedFile>& files,
       bool insists = false, const Row* seen = nullptr) {
    const auto answer = [&opened](Change change) {
        Edited out;
        out.saved = std::move(change.saved);
        out.saved.uid = opened.uid;
        return out;
    };
    if (unreadable(now, store)) {
        return answer(only(Status::CannotRead));
    }
    const Row* const present = find_row(now.at(store).stored.rows, store, opened.uid);
    if (present == nullptr) {
        return answer(not_there(now, store, Status::Deleted));
    }
    Merged merged = seen != nullptr ? put_over(store, opened.fields, draft, seen->fields, present->fields)
                                    : merge(store, opened.fields, draft, present->fields, insists);
    if (!merged.clashes.empty()) {
        Edited out = answer(clash_with(*present, std::move(merged.clashes)));
        out.saved.replaced = put_over(store, opened.fields, draft, present->fields, present->fields).replaced;
        return out;
    }
    const std::shared_ptr<Picks> picks = std::make_shared<Picks>(files);
    if (merged.changes.empty()) {
        Edited out = answer(only(Status::Ok));
        const auto condition = files_as_picked(store, present->fields, present->fields, picks);
        if (condition) { /* nothing is written, so nothing needs the lock */
            (void)condition(&out.saved);
        }
        return out;
    }
    Change change = checked(now, store, opened.uid, present->fields, merged.fields, picks, only(Status::Ok));
    Edited out = answer(change);
    if (out.saved.status == Status::Ok) {
        out.present = present;
        out.fields = std::move(merged.fields);
        out.condition = std::move(change.condition);
    }
    return out;
}

/* All of @p edits of saved systems, each that can be; what became of it in @p each. */
Change
all_edited(const Loaded& now, const std::vector<RecordEdit>& edits, std::vector<Saved>* each) {
    const Store store = Store::Systems;
    each->clear();
    if (unreadable(now, store)) {
        return only(Status::CannotRead);
    }
    Loaded next = now;
    std::vector<Row>& rows = next.at(store).stored.rows;
    bool changed = false;
    for (const RecordEdit& edit : edits) {
        Edited one = edited(next, store, edit.opened, edit.draft, {});
        /* No file was picked, so what it asks for is that each new one is the user's own: nothing that waits for the
           lock. */
        if (one.present != nullptr && (!one.condition || one.condition(&one.saved))) {
            rows[static_cast<std::size_t>(one.present - rows.data())].fields = std::move(one.fields);
            changed = true;
        }
        each->push_back(std::move(one.saved));
    }
    return changed ? write_rows(store, std::move(rows), Text()) : only(Status::Ok);
}

/* Why the saved system @p uid cannot go yet: scan lists need it that are not among @p agreed. */
Saved
needed(const Loaded& now, const Text& uid, const std::vector<Text>& agreed) {
    Saved out;
    out.status = unreadable(now, Store::ScanLists) ? Status::CannotRead : Status::Ok;
    out.uid = uid;
    std::vector<ListUser> users = lists_with(now.at(Store::ScanLists).stored.rows, uid);
    if (std::any_of(users.begin(), users.end(), [&agreed](const ListUser& user) {
            return std::find(agreed.begin(), agreed.end(), user.uid) == agreed.end();
        })) {
        out.status = Status::InUse;
        out.users = std::move(users);
    }
    return out;
}

/* Adds the files that an -i among the typed options of a start of @p system opens. */
void
add_typed_inputs(const dsd_session::SystemInput& system, const dsd_session::StartPrefs& prefs,
                 std::vector<std::string>* played) {
    const std::vector<Text> files = dsd_session::typed_input_files(system, prefs);
    std::transform(files.begin(), files.end(), std::back_inserter(*played), dsd_session::c_text);
}

/* The fields of a record that say how a start of it goes. */
Fields
start_fields(const UsedRecord& used) {
    Fields out = used.row.fields;
    out.erase(u"lastHeard");
    for (auto field = out.begin(); used.store == Store::Settings && field != out.end();) {
        const bool is_other = field->first.compare(0, 7, u"listen/") == 0 || field->first.compare(0, 3, u"rr/") == 0
                              || is_of_making(field->first);
        field = is_other ? out.erase(field) : std::next(field);
    }
    return out;
}

Change
removed(const Loaded& now, Store store, const Row& opened, const std::vector<Text>& agreed) {
    if (unreadable(now, store)) {
        return only(Status::CannotRead);
    }
    const Row* const present = find_row(now.at(store).stored.rows, store, opened.uid);
    if (present == nullptr) {
        return not_there(now, store, Status::Ok);
    }
    std::vector<Row> rows = now.at(store).stored.rows;
    const auto end =
        std::remove_if(rows.begin(), rows.end(), [&opened](const Row& row) { return row.uid == opened.uid; });
    if (rows.end() - end > 1) { /* only profiles: the others get ids of their own when they are read */
        return only(Status::SameId, opened.uid);
    }
    rows.erase(end, rows.end());
    std::vector<Text> theirs = differing_fields(store, opened.fields, present->fields);
    theirs.erase(std::remove(theirs.begin(), theirs.end(), u"lastHeard"), theirs.end());
    if (!theirs.empty()) {
        return clash_with(*present, clashes_of(store, theirs, present->fields));
    }
    if (store == Store::Systems) {
        Change stays = only(Status::Ok);
        stays.saved = needed(now, opened.uid, agreed);
        if (stays.saved.status != Status::Ok) {
            return stays;
        }
    }
    Change out = write_rows(store, std::move(rows), Text());
    if (store == Store::Profiles) {
        const Status status = judge_removal(now, opened.uid);
        if (status != Status::Ok) {
            return only(status, opened.uid);
        }
        /* What sessions use: a profile by the reference they began with, which each save of it replaces, or a file that was
           made for it. */
        const std::string uid = dsd_session::c_text(opened.uid);
        std::vector<std::string> used = {now.dir + "/decryption/" + uid, kProfilePrefix + uid};
        const auto add = [&used](const Value& reference) {
            used.push_back(kProfilePrefix + dsd_session::c_text(text_of(reference)));
        };
        add(value_in(present->fields, u"runtimeRef"));
        const auto compiled = present->fields.find(u"compiled");
        if (compiled != present->fields.end()) {
            add(value_in(members_of(compiled->second), u"decryptionProfileRef"));
        }
        const auto past = present->fields.find(u"pastRuntimeRefs");
        if (past != present->fields.end()) {
            for (const Json& reference : elements_of(past->second)) {
                add(value_of(reference));
            }
        }
        out.condition = [used](Saved* saved) {
            std::vector<const char*> paths;
            std::transform(used.begin(), used.end(), std::back_inserter(paths),
                           [](const std::string& path) { return path.c_str(); });
            if (dsd_managed_in_use(paths.data(), paths.size()) != 0) {
                saved->status = Status::InUse;
                saved->used_by = dsd_managed_refusal();
            }
            return saved->status == Status::Ok;
        };
    }
    return out;
}

/* Saves the ids that were given to the records and entries of @p store, or says that they do not last. */
void
save_ids(Loaded* loaded, std::uint64_t deadline_ns, Store store) {
    const auto due = [store](const Loaded& now) {
        const LoadedStore& content = now.at(store);
        return !now.read_only && content.stored.state == StoredRows::State::Whole
               && (content.given.records || content.given.entries);
    };
    if (!due(*loaded)) {
        return;
    }
    const Saved saved = guarded([&]() {
        return commit(loaded, deadline_ns, nullptr, [&](const Loaded& now) {
            return due(now) ? write_rows(store, now.at(store).stored.rows, Text()) : only(Status::Ok);
        });
    });
    if (saved.status != Status::Ok) {
        LOG_WARN("WARNING: Library: missing ids could not be saved; they are others the next time\n");
    }
}

} // namespace

constexpr unsigned Library::kWaitMs;

Library::Library(unsigned wait_ms) : m_loaded(new Loaded), m_wait_ms(wait_ms) {}

Library::~Library() = default;

Status
Library::load() {
    const std::uint64_t until = deadline_in(m_wait_ms);
    try {
        const Status status = refresh(m_loaded.get(), until);
        if (status != Status::Ok) {
            return status;
        }
        save_ids(m_loaded.get(), until, Store::Systems);
        save_ids(m_loaded.get(), until, Store::ScanLists);
        return m_loaded->status;
    } catch (const std::exception& error) {
        LOG_ERROR("Library: it cannot be read now: %s\n", error.what());
    }
    forget(m_loaded.get());
    return Status::CannotRead;
}

bool
Library::changed(bool read_again) const {
    try {
        return files_changed(*m_loaded, read_again);
    } catch (const std::exception&) {
        return true; /* load() says what is wrong */
    }
}

Status
Library::reading() const {
    return m_loaded->last;
}

Status
Library::may_change() const {
    return m_loaded->status != Status::Ok ? m_loaded->last : m_loaded->read_only ? Status::ReadOnly : Status::Ok;
}

std::uint64_t
Library::revision() const {
    return m_loaded->revision;
}

const std::string&
Library::mark() const {
    return m_loaded->mark;
}

StoredRows::State
Library::state(Store store) const {
    return m_loaded->at(store).stored.state;
}

const std::vector<Row>&
Library::rows(Store store) const {
    return m_loaded->at(store).stored.rows;
}

const Row*
Library::find(Store store, const Text& uid) const {
    return find_row(rows(store), store, uid);
}

Saved
Library::add(Store store, const Row& draft, const std::vector<PickedFile>& files) {
    return guarded([&]() { return add(store, std::vector<Row>(1, draft), files, nullptr, nullptr); });
}

Saved
Library::add(Store store, const std::vector<Row>& drafts, const std::vector<PickedFile>& files, const Check& check,
             std::vector<Text>* uids) {
    if (store == Store::Settings) {
        return Saved();
    }
    return guarded([&]() {
        std::vector<Draft> next;
        std::transform(drafts.begin(), drafts.end(), std::back_inserter(next),
                       [](const Row& draft) { return Draft{draft.uid.empty() ? new_id() : draft.uid, draft.fields}; });
        if (uids != nullptr) {
            uids->clear();
            std::transform(next.begin(), next.end(), std::back_inserter(*uids), [](const Draft& d) { return d.uid; });
        }
        const std::string from = drafts.empty() ? std::string() : drafts.front().mark;
        Saved out;
        if (next.empty()) {
            out.status = Status::Ok;
            return out;
        }
        if (std::any_of(drafts.begin(), drafts.end(), [&from](const Row& draft) { return draft.mark != from; })) {
            out.status = Status::OtherLibrary;
            return out;
        }
        std::vector<Text> ids;
        std::transform(next.begin(), next.end(), std::back_inserter(ids), [](const Draft& d) { return d.uid; });
        std::sort(ids.begin(), ids.end());
        const auto twice = std::adjacent_find(ids.begin(), ids.end());
        if (twice != ids.end()) {
            LOG_ERROR("Library: nothing is added: two new records have one id\n");
            return only_clashes(clashes_of(store, {u"uid"}, Fields()), *twice).saved;
        }
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &from, [&](const Loaded& now) {
            if (all_there(now, store, next)) {
                return only(Status::Ok, next.size() == 1 ? next.front().uid : Text());
            }
            return !check || check(*this) ? added(now, store, next, files) : only(Status::Clash);
        });
    });
}

Saved
Library::save(Store store, const Row& opened, const Fields& draft, const std::vector<PickedFile>& files,
              const Check& check, bool insists, const Row* seen) {
    return guarded([&]() {
        const Row row = copy_of(opened);
        const Row theirs = seen != nullptr ? copy_of(*seen) : Row();
        Fields edit = draft;
        if (store != Store::Settings) {
            edit.erase(u"uid");
        }
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &row.mark, [&](const Loaded& now) {
            if (check && !check(*this)) {
                return only(Status::Clash, row.uid);
            }
            Edited next = edited(now, store, row, edit, files, insists, seen != nullptr ? &theirs : nullptr);
            Change out = next.present != nullptr ? write_record(now, store, *next.present, std::move(next.fields))
                                                 : only(Status::Ok);
            out.saved = std::move(next.saved);
            out.condition = std::move(next.condition);
            return out;
        });
    });
}

SavedAll
Library::save_all(Store store, const std::vector<RecordEdit>& edits, const Check& check) {
    SavedAll out;
    if (store != Store::Systems) {
        return out;
    }
    Saved saved = guarded([&]() {
        const Text id = u"uid";
        std::vector<RecordEdit> all = edits;
        std::for_each(all.begin(), all.end(), [&id](RecordEdit& edit) { edit.draft.erase(id); });
        const std::string from = all.empty() ? std::string() : all.front().opened.mark;
        Saved done;
        if (all.empty()
            || std::any_of(all.begin(), all.end(), [&from](const RecordEdit& e) { return e.opened.mark != from; })) {
            done.status = all.empty() ? Status::Ok : Status::OtherLibrary;
            return done;
        }
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &from, [&](const Loaded& now) {
            return !check || check(*this) ? all_edited(now, all, &out.each) : only(Status::Clash);
        });
    });
    out.status = saved.status;
    out.kept_as = std::move(saved.kept_as); /* nothing asks for memory once it is saved */
    if (out.status != Status::Ok && out.status != Status::MaybeSaved) {
        out.each.clear();
    }
    return out;
}

Saved
Library::remove(Store store, const Row& opened, const std::vector<Text>& agreed) {
    if (store == Store::Settings || opened.uid.empty()) {
        return Saved();
    }
    return guarded([&]() {
        const Row row = copy_of(opened);
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &row.mark,
                      [&](const Loaded& now) { return removed(now, store, row, agreed); });
    });
}

Saved
Library::start_holds(const std::vector<UsedRecord>& used) {
    return guarded([&]() {
        Saved out;
        out.status = refresh(m_loaded.get(), deadline_in(m_wait_ms));
        for (auto record = used.begin(); out.status == Status::Ok && record != used.end(); ++record) {
            const Row* const now = find(record->store, record->row.uid);
            out.uid = record->row.uid;
            out.store = record->store;
            if (record->row.mark != mark()) {
                out.status = Status::OtherLibrary;
            } else if (state(record->store) != StoredRows::State::Whole) {
                out.status = Status::CannotRead;
            } else if (now == nullptr) {
                out.status = Status::Deleted;
            } else if (start_fields({record->store, *now}) != start_fields(*record)) {
                out.status = Status::Clash;
            }
        }
        if (out.status == Status::Clash || out.status == Status::Deleted) {
            out.message.id = dsd_session::MessageId::LibraryStartChanged;
        }
        return out;
    });
}

bool
Library::recording_protection(const Pairing& data, RecordingProtection* out) {
    try {
        RecordingProtection next;
        if (refresh(m_loaded.get(), deadline_in(m_wait_ms)) != Status::Ok
            || owners(data, OwnerUse::SystemsAndSettings) != Owners::Certain) {
            return false;
        }
        const StoredSettings settings = read_settings(rows(Store::Settings).front().fields);
        dsd_session::StartPrefs prefs;
        prefs.extra_args = settings.extra_args;
        add_typed_inputs(dsd_session::SystemInput(), prefs, &next.played); /* a start of no saved system */
        for (const Row& row : rows(Store::Systems)) {
            const StoredSystem system = read_system(row.fields);
            /* One that was switched to a receiver keeps the path, and does not play it. */
            if (system.source == u"file" && !system.file_path.empty()) {
                next.played.push_back(dsd_session::c_text(system.file_path));
            }
            add_typed_inputs(system_input(system), prefs, &next.played);
        }
        next.limit = std::int64_t{std::max(settings.recording_limit_mb, 0)} * 1000000;
        *out = std::move(next);
        return true;
    } catch (const std::exception& error) {
        LOG_ERROR("Library: what the storage limit has to know cannot be told now: %s\n", error.what());
    }
    return false;
}

std::string
loose_name(const std::string& path) {
#ifdef _WIN32
    const std::size_t end = path.find_last_of("/\\");
#else
    const std::size_t end = path.rfind('/');
#endif
    std::string out;
    for (const char c : path.substr(end == std::string::npos ? 0 : end + 1)) {
        if (static_cast<unsigned char>(c) < 0x80U) {
            out += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        } else if (out.empty() || out.back() != '\x7F') {
            out += '\x7F';
        }
    }
    return out;
}

std::set<std::string>
loose_names(const RecordingProtection& protection) {
    std::set<std::string> names;
    for (const std::string& path : protection.played) {
        std::array<char, 4096> opened = {};
        if (dsd_path_expand_user(path.c_str(), opened.data(), opened.size()) == 0
            && dsd_path_is_absolute(opened.data()) == 0) {
            names.insert(loose_name(opened.data()));
        }
    }
    return names;
}

} // namespace dsd_library
