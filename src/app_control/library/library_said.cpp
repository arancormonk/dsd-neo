// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The sentences for what became of a change, the same in every program (session_message.h). */

#include <algorithm>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <iterator>
#include <string>
#include <vector>

#include "../session/text_rules.h"

namespace dsd_library {

namespace {

using dsd_session::Message;
using dsd_session::MessageId;

Message
in_use(const Saved& saved, const Text& name) {
    if (!saved.used_by.empty()) {
        return {MessageId::LibraryInUse, {dsd_session::from_c_text(saved.used_by)}};
    }
    if (saved.users.empty()) {
        return {MessageId::LibraryNeeded, {}};
    }
    if (saved.users.size() == 1) {
        return {MessageId::LibraryNeededByList, {name, saved.users.front().name}};
    }
    return {MessageId::LibraryNeededByLists, {name, dsd_session::from_c_text(std::to_string(saved.users.size()))}};
}

Message
clash(const Saved& saved) {
    if (saved.clashes.empty()) {
        return {MessageId::LibraryMoved, {}};
    }
    if (saved.clashes.front().key == u"uid") { /* without a record it is one of the request itself */
        return {saved.present.uid.empty() ? MessageId::LibraryFailed : MessageId::LibraryThere, {}};
    }
    return {MessageId::LibraryClash, {}};
}

struct Said {
    Status status;
    MessageId id;
};

/* What has one sentence without anything in it. */
constexpr Said kSaid[] = {
    {Status::Ok, MessageId::None},
    {Status::Busy, MessageId::LibraryBusy},
    {Status::Deleted, MessageId::LibraryDeleted},
    {Status::OtherLibrary, MessageId::LibraryReplaced},
    {Status::SameId, MessageId::LibrarySameId},
    {Status::FileChanged, MessageId::LibraryFileChanged},
    {Status::ProfileMissing, MessageId::LibraryProfileMissing},
    {Status::ProfileUnusable, MessageId::LibraryProfileUnusable},
    {Status::NotShared, MessageId::LibraryNotShared},
    {Status::Absent, MessageId::LibraryNotShared},
    {Status::ReadOnly, MessageId::LibraryReadOnly},
    {Status::CannotRead, MessageId::LibraryCannotRead},
    {Status::Lost, MessageId::LibraryLost},
    {Status::MaybeSaved, MessageId::LibraryMaybeSaved},
};

} // namespace

Message
library_said(const Saved& saved, const Text& name) {
    if (saved.message.id != MessageId::None) {
        return saved.message;
    }
    if (saved.status == Status::InUse) {
        return in_use(saved, name);
    }
    if (saved.status == Status::Clash) {
        return clash(saved);
    }
    if (saved.status == Status::Full) {
        return {MessageId::LibraryFull, {dsd_session::from_c_text(std::to_string(kMostPins))}};
    }
    const auto* const said = std::find_if(std::begin(kSaid), std::end(kSaid),
                                          [&saved](const Said& one) { return one.status == saved.status; });
    return {said != std::end(kSaid) ? said->id : MessageId::LibraryFailed, {}};
}

Message
library_start_said(const Saved& saved) {
    switch (saved.status) {
        case Status::Busy: return {MessageId::LibraryStartBusy, {}};
        case Status::CannotRead: return {MessageId::LibraryStartUnreadable, {}};
        case Status::Failed: return {MessageId::LibraryStartFailed, {}};
        default: return library_said(saved);
    }
}

namespace {

struct FieldWord {
    const char16_t* key;
    const char* word;
};

/* In the order in which a form has them. */
constexpr FieldWord kFieldWords[] = {{u"name", "name"},
                                     {u"sourceType", "receiver"},
                                     {u"rtlSerial", "serial"},
                                     {u"host", "host"},
                                     {u"port", "port"},
                                     {u"freqMhz", "frequency"},
                                     {u"decodeFlag", "mode"},
                                     {u"trunking", "follow calls"},
                                     {u"gainDb", "gain"},
                                     {u"ppm", "PPM correction"},
                                     {u"bandwidthKhz", "bandwidth"},
                                     {u"biasTee", "bias tee"},
                                     {u"hangtime", "hang time"},
                                     {u"chanCsvPath", "channel map"},
                                     {u"groupCsvPath", "talkgroup list"},
                                     {u"rememberTalkgroups", "heard groups"},
                                     {u"p25BandplanCsvPath", "band plan"},
                                     {u"srcCsvPath", "radio IDs"},
                                     {u"decryptionProfileUid", "decryption"},
                                     {u"extraArgs", "extra options"},
                                     {u"voiceOnly", "voice only"},
                                     {u"skipSilent", "skip silent channels"},
                                     {u"defaultDwellMs", "default dwell"},
                                     {u"defaultHoldMs", "default hold"}};

const FieldWord*
word_of(const Text& key) {
    return std::find_if(std::begin(kFieldWords), std::end(kFieldWords),
                        [&key](const FieldWord& each) { return key == each.key; });
}

} // namespace

const char*
field_word(Store store, const Text& key) {
    static const struct {
        unsigned group;
        const char* word;
    } kGroups[] = {{kReceiverGroup, "receiver"},
                   {kModeGroup, "mode"},
                   {kSiteGroup, "site"},
                   {kKeysGroup, "keys"},
                   {kTargetsGroup, "what it scans"}};

    const FieldWord* const field = word_of(key);
    if (field != std::end(kFieldWords)) {
        return field->word;
    }
    const unsigned group = field_rule(store, key).group;
    const auto* const known =
        std::find_if(std::begin(kGroups), std::end(kGroups), [group](const auto& each) { return each.group == group; });
    return known != std::end(kGroups) ? known->word : "another setting";
}

std::vector<std::string>
clash_words(Store store, std::vector<Clash> replaced) {
    std::vector<std::string> words;
    std::stable_sort(replaced.begin(), replaced.end(),
                     [](const Clash& a, const Clash& b) { return word_of(a.key) < word_of(b.key); });
    for (const Clash& clash : replaced) {
        std::string word = field_word(store, clash.key);
        const bool typed = clash.key == u"name" || clash.key == u"freqMhz" || clash.key == u"host";
        if (typed && clash.shown && !clash.value.empty()) {
            word += " (now " + dsd_session::c_text(clash.value) + ")";
        }
        if (std::find(words.begin(), words.end(), word) == words.end()) {
            words.push_back(word);
        }
    }
    return words;
}

} // namespace dsd_library
