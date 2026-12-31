// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The folder a session records into (recording_folder.h). The names, the numbers and folder.json are those of the
   window's recording store (src/ui/qt/recording_store.cpp); UI_QT_RECORDING_FOLDER holds the two together. */

#include <dsd-neo/app_control/recording_folder.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/user_data_dir.h>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_files.h"
#include "stored_json.h"

struct dsd_app_recording_hold {
    /* As the caller spells it, and which folder that was when it was taken, whatever it is called since. */
    std::string path;
    dsd_file_object_t object = {};
    dsd_file_lock* lock = nullptr;
    dsd_app_recording_hold* next = nullptr;
    /* Both are read and written with the mutex of the list held. How many have the hold: the lock is given back when
       the last one lets go. */
    unsigned hands = 1;
    /* The lock is had, and not only asked for, and the folder is finished if it is a new one. */
    bool locked = false;
};

namespace dsd_library {

namespace {

#if DSD_PLATFORM_WIN_NATIVE
constexpr const char* kSeparators = "/\\";
#else
constexpr const char* kSeparators = "/";
#endif

constexpr std::size_t kMostNameUnits = 48;
constexpr std::size_t kUidUnits = 8;
constexpr std::size_t kMostMarkerBytes = std::size_t{64} * 1024;
/* No folder has so many entries; it only keeps a file system that says "taken" to every name from going on for ever. */
constexpr int kMostNumbers = 100000;
/* For files nobody else has a reason to have open: a virus scanner may, on Windows. */
constexpr std::uint64_t kWaitNs = 250000000;

/* ---- This program's holds: without locks nothing else keeps two of its sessions apart ---- */

std::mutex g_holds_mutex;
dsd_app_recording_hold* g_holds = nullptr;

/* The one for the folder @p object, with the mutex held; NULL for none. */
dsd_app_recording_hold*
listed(const dsd_file_object_t& object) {
    dsd_app_recording_hold* hold = g_holds;
    while (hold != nullptr && dsd_file_object_same(&hold->object, &object) != 1) {
        hold = hold->next;
    }
    return hold;
}

/* Notes whether @p hold has its lock and can be shared. */
void
note_lock(dsd_app_recording_hold* hold, bool locked) {
    const std::lock_guard<std::mutex> guard(g_holds_mutex);
    hold->locked = locked;
}

/* One more hand on the hold this program has for the folder @p object with its lock taken; NULL when it has none. */
dsd_app_recording_hold*
shared(const dsd_file_object_t& object) {
    const std::lock_guard<std::mutex> guard(g_holds_mutex);
    dsd_app_recording_hold* const hold = listed(object);
    if (hold == nullptr || !hold->locked) {
        return nullptr;
    }
    hold->hands++;
    return hold;
}

/* Takes one hand off @p hold. Whether it was the last one, after which it is nobody's to share. */
bool
let_go(dsd_app_recording_hold* hold) {
    const std::lock_guard<std::mutex> guard(g_holds_mutex);
    hold->hands--;
    hold->locked = hold->locked && hold->hands != 0;
    return hold->hands == 0;
}

/* Lists @p hold, unless there is one for its folder. */
bool
enter(dsd_app_recording_hold* hold) {
    const std::lock_guard<std::mutex> guard(g_holds_mutex);
    if (listed(hold->object) != nullptr) {
        return false;
    }
    hold->next = g_holds;
    g_holds = hold;
    return true;
}

struct GiveBack {
    void
    operator()(dsd_app_recording_hold* hold) const {
        if (!let_go(hold)) {
            return;
        }
        dsd_file_lock_release(hold->lock);
        {
            const std::lock_guard<std::mutex> guard(g_holds_mutex);
            dsd_app_recording_hold** at = &g_holds;
            while (*at != nullptr && *at != hold) {
                at = &(*at)->next;
            }
            if (*at != nullptr) {
                *at = hold->next;
            }
        }
        delete hold;
    }
};

using Hold = std::unique_ptr<dsd_app_recording_hold, GiveBack>;

/* ---- Answers ---- */

struct Outcome {
    dsd_app_recording_answer answer = DSD_APP_RECORDING_FAILED;
    int error = 0;
    std::string where;
    /* The folder is held, or not there any more: the owner's next one may do. */
    bool passed_over = false;
};

/* What @p error at @p where comes to, @p otherwise if it has no answer of its own. */
Outcome
failed(int error, const std::string& where, dsd_app_recording_answer otherwise = DSD_APP_RECORDING_FAILED) {
    dsd_app_recording_answer answer = otherwise;
    switch (error) {
        case EACCES:
        case EPERM:
        case EROFS: answer = DSD_APP_RECORDING_DENIED; break;
        case ENOSPC:
#ifdef EDQUOT
        case EDQUOT:
#endif
            answer = DSD_APP_RECORDING_DISK_FULL;
            break;
        case ELOOP: answer = DSD_APP_RECORDING_LINK; break;
        default: break;
    }
    return {answer, error, where, false};
}

Outcome
passed_over(int error, const std::string& where) {
    Outcome out = failed(error, where);
    out.passed_over = true;
    return out;
}

/* Which folder is at @p path, no link to one: 0, or the errno. A path that is longer than a hold's is told first. */
int
folder_at(const std::string& path, dsd_file_object_t* out) {
    if (path.size() >= DSD_APP_RECORDING_PATH_MAX) {
        return ENAMETOOLONG;
    }
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    if (dsd_path_type_nofollow(path.c_str(), &type) != 1) {
        return errno;
    }
    if (type != DSD_PATH_TYPE_DIR) {
        return type == DSD_PATH_TYPE_LINK ? ELOOP : ENOTDIR;
    }
    return dsd_path_object(path.c_str(), out) == 0 ? 0 : errno;
}

/* Whether @p path still leads to the folder @p object: somebody can move a folder and put another one in its place. 0
   when it does, ENOENT when it does not, another errno when that cannot be told. */
int
leads_to(const std::string& path, const dsd_file_object_t& object) {
    dsd_file_object_t now = {};
    const int error = folder_at(path, &now);
    if (error != 0) {
        return error == ENOTDIR || error == ELOOP ? ENOENT : error;
    }
    const int same = dsd_file_object_same(&now, &object);
    return same == 1 ? 0 : same == 0 ? ENOENT : EIO;
}

/* What an error of leads_to() comes to. */
Outcome
moved(int error, const std::string& where) {
    return error == ENOENT ? passed_over(error, where) : failed(error, where);
}

/* ---- Names, as recording_folder_base_name() makes them ---- */

bool
is_trimmed(char16_t unit) {
    return unit == u'.' || dsd_session::is_blank(unit);
}

Text
trimmed(const Text& text) {
    const auto begin = std::find_if_not(text.begin(), text.end(), is_trimmed);
    const auto end = std::find_if_not(text.rbegin(), Text::const_reverse_iterator(begin), is_trimmed).base();
    return Text(begin, end);
}

/* @p text as a part of a file name, on every file system. */
Text
name_part(const Text& text) {
    static const Text kUnsafe = u"/\\:*?\"<>|\u007F";
    Text out = text;
    std::replace_if(
        out.begin(), out.end(), [](char16_t unit) { return unit < 0x20 || kUnsafe.find(unit) != Text::npos; }, u'_');
    out = trimmed(out);
    if (out.size() > kMostNameUnits) {
        const bool splits_pair = out[kMostNameUnits - 1] >= 0xD800 && out[kMostNameUnits - 1] <= 0xDBFF;
        out = trimmed(out.substr(0, kMostNameUnits - (splits_pair ? 1 : 0)));
    }
    return out;
}

struct Owner {
    Text kind;
    Text uid;
    Text name;
};

const Text&
explore() {
    static const Text kExplore = u"explore";
    return kExplore;
}

/* @p bytes as text. False when they are no UTF-8 or begin with a mark that is dropped: others can give the same text.
   */
bool
decoded(const std::string& bytes, Text* out) {
    *out = dsd_session::from_c_text(bytes);
    return dsd_session::c_text(*out) == bytes;
}

/* False when @p uid counts and is no text. */
bool
owner_of(const char* kind, const char* uid, const char* name, Owner* out) {
    const auto given = [](const char* text) { return std::string(text != nullptr ? text : ""); };
    *out = {dsd_session::from_c_text(given(kind)), Text(), dsd_session::from_c_text(given(name))};
    if (given(uid).empty() || (out->kind != u"saved" && out->kind != u"scan")) {
        *out = {explore(), explore(), u"Explore"};
        return true;
    }
    return decoded(given(uid), &out->uid);
}

std::string
base_name(const Owner& owner) {
    if (owner.kind == explore()) {
        return "Explore";
    }
    Text label = name_part(owner.name);
    if (label.empty()) {
        label = owner.kind == u"scan" ? u"Scan list" : u"System";
    }
    const Text tag = name_part(owner.uid.substr(0, kUidUnits));
    return dsd_session::c_text(tag.empty() ? label : label + u" (" + tag + u")");
}

/* ---- folder.json ---- */

struct Marker {
    /* Empty: the folder is nobody's. */
    Text uid;
    Text name;
};

std::string
marker_path(const std::string& folder) {
    return folder + "/folder.json";
}

std::string
lock_path(const std::string& folder) {
    return folder + "/recordings.lock";
}

Marker
marker_of(const std::string& folder) {
    Marker out;
    Fields fields;
    const FileText file = read_file(marker_path(folder));
    if (file.state != FileText::State::Read || file.text.size() > kMostMarkerBytes
        || !parse_object(file.text.data(), file.text.size(), &fields)) {
        return out;
    }
    const auto text = [&fields](const char16_t* key) {
        const Value value = value_in(fields, key);
        return value.kind == Kind::String ? value.text : Text();
    };
    out.uid = text(u"uid");
    out.name = text(u"name");
    return out;
}

enum class Put { Nothing, IfItGoes, Surely };

/* Writes the owner's folder.json beside the one in the folder of @p hold, which shows that it takes files, and puts it
   in place as @p put says. The answer is @p held unless something failed, or the folder is not at its name any more. */
Outcome
write_marker(const dsd_app_recording_hold& hold, const Owner& owner, Put put, Outcome held) {
    const std::string& folder = hold.path;
    Json text = object_json(
        {{u"kind", text_json(owner.kind)}, {u"name", text_json(owner.name)}, {u"uid", text_json(owner.uid)}});
    text.push_back('\n');
    if (text.size() > kMostMarkerBytes) { /* nobody would read it */
        if (put == Put::Surely) {
            return failed(EFBIG, folder);
        }
        put = Put::Nothing;
    }
    StagedFile staged(marker_path(folder), text);
    const int before = leads_to(folder, hold.object);
    if (before != 0) {
        return moved(before, folder);
    }
    if (staged.written()
        && (put == Put::Nothing || staged.replace(dsd_realtime_mono_ns() + kWaitNs) == StagedFile::Arrival::Yes
            || put == Put::IfItGoes)) {
        const int after = leads_to(folder, hold.object);
        return after == 0 ? std::move(held) : moved(after, folder); /* no memory is asked for once it is in place */
    }
    return failed(staged.cause(), folder);
}

/* ---- The search ---- */

/* Holds @p folder, which has to be @p expected unless that is NULL. Without a hold in @p out the answer says why. */
Outcome
take(const std::string& folder, const dsd_file_object_t* expected, std::uint64_t deadline_ns, Hold* out) {
    Hold hold(new dsd_app_recording_hold);
    hold->path = folder;
    const int looked = folder_at(folder, &hold->object);
    if (looked != 0) {
        const bool gone = looked == ENOENT || looked == ENOTDIR || looked == ELOOP;
        return gone ? passed_over(looked, folder) : failed(looked, folder);
    }
    if (expected != nullptr && dsd_file_object_same(expected, &hold->object) != 1) {
        return passed_over(ENOENT, folder);
    }
    if (!enter(hold.get())) {
        return {DSD_APP_RECORDING_BUSY, EBUSY, folder, true};
    }
    const std::string path = lock_path(folder);
    const dsd_file_lock_status status = dsd_file_lock_take(path.c_str(), 0, deadline_ns, &hold->lock);
    const int error = errno;
    if (status == DSD_FILE_LOCK_BUSY) {
        return {DSD_APP_RECORDING_BUSY, EBUSY, folder, true};
    }
    const int now = leads_to(folder, hold->object);
    if (now != 0) {
        return moved(now, folder);
    }
    if (status != DSD_FILE_LOCK_OK && status != DSD_FILE_LOCK_UNSUPPORTED) {
        return failed(error, path, DSD_APP_RECORDING_LOCK_BROKEN);
    }
    const bool locked = status == DSD_FILE_LOCK_OK;
    note_lock(hold.get(), locked && expected == nullptr); /* a new folder is not to be shared before it is finished */
    *out = std::move(hold);
    return {locked ? DSD_APP_RECORDING_LOCKED : DSD_APP_RECORDING_UNLOCKED, locked ? 0 : error, folder, false};
}

/* A hand on @p folder: on the hold that this program has already, else on one of its own. A session can take or give
   back the folder in the middle of this, so what is busy is asked for once more. */
Outcome
share(const std::string& folder, Hold* out) {
    Outcome outcome;
    for (int tries = 0; tries < 2; ++tries) {
        dsd_file_object_t object = {};
        const int looked = folder_at(folder, &object);
        if (looked != 0) {
            return failed(looked, folder);
        }
        out->reset(shared(object));
        if (*out) {
            return {DSD_APP_RECORDING_LOCKED, 0, folder, false};
        }
        outcome = tries == 0 ? take(folder, nullptr, 0, out) : outcome;
        if (outcome.answer != DSD_APP_RECORDING_BUSY) {
            return outcome;
        }
    }
    return outcome;
}

/* A folder that is made for one start, and taken back at every way out before keep(), as far as it is certain that it
   is that folder and that nobody else has it. Else it stays, and is nobody's: its number is passed over from then on.
   It allocates nothing once the folder is there. */
class NewFolder {
  public:
    NewFolder(const std::string& folder, Hold* hold) : m_folder(folder), m_lock(lock_path(folder)), m_hold(hold) {}

    ~NewFolder() {
        if (m_made) {
            take_back();
        }
    }

    NewFolder(const NewFolder&) = delete;
    NewFolder& operator=(const NewFolder&) = delete;

    /* 0, or the errno. */
    int
    make() {
        if (dsd_mkdir(m_folder.c_str(), 0700) != 0) {
            return errno;
        }
        const int error = folder_at(m_folder, &m_object);
        m_made = error == 0;
        return error == EEXIST ? EIO : error;
    }

    const dsd_file_object_t*
    object() const {
        return &m_object;
    }

    void
    keep() {
        m_made = false;
    }

  private:
    /* Whether nobody else can have the lock: it is held here, in @p mine if not by the hold, or no lock works there. */
    bool
    locks(dsd_file_lock** mine) const {
        if (*m_hold) {
            return true;
        }
        const dsd_file_lock_status status = dsd_file_lock_take(m_lock.c_str(), 0, 0, mine);
        return status == DSD_FILE_LOCK_OK || status == DSD_FILE_LOCK_UNSUPPORTED
               || (status == DSD_FILE_LOCK_FAILED && (errno == EIO || errno == ENOLCK));
    }

    /* Windows removes no file that is open, so there the lock file goes right after it is given back, and stays if
       somebody was faster. */
    void
    take_back() {
        dsd_file_lock* mine = nullptr;
        const bool removes = leads_to(m_folder, m_object) == 0 && locks(&mine);
#if !DSD_PLATFORM_WIN_NATIVE
        if (removes) {
            (void)dsd_remove_file(m_lock.c_str());
        }
#endif
        dsd_file_lock_release(mine);
        m_hold->reset();
#if DSD_PLATFORM_WIN_NATIVE
        if (removes) {
            (void)dsd_remove_file(m_lock.c_str());
        }
#endif
        if (leads_to(m_folder, m_object) == 0) {
            (void)dsd_rmdir(m_folder.c_str()); /* an empty one alone */
        }
    }

    std::string m_folder;
    std::string m_lock;
    Hold* m_hold;
    dsd_file_object_t m_object = {};
    bool m_made = false;
};

struct Listing {
    /* A name with the text the window sorts it by. */
    std::vector<std::pair<Text, std::string>> names;
    bool memory = true;
};

int
list_one(const char* name, void* user) {
    auto* const listing = static_cast<Listing*>(user);
    try {
        Text text;
        const bool marked = std::strncmp(name, "\xEF\xBB\xBF", 3) == 0; /* part of the name here */
        if (decoded(marked ? name + 3 : name, &text)) {                 /* the window never sees any other */
            listing->names.emplace_back(std::move(text), name);
        }
    } catch (const std::bad_alloc&) {
        listing->memory = false; /* nothing may be thrown through the C function that lists */
        return 1;
    }
    return 0;
}

/* The folders in @p root by name. 0, or the errno. */
int
list_root(const std::string& root, Listing* out) {
    out->names.clear();
    if (dsd_dir_list_folders(root.c_str(), list_one, out) != 0) {
        return errno;
    }
    if (!out->memory) {
        return ENOMEM;
    }
    std::sort(out->names.begin(), out->names.end());
    return 0;
}

/* 0 when the folder @p path is made or something is there, else the errno. */
int
make_one(const std::string& path) {
    return dsd_mkdir(path.c_str(), 0700) == 0 || errno == EEXIST ? 0 : errno;
}

/* Makes the folder @p path and those above it that are missing. 0, or the errno of what failed. */
int
make_folders(const std::string& path) {
    std::vector<std::string> missing;
    std::string at = path;
    int error = make_one(at);
    while (error == ENOENT) {
        const std::size_t cut = at.find_last_of(kSeparators);
        if (cut == std::string::npos || cut == 0) {
            return error;
        }
        missing.push_back(at);
        at.resize(cut);
        error = make_one(at);
    }
    for (; error == 0 && !missing.empty(); missing.pop_back()) {
        error = make_one(missing.back());
    }
    return error;
}

/* The first of the owner's folders that can be had. False when each is held, or there is none. */
bool
find_folder(const std::string& root, const Listing& listing, const Owner& owner, Outcome* out, Hold* hold) {
    for (const auto& name : listing.names) {
        const std::string folder = root + "/" + name.second;
        if (marker_of(folder).uid != owner.uid) {
            continue;
        }
        *out = take(folder, nullptr, 0, hold);
        if (*hold) {
            const Marker now = marker_of(folder);
            const bool renamed = owner.kind != explore() && !owner.name.empty() && now.name != owner.name;
            /* It can have become somebody else's before it was held. An old name is no reason not to record. */
            *out = now.uid != owner.uid
                       ? passed_over(ENOENT, folder)
                       : write_marker(**hold, owner, renamed ? Put::IfItGoes : Put::Nothing, std::move(*out));
        }
        if (!out->passed_over) {
            return true;
        }
        hold->reset();
    }
    return false;
}

/* A new folder for the owner, with its lock and then its folder.json: whoever finds that finds the folder held. */
Outcome
make_folder(const std::string& root, const Owner& owner, Hold* hold) {
    const std::string base = root + "/" + base_name(owner);
    for (int number = 1; number <= kMostNumbers; ++number) {
        const std::string folder = number == 1 ? base : base + " " + std::to_string(number);
        if (folder.size() >= DSD_APP_RECORDING_PATH_MAX) {
            return failed(ENAMETOOLONG, folder);
        }
        NewFolder made(folder, hold);
        const int error = made.make();
        if (error == EEXIST) {
            dsd_file_object_t there = {};
            if (folder_at(folder, &there) == ELOOP) {
                return failed(ELOOP, folder);
            }
            continue;
        }
        if (error != 0) {
            return failed(error, folder);
        }
        Outcome out = take(folder, made.object(), dsd_realtime_mono_ns() + kWaitNs, hold);
        if (*hold) {
            out = write_marker(**hold, owner, Put::Surely, std::move(out));
        } else if (out.answer == DSD_APP_RECORDING_BUSY) {
            out.answer = DSD_APP_RECORDING_FAILED; /* somebody was faster, or only has the new file open */
        }
        if (out.answer <= DSD_APP_RECORDING_UNLOCKED) {
            made.keep();
            note_lock(hold->get(), out.answer == DSD_APP_RECORDING_LOCKED);
        }
        return out;
    }
    return failed(EEXIST, base);
}

Outcome
search(const std::string& root, const Owner& owner, Hold* hold) {
    Listing listing;
    int error = list_root(root, &listing);
    if (error == ENOENT) {
        error = make_folders(root);
        error = error == 0 ? list_root(root, &listing) : error;
    }
    if (error != 0) {
        dsd_file_object_t there = {};
        return failed(error == ENOENT && folder_at(root, &there) == ELOOP ? ELOOP : error, root);
    }
    Outcome out = {DSD_APP_RECORDING_FAILED, 0, root, false};
    return find_folder(root, listing, owner, &out, hold) ? out : make_folder(root, owner, hold);
}

/* Does @p work, which gives an answer and maybe a hold, for a caller in C, who hears why there is none from the log if
   @p logs is set. */
template <typename Work>
dsd_app_recording_answer
answer_to(const Work& work, dsd_app_recording_hold** hold, bool logs = true) {
    Outcome out = {DSD_APP_RECORDING_FAILED, ENOMEM, std::string(), false};
    {
        Hold got;
        try {
            out = work(&got);
        } catch (const std::bad_alloc&) {
            got.reset();
        }
        if (out.answer <= DSD_APP_RECORDING_UNLOCKED) {
            *hold = got.release();
        }
    }
    if (logs && out.answer > DSD_APP_RECORDING_BUSY) {
        LOG_ERROR("Recording folder: %s cannot be used: %s\n", out.where.c_str(),
                  out.answer == DSD_APP_RECORDING_LINK ? "a link is in its place" : std::strerror(out.error));
    }
    errno = out.error;
    return out.answer;
}

} // namespace

} // namespace dsd_library

int
dsd_app_recording_root(char* out, std::size_t out_size) {
    static const char kName[] = "/Call recordings";
    if (dsd_user_data_dir(out, out_size) != 0) {
        return -1;
    }
    const std::size_t len = std::strlen(out);
    if (out_size - len < sizeof kName) {
        out[0] = '\0';
        errno = ENAMETOOLONG;
        return -1;
    }
    DSD_MEMCPY(out + len, kName, sizeof kName);
    return 0;
}

dsd_app_recording_answer
dsd_app_recording_folder(const char* root, const char* kind, const char* uid, const char* name,
                         dsd_app_recording_hold** hold) {
    if (hold != nullptr) {
        *hold = nullptr;
    }
    if (hold == nullptr || root == nullptr || root[0] == '\0') {
        errno = EINVAL;
        return DSD_APP_RECORDING_FAILED;
    }
    return dsd_library::answer_to(
        [=](dsd_library::Hold* got) {
            dsd_library::Owner owner;
            return dsd_library::owner_of(kind, uid, name, &owner)
                       ? dsd_library::search(dsd_library::without_end(root), owner, got)
                       : dsd_library::failed(EINVAL, "a uid that is no UTF-8");
        },
        hold);
}

dsd_app_recording_answer
dsd_app_recording_folder_hold(const char* folder, dsd_app_recording_hold** hold) {
    if (hold != nullptr) {
        *hold = nullptr;
    }
    if (hold == nullptr || folder == nullptr || folder[0] == '\0') {
        errno = EINVAL;
        return DSD_APP_RECORDING_FAILED;
    }
    const dsd_app_recording_answer answer = dsd_library::answer_to(
        [folder](dsd_library::Hold* got) {
            return dsd_library::take(dsd_library::without_end(folder), nullptr, 0, got);
        },
        hold);
    if (answer == DSD_APP_RECORDING_UNLOCKED) {
        dsd_app_recording_hold_release(hold);
    }
    return answer;
}

dsd_app_recording_answer
dsd_app_recording_folder_share(const char* folder, dsd_app_recording_hold** hold) {
    if (hold != nullptr) {
        *hold = nullptr;
    }
    if (hold == nullptr || folder == nullptr || folder[0] == '\0') {
        errno = EINVAL;
        return DSD_APP_RECORDING_FAILED;
    }
    const dsd_app_recording_answer answer = dsd_library::answer_to(
        [folder](dsd_library::Hold* got) { return dsd_library::share(dsd_library::without_end(folder), got); }, hold,
        false);
    if (answer == DSD_APP_RECORDING_UNLOCKED) {
        dsd_app_recording_hold_release(hold);
    }
    return answer;
}

const char*
dsd_app_recording_hold_path(const dsd_app_recording_hold* hold) {
    return hold != nullptr ? hold->path.c_str() : "";
}

void
dsd_app_recording_hold_release(dsd_app_recording_hold** hold) {
    if (hold != nullptr && *hold != nullptr) {
        dsd_library::GiveBack()(*hold);
        *hold = nullptr;
    }
}
