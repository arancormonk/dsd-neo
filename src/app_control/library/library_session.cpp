// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <dsd-neo/app_control/config_entries.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_session.h>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <exception>
#include <iterator>
#include <string>
#include <vector>

#include "../session/text_rules.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

namespace dsd_library {

namespace {

using dsd_session::Message;
using dsd_session::MessageId;
using dsd_session::SessionArgsError;
using dsd_session::StartPrefs;
using dsd_session::SystemInput;

/* What the decoder has room for. */
constexpr auto kChannelsPathBytes = sizeof(dsd_opts::dmr_chan_overrides_file);
constexpr auto kFolderPathBytes = sizeof(dsd_opts::wav_out_dir);

/* The one that the files of this program are protected for, null for none: there is one session in a program. */
std::atomic<const LibrarySession*> g_protected{nullptr};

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

Message
profile_message(ProfileRefusal refusal) {
    switch (refusal) {
        case ProfileRefusal::None: break;
        case ProfileRefusal::Missing: return {MessageId::ProfileMissing, {}};
        case ProfileRefusal::SaveAgain: return {MessageId::ProfileSaveAgain, {}};
        case ProfileRefusal::KeyFile: return {MessageId::ProfileKeyFile, {}};
    }
    return {};
}

StartPrefs
start_prefs(const StoredSettings& settings) {
    StartPrefs prefs;
    prefs.gain_db = settings.gain_db;
    prefs.ppm = settings.ppm;
    prefs.bandwidth_khz = settings.bandwidth_khz;
    prefs.bias_tee = settings.bias_tee;
    prefs.skip_encrypted = settings.skip_encrypted;
    prefs.persist_lockouts = settings.persist_lockouts;
    prefs.auto_ppm = settings.auto_ppm;
    prefs.relaxed_crc = settings.relaxed_crc;
    prefs.hangtime_sec = settings.hangtime_sec;
    prefs.extra_args = settings.extra_args;
    prefs.squelch_default = settings.squelch;
    prefs.record_calls = settings.record_calls;
    prefs.record_unknown_only = settings.record_unknown_only;
    prefs.analog_max_gap_ms = settings.analog_max_gap_ms;
    prefs.analog_preroll_ms = settings.analog_preroll_ms;
    prefs.app_receiver = settings.receiver;
    prefs.library_start = true;
    prefs.host_options_apart = true;
    return prefs;
}

/* The arguments of @p system, or why there are none. */
Message
build(const SystemInput& system, const StartPrefs& prefs, PlannedArguments* out) {
    dsd_session::StartArgs built = dsd_session::build_start(system, prefs); /* without arguments when it is refused */
    dsd_session::erase_args(&out->args);
    out->args.swap(built.args);
    if (built.refusal.error == SessionArgsError::ExtraStructure) {
        return dsd_session::structure_message(built.fault, system.name);
    }
    return dsd_session::refusal_message(built.refusal);
}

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

/* path_argument() for the file of the channels, which the decoder opens with ~ and $NAME expanded. */
Text
channels_argument(const std::string& path) {
    char opened[kChannelsPathBytes] = {};
    const bool same = dsd_path_expand_user(path.c_str(), opened, sizeof opened) == 0 && path == opened;
    return same ? path_argument(path, sizeof opened) : Text();
}

/* Writes @p channels down for this start alone. The path, or empty: it starts without them then, and that is said. */
Text
write_channels(const std::vector<dsd_session::DmrChannel>& channels, const Text& uid) {
    const std::string csv = dsd_session::dmr_channels_csv(channels);
    if (csv.empty()) {
        return {};
    }
    char folder[kChannelsPathBytes] = {};
    const char* reason = "there is no folder for it";
    if (dsd_managed_session_dir(folder, sizeof folder) == 0) {
        const std::string path = std::string(folder) + "/" + channels_name(uid);
        const Text argument = channels_argument(path);
        FILE* const file = argument.empty() ? nullptr : dsd_fopen_private(path.c_str(), "wb");
        if (file != nullptr) {
            const bool written = std::fwrite(csv.data(), 1, csv.size(), file) == csv.size();
            if (std::fclose(file) == 0 && written) {
                return argument;
            }
        }
        reason = argument.empty() ? "the decoder cannot open its path as it is" : "it could not be written";
    }
    LOG_WARN("The file of the system's DMR Tier III channels is not there (%s): it starts without them.\n", reason);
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

/* The records of the start, each kept in m_used as it was read. */
Message
LibrarySession::read_records(const ChosenSystem& chosen, SystemInput* system,
                             std::vector<dsd_session::DmrChannel>* channels, StartPrefs* prefs) {
    const Status loaded = m_library.load();
    if (loaded != Status::Ok) {
        return said(loaded);
    }
    if (m_library.mark() != chosen.mark) {
        return said(Status::OtherLibrary);
    }
    if (!is_whole(Store::Systems) || !is_whole(Store::Settings)) {
        return said(Status::CannotRead);
    }
    const Row* const row = m_library.find(Store::Systems, chosen.uid);
    if (row == nullptr) {
        return said(Status::Deleted);
    }
    const Row& settings = m_library.rows(Store::Settings).front();
    m_used = {{Store::Systems, *row}, {Store::Settings, settings}};
    const StoredSystem stored = read_system(row->fields);
    if (stored.avoid_site) {
        return {MessageId::SiteAvoided, {stored.name}};
    }
    *system = system_input(stored);
    *channels = stored.dmr_channels;
    *prefs = start_prefs(read_settings(settings.fields));
    /* In the order of the window: the receiver and the input first. */
    const dsd_session::Refusal refusal = dsd_session::preflight(*system, *prefs);
    if (refusal.error != SessionArgsError::None || stored.profile_uid.empty()) {
        return dsd_session::refusal_message(refusal);
    }
    if (!is_whole(Store::Profiles)) {
        return said(Status::CannotRead);
    }
    const ProfileRefusal refused = use_profile(m_library.rows(Store::Profiles), stored.profile_uid, system);
    if (refused == ProfileRefusal::None) {
        m_used.push_back({Store::Profiles, *m_library.find(Store::Profiles, stored.profile_uid)});
    }
    return profile_message(refused);
}

void
LibrarySession::take_recording_folder(const SessionHost& host, const Text& name, StartPrefs* prefs) {
    if (!host.recording_root.empty()) {
        (void)dsd_app_recording_folder(host.recording_root.c_str(), "saved", dsd_session::c_text(m_chosen.uid).c_str(),
                                       dsd_session::c_text(name).c_str(), &m_recording);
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

Message
LibrarySession::prepare_system(const ChosenSystem& chosen, const SessionHost& host) {
    SystemInput system;
    std::vector<dsd_session::DmrChannel> channels;
    StartPrefs prefs;
    Message refusal = read_records(chosen, &system, &channels, &prefs);
    if (refusal.id != MessageId::None) {
        return refusal;
    }
    m_chosen = chosen;
    /* Once before anything is made for it, and again with what was made. */
    PlannedArguments planned;
    refusal = build(system, prefs, &planned);
    if (refusal.id == MessageId::None) {
        system.dmr_overrides_path = write_channels(channels, chosen.uid);
        take_recording_folder(host, system.name, &prefs);
        refusal = build(system, prefs, &planned);
    }
    if (refusal.id == MessageId::None) {
        begin_arguments(host);
        for (const Text& argument : planned.args) {
            add_argument(ArgumentBytes(argument).text);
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
            refusal = prepare_system(chosen, host);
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
        note("what was started last", m_library.last_started(m_chosen.mark, u"saved", m_chosen.uid, {}));
        note("when it was heard last",
             m_library.heard(Store::Systems, m_chosen.mark, m_chosen.uid, std::int64_t{dsd_realtime_time()}));
    } catch (const std::exception& error) {
        LOG_WARN("Library: the start could not be noted: %s\n", error.what());
    }
}

} // namespace dsd_library
