// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/key_profile_ref.h>
#include <functional>
#include <map>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

using dsd_session::SystemInput;

/* Judged on the whole text: a reference with a NUL in it is none, whatever stands before the NUL. */
bool
holds_reference(const Fields& fields, const char16_t* key) {
    const std::string text = dsd_session::c_text(text_of(value_in(fields, key)));
    return text.find('\0') == std::string::npos && dsd_key_profile_ref_valid(text.c_str()) != 0;
}

/* The form of the profile @p record that was made for the decoder when it was saved; empty when it cannot be used. */
Fields
usable_compiled(const Fields& record) {
    const auto stored = record.find(u"compiled");
    Fields compiled = stored == record.end() ? Fields() : members_of(stored->second);
    if (!holds_reference(record, u"runtimeRef") || !holds_reference(compiled, u"decryptionProfileRef")) {
        compiled.clear();
    }
    return compiled;
}

/* Reads field @p key of @p compiled into a member; one that is left out leaves the member as it is. */
void
put(const Fields& compiled, const char16_t* key, Text* out) {
    if (compiled.count(key) != 0) {
        *out = text_of(value_in(compiled, key));
    }
}

void
put(const Fields& compiled, const char16_t* key, bool* out) {
    if (compiled.count(key) != 0) {
        *out = flag_of(value_in(compiled, key));
    }
}

void
put(const Fields& compiled, const char16_t* key, OptionalInt* out) {
    if (compiled.count(key) != 0) {
        *out = optional_int(value_in(compiled, key));
    }
}

/* Writes each field that @p compiled has into @p system. */
void
put_compiled(const Fields& compiled, SystemInput* system) {
    dsd_session::ProfileInput& profile = system->profile;
    put(compiled, u"encKeyType", &system->key_type);
    put(compiled, u"encKeyValue", &system->key_value);
    put(compiled, u"encForceKey", &system->force_key);
    put(compiled, u"keyCsvPath", &system->key_csv);
    put(compiled, u"keyCsvHex", &system->key_csv_hex);
    put(compiled, u"keysHexCsvPath", &profile.keys_hex_csv);
    put(compiled, u"keysDecCsvPath", &profile.keys_dec_csv);
    put(compiled, u"dmrTgKeyCsvPath", &profile.dmr_tg_key_csv);
    put(compiled, u"dmrTgKeyClear", &profile.dmr_tg_key_clear);
    put(compiled, u"decryptionProtocol", &profile.protocol);
    put(compiled, u"decryptionProfileRef", &profile.reference);
    put(compiled, u"decryptionSelectionMode", &profile.mode);
    put(compiled, u"decryptionClearKeys", &profile.clear_keys);
    put(compiled, u"decryptionLegacy", &profile.legacy);
    put(compiled, u"decryptionForce", &profile.force);
    const auto vendor = compiled.find(u"decryptionVendorArgs");
    if (vendor != compiled.end()) {
        profile.vendor_args.clear();
        for (const Json& argument : elements_of(vendor->second)) {
            profile.vendor_args.push_back(text_of(value_of(argument)));
        }
    }
}

LiveProfile
live_profile(const Fields& compiled) {
    LiveProfile out;
    const Text mode = text_of(value_in(compiled, u"decryptionSelectionMode"));
    out.vendor = mode == u"vendor";
    if (mode == u"automatic") {
        out.source = DSD_APP_KEY_SOURCE_COLLECTION;
    } else {
        out.source =
            text_of(value_in(compiled, u"encKeyType")).empty() ? DSD_APP_KEY_SOURCE_NONE : DSD_APP_KEY_SOURCE_DIRECT;
    }
    /* One that is there and no number is 0, which ends a forcing; a start takes it for none given. */
    int force = compiled.count(u"decryptionForce") != 0 ? 0 : -1;
    (void)int_of(value_in(compiled, u"decryptionForce"), &force);
    if (force >= 0) {
        out.force = {true, force};
    }
    return out;
}

} // namespace

bool
is_readable_file(const Text& path) {
    /* c_text() leaves half of a surrogate pair out, and what is left could name another file. */
    const std::string name = dsd_session::has_lone_surrogate(path) ? std::string() : dsd_session::c_text(path);
    if (name.find('\0') != std::string::npos) {
        return false;
    }
    const int answer = dsd_path_is_readable_file(name.c_str());
    if (answer < 0) {
        throw std::bad_alloc();
    }
    return answer != 0;
}

dsd_session::Message
profile_refused(ProfileRefusal refusal) {
    using dsd_session::MessageId;
    switch (refusal) {
        case ProfileRefusal::None: break;
        case ProfileRefusal::Missing: return {MessageId::ProfileMissing, {}};
        case ProfileRefusal::SaveAgain: return {MessageId::ProfileSaveAgain, {}};
        case ProfileRefusal::KeyFile: return {MessageId::ProfileKeyFile, {}};
    }
    return {};
}

ProfileRefusal
use_profile(const std::vector<Row>& profiles, const Text& uid, SystemInput* system, LiveProfile* live,
            const std::function<bool(const Text& path)>& readable) {
    /* A row without an id is no profile. */
    const auto row = std::find_if(profiles.begin(), profiles.end(),
                                  [&uid](const Row& profile) { return !uid.empty() && profile.uid == uid; });
    if (row == profiles.end()) {
        return ProfileRefusal::Missing;
    }
    const Fields compiled = usable_compiled(row->fields);
    if (compiled.empty()) {
        return ProfileRefusal::SaveAgain;
    }
    for (const char16_t* const key : {u"keysHexCsvPath", u"keysDecCsvPath", u"dmrTgKeyCsvPath"}) {
        const Text path = text_of(value_in(compiled, key));
        if (!path.empty() && !readable(path)) {
            return ProfileRefusal::KeyFile;
        }
    }
    SystemInput out = *system; /* so that @p system is whole when there is too little memory */
    put_compiled(compiled, &out);
    if (text_of(value_in(row->fields, u"mode")) == u"direct") {
        /* The record keeps the key as it was typed. */
        out.key_value = dsd_session::key_value_normalize(text_of(value_in(compiled, u"encKeyType")),
                                                         text_of(value_in(row->fields, u"directValue")));
    }
    if (live != nullptr) {
        *live = live_profile(compiled);
        /* Also when what was compiled does not say so: without its arguments it would take the session's keys away. */
        live->vendor =
            live->vendor || !out.profile.vendor_args.empty() || text_of(value_in(row->fields, u"mode")) == u"vendor";
    }
    *system = std::move(out);
    return ProfileRefusal::None;
}

} // namespace dsd_library
