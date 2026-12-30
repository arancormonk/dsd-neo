// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "record_table.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

/* A decryption profile is compared by its text: all of it but its label is one group. */
struct Profile {
    Text label;
};

const Table<Profile>&
profile_table() {
    static const Table<Profile> table = sorted<Profile>({
        {u"label", kShown, &read_member<Profile, Text, &Profile::label>, &same_member<Profile, Text, &Profile::label>,
         nullptr},
    });
    return table;
}

Profile
read_profile(const Fields& fields) {
    Profile out;
    read_fields(profile_table(), fields, &out);
    return out;
}

/* What @p visit returns for the table of @p store and its reader. */
template <typename Visit>
auto
with_table(Store store, const Visit& visit) {
    switch (store) {
        case Store::Systems: return visit(system_table(), &read_system);
        case Store::ScanLists: return visit(scan_list_table(), &read_scan_list);
        case Store::Profiles: return visit(profile_table(), &read_profile);
        case Store::Settings:
        default: return visit(settings_table(), &read_settings);
    }
}

/* What of an object the reader does not know. */
Fields
unknown_members(const Json& stored, bool (*knows)(const Text&)) {
    Fields out = members_of(stored);
    for (auto member = out.begin(); member != out.end();) {
        member = knows(member->first) ? out.erase(member) : std::next(member);
    }
    return out;
}

const Json&
stored_in(const Fields& fields, const Text& key) {
    static const Json none;
    const auto field = fields.find(key);
    return field == fields.end() ? none : field->second;
}

/* The id is no field of an edit. The settings have none. */
bool
is_id(Store store, const Text& key) {
    return store != Store::Settings && key == u"uid";
}

} // namespace

void
overwrite(Fields* row, const char16_t* key, Json value) {
    const auto field = row->find(key);
    if (field != row->end()) {
        field->second = std::move(value);
    }
}

void
overwrite_unless(const Fields& draft, Fields* row, const char16_t* key, Json value) {
    if (draft.count(key) == 0) {
        overwrite(row, key, std::move(value));
    }
}

void
keep_unknown(const Fields& before, const Fields& draft, const char16_t* key, bool (*knows)(const Text&), Fields* row) {
    const auto field = row->find(key);
    const Fields unknown = unknown_members(stored_in(before, key), knows);
    if (field != row->end() && draft.count(key) != 0 && !unknown.empty()) {
        Fields object = members_of(field->second);
        object.insert(unknown.begin(), unknown.end());
        field->second = object_json(object);
    }
}

FieldRule
field_rule(Store store, const Text& key) {
    return with_table(store, [&](const auto& table, auto /*read*/) {
        const auto* const row = find_row(table, key);
        return row != nullptr ? row->rule : FieldRule{store == Store::Profiles ? kProfileGroup : kNoGroup, 0, false};
    });
}

bool
fields_clash(Store store, const Text& key, const Text& other) {
    const FieldRule a = field_rule(store, key);
    const FieldRule b = field_rule(store, other);
    return key == other || ((a.group | a.with) & b.group) != 0 || (b.with & a.group) != 0;
}

std::vector<Text>
differing_fields(Store store, const Fields& a, const Fields& b) {
    std::vector<Text> out;
    with_table(store, [&](const auto& table, auto read) {
        const auto of_a = read(a);
        const auto of_b = read(b);
        for (const auto& row : table) {
            const Json& in_a = stored_in(a, row.key);
            const Json& in_b = stored_in(b, row.key);
            const bool same_unknown = row.knows == nullptr || in_a == in_b
                                      || unknown_members(in_a, row.knows) == unknown_members(in_b, row.knows);
            if (!row.same(of_a, of_b) || !same_unknown) {
                out.push_back(row.key);
            }
        }
        std::set<Text> unknown;
        for (const Fields* const record : {&a, &b}) {
            for (const auto& field : *record) {
                if (!is_id(store, field.first) && find_row(table, field.first) == nullptr
                    && stored_in(a, field.first) != stored_in(b, field.first)) {
                    unknown.insert(field.first);
                }
            }
        }
        out.insert(out.end(), unknown.begin(), unknown.end());
    });
    return out;
}

void
settle(Store store, const Fields& before, const Fields& draft, Fields* row) {
    Fields out = *row; /* so that @p row is whole when there is too little memory */
    const auto uid = before.find(u"uid");
    if (uid != before.end() && is_id(store, uid->first)) {
        out[uid->first] = uid->second;
    }
    if (store == Store::Systems) {
        settle_system(before, draft, &out);
    } else if (store == Store::ScanLists) {
        settle_scan_list(before, draft, &out);
    } else if (store == Store::Settings) {
        settle_settings(before, draft, &out);
    }
    row->swap(out);
}

} // namespace dsd_library
