// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The saved systems for the terminal, which is C. What a change comes to is decided in library.cpp. */

#include <dsd-neo/app_control/library_systems.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/runtime/log.h>
#include <exception>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../session/option_walk.h"
#include "../session/start_parts.h"
#include "../session/text_rules.h"
#include "library_references.h"
#include "library_systems_list.h"
#include "library_wait.h"

using dsd_library::Library;
using dsd_library::ListedSystem;
using dsd_library::ListUser;
using dsd_library::ModeName;
using dsd_library::Row;
using dsd_library::Saved;
using dsd_library::Status;
using dsd_library::Store;
using dsd_library::StoredRows;
using dsd_library::StoredSystem;
using dsd_session::c_text;
using dsd_session::from_c_text;
using dsd_session::Text;

namespace dsd_library {

const std::array<ModeName, 13>&
mode_names() {
    static constexpr std::array<ModeName, 13> kModes = {{{u"", "Auto"},
                                                         {u"-ft", "P25"},
                                                         {u"-mq", "P25 LSM"},
                                                         {u"-fs", "DMR"},
                                                         {u"-fi", "NXDN48"},
                                                         {u"-fn", "NXDN96"},
                                                         {u"-fm", "dPMR"},
                                                         {u"-fd", "D-STAR"},
                                                         {u"-fy", "YSF"},
                                                         {u"-fz", "M17"},
                                                         {u"-fT", "TETRA"},
                                                         {u"-fA", "NFM"},
                                                         {u"-fM", "AM"}}};
    return kModes;
}

std::string
short_text(const std::string& text) {
    constexpr std::size_t kMost = 40;
    Text out = from_c_text(text);
    std::replace_if(out.begin(), out.end(), [](char16_t c) { return c < u' ' || c == u'\x7F'; }, u'?');
    return c_text(out.size() <= kMost ? out : out.substr(0, kMost / 2) + u"..." + out.substr(out.size() - kMost / 2));
}

std::string
file_name_of(const Text& path) {
    const std::string text = c_text(path);
    if (text.find("://") != std::string::npos || text.compare(0, 2, "//") == 0) {
        return "not known";
    }
    const std::string file = text.substr(0, text.find('?'));
    return file.substr(file.find_last_of("/\\") + 1);
}

Text
shared_path(Text path, char16_t separator) {
    std::replace(path.begin(), path.end(), separator, u'/');
    return path;
}

std::string
said_of(const Saved& saved, const std::string& name) {
    const dsd_session::Message message = library_said(saved, from_c_text(name));
    return c_text(dsd_session::message_text(dsd_session::message_source(message.id), message.args));
}

} // namespace dsd_library

dsd_app_systems::dsd_app_systems() : library(dsd_library::terminal_wait_ms()) {}

namespace {

std::string
mode_text(const Text& flag) {
    const std::array<ModeName, 13>& modes = dsd_library::mode_names();
    const auto mode =
        std::find_if(modes.begin(), modes.end(), [&flag](const ModeName& one) { return flag == one.flag; });
    return mode != modes.end() ? mode->label : "custom";
}

std::string
with_more(const char* kind, const std::string& more) {
    return more.empty() ? kind : std::string(kind) + " " + more;
}

/* Whether @p receiver is one that a start would take. Any other text in its place can be a password. */
bool
can_be_shown(const dsd_session::OpenedReceiver& receiver) {
    if (receiver.source == u"usb") {
        return receiver.serial.empty() || dsd_session::rtl_serial_valid(receiver.serial);
    }
    if (receiver.source == u"airspy") {
        return dsd_session::airspy_serial_valid(receiver.serial);
    }
    return (receiver.source != u"rtltcp" && receiver.source != u"tcp")
           || dsd_session::endpoint_error(receiver.host, {true, 1}) == dsd_session::MessageId::None;
}

std::string
receiver_text(const dsd_session::OpenedReceiver& receiver) {
    if (!can_be_shown(receiver)) {
        return "not known";
    }
    const std::string port = std::to_string(receiver.port);
    const std::string serial = c_text(receiver.serial);
    if (receiver.source == u"usb") {
        return with_more("USB", serial);
    }
    if (receiver.source == u"airspy") {
        return with_more("Airspy", serial);
    }
    if (receiver.source == u"rtltcp") {
        return with_more("RTL-TCP", c_text(receiver.host) + ":" + port);
    }
    if (receiver.source == u"tcp") {
        return with_more("TCP", c_text(receiver.host) + ":" + port);
    }
    if (receiver.source == u"udp") {
        return with_more("UDP", port);
    }
    return dsd_library::file_name_of(receiver.file_path.text);
}

/* How a start of @p system runs: its mode, what it opens, and the frequency that it tunes there. @p settings: what is set
   for all systems, null when nobody can tell. */
void
describe(const StoredSystem& system, const dsd_library::StoredSettings* settings, ListedSystem* out) {
    if (settings == nullptr) {
        out->mode = mode_text(system.decode_flag);
        out->receiver = "not known";
        return;
    }
    dsd_session::StartPrefs prefs;
    prefs.extra_args = settings->extra_args;
    const dsd_session::TypedStart start = dsd_session::typed_start(dsd_library::system_input(system), prefs);
    const Text extras = start.system.extra_args + u' ' + start.prefs.extra_args;
    const std::vector<Text> typed = dsd_session::words(start.system.decode_flag.text + u' ' + extras);
    /* The settings that were confirmed while listening come last. */
    const bool typed_mode = !dsd_session::read_options(dsd_session::words(extras)).modes.empty();
    out->mode = system.radio.decode_flag.present ? mode_text(start.system.radio.decode_flag.text)
                : typed_mode                     ? "custom"
                                                 : mode_text(start.system.decode_flag.text);
    dsd_session::SystemInput input = dsd_library::system_input(system);
    const bool is_radio = dsd_session::is_radio(input.tuner.source);
    if (is_radio && settings->receiver.damaged) {
        out->receiver = "not known";
        return;
    }
    /* The receiver for all systems comes after every typed option. */
    if (!dsd_session::apply_app_receiver(&input.tuner, settings->receiver)
        && (dsd_session::chooses_input(typed)
            || (input.tuner.source == u"airspy"
                && dsd_session::any_named(dsd_session::read_options(typed).names, {u"--airspy-serial"})))) {
        out->receiver = "by its options";
        return;
    }
    out->frequency = is_radio ? c_text(dsd_session::trim(system.freq_mhz)) : std::string();
    out->receiver = receiver_text(dsd_session::opened_receiver(input));
}

/* ---- The line that starts one ---- */

/* How often something in the library is called so, by its name or by its id, whatever the case of the letters. */
using Called = std::map<Text, int>;

/* The same for two that may be taken for one another: half of a surrogate pair is lost in UTF-8. */
Text
called_as(const Text& text) {
    return dsd_session::lower_ascii(dsd_session::trim(from_c_text(c_text(text))));
}

Called
names_and_ids(const Library& library) {
    Called called;
    for (const Row& row : library.rows(Store::Systems)) {
        ++called[called_as(dsd_library::read_system(row.fields).name)];
        ++called[called_as(row.uid)];
    }
    for (const Row& row : library.rows(Store::ScanLists)) {
        ++called[called_as(dsd_library::read_scan_list(row.fields).name)];
        ++called[called_as(row.uid)];
    }
    return called;
}

/* Whether every shell takes @p name in double quotes as it is, an option takes it as its value, and it is short. */
bool
is_plain(const Text& name) {
    return !name.empty() && name.size() <= 60 && name.front() != u'-' && name.front() != u' ' && name.back() != u' '
           && std::all_of(name.begin(), name.end(), [](char16_t c) {
                  return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') || c == u' '
                         || c == u'-';
              });
}

/* The name only where nothing else can be meant by it. */
std::string
start_line(const Called& called, const Text& name, const Text& uid) {
    const auto own = called.find(called_as(name));
    const bool is_its_own = is_plain(name) && own != called.end() && own->second == 1;
    return "dsd-neo --system " + (is_its_own ? "\"" + c_text(name) + "\"" : "system:" + c_text(uid));
}

/* ---- The list ---- */

ListedSystem
listed(const Called& called, const Row& row, const dsd_library::StoredSettings* settings) {
    const StoredSystem system = dsd_library::read_system(row.fields);
    ListedSystem out;
    out.row = row;
    out.name = c_text(system.name);
    describe(system, settings, &out);
    out.uid = c_text(row.uid);
    out.start_line = start_line(called, system.name, row.uid);
    out.shown.last_heard = system.last_heard;
    return out;
}

Saved
answer(Status status) {
    Saved out;
    out.status = status;
    return out;
}

bool
read_rows(dsd_app_systems* systems) {
    const Library& library = systems->library;
    Status status = systems->library.load();
    if (status == Status::Ok && library.state(Store::Systems) == StoredRows::State::CannotRead) {
        status = Status::CannotRead;
    }
    if (status != Status::Ok) {
        systems->said = dsd_library::said_of(answer(status));
        return false;
    }
    std::unique_ptr<dsd_library::StoredSettings> settings;
    if (library.state(Store::Settings) == StoredRows::State::Whole) {
        settings.reset(
            new dsd_library::StoredSettings(dsd_library::read_settings(library.rows(Store::Settings).front().fields)));
    }
    /* Of a store that is not whole nobody knows what it has: no name is the only one then. */
    const bool is_whole = library.state(Store::Systems) == StoredRows::State::Whole
                          && library.state(Store::ScanLists) == StoredRows::State::Whole;
    const Called called = is_whole ? names_and_ids(library) : Called();
    const std::vector<Row>& rows = library.rows(Store::Systems);
    std::transform(rows.begin(), rows.end(), std::back_inserter(systems->rows),
                   [&](const Row& row) { return listed(called, row, settings.get()); });
    for (ListedSystem& row : systems->rows) { /* where they stay now */
        row.shown.uid = row.uid.c_str();
        row.shown.name = row.name.c_str();
        row.shown.mode = row.mode.c_str();
        row.shown.frequency = row.frequency.c_str();
        row.shown.receiver = row.receiver.c_str();
    }
    if (library.state(Store::Systems) == StoredRows::State::Damaged) {
        systems->said = "The store of the saved systems is damaged. What could be read of it is listed.";
    } else if (library.state(Store::Systems) == StoredRows::State::Missing) {
        systems->said = "The store of the saved systems could not be found.";
    }
    return true;
}

/* ---- Removing one ---- */

/* Tells of @p saved, and notes the scan lists that it names as those that the question told of. */
dsd_app_systems_outcome
told(dsd_app_systems* systems, Saved saved, const std::string& name) {
    for (ListUser& user : saved.users) {
        user.name = from_c_text(dsd_library::short_text(c_text(user.name)));
    }
    systems->agreed.clear();
    std::transform(saved.users.begin(), saved.users.end(), std::back_inserter(systems->agreed),
                   [](const ListUser& user) { return user.uid; });
    systems->said = dsd_library::said_of(saved, name);
    return !saved.users.empty() ? DSD_APP_SYSTEMS_ASK : DSD_APP_SYSTEMS_REFUSED;
}

dsd_app_systems_outcome
ask(dsd_app_systems* systems, const Row& row, const std::string& name) {
    Saved saved = answer(systems->library.load());
    if (saved.status == Status::Ok && systems->library.state(Store::ScanLists) == StoredRows::State::CannotRead) {
        saved.status = Status::CannotRead;
    }
    if (saved.status != Status::Ok) {
        return told(systems, saved, name);
    }
    saved.users = dsd_library::lists_with(systems->library.rows(Store::ScanLists), row.uid);
    if (!saved.users.empty()) {
        saved.status = Status::InUse;
    }
    (void)told(systems, saved, name);
    return DSD_APP_SYSTEMS_ASK;
}

/* What @p work comes to on the system @p index. */
template <typename Work>
dsd_app_systems_outcome
answered(dsd_app_systems* systems, std::size_t index, const Work& work) {
    systems->said.clear();
    try {
        return work(systems->rows.at(index).row);
    } catch (const std::exception& error) {
        LOG_ERROR("Library: a saved system cannot be removed now: %s\n", error.what());
    }
    systems->agreed.clear();
    return DSD_APP_SYSTEMS_REFUSED;
}

} // namespace

dsd_app_systems*
dsd_app_systems_new(void) {
    try {
        return new dsd_app_systems();
    } catch (const std::exception& error) {
        LOG_ERROR("Library: the saved systems cannot be listed: %s\n", error.what());
    }
    return nullptr;
}

void
dsd_app_systems_free(dsd_app_systems* systems) {
    delete systems;
}

int
dsd_app_systems_read(dsd_app_systems* systems) {
    systems->rows.clear();
    systems->agreed.clear();
    systems->said.clear();
    try {
        return read_rows(systems) ? 1 : 0;
    } catch (const std::exception& error) {
        LOG_ERROR("Library: the saved systems cannot be listed: %s\n", error.what());
    }
    systems->rows.clear();
    return 0;
}

std::size_t
dsd_app_systems_count(const dsd_app_systems* systems) {
    return systems->rows.size();
}

const dsd_app_system_row*
dsd_app_systems_row(const dsd_app_systems* systems, std::size_t index) {
    return &systems->rows[index].shown;
}

const char*
dsd_app_systems_start_line(const dsd_app_systems* systems, std::size_t index) {
    return systems->rows[index].start_line.c_str();
}

dsd_app_systems_outcome
dsd_app_systems_ask(dsd_app_systems* systems, std::size_t index, const char* name) {
    return answered(systems, index, [&](const Row& row) { return ask(systems, row, name); });
}

dsd_app_systems_outcome
dsd_app_systems_remove(dsd_app_systems* systems, std::size_t index, const char* name) {
    return answered(systems, index, [&](const Row& row) {
        const Saved saved = systems->library.remove(Store::Systems, row, systems->agreed);
        return saved.status == Status::Ok ? DSD_APP_SYSTEMS_REMOVED : told(systems, saved, name);
    });
}

const char*
dsd_app_systems_said(const dsd_app_systems* systems) {
    return systems->said.c_str();
}
