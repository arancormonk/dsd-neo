// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_namings.h"

#include <algorithm>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/managed_share.h>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "../session/text_rules.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_references.h"

namespace dsd_library {

namespace {

using ListNames = std::set<std::pair<std::string, bool>>;

void
note_reference(const dsd_app_scan_csv_reference* reference, void* names) {
    static_cast<ListNames*>(names)->emplace(reference->resolved_path, reference->kind == DSD_APP_SCAN_FILE_CHANNEL);
}

/* Whether what is at @p path, no link, is kept by the programs, or may be: the user's own lists are not looked at. */
bool
is_kept_here(const std::string& path) {
    const dsd_managed_place where = dsd_managed_place_of(path.c_str(), 0);
    return where != DSD_MANAGED_ELSEWHERE && where != DSD_MANAGED_OWN;
}

} // namespace

const NamedPlace&
Namings::place(const std::string& path, bool expanded) {
    const auto key = std::make_pair(path, expanded);
    const auto known = m_places.find(key);
    return known != m_places.end() ? known->second : m_places.emplace(key, place_named(path, expanded)).first->second;
}

/* What the list at @p path names, as the decoder reads it. Looked at before it is read: a change in between shows. */
const Namings::List&
Namings::list(const std::string& path, bool channel_map) {
    const auto key = std::make_pair(path, channel_map);
    const auto known = m_lists.find(key);
    if (known != m_lists.end()) {
        return known->second;
    }
    List read;
    read.look = look_at(path);
    const dsd_app_scan_csv_callbacks callbacks = {nullptr, note_reference, &read.names, nullptr};
    read.understood = dsd_app_scan_csv_inspect(path.c_str(), nullptr, channel_map ? 1 : 0, &callbacks, nullptr, 0) == 0;
    return m_lists.emplace(key, std::move(read)).first->second;
}

/* Adds what the list that @p by names has in it, and what the channel maps in that have. */
void
Namings::follow(const Naming& by, bool channel_map, const Goes& goes) {
    if (by.place.there != NamedPlace::There::Yes || !is_kept_here(by.place.path) || goes(by.place)) {
        return;
    }
    const List& read = list(by.place.path, channel_map);
    Naming named = by;
    named.through = by.place.path;
    if (!read.understood) {
        named.place = NamedPlace();
        m_all.push_back(named);
        return;
    }
    for (const auto& name : read.names) {
        named.place = place(name.first, false);
        m_all.push_back(named);
        if (name.second && !channel_map) {
            follow(named, true, goes);
        }
    }
}

Namings::Namings(const Loaded& now, const Goes& goes) {
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
        for (const Row& row : now.at(store).stored.rows) {
            for (const NamedFile& file : files_of(store, row.fields)) {
                Naming named;
                named.store = store;
                named.uid = row.uid;
                named.key = file.key;
                named.place = place(dsd_session::c_text(file.path), true);
                m_all.push_back(named);
                if (file.key == u"chanCsvPath" || file.key == u"targetsCsvPath") {
                    follow(named, file.key == u"chanCsvPath", goes);
                }
            }
        }
    }
}

void
Namings::add_list(const std::string& path, bool channel_map) {
    Naming named;
    named.place = place(path, false);
    follow(named, channel_map, [](const NamedPlace& /*list*/) { return false; });
}

bool
Namings::lists_same() const {
    return std::all_of(m_lists.begin(), m_lists.end(),
                       [](const auto& list) { return same_look(look_at(list.first.first), list.second.look); });
}

} // namespace dsd_library
