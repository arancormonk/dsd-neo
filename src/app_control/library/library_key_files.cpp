// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The key files that were made for decryption profiles, in `library/decryption/<uid>`: their removal.
 *
 * The name of each holds an id of its own. So the name alone says that it was made here, and whether anybody means it: no
 * path is followed and no file compared, and it does not matter where the config folder was when a path was stored.
 */

#include <dsd-neo/app_control/library.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_change.h"
#include "library_commit.h"
#include "library_losses.h"
#include "library_namings.h"
#include "library_references.h"

namespace dsd_library {

namespace {

/* Somebody makes the files of a profile right before it is saved. */
constexpr std::int64_t kLongEnoughSeconds = 3600;

constexpr std::size_t kIdLength = 36;

/* @p name with small letters: some file systems do not tell the two cases apart. */
std::string
lowered(std::string name) {
    std::transform(name.begin(), name.end(), name.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return name;
}

/* What is behind the last separator of @p path. */
std::string
name_in(const std::string& path) {
    return path.substr(path.find_last_of("/\\") + 1);
}

bool
is_digit(char c) {
    return c >= '0' && c <= '9';
}

/* Whether @p id, in small letters, is an id made at random. */
bool
is_random_id(const std::string& id) {
    static const char kForm[] = "xxxxxxxx-xxxx-4xxx-vxxx-xxxxxxxxxxxx";
    return std::equal(kForm, kForm + kIdLength, id.begin(), id.end(), [](char wanted, char c) {
        return wanted == 'x'   ? is_digit(c) || (c >= 'a' && c <= 'f')
               : wanted == 'v' ? c == '8' || c == '9' || c == 'a' || c == 'b'
                               : c == wanted;
    });
}

/* Whether @p name, all of it, is one that a key file is given when it is made: an id, what is in it, and six more
   characters until it is whole. */
bool
is_made(const std::string& name) {
    constexpr std::size_t kLength = kIdLength + 8;
    const std::string low = lowered(name);
    if (low.size() != kLength && low.size() != kLength + 7) {
        return false;
    }
    const std::string kind = low.substr(kIdLength, kLength - kIdLength);
    const std::string rest = low.substr(kLength);
    const bool is_whole_or_not_yet =
        rest.empty() || (rest.front() == '.' && std::all_of(rest.begin() + 1, rest.end(), [](char c) {
                             return is_digit(c) || (c >= 'a' && c <= 'z');
                         }));
    return is_whole_or_not_yet && (kind == ".hex.csv" || kind == ".dec.csv" || kind == ".map.csv")
           && is_random_id(low.substr(0, kIdLength));
}

/* Key files that may go. */
struct KeyFiles {
    struct One {
        std::string folder;
        std::string name;
    };

    explicit KeyFiles(const Loaded& now) : library(now.dir), all(now.dir + "/decryption") {}

    /* Notes that @p what could not be looked at, or not be removed: this is not all that was to be done. */
    void
    miss(const std::string& what, const char* why) {
        if (missed.empty()) {
            missed = what + ": " + why;
        }
    }

    std::string library;
    std::string all; /* the folder with the folders */
    std::vector<One> files;
    bool only_old = false;
    bool any_used = false;
    std::string missed;
    Namings namings;
};

/* Whether @p path is a folder, and no link to one. */
bool
is_folder(const std::string& path, KeyFiles* files) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    const int told = dsd_path_type_nofollow(path.c_str(), &type);
    if (told < 0) {
        files->miss(path, std::strerror(errno));
    }
    return told == 1 && type == DSD_PATH_TYPE_DIR;
}

int
add_name(const char* name, void* user) {
    static_cast<std::vector<std::string>*>(user)->push_back(name);
    return 0;
}

/* All names in @p folder, whatever they are of; none when it is not there. */
std::vector<std::string>
names_in(const std::string& folder, KeyFiles* files) {
    std::vector<std::string> names;
    if (dsd_dir_list_all(folder.c_str(), add_name, &names) != 0 && errno != ENOENT) {
        files->miss(folder, std::strerror(errno));
    }
    return names;
}

/* Takes out of @p files those whose name is mentioned anywhere. Not while another program is in the middle of a change,
   which it can take back: a list that is read then could look afterwards as if it had never been another one. */
Status
leave_mentioned(const Loaded& now, std::uint64_t deadline_ns, KeyFiles* files) {
    dsd_file_lock* taken = nullptr;
    const dsd_managed_status locked = dsd_managed_lock(1, deadline_ns, &taken);
    const std::unique_ptr<dsd_file_lock, decltype(&dsd_file_lock_release)> lock(taken, dsd_file_lock_release);
    if (locked != DSD_MANAGED_OK) {
        return locked == DSD_MANAGED_BUSY ? Status::Busy : Status::CannotRead;
    }
    std::set<std::string> mentioned;
    std::string unread;
    const bool told = files->namings.read(
        now, [](const NamedPlace&) { return false; },
        [&](const Naming& naming) {
            mentioned.insert(lowered(name_in(naming.written)));
            unread = naming.written.empty() ? naming.through : unread;
        },
        true);
    if (!told) {
        files->miss(unread.empty() ? std::string("a list") : unread, "it cannot be read, and may name one");
        return Status::CannotRead;
    }
    files->files.erase(
        std::remove_if(files->files.begin(), files->files.end(),
                       [&mentioned](const KeyFiles::One& one) { return mentioned.count(lowered(one.name)) != 0; }),
        files->files.end());
    return Status::Ok;
}

/* Removes @p one, with the lock held, if it still is what may go. */
void
remove_one(const KeyFiles::One& one, std::int64_t now_s, KeyFiles* files) {
    const std::string folder = files->all + "/" + one.folder;
    const std::string path = folder + "/" + one.name;
    dsd_file_identity_t file;
    if (!is_folder(files->library, files) || !is_folder(files->all, files) || !is_folder(folder, files)) {
        return;
    }
    if (dsd_path_file_identity(path.c_str(), &file) != 0) {
        if (errno != ENOENT && errno != ELOOP && errno != EISDIR && errno != ENODEV) {
            files->miss(path, std::strerror(errno));
        }
        return;
    }
    const char* const used = path.c_str();
    if (dsd_managed_in_use(&used, 1) != 0) {
        files->any_used = true;
    } else if ((!files->only_old || file.mtime_s < now_s - kLongEnoughSeconds) && dsd_remove_file(path.c_str()) != 0
               && errno != ENOENT) {
        files->miss(path, std::strerror(errno));
    }
}

/* The change that removes @p files, but for those that somebody mentions. */
Change
take_out(const Loaded& now, std::uint64_t deadline_ns, const std::shared_ptr<KeyFiles>& files) {
    if (!files->files.empty()) {
        const Status told = leave_mentioned(now, deadline_ns, files.get());
        if (told != Status::Ok) {
            return only(told);
        }
    }
    Change out = only(Status::Ok);
    if (files->files.empty()) {
        return out;
    }
    out.condition = [files](Saved* saved) {
        saved->status = files->namings.lists_same() ? Status::Ok : Status::Busy;
        return saved->status == Status::Ok;
    };
    out.finish = [files]() {
        const std::int64_t now_s = std::int64_t{dsd_realtime_time()};
        for (const KeyFiles::One& one : files->files) {
            remove_one(one, now_s, files.get());
        }
        return true;
    };
    return out;
}

/* Whether all are known who can mention a file, so that one may go that nobody mentions. */
Status
may_remove(const Loaded& now) {
    const Status told = who_names(now);
    return told == Status::Ok && !losses_of(now).empty() ? Status::Lost : told;
}

const char*
why_not(Status status) {
    switch (status) {
        case Status::Busy: return "another program uses the lists";
        case Status::InUse: return "a session uses one";
        case Status::Lost: return "something of the lists was lost";
        case Status::CannotRead: return "the lists cannot be read";
        default: return "the library cannot be changed";
    }
}

/* What became of @p files, which are null when nobody came to look for them, as the change came to @p saved. Whatever kept
   any from going is in the log, and only the first time when @p is_said is there. */
Saved
outcome(Saved saved, const KeyFiles* files, bool* is_said) {
    const bool missed = files != nullptr && !files->missed.empty();
    if (saved.status == Status::Ok && files != nullptr && (missed || files->any_used)) {
        saved.status = missed ? Status::CannotRead : Status::InUse;
    }
    if (saved.status != Status::Ok && (is_said == nullptr || !*is_said)) {
        LOG_WARN("Library: key files stay that may be of no use: %s\n",
                 missed ? files->missed.c_str() : why_not(saved.status));
        if (is_said != nullptr) {
            *is_said = true;
        }
    }
    return saved;
}

} // namespace

Saved
Library::remove_made_files(const Row& removed) {
    return guarded([&]() {
        const Row row = copy_of(removed); /* it can be one of this library, which is replaced here */
        const std::uint64_t until = deadline_in(m_wait_ms);
        std::shared_ptr<KeyFiles> files;
        Saved saved = commit(m_loaded.get(), until, &row.mark, [&](const Loaded& now) {
            files = std::make_shared<KeyFiles>(now);
            const std::string folder = dsd_session::c_text(row.uid);
            if (folder.empty() || folder.find_first_of("/\\.") != std::string::npos) {
                return only(Status::Ok);
            }
            for (const NamedFile& file : files_of(Store::Profiles, row.fields)) {
                const std::string name = name_in(dsd_session::c_text(file.path));
                if (is_made(name)) {
                    files->files.push_back({folder, name});
                }
            }
            const Status told = may_remove(now);
            return told == Status::Ok ? take_out(now, until, files) : only(told);
        });
        return outcome(std::move(saved), files.get(), nullptr);
    });
}

Saved
Library::remove_left_key_files() {
    static bool is_said = false; /* in this run */
    return guarded([&]() {
        const std::uint64_t until = deadline_in(m_wait_ms);
        std::shared_ptr<KeyFiles> files;
        Saved saved = commit(m_loaded.get(), until, nullptr, [&](const Loaded& now) {
            files = std::make_shared<KeyFiles>(now);
            files->only_old = true;
            const Status told = may_remove(now);
            if (told != Status::Ok || !is_folder(files->all, files.get())) {
                return only(told);
            }
            for (const std::string& folder : names_in(files->all, files.get())) {
                const std::string path = files->all + "/" + folder;
                const std::vector<std::string> names =
                    is_folder(path, files.get()) ? names_in(path, files.get()) : std::vector<std::string>();
                for (const std::string& name : names) {
                    if (is_made(name)) {
                        files->files.push_back({folder, name});
                    }
                }
            }
            return take_out(now, until, files);
        });
        return outcome(std::move(saved), files.get(), &is_said);
    });
}

} // namespace dsd_library
