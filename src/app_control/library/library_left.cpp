// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The notices and the losses of the library for the terminal, which is C. What they are is decided in
   library_notices.cpp and library_owners.cpp. */

#include <dsd-neo/app_control/library_left.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/user_data_dir.h>
#include <exception>
#include <iterator>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_wait.h"

using dsd_library::Damage;
using dsd_library::Library;
using dsd_library::Owed;
using dsd_library::Pairing;
using dsd_library::Program;
using dsd_library::Saved;
using dsd_library::Status;

struct dsd_app_left {
    Library library{dsd_library::terminal_wait_ms()};
    std::string data_dir;
    Pairing data;
    Damage damage;
    std::vector<Owed> owed;
    std::vector<std::string> notices;
    std::vector<std::string> rows;
    std::string question;
    std::string said;
};

namespace {

std::string
sentence(const dsd_session::Message& message) {
    return dsd_session::c_text(dsd_session::message_text(dsd_session::message_source(message.id), message.args));
}

std::string
sentence(Status status) {
    Saved saved;
    saved.status = status;
    return sentence(dsd_library::library_said(saved));
}

/* One loss as a row: "Scan lists: could not be read; the file is kept as scan_lists.json.unreadable-1". */
std::string
row_of(const Damage::One& one) {
    static const char* const kWhy[] = {"could not be read",
                                       "could not be found",
                                       "were gone, and new ones were begun",
                                       "could not be read when they were brought here",
                                       "could not be read at an earlier time",
                                       "could not be read whole when they were brought here",
                                       "had an id that was replaced"};
    if (one.why == Damage::Why::Unknown) {
        return sentence({dsd_session::MessageId::LibraryLossesUnknown, {}});
    }
    std::string out = dsd_library::lost_name(one);
    out.front() = static_cast<char>(out.front() - 'a' + 'A');
    return out + ": " + kWhy[static_cast<std::size_t>(one.why)]
           + (one.kept.empty() ? "" : "; the file is kept as " + one.kept);
}

void
list(dsd_app_left* left) {
    left->damage = left->library.damage();
    left->owed = left->library.owed(Program::Terminal, left->data, false);
    left->notices.clear();
    std::transform(left->owed.begin(), left->owed.end(), std::back_inserter(left->notices),
                   [](const Owed& one) { return sentence(one.said); });
    left->rows.clear(); /* the losses first: the files can be many */
    std::transform(left->damage.all.begin(), left->damage.all.end(), std::back_inserter(left->rows), row_of);
    const dsd_library::LeftOut out = left->library.left_out();
    for (const auto& import : out.imports) {
        left->rows.push_back(import.name + ": " + dsd_library::left_out_reason(import.why));
    }
    left->rows.insert(left->rows.end(), out.window_files.begin(), out.window_files.end());
    left->question.clear();
    if (!left->damage.empty() || left->data.is != Pairing::Is::Ours) {
        /* All that it is about stands in it, whatever a list has shown. */
        for (const Damage::One& one : left->damage.all) {
            left->question += row_of(one) + "\n";
        }
        const char* space = "";
        for (const dsd_session::Message& message : dsd_library::accept_said(left->damage, left->data)) {
            left->question += space + sentence(message);
            space = " ";
        }
    }
}

bool
read(dsd_app_left* left) {
    std::array<char, 4096> data_dir = {};
    left->data_dir = dsd_user_data_dir(data_dir.data(), data_dir.size()) == 0 ? data_dir.data() : "";
    const Status status = left->library.load();
    if (status != Status::Ok) {
        left->said = sentence(status);
        return false;
    }
    left->data = dsd_library::pair_folder(left->data_dir, dsd_managed_config_dir(), dsd_library::WasLoaded::Yes);
    list(left);
    return true;
}

bool
accept(dsd_app_left* left) {
    dsd_library::WentOn went = dsd_library::go_on(&left->library, left->damage, left->data);
    left->data = std::move(went.data);
    list(left);
    left->said = went.done ? "" : sentence(went.said);
    return went.done;
}

/* What @p work comes to; 0 when there is too little memory. */
template <typename Work>
int
answered(dsd_app_left* left, const Work& work) {
    left->said.clear();
    try {
        return work() ? 1 : 0;
    } catch (const std::exception& error) {
        LOG_ERROR("Library: what was left out cannot be told: %s\n", error.what());
    }
    return 0;
}

} // namespace

dsd_app_left*
dsd_app_left_new(void) {
    try {
        return new dsd_app_left();
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}

void
dsd_app_left_free(dsd_app_left* left) {
    delete left;
}

int
dsd_app_left_read(dsd_app_left* left) {
    return answered(left, [left]() { return read(left); });
}

std::size_t
dsd_app_left_notice_count(const dsd_app_left* left) {
    return left->notices.size();
}

const char*
dsd_app_left_notice(const dsd_app_left* left, std::size_t index) {
    return left->notices[index].c_str();
}

int
dsd_app_left_told(dsd_app_left* left, std::size_t index) {
    return answered(left, [left, index]() {
        const Status status = left->library.told(Program::Terminal, {left->owed.at(index)}).status;
        left->said = status == Status::Ok ? "" : sentence(status);
        return status == Status::Ok;
    });
}

std::size_t
dsd_app_left_count(const dsd_app_left* left) {
    return left->rows.size();
}

const char*
dsd_app_left_row(const dsd_app_left* left, std::size_t index) {
    return left->rows[index].c_str();
}

const char*
dsd_app_left_question(const dsd_app_left* left) {
    return left->question.c_str();
}

int
dsd_app_left_accept(dsd_app_left* left) {
    return answered(left, [left]() { return accept(left); });
}

const char*
dsd_app_left_said(const dsd_app_left* left) {
    return left->said.c_str();
}
