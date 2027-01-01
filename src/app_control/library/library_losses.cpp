// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_losses.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/nonce.h>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_commit.h"
#include "library_merge.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

/* As the note calls them, in the order of their values. */
constexpr const char16_t* kStoreWords[] = {u"systems", u"scanLists", u"profiles", u"settings"};
constexpr const char16_t* kWhyWords[] = {u"damaged",    u"gone",           u"beganEmpty", u"oldStore",
                                         u"keptBefore", u"settingsMended", u"otherId",    u"unknown"};

template <typename Value, std::size_t Count>
bool
read_word(const Fields& fields, const char16_t* key, const char16_t* const (&words)[Count], Value* out) {
    const Text word = text_of(value_in(fields, key));
    const auto* const known = std::find(std::begin(words), std::end(words), word);
    *out = static_cast<Value>(known - std::begin(words));
    return known != std::end(words);
}

bool
read_one(const Json& json, Damage::One* out) {
    const Fields fields = members_of(json);
    out->kept = dsd_session::c_text(text_of(value_in(fields, u"kept")));
    out->which = dsd_session::c_text(text_of(value_in(fields, u"id")));
    return read_word(fields, u"store", kStoreWords, &out->store) && read_word(fields, u"why", kWhyWords, &out->why);
}

std::string
random_id() {
    std::uint64_t random = 0;
    dsd_nonce_fill(&random, sizeof random);
    return std::to_string(random);
}

/* The note of @p lost that is called @p id. */
Json
text_of_note(const std::string& id, const std::vector<Damage::One>& lost) {
    std::vector<Json> all;
    std::transform(lost.begin(), lost.end(), std::back_inserter(all), [](const Damage::One& one) {
        Fields fields;
        fields[u"id"] = text_json(dsd_session::from_c_text(one.which));
        fields[u"store"] = text_json(kStoreWords[static_cast<std::size_t>(one.store)]);
        fields[u"why"] = text_json(kWhyWords[static_cast<std::size_t>(one.why)]);
        if (!one.kept.empty()) {
            fields[u"kept"] = text_json(dsd_session::from_c_text(one.kept));
        }
        return object_json(fields);
    });
    Fields note;
    note[u"id"] = text_json(dsd_session::from_c_text(id));
    note[u"lost"] = list_json(all);
    return object_json(note);
}

/* A file by which one it is, its size and its time; anything else by what it is. */
std::string
text_of_look(const FileLook& look) {
    const dsd_file_mark_t& mark = look.mark;
    std::string out = "file " + std::to_string(static_cast<int>(look.kind)) + " " + std::to_string(mark.object.volume);
    for (const unsigned char byte : mark.object.id) {
        out += " " + std::to_string(byte);
    }
    return out + " " + std::to_string(mark.identity.size) + " " + std::to_string(mark.identity.mtime_s) + " "
           + std::to_string(mark.identity.mtime_ns);
}

/* Takes the earlier losses out of @p lost of which nothing was kept: the next one says the same of @p store. */
void
drop_earlier(Store store, Damage::Why why, std::vector<Damage::One>* lost) {
    lost->erase(std::remove_if(lost->begin(), lost->end(),
                               [store, why](const Damage::One& one) {
                                   return one.store == store && one.why == why && one.kept.empty();
                               }),
                lost->end());
}

} // namespace

LossNote
loss_note(const FileText& text) {
    LossNote out;
    out.look = text.look;
    if (text.state == FileText::State::Missing) {
        return out;
    }
    Fields fields;
    bool is_known = text.state == FileText::State::Read && parse_object(text.text.data(), text.text.size(), &fields);
    out.id = dsd_session::c_text(text_of(value_in(fields, u"id")));
    for (const Json& json : elements_of(fields[u"lost"])) {
        Damage::One one;
        is_known = is_known && read_one(json, &one) && !one.which.empty();
        out.lost.push_back(one);
    }
    /* Anything but what is written here says nothing for certain. */
    out.is_unknown = !is_known || out.id.empty() || text_of_note(out.id, out.lost) != text.text;
    if (out.is_unknown) {
        out.id = text_of_look(text.look);
        out.lost.assign(1, {Store::Systems, Damage::Why::Unknown, std::string(), out.id});
    }
    return out;
}

Json
loss_text(const std::vector<Damage::One>& lost) {
    return text_of_note(random_id(), lost);
}

void
add_loss(Store store, Damage::Why why, const std::string& kept, std::vector<Damage::One>* lost) {
    if (std::none_of(lost->begin(), lost->end(), [&](const Damage::One& known) {
            return known.store == store && known.why == why && known.kept == kept;
        })) {
        lost->push_back({store, why, kept, random_id()});
    }
}

void
take_over(LossNote* note) {
    if (note->is_unknown) {
        note->lost.front().which = random_id();
        note->is_unknown = false;
    }
}

bool
add_losses_of(Store store, const LoadedStore& read, bool is_noted, LossNote* note) {
    const auto add = [&](Damage::Why why) {
        drop_earlier(store, why, &note->lost);
        note->lost.push_back(
            {store, why, std::string(), is_noted ? random_id() : note->id + ":" + std::to_string(read.digest)});
    };
    const bool is_gone = read.stored.state == StoredRows::State::Missing;
    const bool is_damaged = read.stored.state == StoredRows::State::Damaged;
    if (is_gone || is_damaged) {
        add(is_gone ? Damage::Why::Gone : Damage::Why::Damaged);
    }
    if (read.given.lost) {
        add(Damage::Why::OtherId);
    }
    return is_gone || is_damaged || read.given.lost;
}

Damage
losses_of(const Loaded& now) {
    Damage out;
    LossNote note = now.note;
    out.mark = now.mark;
    out.content = note.id;
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles, Store::Settings}) {
        const LoadedStore& read = now.at(store);
        /* What is in a store that lost nothing is no part of it: other programs save there all the time. */
        out.content += " " + std::to_string(static_cast<int>(read.stored.state));
        if (add_losses_of(store, read, false, &note)) {
            out.content += ":" + std::to_string(read.digest);
        }
    }
    out.all = std::move(note.lost);
    const std::vector<Row>& settings = now.at(Store::Settings).stored.rows;
    out.unsets_limit = out.has_settings() && (settings.empty() || !has_recording_limit(settings.front().fields));
    return out;
}

} // namespace dsd_library
