// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/config_entries.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_session.h>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/app_control/scan_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <exception>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "start_plan.h"
#include "terminal_systems.h"

namespace dsd_library {

namespace {

using dsd_session::Message;
using dsd_session::MessageId;
using dsd_session::StartPrefs;

/* What the decoder has room for. */
constexpr auto kChannelsPathBytes = sizeof(dsd_opts::dmr_chan_overrides_file);
constexpr auto kTargetsPathBytes = sizeof(dsd_trunk_scan_list_spec::path);
constexpr auto kFolderPathBytes = sizeof(dsd_opts::wav_out_dir);

/* The one that the files of this program are protected for, null for none: there is one session in a program. */
std::atomic<const LibrarySession*> g_protected{nullptr};

/* running_receiver() */
std::mutex g_running_mutex;
Fields g_running_receiver;

/* library_said() for a start, which saves nothing. */
Message
said(const Saved& saved) {
    switch (saved.status) {
        case Status::Busy: return {MessageId::LibraryStartBusy, {}};
        case Status::CannotRead: return {MessageId::LibraryStartUnreadable, {}};
        case Status::Failed: return {MessageId::LibraryStartFailed, {}};
        default: return library_said(saved);
    }
}

Message
said(Status status) {
    Saved saved;
    saved.status = status;
    return said(saved);
}

/* Arguments in the plan's form, wiped however it ends. */
struct PlannedArguments {
    std::vector<Text> args;

    PlannedArguments() = default;

    ~PlannedArguments() { dsd_session::erase_args(&args); }

    PlannedArguments(const PlannedArguments&) = delete;
    PlannedArguments& operator=(const PlannedArguments&) = delete;
};

/* One as the decoder takes it. */
struct ArgumentBytes {
    std::string text;

    explicit ArgumentBytes(const Text& argument) : text(dsd_session::c_text(argument)) {}

    ~ArgumentBytes() { DSD_SECURE_ZERO(&text[0], text.size()); }

    ArgumentBytes(const ArgumentBytes&) = delete;
    ArgumentBytes& operator=(const ArgumentBytes&) = delete;
};

/* A name for a file made of @p uid, which a hand can have written. */
std::string
channels_name(const Text& uid) {
    const bool plain = !uid.empty() && uid.size() <= 64 && std::all_of(uid.begin(), uid.end(), [](char16_t c) {
        return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || c == u'-';
    });
    return "dmr-channels" + (plain ? "-" + dsd_session::c_text(uid) : std::string()) + ".csv";
}

/* @p path as an argument for a field of @p room bytes; empty when it does not fit, or would be another one there: a path
   can have bytes that are no UTF-8. */
Text
path_argument(const std::string& path, std::size_t room) {
    const Text argument = dsd_session::from_c_text(path);
    return path.size() < room && dsd_session::c_text(argument) == path ? argument : Text();
}

/* path_argument() for a file that the decoder opens with ~ and $NAME expanded. */
Text
opened_argument(const std::string& path, std::size_t room) {
    std::vector<char> opened(room);
    const bool same = dsd_path_expand_user(path.c_str(), opened.data(), room) == 0 && path == opened.data();
    return same ? path_argument(path, room) : Text();
}

/* The path of the file @p name in the folder of this session, which the decoder opens with @p capacity bytes for it;
   empty when there is none, with the reason. */
std::string
session_file(const std::string& name, std::size_t capacity, const char** reason) {
    std::vector<char> folder(capacity);
    if (dsd_managed_session_dir(folder.data(), capacity) != 0) {
        *reason = "there is no folder for it";
        return {};
    }
    std::string path = std::string(folder.data()) + "/" + name;
    if (opened_argument(path, capacity).empty()) {
        *reason = "the decoder cannot open its path as it is";
        return {};
    }
    return path;
}

bool
write_file(const std::string& path, const std::string& text) {
    FILE* const file = dsd_fopen_private(path.c_str(), "wb");
    if (file == nullptr) {
        return false;
    }
    const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    return std::fclose(file) == 0 && written;
}

/* Writes @p channels down for this start alone. The path, or empty: it starts without them then, and that is said. */
Text
write_channels(const std::vector<dsd_session::DmrChannel>& channels, const Text& uid) {
    const std::string csv = dsd_session::dmr_channels_csv(channels);
    if (csv.empty()) {
        return {};
    }
    const char* reason = "it could not be written";
    const std::string path = session_file(channels_name(uid), kChannelsPathBytes, &reason);
    if (!path.empty() && write_file(path, csv)) {
        return dsd_session::from_c_text(path);
    }
    LOG_WARN("The file of the system's DMR Tier III channels is not there (%s): it starts without them.\n", reason);
    return {};
}

/* @p note as it is read: the entry that it is about, then the sentence. */
Text
note_text(const dsd_session::ScanNote& note) {
    const Text sentence = dsd_session::message_text(dsd_session::message_source(note.message.id), note.message.args);
    return note.name.present ? note.name.text + u": " + sentence : sentence;
}

Message
note_message(const dsd_session::ScanNote& note) {
    return note.name.present ? Message{MessageId::ScanEntryRefused, {note.name.text, note_text({note.message, {}})}}
                             : note.message;
}

struct NamedByTargets {
    Text written;
    std::string path;
    std::size_t row = 0;
    bool channel_map = false;
};

void
keep_named(const dsd_app_scan_csv_reference* reference, void* files) {
    static_cast<std::vector<NamedByTargets>*>(files)->push_back({dsd_session::from_c_text(reference->path),
                                                                 reference->resolved_path, reference->row,
                                                                 reference->kind == DSD_APP_SCAN_FILE_CHANNEL});
}

/* @p message about the target in @p row of the text of @p plan, whose first row has the names of the columns. */
Message
about_row(const ScanPlan& plan, std::size_t row, Message message) {
    return row < 2 || row - 2 >= plan.targets.size()
               ? message
               : note_message({std::move(message), {true, plan.targets[row - 2]}});
}

/* What the decoder's reader says of the targets that were written, about the target that it names: "row 3 ...". */
Message
rejected(const ScanPlan& plan, const char* detail) {
    unsigned long row = 0;
    if (std::strncmp(detail, "row ", 4) == 0) {
        char* end = nullptr;
        row = std::strtoul(detail + 4, &end, 10);
        row = *end == ' ' || *end == ':' ? row : 0;
    }
    return about_row(plan, row, {MessageId::ScanRejected, {dsd_session::from_c_text(detail)}});
}

/* Whether the decoder opens for @p file what the records mean that @p plan was made of. What a path leads to is asked
   of the system: a folder called "$NAME", or a link before "..", makes another file of it. */
bool
is_meant(const ScanPlan& plan, const NamedByTargets& file) {
    bool known = false;
    for (const MeantFile& one : plan.files) {
        if (one.written == file.written) {
            int same = 0;
            known =
                dsd_path_same_file(dsd_session::c_text(one.meant).c_str(), file.path.c_str(), &same) == 0 && same != 0;
            if (!known) {
                break;
            }
        }
    }
    return known;
}

/* Has each file that the targets at @p path name, each that their channel maps name, and the profiles of @p plan
   counted as used by this session: the decoder opens them one after the other, when the bootstrap protects every file
   no more. Refused when one of them is not what the records mean, and when nobody can tell what a map names. */
Message
use_what_targets_name(const ScanPlan& plan, const Text& path) {
    std::vector<NamedByTargets> named;
    std::vector<NamedByTargets> named_by_maps;
    const dsd_app_scan_csv_callbacks callbacks = {nullptr, keep_named, &named, nullptr};
    const dsd_app_scan_csv_callbacks for_maps = {nullptr, keep_named, &named_by_maps, nullptr};
    char detail[512] = {};
    if (dsd_app_scan_csv_inspect(dsd_session::c_text(path).c_str(), nullptr, 0, &callbacks, detail, sizeof detail)
        != 0) {
        return rejected(plan, detail);
    }
    for (const NamedByTargets& file : named) {
        if (plan.targets_csv.empty() && !is_meant(plan, file)) { /* an imported list was compared as it was copied */
            return about_row(plan, file.row, {MessageId::ScanSideFile, {}});
        }
        if (file.channel_map
            && dsd_app_scan_csv_inspect(file.path.c_str(), nullptr, 1, &for_maps, detail, sizeof detail) != 0
            && dsd_path_exists_nofollow(file.path.c_str()) != 0) { /* the decoder says it of one that is not there */
            return about_row(plan, file.row, {MessageId::ScanRejected, {dsd_session::from_c_text(detail)}});
        }
    }
    const auto use = [](const NamedByTargets& file) { return dsd_managed_use(file.path.c_str()) >= 0; };
    const bool used =
        std::all_of(named.begin(), named.end(), use) && std::all_of(named_by_maps.begin(), named_by_maps.end(), use)
        && std::all_of(plan.profile_references.begin(), plan.profile_references.end(), [](const Text& reference) {
               return dsd_managed_use_profile(dsd_session::c_text(reference).c_str()) >= 0;
           });
    return used ? Message()
                : Message{MessageId::LibraryStartUnprotected, {dsd_session::from_c_text(dsd_managed_refusal())}};
}

/* Writes the file of the targets of @p plan for this start alone, or copies the imported one there. An imported one
   that cannot be copied is scanned from itself. */
Message
write_targets(const ScanPlan& plan, Text* out) {
    const char* reason = "";
    const std::string path = session_file(dsd_session::c_text(plan.file_stem) + ".csv", kTargetsPathBytes, &reason);
    if (!plan.targets_csv.empty()) {
        const std::string why =
            path.empty() ? reason : copy_scan_file(plan.targets_csv, dsd_session::from_c_text(path));
        *out = why.empty() ? dsd_session::from_c_text(path) : plan.targets_csv;
        if (!why.empty()) {
            if (!path.empty()) {
                (void)dsd_remove_file(path.c_str());
            }
            LOG_INFO("NOTICE: The scan list runs from its imported file, named after that file: no copy under the "
                     "list's name (%s)\n",
                     why.c_str());
        }
        return {};
    }
    if (path.empty() || !write_file(path, plan.csv)) {
        LOG_ERROR("The file of the scan list's targets cannot be written (%s).\n",
                  path.empty() ? reason : "it could not be written");
        return {MessageId::ScanNotSaved, {}};
    }
    char detail[512] = {};
    if (dsd_app_trunk_scan_validate_targets_csv(path.c_str(), nullptr, detail, sizeof detail) != 0) {
        return rejected(plan, detail);
    }
    *out = dsd_session::from_c_text(path);
    return {};
}

void
note(const char* what, const Saved& saved) {
    if (saved.status != Status::Ok) {
        const Message message = library_said(saved);
        const Text text = dsd_session::message_text(dsd_session::message_source(message.id), message.args);
        LOG_WARN("Library: %s could not be noted. %s\n", what, dsd_session::c_text(text).c_str());
    }
}

} // namespace

Fields
running_receiver() {
    const std::lock_guard<std::mutex> guard(g_running_mutex);
    return g_running_receiver;
}

LibrarySession::LibrarySession(unsigned wait_ms) : m_library(wait_ms) {}

LibrarySession::~LibrarySession() { end(); }

void
LibrarySession::end() {
    if (g_protected.load() == this) {
        dsd_managed_session_end(); /* nothing once the engine or the bootstrap has done it */
        g_protected.store(nullptr);
    }
    dsd_app_recording_hold_release(&m_recording);
    m_arguments.clear();
    m_used.clear();
    if (m_stage == Stage::Started) {
        const std::lock_guard<std::mutex> guard(g_running_mutex);
        g_running_receiver.clear();
    }
    m_stage = Stage::Empty;
}

/* Whether @p store can be read whole; else the log says which one cannot. */
bool
LibrarySession::is_whole(Store store) const {
    if (m_library.state(store) == StoredRows::State::Whole) {
        return true;
    }
    static constexpr const char* kNames[] = {"the saved systems", "the scan lists", "the decryption profiles",
                                             "the settings"};
    LOG_ERROR("Library: %s cannot be read whole, so nothing starts from them.\n", kNames[static_cast<int>(store)]);
    return false;
}

/* Reads the library: what was chosen is the first in m_used then, each record there as it was read, and the settings
   are the second. */
Message
LibrarySession::read_chosen() {
    const Status loaded = m_library.load();
    if (loaded != Status::Ok) {
        return said(loaded);
    }
    if (m_library.mark() != m_mark) {
        return said(Status::OtherLibrary);
    }
    if (!is_whole(m_store) || !is_whole(Store::Settings)) {
        return said(Status::CannotRead);
    }
    const Row* const row = m_library.find(m_store, m_uid);
    if (row == nullptr) {
        return said(Status::Deleted);
    }
    m_used = {{m_store, *row}, {Store::Settings, m_library.rows(Store::Settings).front()}};
    return {};
}

Message
LibrarySession::read_system_records(StartPlan* plan) {
    Message unread = read_chosen();
    if (unread.id != MessageId::None) {
        return unread;
    }
    const Message refusal = plan_start(m_library, m_used.front().row, plan);
    if (refusal.id == MessageId::LibraryStartUnreadable) {
        (void)is_whole(Store::Profiles); /* the log says that it is this one */
    }
    if (plan->profile != nullptr) {
        m_used.push_back({Store::Profiles, *plan->profile});
    }
    return refusal;
}

void
LibrarySession::take_recording_folder(const SessionHost& host, const Text& name, StartPrefs* prefs) {
    if (!host.recording_root.empty()) {
        (void)dsd_app_recording_folder(host.recording_root.c_str(), m_store == Store::ScanLists ? "scan" : "saved",
                                       dsd_session::c_text(m_uid).c_str(), dsd_session::c_text(name).c_str(),
                                       &m_recording);
    } else if (prefs->record_calls) {
        LOG_WARN("Your calls are not recorded in this session: your data folder, where the recordings go, cannot be "
                 "named, or its path is too long.\n");
    }
    const std::string folder = m_recording != nullptr ? dsd_app_recording_hold_path(m_recording) : "";
    prefs->recording_folder = path_argument(folder, kFolderPathBytes);
    if (m_recording != nullptr && prefs->recording_folder.empty()) {
        LOG_WARN("The decoder cannot take the path of the recording folder as it is: nothing is recorded there.\n");
        dsd_app_recording_hold_release(&m_recording);
    }
    prefs->recording_unavailable = m_recording == nullptr;
}

void
LibrarySession::add_argument(const std::string& argument) {
    m_arguments.emplace_back(argument.c_str(), argument.c_str() + argument.size() + 1);
}

void
LibrarySession::begin_arguments(const SessionHost& host) {
    add_argument("dsd-neo");
    for (const std::string& argument : host.args) {
        add_argument(argument);
    }
}

void
LibrarySession::take_arguments(const SessionHost& host, const std::vector<Text>& planned) {
    begin_arguments(host);
    for (const Text& argument : planned) {
        add_argument(ArgumentBytes(argument).text);
    }
}

Message
LibrarySession::prepare_system(const SessionHost& host) {
    StartPlan plan;
    Message refusal = read_system_records(&plan);
    if (refusal.id != MessageId::None) {
        return refusal;
    }
    /* Once before anything is made for it, and again with what was made. */
    PlannedArguments planned;
    refusal = plan_arguments(plan, &planned.args);
    if (refusal.id == MessageId::None) {
        plan.system.dmr_overrides_path = write_channels(plan.channels, m_uid);
        take_recording_folder(host, plan.system.name, &plan.prefs);
        refusal = plan_arguments(plan, &planned.args);
    }
    if (refusal.id == MessageId::None) {
        take_arguments(host, planned.args);
    }
    return refusal;
}

Message
LibrarySession::prepare_scan(const SessionHost& host) {
    Message refusal = read_chosen();
    if (refusal.id != MessageId::None) {
        return refusal;
    }
    StartPrefs prefs = start_prefs(read_settings(m_library.rows(Store::Settings).front().fields));
    const StoredScanList list = read_scan_list(m_used.front().row.fields);
    const bool names_systems = std::any_of(list.entries.begin(), list.entries.end(), [](const StoredScanEntry& entry) {
        return entry.enabled && entry.kind == u"system";
    });
    if (names_systems && !is_whole(Store::Systems)) {
        return said(Status::CannotRead);
    }
    const ScanPlan plan =
        plan_scan(list, m_uid, m_library.rows(Store::Systems), m_library.rows(Store::Profiles), prefs);
    const bool asks_profiles = plan.refusal.message.id == MessageId::ProfileMissing
                               || std::any_of(plan.used.begin(), plan.used.end(),
                                              [](const UsedRecord& used) { return used.store == Store::Profiles; });
    if (asks_profiles && !is_whole(Store::Profiles)) {
        return said(Status::CannotRead);
    }
    if (plan.refusal.message.id != MessageId::None) {
        return note_message(plan.refusal);
    }
    m_used.insert(m_used.end(), plan.used.begin(), plan.used.end());
    /* Once before anything is made for it, and again with what was made. */
    PlannedArguments planned;
    const auto build = [&](const Text& path) {
        dsd_session::ScanArgs built =
            dsd_session::build_scan(plan.list, {{path}, plan.first_freq_mhz, plan.tetra}, prefs);
        dsd_session::erase_args(&planned.args);
        planned.args.swap(built.args);
        return built.refusal;
    };
    refusal = build(plan.file_stem + u".csv");
    Text path;
    if (refusal.id == MessageId::None) {
        refusal = write_targets(plan, &path);
    }
    if (refusal.id == MessageId::None) {
        refusal = use_what_targets_name(plan, path);
    }
    if (refusal.id == MessageId::None) {
        take_recording_folder(host, list.name, &prefs);
        refusal = build(path);
    }
    if (refusal.id == MessageId::None) {
        take_arguments(host, planned.args);
        for (const dsd_session::ScanNote& warning : plan.warnings) {
            LOG_WARN("Scan list: %s\n", dsd_session::c_text(note_text(warning)).c_str());
        }
    }
    return refusal;
}

/* Whether the files can be protected for this one; else it is said. */
bool
LibrarySession::take_turn() {
    const LibrarySession* nobody = nullptr;
    if (g_protected.load() != this && !g_protected.compare_exchange_strong(nobody, this)) {
        LOG_ERROR("Library: another session of this program has not ended.\n");
        return false;
    }
    return true;
}

Message
LibrarySession::prepare(const ChosenSystem& chosen, const SessionHost& host) {
    return prepare_entry(Store::Systems, chosen.mark, chosen.uid, host);
}

Message
LibrarySession::prepare(const ChosenScanList& chosen, const SessionHost& host) {
    return prepare_entry(Store::ScanLists, chosen.mark, chosen.uid, host);
}

Message
LibrarySession::prepare_entry(Store store, const std::string& mark, const Text& uid, const SessionHost& host) {
    if (m_stage == Stage::Started) {
        LOG_ERROR("Library: this session has not ended.\n");
        return said(Status::Failed);
    }
    end();
    if (!take_turn()) {
        return said(Status::Failed);
    }
    Message refusal;
    try {
        if (dsd_managed_session_begin() != 0) {
            refusal = {MessageId::LibraryStartUnprotected, {dsd_session::from_c_text(dsd_managed_refusal())}};
        } else {
            m_store = store;
            m_mark = mark;
            m_uid = uid;
            refusal = store == Store::ScanLists ? prepare_scan(host) : prepare_system(host);
        }
    } catch (const std::exception& error) {
        LOG_ERROR("Library: a start could not be worked out: %s\n", error.what());
        refusal = said(Status::Failed);
    }
    if (refusal.id != MessageId::None) {
        end();
        return refusal;
    }
    m_kind = DSD_START_LIBRARY;
    m_stage = Stage::Prepared;
    return refusal;
}

Message
LibrarySession::prepare(const dsd_session::ConfigEntry& config, const SessionHost& host) {
    if (m_stage == Stage::Started) {
        LOG_ERROR("Library: this session has not ended.\n");
        return said(Status::Failed);
    }
    end();
    try {
        m_config_path = config.path;
        m_config_profile = config.profile;
        begin_arguments(host);
    } catch (const std::exception& error) {
        LOG_ERROR("Library: a start could not be worked out: %s\n", error.what());
        end();
        return said(Status::Failed);
    }
    m_kind = DSD_START_LISTED_CONFIG;
    m_stage = Stage::Prepared;
    return {};
}

Message
LibrarySession::bootstrap(dsd_opts* opts, dsd_state* state, int* rc, int* exit_rc) {
    *rc = DSD_BOOTSTRAP_ERROR;
    *exit_rc = 1;
    if (m_stage != Stage::Prepared) {
        LOG_ERROR("Library: nothing is prepared that could start.\n");
        return said(Status::Failed);
    }
    Message refusal;
    std::vector<char*> argv;
    try {
        std::transform(m_arguments.begin(), m_arguments.end(), std::back_inserter(argv),
                       [](Argument& argument) { return argument.data(); });
        argv.push_back(nullptr);
        if (m_kind == DSD_START_LIBRARY) {
            const Saved holds = m_library.start_holds(m_used);
            if (holds.status == Status::CannotRead) {
                for (const UsedRecord& used : m_used) {
                    (void)is_whole(used.store); /* which one it is */
                }
            }
            refusal = said(holds);
        } else if (!take_turn()) {
            refusal = said(Status::Failed);
        }
    } catch (const std::exception& error) {
        LOG_ERROR("Library: a start could not be looked at again: %s\n", error.what());
        refusal = said(Status::Failed);
    }
    if (refusal.id == MessageId::None) {
        m_stage = Stage::Started;
        const dsd_start_policy policy = {m_kind, m_config_path.c_str(), m_config_profile.c_str()};
        *rc = dsd_runtime_bootstrap_as(&policy, static_cast<int>(m_arguments.size()), argv.data(), opts, state, nullptr,
                                       exit_rc);
    }
    if (*rc != DSD_BOOTSTRAP_CONTINUE) {
        end();
    }
    return refusal;
}

void
LibrarySession::opened() {
    if (m_stage != Stage::Started || m_kind != DSD_START_LIBRARY) {
        return;
    }
    try {
        {
            const std::lock_guard<std::mutex> guard(g_running_mutex);
            g_running_receiver = receiver_in(m_used.front().row.fields);
        }
        /* With their lengths, or GCC 15 warns of an overlong read when it links. */
        const Text kind = m_store == Store::ScanLists ? Text(u"scan", 4) : Text(u"saved", 5);
        note("what was started last", m_library.last_started(m_mark, kind, m_uid, {}));
        note("when it was heard last", m_library.heard(m_store, m_mark, m_uid, std::int64_t{dsd_realtime_time()}));
    } catch (const std::exception& error) {
        LOG_WARN("Library: the start could not be noted: %s\n", error.what());
    }
}

} // namespace dsd_library
