// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* An import of the terminal as a saved system (library_pairs.h). */

#include <dsd-neo/app_control/library_pairs.h>

#include <algorithm>
#include <cstddef>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_session.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/setup_system.h>
#include <dsd-neo/app_control/start_list.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/log.h>
#include <exception>
#include <string>
#include <vector>

#include "../session/text_rules.h"
#include "library_references.h"
#include "stored_json.h"
#include "terminal_systems.h"

namespace dsd_library {

namespace {

/* Whether a saved system in @p library names one of @p files, however it spells it. */
bool
is_named(const Library& library, const std::vector<dsd_file_object_t>& files) {
    const std::vector<Row>& systems = library.rows(Store::Systems);
    return std::any_of(systems.begin(), systems.end(), [&files](const Row& row) {
        const std::vector<NamedFile> named = files_of(Store::Systems, row.fields);
        return std::any_of(named.begin(), named.end(), [&files](const NamedFile& file) {
            const NamedPlace place = place_named(dsd_session::c_text(file.path), true);
            return place.there == NamedPlace::There::Yes
                   && std::any_of(files.begin(), files.end(), [&place](const dsd_file_object_t& object) {
                          return dsd_file_object_same(&object, &place.object) == 1;
                      });
        });
    });
}

const char*
reason(StaysFile why, bool of_session) {
    switch (why) {
        case StaysFile::ReceiverNumber:
            return of_session ? "this session names its receiver by the number"
                              : "config.ini names the receiver by its number";
        case StaysFile::ReceiverSerial:
            return of_session ? "the serial of this receiver cannot be kept"
                              : "the receiver's serial in config.ini is not valid";
        case StaysFile::ReceiverSoapy: return "a SoapySDR receiver cannot be kept there";
        case StaysFile::ConfigNotRead: return "config.ini cannot be read";
        case StaysFile::NoRecipe: return "RadioReference does not say how to receive it";
        case StaysFile::PathNoText: return "this folder's name cannot be kept";
        case StaysFile::CannotStart: return "it cannot start on this receiver";
        case StaysFile::Unreadable:
        case StaysFile::OtherKind: break;
    }
    return "its files cannot be read";
}

std::string
not_saved(const std::string& why) {
    return "Not in your systems: " + why + ".";
}

/* Said when a file is not the one that was put in. */
constexpr const char* kChanged = "Not in your systems: its files changed meanwhile.";

std::string
not_saved(const Saved& saved) {
    switch (saved.status) {
        case Status::FileChanged: return kChanged;
        case Status::MaybeSaved:
            return "It may be saved. Look under Systems first."; /* the plan's row has 58 columns */
        default: return not_saved_text("Not in your systems.", saved);
    }
}

/* One file of the import. */
struct Half {
    const char* path;
    const dsd_app_import_seen* seen;
    const char16_t* key;
};

/* Whether @p entry is the very import that was put in. */
bool
is_installed(const dsd_app_import_entry& entry, const dsd_app_import_seen& seen) {
    return dsd_file_mark_same(&entry.seen.file, &seen.file) == 1
           && dsd_file_mark_same(&entry.seen.record, &seen.record) == 1;
}

/* This session's own input, where it was started with one. */
struct SessionInput {
    const dsdneoUserConfig* config;
    bool bias_tee;
};

/* Whether an option that is set for all systems has the system @p fields start on another receiver than its own. */
bool
is_other_receiver(const Library& library, const Fields& fields) {
    const StoredSystem system = read_system(fields);
    const StoredSettings settings = read_settings(library.rows(Store::Settings).front().fields);
    return dsd_session::receiver_option_conflict(system_input(system), system.source, settings.extra_args)
           != dsd_session::MessageId::None;
}

/* The record of the import @p entries on the receiver of this session, or else of config.ini; why not, if there is none. */
std::string
system_here(const Library& library, const std::vector<dsd_app_import_entry>& entries, const SessionInput& input,
            Row* row) {
    const dsdneoUserConfig* const session = input.config;
    const Fields receiver = running_receiver();
    const bool of_session = receiver.empty() && session != nullptr && names_radio(*session);
    const dsd_app_import_entry* const second = entries.size() > 1 ? &entries[1] : nullptr;
    if (of_session && session->input_source == DSDCFG_INPUT_RTLTCP
        && (session->input_unholdable & DSD_USER_CONFIG_UNHOLDABLE_RTLTCP_HOST) != 0U) {
        return not_saved("the host name of this receiver is too long to keep");
    }
    StaysFile why = StaysFile::Unreadable;
    const bool is_one = of_session
                            ? system_of_import(entries[0], second, *session, input.bias_tee, row, &why)
                            : system_of_import(entries[0], second, receiver.empty() ? nullptr : &receiver, row, &why);
    if (!is_one) {
        return not_saved(reason(why, of_session));
    }
    return is_other_receiver(library, row->fields) ? not_saved("the extra options for all systems choose the receiver")
                                                   : "";
}

/* Saves it; @return the sentence. Of two programs that import one site at the same moment each puts in files of its own,
   and both are saved. */
std::string
save_system(const dsd_app_library_pair_result& installed, const dsd_import_record& record, const SessionInput& input) {
    std::vector<Half> halves = {{installed.chan_path, &installed.chan_seen, u"chanCsvPath"},
                                {installed.group_path, &installed.group_seen, u"groupCsvPath"}};
    halves.erase(std::remove_if(halves.begin(), halves.end(), [](const Half& half) { return half.path[0] == '\0'; }),
                 halves.end());
    Library library;
    if (library.load() != Status::Ok || !library.is_complete(Store::Systems) || !library.is_complete(Store::Settings)) {
        return not_saved("your lists cannot be read whole now");
    }
    std::vector<dsd_file_object_t> files;
    std::vector<dsd_app_import_entry> entries(std::max<std::size_t>(halves.size(), 1));
    for (std::size_t i = 0; i < halves.size(); ++i) {
        files.push_back(halves[i].seen->file.object);
        entries[i].state = dsd_app_import_read(halves[i].path, &entries[i]);
        if (!is_installed(entries[i], *halves[i].seen)) {
            return kChanged;
        }
    }
    if (halves.empty()) {
        entries[0].state = DSD_APP_IMPORT_VALID;
        entries[0].record = record;
    }
    if (is_named(library, files)) {
        return "";
    }
    Row row;
    std::string refusal = system_here(library, entries, input, &row);
    if (!refusal.empty()) {
        return refusal;
    }
    row.mark = library.mark();
    std::vector<PickedFile> picked(
        halves.size()); /* with the paths as the record writes them, and as they were put in */
    for (std::size_t i = 0; i < halves.size(); ++i) {
        picked[i].path = text_of(value_in(row.fields, halves[i].key));
        picked[i].key = halves[i].key;
        picked[i].mark = halves[i].seen->file;
        picked[i].record = halves[i].seen->record;
    }
    bool is_there = false;
    const Saved saved = add_new_system(&library, row, picked, [&files, &row, &is_there](const Library& now) {
        is_there = files.empty() ? has_system(now, row.fields) : is_named(now, files);
        return !is_there;
    });
    if (saved.status == Status::Ok) {
        return "Saved as \"" + shown_text(read_system(row.fields).name) + "\".";
    }
    return is_there ? "" : not_saved(saved);
}

} // namespace

} // namespace dsd_library

int
dsd_app_library_pair_save_system(const dsd_app_library_pair_result* installed, const dsd_import_record* record,
                                 const dsdneoUserConfig* session, int bias_tee, char* out, size_t out_size) {
    DSD_SNPRINTF(out, out_size, "%s", "");
    if (dsd_app_library_source() != DSD_APP_LISTS_LIBRARY || installed->outcome != DSD_APP_LIBRARY_PAIR_DONE
        || installed->not_told != 0) {
        return 0;
    }
    try {
        const std::string said = dsd_library::save_system(*installed, *record, {session, bias_tee != 0});
        DSD_SNPRINTF(out, out_size, "%s", said.c_str());
        return said == dsd_library::kChanged ? 1 : 0;
    } catch (const std::exception& error) {
        LOG_ERROR("Library: an import could not be saved as a system: %s\n", error.what());
        DSD_SNPRINTF(out, out_size, "%s", "Not in your systems. The log says why.");
    }
    return 0;
}
