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

} // namespace dsd_library
