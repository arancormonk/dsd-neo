// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the programs say once about the library, each for itself. Who has told what is in the settings, beside what its
   maker noted (library_made.h). */

#include <dsd-neo/app_control/library_notices.h>

#include <algorithm>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_change.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_made.h"
#include "stored_json.h"
#include "window_index.h"

namespace dsd_library {

namespace {

using dsd_session::from_c_text;
using dsd_session::Message;
using dsd_session::MessageId;

constexpr const char16_t* kBy = u"made/by";
constexpr const char16_t* kBrought = u"made/brought";
constexpr const char16_t* kLeft = u"made/left";

/* By StaysFile: how the note calls it, and the end of the sentence. */
constexpr struct {
    const char16_t* word;
    const char* reason;
} kReasons[] = {
    {u"unreadable", "it cannot be read"},
    {u"otherKind", "it is a list and no system"},
    {u"noRecipe", "it does not say how to receive the system"},
    {u"pathNoText", "its file name cannot be used"},
    {u"configNotRead", "config.ini cannot be read whole"},
    {u"receiverNumber", "config.ini names the receiver by its number"},
    {u"receiverSerial", "config.ini names the receiver by an invalid serial"},
    {u"receiverSoapy", "config.ini names a SoapySDR device"},
    {u"cannotStart", "the receiver in config.ini cannot run it"},
};

static_assert(sizeof kReasons / sizeof kReasons[0] == kStaysFileReasons, "one for each StaysFile");

/* By Notice, as it is noted that it was told. */
constexpr const char16_t* kNotices[] = {u"brought",        u"sharedNow", u"leftOut", u"filesLeft",
                                        u"configVariable", u"elsewhere", u"lost"};

/* By Store, in a sentence. */
constexpr const char* kStoreNames[] = {"saved systems", "scan lists", "decryption profiles", "settings"};

/* What the terminal's line has room for, in bytes. */
constexpr std::size_t kLineBytes = 110;

Text
number(std::size_t count) {
    return from_c_text(std::to_string(count));
}

const char16_t*
told_key(Program program) {
    return program == Program::Terminal ? u"made/toldTerminal" : u"made/toldWindow";
}

/* How it is noted that @p incident of @p what was told. */
Json
told_word(Notice what, const std::string& incident) {
    const Text word = kNotices[static_cast<std::size_t>(what)];
    return text_json(incident.empty() ? word : word + u":" + from_c_text(incident));
}

/* Which loss @p one is, for whoever was told. One that was told before somebody saved over the store is told once more
   after it: a warning that comes twice does no harm, and one that stays away does. */
std::string
incident_of(const Damage::One& one) {
    return std::to_string(static_cast<int>(one.store)) + "-" + std::to_string(static_cast<int>(one.why)) + "-"
           + one.which;
}

/* Which folder with which others @p data is: by what it is too, for another one can come to its path. */
std::string
incident_of(const Pairing& data) {
    const std::string folder = canonical(data.data_dir);
    std::string all = (folder.empty() ? data.data_dir : folder) + '\n' + std::to_string(data.object.volume);
    for (const unsigned char byte : data.object.id) {
        all += ' ' + std::to_string(byte);
    }
    std::vector<std::string> others = data.others;
    std::sort(others.begin(), others.end());
    for (const std::string& other : others) {
        all += '\n' + other;
    }
    return std::to_string(digest_of(Json(all.begin(), all.end())));
}

/* The config folders of the other lists that @p data is used with. */
std::string
others_of(const Pairing& data) {
    std::string out;
    for (const std::string& other : data.others) {
        out += (out.empty() ? "" : ", ") + other;
    }
    return out;
}

/* @p path in @p room bytes, without some of its middle when it is longer. */
std::string
cut(const std::string& path, std::size_t room) {
    const auto is_inside = [&path](std::size_t at) {
        return at < path.size() && (static_cast<unsigned char>(path[at]) & 0xC0U) == 0x80U;
    };
    if (path.size() <= room || room < 3) {
        return path;
    }
    std::size_t front = (room - 3) / 2;
    std::size_t back = path.size() - (room - 3 - front);
    while (front > 0 && is_inside(front)) {
        --front;
    }
    while (is_inside(back)) {
        ++back;
    }
    return path.substr(0, front) + "..." + path.substr(back);
}

/* The sentence @p id with @p paths, as far as the line of @p program has room for them. */
Message
with_paths(MessageId id, const std::vector<std::string>& paths, Program program) {
    Message out = {id, std::vector<Text>(paths.size())};
    const std::size_t words =
        dsd_session::c_text(dsd_session::message_text(dsd_session::message_source(id), out.args)).size();
    const std::size_t room = (kLineBytes - std::min(words, kLineBytes)) / paths.size();
    std::transform(paths.begin(), paths.end(), out.args.begin(), [room, program](const std::string& path) {
        const Text text = from_c_text(path); /* in which a byte that is no text has become three */
        return program == Program::Terminal ? from_c_text(cut(dsd_session::c_text(text), room)) : text;
    });
    return out;
}

/* Whether @p one was the window's list of imported files, for which the systems are said to have lost something. */
bool
is_import_list(const Damage::One& one) {
    const bool is_old = one.why == Damage::Why::OldStore || one.why == Damage::Why::KeptBefore;
    return is_old && one.kept.compare(0, std::strlen(kWindowIndex), kWindowIndex) == 0;
}

Message
lost_said(const std::vector<Damage::One>& lost) {
    const Damage::One& first = lost.front();
    const auto all_are = [&lost](Damage::Why why) {
        return std::all_of(lost.begin(), lost.end(), [why](const Damage::One& one) { return one.why == why; });
    };
    if (all_are(Damage::Why::BeganEmpty)) {
        return {MessageId::LibraryBeganEmpty, {}};
    }
    if (all_are(Damage::Why::Unknown)) {
        return {MessageId::LibraryLossesUnknown, {}};
    }
    const bool is_read = first.why == Damage::Why::Damaged || first.why == Damage::Why::OldStore;
    if (lost.size() == 1 && is_import_list(first)) {
        return {MessageId::LibraryImportListDamaged, {}};
    }
    if (lost.size() == 1 && (is_read || first.why == Damage::Why::Gone)) {
        return {is_read ? MessageId::LibraryStoreDamaged : MessageId::LibraryStoreGone,
                {from_c_text(lost_name(first))}};
    }
    return {MessageId::LibrarySomeLost, {}};
}

Message
imports_left_said(const std::vector<LeftOut::Import>& imports) {
    const StaysFile why = imports.front().why;
    if (imports.size() == 1) {
        return {MessageId::LibraryImportLeft, {from_c_text(left_out_reason(why))}};
    }
    const bool same =
        std::all_of(imports.begin(), imports.end(), [why](const LeftOut::Import& import) { return import.why == why; });
    const bool of_config = why == StaysFile::ConfigNotRead || why == StaysFile::ReceiverNumber
                           || why == StaysFile::ReceiverSerial || why == StaysFile::ReceiverSoapy;
    return same && of_config
               ? Message{MessageId::LibraryImportsLeftFor, {number(imports.size()), from_c_text(left_out_reason(why))}}
               : Message{MessageId::LibraryImportsLeft, {number(imports.size())}};
}

/* One that there can be only once. */
Owed
once(Notice what, Message said) {
    Owed out;
    out.what = what;
    out.incidents.emplace_back();
    out.said = std::move(said);
    return out;
}

/* What is to be said of the making, whether it was or not. */
void
add_of_making(const Made& made, Program program, const Pairing& data, std::vector<Owed>* out) {
    const bool is_maker = made.by == program;
    const bool is_window = program == Program::Window;
    if (is_maker && made.of_terminal > 0) {
        const auto count = static_cast<std::size_t>(made.of_terminal);
        const MessageId one = is_window ? MessageId::LibraryBroughtOne : MessageId::LibraryMadeOne;
        const MessageId many = is_window ? MessageId::LibraryBroughtMany : MessageId::LibraryMadeMany;
        out->push_back(once(Notice::Brought, count == 1 ? Message{one, {}} : Message{many, {number(count)}}));
    }
    /* Something of the other program has to be here. */
    const bool is_shared = is_window ? made.of_terminal > 0 : !is_maker && made.of_window > 0;
    if (is_shared && data.is == Pairing::Is::Ours) {
        out->push_back(once(Notice::SharedNow, {MessageId::LibrarySharedNow, {}}));
    }
    if (!made.left.imports.empty()) {
        out->push_back(once(Notice::LeftOut, imports_left_said(made.left.imports)));
    }
    const std::size_t files = made.left.window_files.size();
    if (files != 0) {
        out->push_back(once(Notice::FilesLeft, files == 1 ? Message{MessageId::LibraryFileStays, {}}
                                                          : Message{MessageId::LibraryFilesStay, {number(files)}}));
    }
}

/* One loss as a row of left_rows(). */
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
        return dsd_session::c_text(
            dsd_session::message_text(dsd_session::message_source(MessageId::LibraryLossesUnknown), {}));
    }
    std::string out = lost_name(one);
    out.front() = static_cast<char>(out.front() - 'a' + 'A');
    return out + ": " + kWhy[static_cast<std::size_t>(one.why)]
           + (one.kept.empty() ? "" : "; the file is kept as " + one.kept);
}

/* What @p program noted in @p settings that it has told. */
std::vector<Json>
told_in(const Fields& settings, Program program) {
    const auto known = settings.find(told_key(program));
    return known != settings.end() ? elements_of(known->second) : std::vector<Json>();
}

} // namespace

const char*
left_out_reason(StaysFile why) {
    return kReasons[static_cast<std::size_t>(why)].reason;
}

std::vector<std::string>
left_rows(const LeftOut& left, const Damage& damage) {
    std::vector<std::string> out; // the losses first: the files can be many
    std::transform(damage.all.begin(), damage.all.end(), std::back_inserter(out), row_of);
    std::transform(left.imports.begin(), left.imports.end(), std::back_inserter(out),
                   [](const LeftOut::Import& import) { return import.name + ": " + left_out_reason(import.why); });
    out.insert(out.end(), left.window_files.begin(), left.window_files.end());
    return out;
}

Message
old_change_said(dsd_app_lists_reason why) {
    return {why == DSD_APP_LISTS_NO_ROOM ? MessageId::LibraryOldChangeNoRoom : MessageId::LibraryOldChange, {}};
}

const char*
lost_name(const Damage::One& one) {
    return is_import_list(one) ? "list of imported files" : kStoreNames[static_cast<std::size_t>(one.store)];
}

WentOn
go_on(Library* library, const Damage& shown, const Pairing& data) {
    WentOn out;
    const Status read = library->load();
    out.data =
        pair_folder(data.data_dir, dsd_managed_config_dir(), read == Status::Ok ? WasLoaded::Yes : WasLoaded::No);
    Saved saved;
    saved.status = read;
    if (read == Status::Ok) {
        saved = library->accept(shown);
    }
    if (saved.status != Status::Ok) {
        out.said = library_said(saved);
        return out;
    }
    if (data.is != Pairing::Is::Ours) {
        out.data = take_folder(data, dsd_managed_config_dir());
    }
    out.done = out.data.is == Pairing::Is::Ours;
    if (!out.done) {
        out.said = {MessageId::LibraryAcceptFolder, {}};
    }
    return out;
}

Message
owners_said(Owners owners, const Pairing& data) {
    switch (owners) {
        case Owners::Certain: break;
        case Owners::NotNow: return {MessageId::LibraryOwnersNotNow, {}};
        case Owners::NoLock: return {MessageId::LibraryOwnersNoLock, {}};
        case Owners::OtherFolder:
            return {data.is == Pairing::Is::Several ? MessageId::LibraryOwnersSeveral : MessageId::LibraryOwnersUntold,
                    {}};
        case Owners::Lost: return {MessageId::LibraryOwnersLost, {}};
    }
    return {};
}

namespace {

/* Why there are no shared lists, for the terminal and for the window, and whether the window has a next step for it. */
struct WhyOld {
    dsd_app_lists_reason why = DSD_APP_LISTS_NO_REASON;
    MessageId said = MessageId::None;
    MessageId window = MessageId::None;
    bool names_it = false;
    bool has_next = false;
};

constexpr WhyOld kWhyOld[] = {
    {DSD_APP_LISTS_WINDOW_STORES, MessageId::LibraryWindowFirst, MessageId::None, false, false},
    {DSD_APP_LISTS_RESTORE_WAITS, MessageId::LibraryWindowRestore, MessageId::LibraryOwnRestore, false, true},
    {DSD_APP_LISTS_OTHERS_RUN, MessageId::LibraryOthersRun, MessageId::LibraryOwnOthersRun, false, true},
    {DSD_APP_LISTS_NO_ROOM, MessageId::LibraryNoneNoRoom, MessageId::LibraryOwnNoRoom, false, true},
    {DSD_APP_LISTS_TOO_MANY, MessageId::LibraryNoneTooMany, MessageId::LibraryOwnTooMany, false, true},
    {DSD_APP_LISTS_OTHER_OWNER, MessageId::LibraryOtherOwner, MessageId::LibraryOtherOwner, true, false},
    {DSD_APP_LISTS_UNREADABLE, MessageId::LibraryNoneUnreadable, MessageId::LibraryOwnNoUse, true, true},
    {DSD_APP_LISTS_TOO_LARGE, MessageId::LibraryNoneTooLarge, MessageId::LibraryOwnTooLarge, true, false},
    {DSD_APP_LISTS_NO_RIGHT, MessageId::LibraryNoneUnwritable, MessageId::LibraryOwnNoUse, true, true},
};

const WhyOld*
why_old(const Obstacle& why) {
    const auto* const known = std::find_if(std::begin(kWhyOld), std::end(kWhyOld),
                                           [&why](const WhyOld& one) { return one.why == why.reason; });
    return known != std::end(kWhyOld) ? known : nullptr;
}

bool
has_no_folder(const Obstacle& why) {
    return why.reason == DSD_APP_LISTS_NO_RIGHT && why.name.empty();
}

Message
about(const WhyOld& known, MessageId said, const Obstacle& why) {
    return {said, known.names_it ? std::vector<Text>{from_c_text(why.name)} : std::vector<Text>()};
}

} // namespace

Message
lists_said(Source lists, const Obstacle& why) {
    if (lists != DSD_APP_LISTS_OLD) {
        return {why.reason == DSD_APP_LISTS_GONE ? MessageId::LibraryRemoved : MessageId::LibraryUnavailable, {}};
    }
    if (has_no_folder(why)) {
        return {MessageId::LibraryNoneNoFolder, {}};
    }
    const WhyOld* const known = why_old(why);
    return known != nullptr ? about(*known, known->said, why) : Message{MessageId::LibraryNoneYet, {}};
}

OwnLists
own_lists_said(const Obstacle& why) {
    OwnLists out;
    const WhyOld* const known = why_old(why);
    if (has_no_folder(why)) {
        out.said = {{MessageId::LibraryOwnNoFolder, {}}};
    } else if (known != nullptr && known->window != MessageId::None) {
        out.said = {about(*known, known->window, why)};
        if (known->has_next) {
            out.said.push_back({MessageId::LibraryOwnUntilThen, {}});
        }
    }
    out.only_on_request = out.said.size() == 1; // without a next step
    return out;
}

std::vector<Message>
accept_said(const Damage& damage, const Pairing& data) {
    std::vector<Message> out = {{MessageId::LibraryAccept, {}}};
    if (data.is == Pairing::Is::Several) {
        out.push_back({MessageId::LibraryAcceptOthers, {from_c_text(others_of(data))}});
    }
    if (damage.unsets_limit) {
        out.push_back({MessageId::LibraryAcceptLimit, {}});
    }
    return out;
}

Message
unavailable_said(const Obstacle& why) {
    const auto about = [&why](MessageId id) {
        return why.name.empty() ? Message() : Message{id, {from_c_text(why.name)}};
    };
    switch (why.reason) {
        case DSD_APP_LISTS_OTHERS_RUN: return {MessageId::LibraryNowBusy, {}};
        case DSD_APP_LISTS_UNREADABLE: return about(MessageId::LibraryNowUnreadable);
        case DSD_APP_LISTS_NO_ROOM: return {MessageId::LibraryNowNoRoom, {}};
        case DSD_APP_LISTS_NO_RIGHT: return about(MessageId::LibraryNowNoUse);
        case DSD_APP_LISTS_GONE: return {MessageId::LibraryNowRemoved, {}};
        default: return {};
    }
}

bool
is_of_making(const Text& key) {
    return key.compare(0, 5, u"made/") == 0;
}

void
note_made(const Made& made, Fields* settings) {
    Fields brought;
    brought[u"terminal"] = whole_json(made.of_terminal);
    brought[u"window"] = whole_json(made.of_window);
    std::vector<Json> left;
    std::transform(made.left.imports.begin(), made.left.imports.end(), std::back_inserter(left),
                   [](const LeftOut::Import& import) {
                       Fields fields;
                       fields[u"name"] = text_json(from_c_text(import.name));
                       fields[u"why"] = text_json(kReasons[static_cast<std::size_t>(import.why)].word);
                       return object_json(fields);
                   });
    std::transform(made.left.window_files.begin(), made.left.window_files.end(), std::back_inserter(left),
                   [](const std::string& file) {
                       Fields fields;
                       fields[u"file"] = text_json(from_c_text(file));
                       return object_json(fields);
                   });
    (*settings)[kBy] = text_json(made.by == Program::Terminal ? u"terminal" : u"window");
    (*settings)[kBrought] = object_json(brought);
    if (!left.empty()) {
        (*settings)[kLeft] = list_json(left);
    }
}

bool
read_made(const Fields& settings, Made* out) {
    const Text by = text_of(value_in(settings, kBy));
    if (by != u"terminal" && by != u"window") {
        return false;
    }
    out->by = by == u"terminal" ? Program::Terminal : Program::Window;
    const auto json_of = [&settings](const char16_t* key) {
        const auto field = settings.find(key);
        return field != settings.end() ? field->second : Json();
    };
    const Fields brought = members_of(json_of(kBrought));
    (void)int64_of(value_in(brought, u"terminal"), &out->of_terminal);
    (void)int64_of(value_in(brought, u"window"), &out->of_window);
    for (const Json& json : elements_of(json_of(kLeft))) {
        const Fields fields = members_of(json);
        const Text word = text_of(value_in(fields, u"why"));
        const auto* const known = std::find_if(std::begin(kReasons), std::end(kReasons),
                                               [&word](const auto& reason) { return word == reason.word; });
        if (known != std::end(kReasons)) {
            out->left.imports.push_back({dsd_session::c_text(text_of(value_in(fields, u"name"))),
                                         static_cast<StaysFile>(known - std::begin(kReasons))});
        } else if (fields.count(u"file") != 0) {
            out->left.window_files.push_back(dsd_session::c_text(text_of(value_in(fields, u"file"))));
        }
    }
    return true;
}

std::vector<Owed>
Library::owed(Program program, const Pairing& data, bool has_variable, const std::vector<Owed>& besides) const {
    std::vector<Owed> out;
    const std::vector<Row>& settings = rows(Store::Settings);
    /* While they cannot be read nobody knows what was told, and it is told once more. */
    const Fields fields = settings.empty() ? Fields() : settings.front().fields;
    const std::vector<Json> before = told_in(fields, program);
    const auto is_told = [&](Notice what, const std::string& incident) {
        const bool is_shown = std::any_of(besides.begin(), besides.end(), [&](const Owed& one) {
            return one.what == what && one.mark == mark()
                   && std::find(one.incidents.begin(), one.incidents.end(), incident) != one.incidents.end();
        });
        return !is_shown && std::find(before.begin(), before.end(), told_word(what, incident)) != before.end();
    };
    Made made;
    if (read_made(fields, &made)) {
        add_of_making(made, program, data, &out);
    }
    if (program == Program::Window && has_variable) {
        out.push_back(once(Notice::ConfigVariable, {MessageId::LibraryConfigVariable, {}}));
    }
    if (data.is == Pairing::Is::Several || data.is == Pairing::Is::NotBrought) {
        std::vector<std::string> paths = {dsd_managed_config_dir()};
        const bool is_several = data.is == Pairing::Is::Several;
        if (is_several) {
            paths.push_back(others_of(data));
        }
        out.push_back(once(
            Notice::Elsewhere,
            with_paths(is_several ? MessageId::LibraryElsewhere : MessageId::LibraryOldElsewhere, paths, program)));
        out.back().incidents.front() = incident_of(data);
    }
    out.erase(std::remove_if(out.begin(), out.end(),
                             [&is_told](const Owed& one) { return is_told(one.what, one.incidents.front()); }),
              out.end());
    std::vector<Damage::One> lost = damage().all;
    lost.erase(std::remove_if(lost.begin(), lost.end(),
                              [&is_told](const Damage::One& one) { return is_told(Notice::Lost, incident_of(one)); }),
               lost.end());
    if (!lost.empty()) {
        Owed of_lost;
        of_lost.what = Notice::Lost;
        std::transform(lost.begin(), lost.end(), std::back_inserter(of_lost.incidents),
                       [](const Damage::One& one) { return incident_of(one); });
        of_lost.said = lost_said(lost);
        out.push_back(std::move(of_lost));
    }
    std::for_each(out.begin(), out.end(), [this](Owed& one) { one.mark = mark(); });
    return out;
}

Saved
Library::told(Program program, const std::vector<Owed>& notices) {
    return guarded([&]() {
        return commit(m_loaded.get(), deadline_in(m_wait_ms), nullptr, [&](const Loaded& now) {
            std::vector<Owed> of_this;
            std::copy_if(notices.begin(), notices.end(), std::back_inserter(of_this),
                         [&now](const Owed& one) { return one.mark == now.mark; });
            if (of_this.empty() || unreadable(now, Store::Settings)) {
                return only(of_this.empty() ? Status::Ok : Status::CannotRead);
            }
            const Row& settings = now.at(Store::Settings).stored.rows.front();
            std::vector<Json> told = told_in(settings.fields, program);
            const std::size_t before = told.size();
            for (const Owed& one : of_this) {
                for (const std::string& incident : one.incidents) {
                    const Json word = told_word(one.what, incident);
                    if (std::find(told.begin(), told.end(), word) == told.end()) {
                        told.push_back(word);
                    }
                }
            }
            /* Settings that were lost are not written over for this: it is told once more then. */
            if (told.size() == before || now.at(Store::Settings).stored.state != StoredRows::State::Whole) {
                return only(Status::Ok);
            }
            Fields fields = settings.fields;
            fields[told_key(program)] = list_json(told);
            return write_record(now, Store::Settings, settings, std::move(fields));
        });
    });
}

LeftOut
Library::left_out() const {
    const std::vector<Row>& settings = rows(Store::Settings);
    Made made;
    if (!settings.empty()) {
        (void)read_made(settings.front().fields, &made);
    }
    return made.left;
}

} // namespace dsd_library
