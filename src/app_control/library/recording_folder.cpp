// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The folder a session records into (recording_folder.h). The names, the numbers and folder.json are those of the window's
   recording store (src/ui/qt/recording_store.cpp); UI_QT_RECORDING_FOLDER holds the two together. */

#include <dsd-neo/app_control/recording_folder.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/env.h>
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
    /* As the caller spells it, and the same folder without links and "..", which tells it from this program's others. */
    std::string path;
    std::string resolved;
    dsd_file_lock* lock = nullptr;
    dsd_app_recording_hold* next = nullptr;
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

/* Lists @p hold, unless there is one for its folder. */
bool
enter(dsd_app_recording_hold* hold) {
    const std::lock_guard<std::mutex> guard(g_holds_mutex);
    for (const dsd_app_recording_hold* other = g_holds; other != nullptr; other = other->next) {
        if (other->resolved == hold->resolved) {
            return false;
        }
    }
    hold->next = g_holds;
    g_holds = hold;
    return true;
}

struct GiveBack {
    void
    operator()(dsd_app_recording_hold* hold) const {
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
    return {answer, error, where};
}

bool
is_link(const std::string& path) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    return dsd_path_type_nofollow(path.c_str(), &type) == 1 && type == DSD_PATH_TYPE_LINK;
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

Owner
owner_of(const char* kind, const char* uid, const char* name) {
    const auto text = [](const char* given) { return dsd_session::from_c_text(given != nullptr ? given : ""); };
    Owner owner = {text(kind), text(uid), text(name)};
    if (owner.uid.empty() || (owner.kind != u"saved" && owner.kind != u"scan")) {
        return {explore(), explore(), u"Explore"};
    }
    return owner;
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

/* Writes the owner's folder.json beside the one in @p folder, which shows that the folder takes files, and puts it in place
   as @p put says. The answer is @p held unless something failed. */
Outcome
write_marker(const std::string& folder, const Owner& owner, Put put, const Outcome& held) {
    Json text = object_json(
        {{u"kind", text_json(owner.kind)}, {u"name", text_json(owner.name)}, {u"uid", text_json(owner.uid)}});
    text.push_back('\n');
    StagedFile staged(marker_path(folder), text);
    if (staged.written()
        && (put == Put::Nothing || staged.replace(dsd_realtime_mono_ns() + kWaitNs) == StagedFile::Arrival::Yes
            || put == Put::IfItGoes)) {
        return held;
    }
    return failed(staged.cause(), folder);
}

/* ---- The search ---- */

/* Holds @p folder. Without a hold in @p out the answer says why. */
Outcome
take(const std::string& folder, std::uint64_t deadline_ns, Hold* out) {
    char resolved[DSD_ENV_PATH_MAX];
    if (dsd_path_canonical(folder.c_str(), resolved, sizeof resolved) != 0) {
        const int error = errno;
        return failed(error, folder);
    }
    Hold hold(new dsd_app_recording_hold{folder, resolved, nullptr, nullptr});
    if (!enter(hold.get())) {
        return {DSD_APP_RECORDING_BUSY, EBUSY, folder};
    }
    const std::string path = lock_path(folder);
    const dsd_file_lock_status status = dsd_file_lock_take(path.c_str(), 0, deadline_ns, &hold->lock);
    const int error = errno;
    switch (status) {
        case DSD_FILE_LOCK_OK: *out = std::move(hold); return {DSD_APP_RECORDING_LOCKED, 0, folder};
        case DSD_FILE_LOCK_UNSUPPORTED: *out = std::move(hold); return {DSD_APP_RECORDING_UNLOCKED, error, folder};
        case DSD_FILE_LOCK_BUSY: return {DSD_APP_RECORDING_BUSY, EBUSY, folder};
        default: return failed(error, path, DSD_APP_RECORDING_LOCK_BROKEN);
    }
}

struct Listing {
    /* A name with the text the window sorts it by. */
    std::vector<std::pair<Text, std::string>> names;
    bool memory = true;
};

int
list_one(const char* name, void* user) {
    auto* const listing = static_cast<Listing*>(user);
    try {
        listing->names.emplace_back(dsd_session::from_c_text(name), name);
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
        *out = take(folder, 0, hold);
        if (!*hold) {
            if (out->answer == DSD_APP_RECORDING_BUSY || out->error == ENOENT || out->error == ENOTDIR) {
                continue; /* held, or gone since it was listed */
            }
            return true;
        }
        const Marker now = marker_of(folder);
        if (now.uid != owner.uid) {
            hold->reset(); /* it became somebody else's before it was held */
            continue;
        }
        const bool renamed = owner.kind != explore() && !owner.name.empty() && now.name != owner.name;
        /* An old name is no reason not to record. */
        *out = write_marker(folder, owner, renamed ? Put::IfItGoes : Put::Nothing, *out);
        return true;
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
        if (dsd_mkdir(folder.c_str(), 0700) != 0) {
            const int error = errno;
            if (error != EEXIST) {
                return failed(error, folder);
            }
            if (is_link(folder)) {
                return failed(ELOOP, folder);
            }
            continue;
        }
        Outcome out = take(folder, dsd_realtime_mono_ns() + kWaitNs, hold);
        if (*hold) {
            out = write_marker(folder, owner, Put::Surely, out);
        } else if (out.answer == DSD_APP_RECORDING_BUSY) {
            out.answer = DSD_APP_RECORDING_FAILED; /* somebody only has the new file open */
        }
        if (out.answer > DSD_APP_RECORDING_UNLOCKED) {
            hold->reset(); /* first: Windows removes no file that is open */
            if (dsd_path_exists_nofollow(marker_path(folder).c_str()) == 0) {
                (void)dsd_remove_file(lock_path(folder).c_str());
                (void)dsd_rmdir(folder.c_str());
            } /* else others may have found it by now, and one of them may hold it */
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
        return failed(error == ENOENT && is_link(root) ? ELOOP : error, root);
    }
    Outcome out = {DSD_APP_RECORDING_FAILED, 0, root};
    return find_folder(root, listing, owner, &out, hold) ? out : make_folder(root, owner, hold);
}

/* @p path without separators at its end, but for a root's own. */
std::string
without_end(const char* path) {
    std::string out(path);
    while (out.size() > 1 && std::strchr(kSeparators, out.back()) != nullptr) {
        out.pop_back();
    }
    return out;
}

/* Does @p work, which gives an answer and maybe a hold, for a caller in C. */
template <typename Work>
dsd_app_recording_answer
answer_to(const Work& work, dsd_app_recording_hold** hold) {
    Outcome out = {DSD_APP_RECORDING_FAILED, ENOMEM, std::string()};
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
    if (out.answer > DSD_APP_RECORDING_BUSY) {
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
            return dsd_library::search(dsd_library::without_end(root), dsd_library::owner_of(kind, uid, name), got);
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
            const std::string path = dsd_library::without_end(folder);
            return dsd_library::is_link(path) ? dsd_library::failed(ELOOP, path) : dsd_library::take(path, 0, got);
        },
        hold);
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
