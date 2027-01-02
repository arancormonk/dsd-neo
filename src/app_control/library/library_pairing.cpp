// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Which libraries have used the window's data folder, by the file `shared-with` in it: {"folders":["<config folder>"]},
   or {"notBrought":true} for old lists that no library took over. It is read, decided on and written with the lock
   `shared-with.lock`, which is taken before the lock between the programs. */

#include "library_pairing.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <exception>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_whole.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

struct SharedWith {
    /* The config folders, as their links lead. */
    std::vector<std::string> folders;
    bool not_brought = false;
    /* The mark of a library that was about to get its place, and its config folder; empty for none. */
    Json making;
    std::string making_in;
};

using FolderLock = std::unique_ptr<dsd_file_lock, decltype(&dsd_file_lock_release)>;

/* What this program was told first of a data folder, known by what it is: another drive can come to its path. */
struct Registered {
    std::string data_dir;
    dsd_file_object_t object = {};
    /* The config folder as it was given, and as it is noted; that is empty until it could be told. */
    std::string config_dir;
    std::string noted;
    Pairing first;
    bool is_new = false;
    /* This library is in the note, or was until the user gave the folder to others. */
    bool is_noted = false;
};

struct Known {
    std::mutex mutex;
    std::vector<Registered> all;
};

/* Never destroyed: a pass that nobody waits for any more can still run while the program ends. */
union KeptKnown {
    Known known;

    KeptKnown() noexcept : known() {}

    ~KeptKnown() {}

    KeptKnown(const KeptKnown&) = delete;
    KeptKnown& operator=(const KeptKnown&) = delete;
};

KeptKnown g_kept;

Json
shared_with_text(const SharedWith& with) {
    Fields fields;
    if (with.not_brought) {
        fields[u"notBrought"] = flag_json(true);
        return object_json(fields);
    }
    if (!with.folders.empty()) {
        std::vector<Json> folders;
        std::transform(with.folders.begin(), with.folders.end(), std::back_inserter(folders),
                       [](const std::string& folder) { return text_json(dsd_session::from_c_text(folder)); });
        fields[u"folders"] = list_json(folders);
    }
    if (!with.making.empty()) {
        Fields making;
        making[u"folder"] = text_json(dsd_session::from_c_text(with.making_in));
        making[u"mark"] = text_json(Text(with.making.begin(), with.making.end()));
        fields[u"making"] = object_json(making);
    }
    return object_json(fields);
}

/* What @p text says; false when it has anything but what is written here. */
bool
read_shared_with(const FileText& text, SharedWith* out) {
    Fields fields;
    if (text.state != FileText::State::Read || !parse_object(text.text.data(), text.text.size(), &fields)) {
        return false;
    }
    out->not_brought = flag_of(value_in(fields, u"notBrought"));
    for (const Json& json : elements_of(fields[u"folders"])) {
        out->folders.push_back(dsd_session::c_text(text_of(value_of(json))));
    }
    const Fields making = members_of(fields[u"making"]);
    const std::string mark = dsd_session::c_text(text_of(value_in(making, u"mark")));
    out->making.assign(mark.begin(), mark.end());
    out->making_in = dsd_session::c_text(text_of(value_in(making, u"folder")));
    const auto is_absolute = [](const std::string& dir) { return dsd_path_is_absolute(dir.c_str()) != 0; };
    const bool is_making = !out->making.empty();
    return out->not_brought == (out->folders.empty() && !is_making) && shared_with_text(*out) == text.text
           && (!is_making || (is_mark(out->making) && is_absolute(out->making_in)))
           && std::all_of(out->folders.begin(), out->folders.end(), is_absolute);
}

/* Whether @p a and @p b are one folder, which can have more than one name. */
bool
same_folder(const std::string& a, const std::string& b) {
    int same = 0;
    return dsd_path_same_file(a.c_str(), b.c_str(), &same) == 0 ? same != 0
                                                                : without_end(a.c_str()) == without_end(b.c_str());
}

bool
has_folder(const SharedWith& with, const std::string& dir) {
    return std::any_of(with.folders.begin(), with.folders.end(),
                       [&dir](const std::string& one) { return same_folder(one, dir); });
}

/* Has @p with say what became of the library that was about to get its place when it was written. With the mark that is
   noted there it did: its config folder is one of them. With another mark, or where there surely is none, it never came
   to anything, whatever was made there since. @return False when that cannot be told now. */
bool
settle_making(SharedWith* with) {
    if (with->making.empty()) {
        return true;
    }
    const Present there = probe(with->making_in);
    bool has_come = false;
    if (there == Present::Library) {
        const FileText mark = read_file(beside(beside(with->making_in, "library"), "mark"));
        if (mark.state != FileText::State::Read || !is_mark(mark.text)) {
            return false;
        }
        has_come = mark.text == with->making;
    } else if ((there != Present::Nothing && there != Present::Made)
               || dsd_path_exists_nofollow(with->making_in.c_str()) <= 0) {
        return false; /* a folder that is gone can be on a drive that is away */
    }
    if (has_come && !has_folder(*with, with->making_in)) {
        with->folders.push_back(with->making_in);
    }
    with->making.clear();
    with->making_in.clear();
    return true;
}

/* The note in a data folder. */
struct Note {
    FileText text;
    SharedWith with;
    /* It can be told what it says. */
    bool is_known = false;
    /* And it says something. */
    bool is_there = false;
};

/* Every reading of it, so nobody else has to know of a library that was being made. */
Note
read_note(const std::string& path) {
    Note out;
    out.text = read_file(path);
    const bool is_missing = out.text.state == FileText::State::Missing;
    out.is_known = is_missing || (read_shared_with(out.text, &out.with) && settle_making(&out.with));
    out.is_there = out.is_known && (out.with.not_brought || !out.with.folders.empty());
    return out;
}

/* The config folder @p dir as it is noted: as its links lead, without separators at its end, but for that of a drive.
   Empty when it is not there. */
std::string
noted_name(const std::string& dir) {
    const std::string path = canonical(dir);
    const std::string name = path.empty() ? path : without_end(path.c_str());
    return dsd_path_is_absolute(name.c_str()) != 0 ? name : path;
}

/* The folders of @p with but for that of this library, @p ours. */
std::vector<std::string>
others_in(const SharedWith& with, const std::string& ours) {
    std::vector<std::string> out;
    std::copy_if(with.folders.begin(), with.folders.end(), std::back_inserter(out),
                 [&ours](const std::string& dir) { return !same_folder(dir, ours); });
    return out;
}

Pairing
answer(Pairing::Is is, const std::string& data_dir, std::vector<std::string> others = {}) {
    Pairing out;
    out.is = is;
    out.others = std::move(others);
    out.data_dir = data_dir;
    return out;
}

std::string
note_in(const std::string& data_dir) {
    return beside(data_dir, "shared-with");
}

/* The lock on the note in @p data_dir; null when it is not to be had until @p deadline_ns. */
FolderLock
lock_folder(const std::string& data_dir, bool shared, std::uint64_t deadline_ns) {
    dsd_file_lock* taken = nullptr;
    (void)dsd_file_lock_take((note_in(data_dir) + ".lock").c_str(), shared ? 1 : 0, deadline_ns, &taken);
    return FolderLock(taken, dsd_file_lock_release);
}

/* What @p with, the note in @p data_dir, says for the library in @p ours. */
Pairing
answer_of(const SharedWith& with, const std::string& data_dir, const std::string& ours) {
    if (with.not_brought) {
        return answer(Pairing::Is::NotBrought, data_dir);
    }
    /* Who is not in it any more has been put out by the user, for those that are. */
    const bool is_in = has_folder(with, ours);
    std::vector<std::string> others = is_in ? others_in(with, ours) : with.folders;
    const bool is_ours = is_in && others.empty();
    return answer(is_ours ? Pairing::Is::Ours : Pairing::Is::Several, data_dir, std::move(others));
}

/* The same, read with the lock. */
Pairing
look(const std::string& data_dir, const std::string& ours) {
    const Note note = read_note(note_in(data_dir));
    return note.is_there ? answer_of(note.with, data_dir, ours) : answer(Pairing::Is::Untold, data_dir);
}

/* Whether @p with is read again as it is: a name that is no text would be another folder then. */
bool
is_read_again(const SharedWith& with, const Json& text) {
    FileText written;
    written.state = FileText::State::Read;
    written.text = text;
    SharedWith again;
    return read_shared_with(written, &again) && again.folders == with.folders && again.making_in == with.making_in;
}

/* Puts @p with in the place of the note @p before, if it is another one. @return 0 or an errno. */
int
write_note(const std::string& path, const FileText& before, const SharedWith& with, std::uint64_t deadline_ns) {
    const Json text = shared_with_text(with);
    if (before.state == FileText::State::Read && before.text == text) {
        return 0;
    }
    if (!is_read_again(with, text)) {
        return EILSEQ;
    }
    StagedFile file(path, text);
    if (file.written() && file.replace(deadline_ns) == StagedFile::Arrival::Yes) {
        return 0;
    }
    return file.cause() != 0 ? file.cause() : EIO;
}

/* Whether the user who was shown @p shown has been shown all that is there, @p now. */
bool
was_shown(const Pairing& now, const Pairing& shown) {
    return now.is == Pairing::Is::Ours
           || (now.is == shown.is && now.others.size() == shown.others.size()
               && std::is_permutation(now.others.begin(), now.others.end(), shown.others.begin()));
}

/* Notes the library in @p ours in @p data_dir, and with @p shown that alone, if the user was shown who else is there.
   Nobody is taken out without that: one whose library is not there can be on a drive that is away. Who takes old lists
   over is in the note, so that old lists which are there without it were not brought: noted only with @p loaded.
   @return Whether it is noted now. What comes of it is in @p out. */
bool
settle(const std::string& data_dir, const std::string& ours, const Pairing* shown, WasLoaded loaded,
       std::uint64_t deadline_ns, Pairing* out) {
    *out = answer(Pairing::Is::Untold, data_dir);
    const FolderLock lock = lock_folder(data_dir, false, deadline_ns);
    if (!lock) {
        return false;
    }
    const std::string path = note_in(data_dir);
    Note note = read_note(path);
    SharedWith& with = note.with;
    if (shown != nullptr) {
        const Pairing now = note.is_there   ? answer_of(with, data_dir, ours)
                            : note.is_known ? answer(Pairing::Is::Ours, data_dir)
                                            : *out;
        if (now.is != Pairing::Is::Ours) {
            *out = now; /* as it stays when it cannot be written */
        }
        if (!was_shown(now, *shown)) {
            return false;
        }
        with = SharedWith();
    } else if (!note.is_known) {
        return false;
    } else if (!note.is_there) {
        with.not_brought = has_old_lists(data_dir);
        if (with.not_brought && loaded == WasLoaded::No) {
            return false;
        }
    }
    if (!with.not_brought && !has_folder(with, ours)) {
        with.folders.push_back(ours);
    }
    if (write_note(path, note.text, with, deadline_ns) != 0) {
        return false;
    }
    *out = answer_of(with, data_dir, ours);
    return true;
}

/* settle() for the folder that @p known is about, which is another one when another came to its path meanwhile. */
bool
note_in_folder(const std::string& data_dir, const std::string& ours, const Pairing* shown, WasLoaded loaded,
               std::uint64_t deadline_ns, Registered* known, Pairing* out) {
    dsd_file_object_t before = {};
    dsd_file_object_t after = {};
    *out = answer(Pairing::Is::Untold, data_dir);
    known->object = after;
    if (make_folders(data_dir) != 0 || dsd_path_object(data_dir.c_str(), &before) != 0) {
        return false;
    }
    if (shown != nullptr && dsd_file_object_same(&shown->object, &before) != 1) {
        return false;
    }
    const bool is_noted = settle(data_dir, ours, shown, loaded, deadline_ns, out);
    if (dsd_path_object(data_dir.c_str(), &after) != 0 || dsd_file_object_same(&before, &after) != 1) {
        *out = answer(Pairing::Is::Untold, data_dir);
        known->is_noted = false;
        return false;
    }
    known->object = before;
    out->object = before;
    return is_noted;
}

/* What is known in this run of the library in @p config_dir, noted as @p ours, and the folder @p object at @p data_dir,
   whatever that was called before. */
Registered&
registered_for(const std::string& data_dir, const dsd_file_object_t& object, const std::string& config_dir,
               const std::string& ours) {
    const auto same_path = [](const std::string& a, const std::string& b) {
        return without_end(a.c_str()) == without_end(b.c_str());
    };
    std::vector<Registered>& all = g_kept.known.all;
    const auto known = std::find_if(all.begin(), all.end(), [&](const Registered& one) {
        const int same = dsd_file_object_same(&one.object, &object);
        const bool is_ours =
            one.noted.empty() || ours.empty() ? same_path(one.config_dir, config_dir) : one.noted == ours;
        return is_ours && (same == 1 || (same < 0 && same_path(one.data_dir, data_dir)));
    });
    if (known != all.end()) {
        known->noted = ours.empty() ? known->noted : ours;
        known->data_dir = data_dir; /* the folder can have another name by now */
        known->first.data_dir = data_dir;
        known->first.object = object;
        return *known;
    }
    all.emplace_back();
    all.back().data_dir = data_dir;
    all.back().config_dir = config_dir;
    all.back().noted = ours;
    all.back().first = answer(Pairing::Is::Untold, data_dir);
    all.back().first.object = object;
    all.back().is_new = true;
    return all.back();
}

/* Notes what @p known is about, for the first time in this run with @p is_first, and again when the user takes it after
   @p shown. */
Pairing
register_now(const Pairing* shown, bool is_first, WasLoaded loaded, std::uint64_t deadline_ns, Registered* known) {
    Pairing now;
    const bool is_noted = note_in_folder(known->data_dir, known->noted, shown, loaded, deadline_ns, known, &now);
    known->is_noted = known->is_noted || is_noted;
    if (is_noted && (is_first || shown != nullptr)) {
        known->first = now;
    }
    if (is_first && now.is == Pairing::Is::Untold) {
        LOG_ERROR("Library: it cannot be told or noted whose %s is, so nothing in it is cleaned up\n",
                  known->data_dir.c_str());
    }
    return shown != nullptr ? now : known->first;
}

Pairing
pair(const std::string& data_dir, const std::string& config_dir, const Pairing* shown, WasLoaded loaded,
     std::uint64_t wait_ns) {
    if (data_dir.empty() || config_dir.empty()) {
        return answer(Pairing::Is::Untold, data_dir);
    }
    const std::uint64_t deadline_ns = dsd_realtime_mono_ns() + wait_ns;
    const std::string ours = noted_name(config_dir);
    const std::lock_guard<std::mutex> guard(g_kept.known.mutex);
    dsd_file_object_t object = {};
    (void)dsd_path_object(data_dir.c_str(), &object);
    if (shown != nullptr && dsd_file_object_same(&shown->object, &object) != 1) {
        shown = nullptr; /* nothing of this folder was shown */
    }
    Registered& known = registered_for(data_dir, object, config_dir, ours);
    const bool is_first = known.is_new;
    known.is_new = false;
    if (ours.empty()) {
        return answer(Pairing::Is::Untold, data_dir);
    }
    if (is_first || shown != nullptr || !known.is_noted) {
        return register_now(shown, is_first, loaded, deadline_ns, &known);
    }
    if (known.first.is != Pairing::Is::Ours) {
        return known.first;
    }
    const FolderLock lock = lock_folder(data_dir, true, deadline_ns);
    Pairing now = lock ? look(data_dir, ours) : answer(Pairing::Is::Untold, data_dir);
    now.object = object;
    return now;
}

Pairing
pair_or_not(const std::string& data_dir, const std::string& config_dir, const Pairing* shown, WasLoaded loaded,
            std::uint64_t wait_ns) {
    try {
        return pair(data_dir, config_dir, shown, loaded, wait_ns);
    } catch (const std::exception& error) {
        LOG_ERROR("Library: whose the data folder is cannot be told now: %s\n", error.what());
    }
    return Pairing();
}

} // namespace

Pairing
pair_folder(const std::string& data_dir, const std::string& config_dir, WasLoaded loaded, std::uint64_t wait_ns) {
    return pair_or_not(data_dir, config_dir, nullptr, loaded, wait_ns);
}

Pairing
take_folder(const Pairing& shown, const std::string& config_dir) {
    return pair_or_not(shown.data_dir, config_dir, &shown, WasLoaded::No, kPairingWaitNs);
}

bool
hold_folder(const std::string& data_dir, const std::string& config_dir, dsd_file_lock** lock) {
    *lock = nullptr;
    try {
        const std::string ours = noted_name(config_dir);
        if (data_dir.empty() || ours.empty()) {
            return false;
        }
        FolderLock held = lock_folder(data_dir, true, 0);
        if (!held || look(data_dir, ours).is != Pairing::Is::Ours) {
            return false;
        }
        *lock = held.release();
        return true;
    } catch (const std::exception& error) {
        LOG_ERROR("Library: whose the data folder is cannot be told now: %s\n", error.what());
    }
    return false;
}

FolderBefore
folder_before(const std::string& data_dir, const std::string& config_dir) {
    const Note note = read_note(note_in(data_dir));
    if (!note.is_known) {
        return FolderBefore::Untold;
    }
    if (!note.is_there) {
        return FolderBefore::Free;
    }
    const std::string ours = noted_name(config_dir);
    return note.with.not_brought                ? FolderBefore::NotBrought
           : ours.empty()                       ? FolderBefore::Untold
           : others_in(note.with, ours).empty() ? FolderBefore::Free
                                                : FolderBefore::Others;
}

FolderMaker::FolderMaker(const std::string& data_dir, const std::string& config_dir, std::uint64_t wait_ns)
    : m_data_dir(data_dir), m_config_dir(config_dir), m_wait_ns(wait_ns),
      m_obstacle({DSD_APP_LISTS_UNREADABLE, note_in(data_dir)}) {
    const int error = make_folders(data_dir);
    if (error != 0) {
        m_obstacle = trouble_of(error, data_dir).what;
        return;
    }
    if (dsd_path_object(data_dir.c_str(), &m_object) != 0) {
        return;
    }
    const std::string path = note_in(data_dir) + ".lock";
    const dsd_file_lock_status status = dsd_file_lock_take(path.c_str(), 0, dsd_realtime_mono_ns() + wait_ns, &m_lock);
    if (status == DSD_FILE_LOCK_BUSY) {
        m_obstacle = {DSD_APP_LISTS_OTHERS_RUN, ""};
    } else if (status != DSD_FILE_LOCK_OK) {
        m_obstacle = obstacle_of(errno, path);
    }
}

FolderMaker::~FolderMaker() { dsd_file_lock_release(m_lock); }

FolderBefore
FolderMaker::before() const {
    return m_lock != nullptr ? folder_before(m_data_dir, m_config_dir) : FolderBefore::Untold;
}

Obstacle
FolderMaker::note(const Json& mark) const {
    const std::string path = note_in(m_data_dir);
    SharedWith alone;
    alone.making = mark;
    alone.making_in = noted_name(m_config_dir);
    if (!is_read_again(alone, shared_with_text(alone))) {
        return obstacle_of(EILSEQ, m_config_dir); /* its name is no text, or cannot be told now */
    }
    Note was = read_note(path);
    dsd_file_object_t now = {};
    (void)dsd_path_object(m_data_dir.c_str(), &now);
    if (!was.is_known || dsd_file_object_same(&now, &m_object) != 1) {
        LOG_ERROR("Library: it cannot be noted in %s whose lists it gets\n", m_data_dir.c_str());
        return {DSD_APP_LISTS_UNREADABLE, path};
    }
    if (was.with.not_brought) {
        return Obstacle();
    }
    was.with.making = alone.making;
    was.with.making_in = alone.making_in;
    const int error = write_note(path, was.text, was.with, dsd_realtime_mono_ns() + m_wait_ns);
    return error == 0 ? Obstacle() : obstacle_of(error, path);
}

void
FolderMaker::made() const {
    try {
        const std::string path = note_in(m_data_dir);
        const Note was = read_note(path);
        if (was.is_there) {
            (void)write_note(path, was.text, was.with, dsd_realtime_mono_ns() + m_wait_ns);
        }
    } catch (const std::exception& error) {
        LOG_ERROR("Library: %s\n", error.what()); /* the library is there, and the note says how to find that out */
    }
}

#ifdef DSD_NEO_TEST_HOOKS
void
pair_forget_for_test() {
    const std::lock_guard<std::mutex> guard(g_kept.known.mutex);
    g_kept.known.all.clear();
}
#endif

} // namespace dsd_library
