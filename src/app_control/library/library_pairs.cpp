// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The two files of a RadioReference system put into the shared imports by the terminal.
 *
 * What is there is read, then the names or the pair to go over are chosen, then one change is made of it. Nothing is
 * reserved in between: the commit compares, and when it says that something else came, all of it is decided again on
 * what is there by then.
 */

#include <dsd-neo/app_control/library_pairs.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <exception>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "library_change.h"
#include "library_wait.h"

using dsd_library::Library;
using dsd_library::Status;

namespace {

/* How often another program may be faster. */
constexpr int kTries = 8;
constexpr int kNumbers = 9999;

using Outcome = dsd_app_library_pair_outcome;
using Result = dsd_app_library_pair_result;
using ChangePtr = std::unique_ptr<dsd_app_import_change, decltype(&dsd_app_import_change_free)>;
using NamesPtr = std::unique_ptr<dsd_app_import_names, decltype(&dsd_app_import_names_free)>;

/* The talkgroup list first, as everywhere here. */
constexpr std::size_t kHalves = 2;
constexpr const char* kKinds[kHalves] = {"group", "chan"};
constexpr const char* kEndings[kHalves] = {" group.csv", " chan.csv"};
using Entries = std::array<const dsd_app_import_entry*, kHalves>;

class ImportList {
  public:
    ImportList() = default;

    ~ImportList() { dsd_app_import_list_free(&m_list); }

    ImportList(const ImportList&) = delete;
    ImportList& operator=(const ImportList&) = delete;

    dsd_app_imports_answer
    read() {
        dsd_app_import_list_free(&m_list);
        return dsd_app_import_list_read(&m_list);
    }

    const dsd_app_import_entry*
    begin() const {
        return m_list.entries;
    }

    const dsd_app_import_entry*
    end() const {
        return m_list.entries + m_list.count;
    }

  private:
    dsd_app_import_list m_list = {};
};

void
refuse(Result* result, Outcome outcome) {
    result->outcome = outcome;
    (void)DSD_SNPRINTF(result->refusal, sizeof result->refusal, "%s", dsd_managed_refusal());
}

/* ---- The change ---- */

ChangePtr
change_begin(Result* result) {
    ChangePtr change(nullptr, dsd_app_import_change_free);
    if (dsd_managed_take_slot(dsd_library::deadline_in(dsd_library::terminal_wait_ms())) == 0) {
        refuse(result, DSD_APP_LIBRARY_PAIR_NOT_NOW);
        return change;
    }
    change.reset(dsd_app_import_change_new());
    if (!change) {
        refuse(result, dsd_managed_refusal()[0] != '\0' ? DSD_APP_LIBRARY_PAIR_NOT_NOW : DSD_APP_LIBRARY_PAIR_FAILED);
    }
    return change;
}

void
answer(Result* result, dsd_app_import_outcome outcome) {
    switch (outcome) {
        case DSD_APP_IMPORT_CHANGE_DONE: result->outcome = DSD_APP_LIBRARY_PAIR_DONE; break;
        case DSD_APP_IMPORT_CHANGE_NOT_NOW: refuse(result, DSD_APP_LIBRARY_PAIR_NOT_NOW); break;
        case DSD_APP_IMPORT_CHANGE_CHANGED:
        case DSD_APP_IMPORT_CHANGE_TAKEN: result->outcome = DSD_APP_LIBRARY_PAIR_CHANGED; break;
        default: result->outcome = DSD_APP_LIBRARY_PAIR_FAILED; break;
    }
}

/* ---- The earlier import ---- */

/* Where a backslash can be in a name it separates nothing. */
#ifdef _WIN32
constexpr const char* kSeparators = "/\\";
#else
constexpr const char* kSeparators = "/";
#endif

std::string
leaf_of(const std::string& path) {
    return path.substr(path.find_last_of(kSeparators) + 1);
}

/* The number of @p name as an import of @p stem writes it before the ending: 1 for none, 0 when it is another name. */
int
number_of(const std::string& name, const std::string& stem) {
    if (name.compare(0, stem.size(), stem) != 0) {
        return 0;
    }
    const std::string rest = name.substr(stem.size());
    if (rest.empty()) {
        return 1;
    }
    int number = 0;
    if (rest.size() < 4 || rest.compare(0, 2, " (") != 0 || rest.back() != ')'
        || dsd_parse_int_strict(rest.substr(2, rest.size() - 3).c_str(), 10, 2, kNumbers, &number) != 0) {
        return 0;
    }
    return rest == " (" + std::to_string(number) + ")" ? number : 0;
}

/* Whether @p entry is what @p half is about: a file of its kind, from the same sites. Only a list that names each site
   by an id of its own proves that. */
bool
is_of(const dsd_app_import_entry& entry, const dsd_app_library_half& half) {
    const dsd_rr_provenance& stored = entry.record.rr;
    const dsd_rr_provenance& wanted = half.record->rr;
    return entry.state == DSD_APP_IMPORT_VALID && std::string(stored.kind) == wanted.kind && stored.sid == wanted.sid
           && dsd_rr_site_ids_complete(wanted.site_ids, nullptr) == 1
           && std::string(stored.site_ids) == wanted.site_ids;
}

/* What of a stored half goes in again: its bytes, with a record that starts the system as the new import does. */
struct Kept {
    std::string text;
    std::string why_not; /* it could not be copied */
    dsd_import_record record = {};
};

enum class Stays { Yes, No, Changed, NotCopied };

/* The bytes of @p entry, which is the file that was listed, however many there are. @p kept has them, or why not. */
Stays
copy_text(const dsd_app_import_entry& entry, Kept* kept) {
    dsd_file_mark_t mark;
    const std::unique_ptr<std::FILE, int (*)(std::FILE*)> in(dsd_fopen_existing_regular_file(entry.path, "rb"),
                                                             std::fclose);
    if (!in && errno == ENOENT) {
        return Stays::Changed; /* somebody took it away since */
    }
    if (!in || dsd_file_stream_mark(in.get(), &mark) != 0) {
        kept->why_not = std::strerror(errno);
        return Stays::NotCopied;
    }
    if (dsd_file_mark_same(&mark, &entry.seen.file) != 1) {
        return Stays::Changed;
    }
    std::string& text = kept->text;
    if (mark.identity.size < 0 || static_cast<std::uint64_t>(mark.identity.size) > text.max_size()) {
        kept->why_not = std::strerror(EFBIG);
        return Stays::NotCopied;
    }
    text.resize(static_cast<std::size_t>(mark.identity.size));
    errno = EIO;
    if (std::fread(&text[0], 1, text.size(), in.get()) == text.size()) {
        return Stays::Yes;
    }
    kept->why_not = std::strerror(errno);
    return std::ferror(in.get()) != 0 ? Stays::NotCopied : Stays::Changed;
}

/* Whether @p entry, for which @p half has no text, can stay in use; then @p kept is what is to be put over it. What is
   asked and what is read has to be the very file that was listed: another one can have been there for a moment, and the
   commit sees only what is there by then. */
Stays
can_stay(const dsd_app_library_pair& pair, const dsd_app_library_half& half, const dsd_app_import_entry& entry,
         Kept* kept) {
    dsd_rr_provenance now;
    dsd_app_import_marks marks;
    const dsd_rr_provenance& wanted = half.record->rr;
    if (!pair.may_keep
        || dsd_app_import_half_usable(entry.path, wanted.kind, wanted.sid, wanted.site_ids, pair.protocol, &now, &marks)
               != 1) {
        return Stays::No;
    }
    if (dsd_file_mark_same(&marks.csv, &entry.seen.file) != 1
        || dsd_file_mark_same(&marks.sidecar, &entry.seen.record) != 1) {
        return Stays::Changed;
    }
    const Stays copied = copy_text(entry, kept);
    if (copied != Stays::Yes) {
        return copied; /* it can be used, so another import beside it would be the wrong answer */
    }
    kept->record = entry.record;
    kept->record.rr.recipe = wanted.recipe;
    return Stays::Yes;
}

/* Whether the file of @p entry has the bytes of @p half. One that cannot be read now has others. */
bool
has_text_of(const dsd_app_import_entry& entry, const dsd_app_library_half& half) {
    Kept there;
    return copy_text(entry, &there) == Stays::Yes && there.text == std::string(half.text, half.len);
}

/* The import that @p pair is once more: both files of the lowest number that has them, or none. In a program that works on
   a library one text alone is also the file of its kind that has no other half and the same bytes, or each import would
   be another saved system. An earlier pair goes first, also when its other half can stay no more: the text gets a new
   name then, and is another saved system. */
Entries
find_earlier(const ImportList& all, const dsd_app_library_pair& pair) {
    std::map<int, Entries> found;
    std::array<char, DSD_APP_IMPORT_PATH_MAX> clean = {};
    dsd_app_import_names_clean(pair.stem, clean.data()); /* as it was written */
    const dsd_app_library_half* const halves[kHalves] = {&pair.group, &pair.chan};
    for (const dsd_app_import_entry& entry : all) {
        const std::string name = leaf_of(entry.path);
        for (std::size_t i = 0; pair.may_replace && i < kHalves; i++) {
            const std::string ending = kEndings[i];
            if (name.size() > ending.size() && name.compare(name.size() - ending.size(), ending.size(), ending) == 0
                && is_of(entry, *halves[i])) {
                const int number = number_of(name.substr(0, name.size() - ending.size()), clean.data());
                if (number != 0) {
                    found[number][i] = &entry;
                }
            }
        }
    }
    const auto both = std::find_if(found.begin(), found.end(), [](const std::pair<const int, Entries>& one) {
        return one.second[0] != nullptr && one.second[1] != nullptr;
    });
    if (both != found.end()) {
        return both->second;
    }
    const std::size_t half = pair.group.text != nullptr ? 0 : 1;
    const bool is_alone = halves[1 - half]->text == nullptr && dsd_app_library_source() == DSD_APP_LISTS_LIBRARY;
    const auto same = std::find_if(found.begin(), found.end(), [&](const std::pair<const int, Entries>& one) {
        return is_alone && one.second[half] != nullptr && has_text_of(*one.second[half], *halves[half]);
    });
    return same != found.end() ? same->second : Entries{};
}

/* ---- Names ---- */

/* The outcome of a list that was not read. */
Outcome
no_list(dsd_app_imports_answer listed) {
    return listed == DSD_APP_IMPORTS_BUSY ? DSD_APP_LIBRARY_PAIR_NOT_NOW : DSD_APP_LIBRARY_PAIR_NO_IMPORTS;
}

/* Hands every file that a record of the library names to @p names. A library that is not there names none. */
Outcome
add_names(dsd_app_import_names* names) {
    Library library(dsd_library::terminal_wait_ms());
    Status loaded = library.load();
    if (loaded == Status::Busy) { /* once is no news for the user */
        loaded = library.load();
    }
    if (loaded == Status::Absent) {
        return DSD_APP_LIBRARY_PAIR_DONE;
    }
    if (loaded != Status::Ok) {
        return loaded == Status::Busy ? DSD_APP_LIBRARY_PAIR_NOT_NOW : DSD_APP_LIBRARY_PAIR_NO_LIBRARY;
    }
    const Status added = library.add_names(names);
    return added == Status::Ok           ? DSD_APP_LIBRARY_PAIR_DONE
           : added == Status::CannotRead ? DSD_APP_LIBRARY_PAIR_NO_LIBRARY
                                         : DSD_APP_LIBRARY_PAIR_FAILED;
}

/* ---- Installing ---- */

/* Where the two files go, and what goes there. */
struct Placed {
    /* What each goes over, in one of the lists: null where nothing is. */
    Entries there = {};
    /* Records without a file: a new import goes over such a one, and it takes no name. */
    std::vector<dsd_app_import_entry> left;
    std::array<Kept, kHalves> kept;
    std::array<bool, kHalves> stays = {{false, false}};
    std::array<dsd_app_import_wanted, kHalves> wanted = {};
};

std::array<const dsd_app_library_half*, kHalves>
halves_of(const dsd_app_library_pair& pair) {
    return {{&pair.group, &pair.chan}};
}

std::array<char*, kHalves>
paths_of(Result* result) {
    return {{result->group_path, result->chan_path}};
}

/* Puts @p pair over the earlier import @p there. No when a half of that would have to stay and cannot: it keeps its name
   for itself then, or the browser would load it with the new half. */
Stays
place_over(const dsd_app_library_pair& pair, const Entries& there, Placed* placed, Result* result) {
    const auto halves = halves_of(pair);
    for (std::size_t i = 0; i < kHalves; i++) {
        placed->stays[i] = halves[i]->text == nullptr && there[i] != nullptr;
        const Stays stays = placed->stays[i] ? can_stay(pair, *halves[i], *there[i], &placed->kept[i]) : Stays::Yes;
        if (stays != Stays::Yes) {
            if (stays == Stays::NotCopied) {
                (void)DSD_SNPRINTF(result->refusal, sizeof result->refusal, "%s", placed->kept[i].why_not.c_str());
            }
            placed->stays = {{false, false}};
            return stays;
        }
    }
    placed->there = there;
    for (std::size_t i = 0; i < kHalves; i++) {
        (void)DSD_SNPRINTF(paths_of(result)[i], DSD_APP_IMPORT_PATH_MAX, "%s",
                           there[i] != nullptr ? there[i]->path : "");
    }
    return Stays::Yes;
}

/* Puts @p stem at two paths that nothing has. */
Outcome
place_new(const char* stem, Placed* placed, Result* result) {
    dsd_app_import_names* read = nullptr;
    const dsd_app_imports_answer listed = dsd_app_import_names_read(&read);
    const NamesPtr names(read, dsd_app_import_names_free);
    if (listed != DSD_APP_IMPORTS_READ) {
        return no_list(listed);
    }
    const Outcome added = add_names(names.get());
    if (added != DSD_APP_LIBRARY_PAIR_DONE) {
        return added;
    }
    switch (dsd_app_import_names_pair(names.get(), stem, result->group_path, result->chan_path)) {
        case 0: break;
        case DSD_APP_IMPORT_NAMES_TAKEN: return DSD_APP_LIBRARY_PAIR_NO_NAME;
        case DSD_APP_IMPORT_NAMES_TOO_LONG: return DSD_APP_LIBRARY_PAIR_TOO_LONG;
        default: return DSD_APP_LIBRARY_PAIR_NO_MEMORY;
    }
    placed->left.resize(kHalves);
    for (std::size_t i = 0; i < kHalves; i++) {
        if (dsd_app_import_read(paths_of(result)[i], &placed->left[i]) == DSD_APP_IMPORT_FILE_GONE) {
            placed->there[i] = &placed->left[i];
        }
    }
    return DSD_APP_LIBRARY_PAIR_DONE;
}

/* Has @p change do what @p placed says. */
dsd_app_import_outcome
put_all(dsd_app_import_change* change, const Placed& placed, Result* result) {
    for (std::size_t i = 0; i < kHalves; i++) {
        if (placed.wanted[i].text != nullptr) {
            const dsd_app_import_outcome outcome =
                dsd_app_import_put_record(change, paths_of(result)[i], placed.there[i], &placed.wanted[i]);
            if (outcome != DSD_APP_IMPORT_CHANGE_DONE) {
                return outcome;
            }
        }
    }
    return dsd_app_import_commit(change, &result->left);
}

/* Notes what @p change put in place. A file that it did put in and that cannot be looked up now is not one that was left
   out: the session would drop its list for that. */
void
note_installed(const dsd_app_import_change* change, const Placed& placed, Result* result) {
    dsd_app_import_seen* const seen[kHalves] = {&result->group_seen, &result->chan_seen};
    for (std::size_t i = 0; i < kHalves; i++) {
        if (placed.wanted[i].text == nullptr) {
            paths_of(result)[i][0] = '\0';
        } else if (dsd_app_import_installed(change, paths_of(result)[i], seen[i]) != 0) {
            result->not_told = 1;
        }
    }
    result->group_stays = placed.stays[0] ? 1 : 0;
    result->chan_stays = placed.stays[1] ? 1 : 0;
}

/* Where @p pair goes: over its earlier import, or to two names that nothing has. */
Outcome
choose_place(const ImportList& all, const dsd_app_library_pair& pair, Placed* placed, Result* result) {
    const Entries earlier = find_earlier(all, pair);
    switch (earlier[0] != nullptr || earlier[1] != nullptr ? place_over(pair, earlier, placed, result) : Stays::No) {
        case Stays::Yes: return DSD_APP_LIBRARY_PAIR_DONE;
        case Stays::Changed: return DSD_APP_LIBRARY_PAIR_CHANGED;
        case Stays::NotCopied: return DSD_APP_LIBRARY_PAIR_NOT_KEPT;
        default: return place_new(pair.stem, placed, result);
    }
}

/* Imports @p pair on what is there now. CHANGED: something else came, which another try finds. */
void
install_once(const dsd_app_library_pair& pair, Result* result) {
    ImportList all;
    const dsd_app_imports_answer listed = all.read();
    if (listed != DSD_APP_IMPORTS_READ) {
        refuse(result, no_list(listed));
        return;
    }
    Placed placed;
    const Outcome found = choose_place(all, pair, &placed, result);
    if (found == DSD_APP_LIBRARY_PAIR_NOT_KEPT) {
        result->outcome = found;
        return;
    }
    if (found != DSD_APP_LIBRARY_PAIR_DONE) {
        refuse(result, found);
        return;
    }
    if ((placed.stays[0] || placed.stays[1]) && pair.keep_refusal != nullptr) {
        result->outcome = DSD_APP_LIBRARY_PAIR_KEEP_REFUSED;
        return;
    }
    const auto halves = halves_of(pair);
    for (std::size_t i = 0; i < kHalves; i++) {
        const Kept& kept = placed.kept[i];
        placed.wanted[i].text = placed.stays[i] ? kept.text.c_str() : halves[i]->text;
        placed.wanted[i].len = placed.stays[i] ? kept.text.size() : halves[i]->len;
        placed.wanted[i].record = placed.stays[i] ? &kept.record : halves[i]->record;
    }
    const ChangePtr change = change_begin(result);
    if (!change) {
        return;
    }
    answer(result, put_all(change.get(), placed, result));
    if (result->outcome == DSD_APP_LIBRARY_PAIR_DONE) {
        note_installed(change.get(), placed, result);
    }
}

/* ---- New texts for what is there ---- */

/* A folder of the programs' own for one text, which goes with this. */
class Staging {
  public:
    Staging() {
        if (dsd_managed_staging_dir(m_dir.data(), m_dir.size()) != 0) {
            m_dir[0] = '\0';
        }
    }

    ~Staging() {
        if (m_dir[0] != '\0' && dsd_remove_tree(m_dir.data()) != 0) {
            LOG_WARN("WARNING: Imports: the temporary folder %s could not be removed\n", m_dir.data());
        }
    }

    Staging(const Staging&) = delete;
    Staging& operator=(const Staging&) = delete;

    /* "" when there is none. */
    const char*
    dir() const {
        return m_dir.data();
    }

  private:
    std::array<char, DSD_APP_IMPORT_PATH_MAX> m_dir = {};
};

/* The rows of @p file's new text, counted as a session would read them: it is written beside nothing. False when they
   cannot be. */
bool
count_rows(const dsd_app_library_renewal& file, dsd_csv_validation* counts) {
    const Staging staging;
    if (staging.dir()[0] == '\0') {
        return false;
    }
    const std::string path = std::string(staging.dir()) + "/text.csv";
    std::FILE* const fp = dsd_fopen_private(path.c_str(), "wb");
    bool written = fp != nullptr && std::fwrite(file.text, 1, file.len, fp) == file.len;
    written = fp != nullptr && std::fclose(fp) == 0 && written;
    if (!written) {
        return false;
    }
    return (std::string(file.record->kind) == kKinds[1] ? dsd_csv_validate_chan_file(path.c_str(), counts)
                                                        : dsd_csv_validate_group_file(path.c_str(), counts))
           == 0;
}

/* Has @p change put @p file in. @return DONE, or why not. */
Outcome
renew_one(const dsd_app_library_renewal& file, dsd_app_import_change* change, Result* result) {
    dsd_csv_validation counts = {0U, 0U, 0U};
    if (!count_rows(file, &counts) || counts.accepted == 0U) {
        return DSD_APP_LIBRARY_PAIR_UNUSABLE;
    }
    /* What the record says besides RadioReference's part is the user's, or about the rows. */
    dsd_import_record record = file.there->record;
    record.rr = *file.record;
    record.policy = file.policy;
    record.usable = static_cast<int>(counts.accepted);
    record.malformed = static_cast<int>(counts.skipped);
    const dsd_app_import_wanted wanted = {file.text, file.len, &record, nullptr};
    answer(result, dsd_app_import_put_record(change, file.there->path, file.there, &wanted));
    return result->outcome;
}

void
renew(const std::vector<dsd_app_library_renewal>& files, Result* result) {
    const ChangePtr change = change_begin(result);
    if (!change) {
        return;
    }
    for (const dsd_app_library_renewal& file : files) {
        const Outcome added = renew_one(file, change.get(), result);
        if (added != DSD_APP_LIBRARY_PAIR_DONE) {
            result->outcome = added;
            return;
        }
    }
    answer(result, dsd_app_import_commit(change.get(), &result->left));
}

/* Has @p work fill @p result, which says that it failed when there is too little memory. */
template <typename Work>
void
filled(Result* result, const Work& work) {
    *result = Result();
    result->outcome = DSD_APP_LIBRARY_PAIR_FAILED;
    try {
        work();
    } catch (const std::bad_alloc&) {
        LOG_ERROR("Imports: nothing was imported: out of memory\n");
        result->outcome = DSD_APP_LIBRARY_PAIR_NO_MEMORY;
    } catch (const std::exception& error) {
        LOG_ERROR("Imports: nothing was imported: %s\n", error.what());
        result->outcome = DSD_APP_LIBRARY_PAIR_FAILED;
    }
}

} // namespace

void
dsd_app_library_pair_install(const dsd_app_library_pair* pair, dsd_app_library_pair_result* result) {
    filled(result, [pair, result]() {
        for (int i = 0; i < kTries; i++) {
            *result = Result();
            install_once(*pair, result);
            if (result->outcome != DSD_APP_LIBRARY_PAIR_CHANGED || result->left.count != 0U) {
                return;
            }
        }
        LOG_ERROR("Imports: %s was not imported: other programs were faster each time\n", pair->stem);
        result->outcome = DSD_APP_LIBRARY_PAIR_FAILED;
    });
}

void
dsd_app_library_pair_renew(const dsd_app_library_renewal* files, size_t count, dsd_app_library_pair_result* result) {
    filled(result,
           [files, count, result]() { renew(std::vector<dsd_app_library_renewal>(files, files + count), result); });
}
