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
#include <vector>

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

/* What the list @p path, which leads to @p where, names, as the decoder reads it. Looked at before it is read, so that
   a change in between shows, and noted too when it is not there: it can come. */
const Namings::List&
Namings::list(const std::string& path, const NamedPlace& where, bool channel_map) {
    const auto key = std::make_pair(path, channel_map);
    const auto known = m_lists.find(key);
    if (known != m_lists.end()) {
        return known->second;
    }
    List content;
    content.path = where.path;
    content.look = look_at(where.path);
    content.understood = where.there == NamedPlace::There::No;
    if (!content.understood) {
        const dsd_app_scan_csv_callbacks callbacks = {nullptr, note_reference, &content.names, nullptr};
        content.understood =
            dsd_app_scan_csv_inspect(path.c_str(), nullptr, channel_map ? 1 : 0, &callbacks, nullptr, 0) == 0;
    }
    return m_lists.emplace(key, std::move(content)).first->second;
}

/* Hands over what the list has in it that @p by names as @p path, and what the channel maps in that have. The path is
   as it is written, since the reader expands it as the decoder does; one with a '$' from a list, which the decoder
   takes as it stands, is not understood then. */
void
Namings::follow(const Naming& by, const std::string& path, bool channel_map, const Goes& goes, const Each& each) {
    if (by.place->there == NamedPlace::There::Unknown || !is_kept_here(by.place->path) || goes(*by.place)) {
        return;
    }
    const List& content = list(path, *by.place, channel_map);
    Naming named = by;
    named.through = by.place->path;
    if (!content.understood) {
        named.place = &place(std::string(), false); /* anywhere */
        each(named);
        return;
    }
    for (const auto& name : content.names) {
        named.place = &place(name.first, false);
        each(named);
        if (name.second && !channel_map) {
            follow(named, name.first, true, goes, each);
        }
    }
}

void
Namings::read(const Loaded& now, const Goes& goes, const Each& each) {
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
        for (const Row& row : now.at(store).stored.rows) {
            for (const NamedFile& file : files_of(store, row.fields)) {
                const std::string path = dsd_session::c_text(file.path);
                Naming named;
                named.store = store;
                named.uid = row.uid;
                named.key = file.key;
                named.place = &place(path, true);
                each(named);
                if (file.key == u"chanCsvPath" || file.key == u"targetsCsvPath") {
                    follow(named, path, file.key == u"chanCsvPath", goes, each);
                }
            }
        }
    }
}

bool
Namings::lists_same() const {
    return std::all_of(m_lists.begin(), m_lists.end(),
                       [](const auto& list) { return same_look(look_at(list.second.path), list.second.look); });
}

} // namespace dsd_library
