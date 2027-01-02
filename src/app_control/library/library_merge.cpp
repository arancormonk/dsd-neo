// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_merge.h"

#include <algorithm>
#include <cstddef>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <iterator>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "stored_json.h"

namespace dsd_library {

namespace {

/* Those of @p keys that @p other does not have. Both are few. */
bool
has(const std::vector<Text>& keys, const Text& key) {
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

/* An id for the record or entry @p fields, unless it has one that is not in @p taken yet. */
bool
give_id(const Text& uid, std::set<Text>* taken, Fields* fields, Text* given) {
    *given = uid;
    while (given->empty() || taken->count(*given) != 0) {
        *given = new_id();
    }
    taken->insert(*given);
    if (*given == uid) {
        return false;
    }
    (*fields)[u"uid"] = text_json(*given);
    return true;
}

/* The same for the entries of the scan list @p list. */
bool
give_entry_ids(std::set<Text>* taken, Fields* list) {
    const auto field = list->find(u"entries");
    if (field == list->end() || text_of(value_in(*list, u"targetSource")) == u"csv") {
        return false;
    }
    bool given = false;
    std::vector<Json> entries = elements_of(field->second);
    for (Json& entry : entries) {
        Fields members = members_of(entry);
        Text uid;
        if (give_id(text_of(value_in(members, u"uid")), taken, &members, &uid)) {
            entry = object_json(members);
            given = true;
        }
    }
    if (given) {
        field->second = list_json(entries);
    }
    return given;
}

/* Whether @p id is null or an empty text. */
bool
is_none(const Json& id) {
    const Kind kind = value_of(id).kind;
    return kind == Kind::String ? text_of(value_of(id)).empty()
                                : kind == Kind::Nothing && std::string(id.begin(), id.end()) == "null";
}

/* Whether the field @p key is one by itself for put_over(). What is not here belongs to the rest, also what comes later. */
bool
is_by_itself(Store store, const Text& key) {
    static const std::vector<Text> kOfSystem = {u"name",     u"groupCsvPath", u"srcCsvPath", u"rememberTalkgroups",
                                                u"hangtime", u"lastHeard"};
    static const std::vector<Text> kOfList = {u"name",           u"voiceOnly",     u"skipSilent",
                                              u"defaultDwellMs", u"defaultHoldMs", u"lastHeard"};
    return has(store == Store::Systems ? kOfSystem : kOfList, key);
}

/* @p opened with what @p draft says. */
Fields
drafted(Store store, const Fields& opened, const Fields& draft) {
    Fields mine = opened;
    for (const auto& field : draft) {
        mine[field.first] = field.second;
    }
    settle(store, opened, draft, &mine); /* what the editor does not know of an object is no change of its */
    return mine;
}

} // namespace

Text
new_id() {
    static const char16_t kDigits[] = u"0123456789abcdef";
    std::random_device random;
    std::uniform_int_distribution<unsigned> digit(0, 15);
    Text out = u"00000000-0000-4000-8000-000000000000";
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (i == 19) {
            out[i] = kDigits[8 + digit(random) % 4]; /* the variant; the 4 before it is the version */
        } else if (out[i] == u'0') {
            out[i] = kDigits[digit(random)];
        }
    }
    return out;
}

const Row*
find_row(const std::vector<Row>& rows, Store store, const Text& uid) {
    if (uid.empty() != (store == Store::Settings)) {
        return nullptr;
    }
    const auto row = std::find_if(rows.begin(), rows.end(), [&uid](const Row& r) { return r.uid == uid; });
    return row != rows.end() ? &*row : nullptr;
}

IdsGiven
give_ids(Store store, std::vector<Row>* rows, std::size_t last) {
    IdsGiven out;
    if (store != Store::Systems && store != Store::ScanLists) {
        return out;
    }
    std::set<Text> records;
    for (Row& row : *rows) {
        Text uid;
        const auto was = row.fields.find(u"uid");
        /* Null and an empty text are none; a number too large to be read is one. */
        const bool had_one = was != row.fields.end() && !is_none(was->second);
        if (give_id(row.uid, &records, &row.fields, &uid)) {
            row.uid = uid;
            out.records = true;
            out.lost = out.lost || had_one;
        }
    }
    if (store == Store::ScanLists) {
        std::set<Text> entries;
        for (std::size_t i = 0; i < rows->size(); ++i) {
            out.entries |= i != last && give_entry_ids(&entries, &(*rows)[i].fields);
        }
        out.entries |= last < rows->size() && give_entry_ids(&entries, &(*rows)[last].fields);
    }
    return out;
}

std::vector<Clash>
clashes_of(Store store, const std::vector<Text>& keys, const Fields& present) {
    std::vector<Clash> out;
    std::transform(keys.begin(), keys.end(), std::back_inserter(out), [store, &present](const Text& key) {
        Clash clash;
        clash.key = key;
        clash.shown = field_rule(store, key).may_show;
        if (clash.shown) {
            clash.value = text_of(value_in(present, key.c_str()));
        }
        return clash;
    });
    return out;
}

Merged
merge(Store store, const Fields& opened, const Fields& draft, const Fields& present, bool insists) {
    Merged out;
    const Fields mine = drafted(store, opened, draft);
    const std::vector<Text> theirs = differing_fields(store, opened, present);
    const std::vector<Text> left = differing_fields(store, mine, present);
    std::vector<Text> wanted = differing_fields(store, opened, mine);
    for (const auto& field : draft) {
        if (insists && !has(wanted, field.first)) {
            wanted.push_back(field.first);
        }
    }
    for (const Text& key : wanted) {
        if (has(left, key)) { /* else both made the same change */
            out.changes.push_back(key);
        }
    }
    std::vector<Text> clashing;
    std::copy_if(theirs.begin(), theirs.end(), std::back_inserter(clashing), [&](const Text& other) {
        return std::any_of(out.changes.begin(), out.changes.end(),
                           [&](const Text& key) { return fields_clash(store, key, other); });
    });
    out.clashes = clashes_of(store, clashing, present);
    out.fields = present;
    if (!out.clashes.empty() || out.changes.empty()) {
        return out;
    }
    /* All that the edit sets but for what the other side changed, which it leaves alone or has the same. Not only the
       changes: that an edit says a field again next to a new mode keeps it. A field it only hands on as it was opened is
       not written over another text, whatever either means now, unless the edit is what brings it into force. */
    const auto handed_on = [&](const Fields::value_type& field) {
        const auto was = opened.find(field.first);
        const auto is = present.find(field.first);
        return was != opened.end() && was->second == field.second && (is == present.end() || is->second != was->second);
    };
    Fields applied;
    std::copy_if(draft.begin(), draft.end(), std::inserter(applied, applied.end()),
                 [&](const Fields::value_type& field) {
                     return !has(theirs, field.first) && (has(out.changes, field.first) || !handed_on(field));
                 });
    for (const auto& field : applied) {
        out.fields[field.first] = field.second;
    }
    settle(store, present, applied, &out.fields);
    return out;
}

Merged
put_over(Store store, const Fields& opened, const Fields& draft, const Fields& seen, const Fields& present) {
    const Fields mine = drafted(store, opened, draft);
    const std::vector<Text> wanted = differing_fields(store, opened, mine);
    const bool rest_is_mine =
        !std::all_of(wanted.begin(), wanted.end(), [store](const Text& key) { return is_by_itself(store, key); });
    const auto is_mine = [&](const Text& key) { return is_by_itself(store, key) ? has(wanted, key) : rest_is_mine; };
    Merged out;
    std::vector<Text> since = differing_fields(store, seen, present);
    since.erase(std::remove(since.begin(), since.end(), u"lastHeard"), since.end());
    out.clashes = clashes_of(store, since, present);
    std::vector<Text> theirs = differing_fields(store, opened, present);
    const std::vector<Text> left = differing_fields(store, mine, present);
    theirs.erase(
        std::remove_if(theirs.begin(), theirs.end(), [&](const Text& key) { return !is_mine(key) || !has(left, key); }),
        theirs.end());
    out.replaced = clashes_of(store, theirs, present);
    for (const auto& field : present) {
        if (field.first == u"uid" || !is_mine(field.first)) {
            out.fields.insert(field);
        }
    }
    for (const auto& field : mine) {
        if (field.first != u"uid" && is_mine(field.first)) {
            out.fields[field.first] = field.second;
        }
    }
    out.changes = differing_fields(store, present, out.fields);
    return out;
}

} // namespace dsd_library
