// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The library's removal of imports for the terminal, which is C. Everything is decided in library_removal.cpp. */

#include <dsd-neo/app_control/library_imports.h>

#include <algorithm>
#include <cstddef>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/runtime/log.h>
#include <exception>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "library_wait.h"

using dsd_library::FileUser;
using dsd_library::Library;
using dsd_library::Removed;
using dsd_library::Row;
using dsd_library::Status;
using dsd_library::Store;

struct dsd_app_library_removal {
    Library library{dsd_library::terminal_wait_ms()};
    std::vector<dsd_app_import_entry> entries;
    /* Who the last question named, as remove_files() wants them, and as the terminal shows them. */
    std::vector<FileUser> named;
    /* The mark of the library that named them (Library::mark()). */
    std::string named_by;
    std::vector<dsd_app_library_user> users;
    std::string refusal;
    dsd_app_import_left left = {};
};

static unsigned g_wait_ms = Library::kWaitMs;

unsigned
dsd_library::terminal_wait_ms() {
    return g_wait_ms;
}

/* Called before a second try; null but in a test. */
static void (*g_before_retry)();

#ifdef DSD_NEO_TEST_HOOKS
void
dsd_app_library_wait_for_test(unsigned int wait_ms) {
    g_wait_ms = wait_ms;
}

void
dsd_app_library_before_retry_for_test(void (*fn)(void)) {
    g_before_retry = fn;
}
#endif

namespace {

template <std::size_t N>
void
copy_name(char (&out)[N], const std::string& text) {
    (void)DSD_SNPRINTF(out, N, "%.*s", static_cast<int>(dsd_utf8_whole_prefix_len(text.c_str(), text.size(), N - 1)),
                       text.c_str());
}

/* What the user calls the import @p path. */
std::string
import_name(const std::string& path) {
    const std::unique_ptr<dsd_app_import_entry> entry(new dsd_app_import_entry());
    (void)dsd_app_import_read(path.c_str(), entry.get());
    if (entry->state == DSD_APP_IMPORT_VALID) {
        return dsd_app_import_shown_name(entry.get());
    }
#ifdef _WIN32
    return path.substr(path.find_last_of("/\\") + 1);
#else
    return path.substr(path.rfind('/') + 1);
#endif
}

dsd_app_library_hold
hold_of(const FileUser& user) {
    if (user.can_let_go) {
        return DSD_APP_LIBRARY_LETS_GO;
    }
    if (user.file.empty()) {
        return DSD_APP_LIBRARY_HOLDS_UNPLACED;
    }
    if (!user.through.empty()) {
        return DSD_APP_LIBRARY_HOLDS_THROUGH;
    }
    return user.store == Store::Profiles ? DSD_APP_LIBRARY_HOLDS_PROFILE : DSD_APP_LIBRARY_HOLDS_UNKNOWN;
}

dsd_app_library_user
shown(const FileUser& user) {
    dsd_app_library_user out = {};
    out.hold = hold_of(user);
    out.ends_site = user.ends_site ? 1 : 0;
    copy_name(out.name, user.name);
    if (!user.through.empty()) {
        copy_name(out.through, import_name(user.through));
    }
    return out;
}

/* A profile can have no id, and two can have one: they are told by their names then, which is all that is shown. */
bool
is_one_record(const FileUser& a, const FileUser& b) {
    return a.store == b.store && a.uid == b.uid && a.name == b.name;
}

/* Whether the question that named @p before did not name @p user, for this file and with all that it loses. */
bool
is_new(const FileUser& user, const std::vector<FileUser>& before) {
    return std::none_of(before.begin(), before.end(), [&user](const FileUser& other) {
        return is_one_record(user, other) && user.key == other.key && user.file == other.file
               && user.ends_site == other.ends_site;
    });
}

/* What the question says of the record that @p one of @p users is about. */
dsd_app_library_user
said_of(const FileUser& one, const std::vector<FileUser>& users, const std::vector<FileUser>& before) {
    dsd_app_library_user out = shown(one);
    out.is_new = is_new(one, before) ? 1 : 0;
    for (const FileUser& user : users) {
        if (is_one_record(user, one)) {
            out.is_new = out.is_new != 0 || is_new(user, before) ? 1 : 0;
            out.ends_site = out.ends_site != 0 || user.ends_site ? 1 : 0;
        }
    }
    return out;
}

/* Has the question name @p users, each record once: a system can name both halves of an import. @p before are those
   whom the question before it named. */
void
name_them(dsd_app_library_removal* removal, std::vector<FileUser> users, const std::vector<FileUser>& before) {
    std::vector<const FileUser*> once;
    for (const FileUser& user : users) {
        const auto same = std::find_if(once.begin(), once.end(),
                                       [&user](const FileUser* other) { return is_one_record(user, *other); });
        if (same == once.end()) {
            once.push_back(&user);
        } else if ((*same)->can_let_go) { /* who holds one of them holds all */
            *same = &user;
        }
    }
    std::vector<dsd_app_library_user> out;
    std::transform(once.begin(), once.end(), std::back_inserter(out),
                   [&](const FileUser* user) { return said_of(*user, users, before); });
    std::stable_partition(out.begin(), out.end(), [](const dsd_app_library_user& user) { return user.is_new != 0; });
    std::stable_partition(out.begin(), out.end(),
                          [](const dsd_app_library_user& user) { return user.hold != DSD_APP_LIBRARY_LETS_GO; });
    removal->users = std::move(out);
    removal->named = std::move(users);
    removal->named_by = removal->library.mark();
}

/* What an answer comes to that is the same for every removal; DSD_APP_LIBRARY_ASK for any other. */
dsd_app_library_outcome
plain_outcome(Status status) {
    static const struct {
        Status status;
        dsd_app_library_outcome outcome;
    } kPlain[] = {{Status::OtherLibrary, DSD_APP_LIBRARY_REPLACED},
                  {Status::FileChanged, DSD_APP_LIBRARY_CHANGED},
                  {Status::Busy, DSD_APP_LIBRARY_BUSY},
                  {Status::Absent, DSD_APP_LIBRARY_NOT_READ},
                  {Status::Lost, DSD_APP_LIBRARY_NOT_READ},
                  {Status::CannotRead, DSD_APP_LIBRARY_NOT_READ},
                  {Status::ReadOnly, DSD_APP_LIBRARY_READ_ONLY},
                  {Status::NotShared, DSD_APP_LIBRARY_READ_ONLY}};

    const auto* const known = std::find_if(std::begin(kPlain), std::end(kPlain),
                                           [status](const auto& plain) { return plain.status == status; });
    return known != std::end(kPlain) ? known->outcome : DSD_APP_LIBRARY_ASK;
}

dsd_app_library_outcome
outcome_of(dsd_app_library_removal* removal, Removed answer, const std::vector<FileUser>& before) {
    removal->left = answer.left;
    if (answer.status == Status::Ok) {
        return answer.files.empty() ? DSD_APP_LIBRARY_REMOVED : DSD_APP_LIBRARY_UNFINISHED;
    }
    if (answer.status == Status::InUse) {
        if (answer.users.empty()) { /* a session does, and the refusal of the removal itself says whose */
            removal->refusal = dsd_managed_refusal();
            return dsd_managed_refused_by_own() != 0 ? DSD_APP_LIBRARY_USED_HERE : DSD_APP_LIBRARY_USED_ELSEWHERE;
        }
        name_them(removal, std::move(answer.users), before);
        return DSD_APP_LIBRARY_ASK;
    }
    const dsd_app_library_outcome plain = plain_outcome(answer.status);
    return plain != DSD_APP_LIBRARY_ASK              ? plain
           : answer.let_go || answer.left.count > 0U ? DSD_APP_LIBRARY_UNFINISHED
                                                     : DSD_APP_LIBRARY_FAILED;
}

/* What the library answers to @p ask. Another program that holds the lock or changes something at the same moment is no
   news for the user the first time. */
template <typename Ask>
Removed
asked_twice(const Ask& ask) {
    Removed answer = ask();
    if (answer.status == Status::Busy) {
        if (g_before_retry != nullptr) {
            g_before_retry();
        }
        answer = ask();
    }
    return answer;
}

/* What @p work comes to, with nothing left of the last answer. */
template <typename Work>
dsd_app_library_outcome
answered(dsd_app_library_removal* removal, const Work& work) {
    removal->users.clear();
    removal->refusal.clear();
    removal->left = dsd_app_import_left();
    try {
        return work();
    } catch (const std::exception& error) {
        LOG_ERROR("Library: who uses an import cannot be told: %s\n", error.what());
    }
    removal->users.clear();
    return DSD_APP_LIBRARY_FAILED;
}

} // namespace

dsd_app_library_removal*
dsd_app_library_removal_new(const dsd_app_import_entry* entries, size_t count) {
    try {
        std::unique_ptr<dsd_app_library_removal> removal(new dsd_app_library_removal());
        removal->entries.assign(entries, entries + count);
        return removal.release();
    } catch (const std::exception& error) {
        LOG_ERROR("Library: nothing is removed: %s\n", error.what());
    }
    return nullptr;
}

dsd_app_library_outcome
dsd_app_library_removal_ask(dsd_app_library_removal* removal) {
    return answered(removal, [removal]() {
        removal->named.clear();
        Removed asked = asked_twice([removal]() { return removal->library.users_of(removal->entries); });
        if (asked.status != Status::Ok) {
            return outcome_of(removal, std::move(asked), {});
        }
        name_them(removal, std::move(asked.users), {});
        for (dsd_app_library_user& user : removal->users) {
            user.is_new = 0; /* nobody was named before */
        }
        return DSD_APP_LIBRARY_ASK;
    });
}

dsd_app_library_outcome
dsd_app_library_removal_go(dsd_app_library_removal* removal) {
    return answered(removal, [removal]() {
        /* Gone from here on: only a new question names somebody again. */
        const std::vector<FileUser> may_lose = std::move(removal->named);
        removal->named.clear();
        return outcome_of(removal, asked_twice([removal, &may_lose]() {
                              return removal->library.remove_files(removal->named_by, removal->entries, may_lose);
                          }),
                          may_lose);
    });
}

size_t
dsd_app_library_removal_users(const dsd_app_library_removal* removal, const dsd_app_library_user** users) {
    *users = removal->users.data();
    return removal->users.size();
}

const char*
dsd_app_library_removal_refusal(const dsd_app_library_removal* removal) {
    return removal->refusal.c_str();
}

const dsd_app_import_left*
dsd_app_library_removal_left(const dsd_app_library_removal* removal) {
    return &removal->left;
}

void
dsd_app_library_removal_free(dsd_app_library_removal* removal) {
    delete removal;
}
