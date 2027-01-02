// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_namings.h"

#include <algorithm>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/runtime/path_policy.h>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_references.h"
#include "stored_json.h"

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

/* Whether a function that opens a file for the user takes @p path as it stands. */
bool
is_plain(const std::string& path) {
    char opened[4096];
    return path.find('$') == std::string::npos && dsd_path_expand_user(path.c_str(), opened, sizeof opened) == 0
           && path == opened;
}

} // namespace

const NamedPlace&
Namings::place(const std::string& path, bool expanded) {
    const auto key = std::make_pair(path, expanded);
    const auto known = m_places.find(key);
    return known != m_places.end() ? known->second : m_places.emplace(key, place_named(path, expanded)).first->second;
}

/* What the list @p path, which leads to @p where, names, as the decoder reads it. Looked at before it is read, so that
   a change in between shows. One that was not there is noted as that, whatever is there by now: it has come since. */
const Namings::List&
Namings::list(const std::string& path, bool expanded, const NamedPlace& where, bool channel_map) {
    const auto key = std::make_pair(path, channel_map);
    const auto known = m_lists.find(key);
    if (known != m_lists.end()) {
        return known->second;
    }
    List content;
    content.path = where.path;
    content.expanded = expanded;
    content.understood = where.there == NamedPlace::There::No;
    if (content.understood) {
        content.look.there = FileLook::There::No;
    } else {
        content.look = look_at(where.path);
        const dsd_app_scan_csv_callbacks callbacks = {nullptr, note_reference, &content.names, nullptr};
        content.understood =
            dsd_app_scan_csv_inspect(path.c_str(), nullptr, channel_map ? 1 : 0, &callbacks, nullptr, 0) == 0;
    }
    return m_lists.emplace(key, std::move(content)).first->second;
}

/* Hands over what the list has in it that @p by names as @p path, and what the channel maps in that have. The path is
   as it is written there. */
void
Namings::follow(const Naming& by, const std::string& path, bool channel_map, const Goes& goes, const Each& each) {
    if (by.place->there == NamedPlace::There::Unknown) {
        m_all_read = false;
        return;
    }
    if ((!m_own && !is_kept_here(by.place->path)) || goes(*by.place)) {
        return;
    }
    const List& content = list(path, by.through.empty(), *by.place, channel_map);
    Naming named = by;
    named.through = by.place->path;
    if (!content.understood) {
        m_all_read = false;
        named.written.clear();
        named.place = &place(std::string(), false); /* anywhere */
        each(named);
        return;
    }
    for (const auto& name : content.names) {
        /* What opens it expands it once more: where that could make another path of it, it may be any file, whether
           anything is at this one or not. */
        named.written = name.first;
        named.place = &place(is_plain(name.first) ? name.first : std::string(), false);
        each(named);
        if (name.second && !channel_map) {
            follow(named, name.first, true, goes, each);
        }
    }
}

bool
Namings::read(const Loaded& now, const Goes& goes, const Each& each, bool own) {
    m_own = own;
    m_all_read = true;
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
        for (const Row& row : now.at(store).stored.rows) {
            for (const NamedFile& file : files_of(store, row.fields)) {
                const std::string path = dsd_session::c_text(file.path);
                Naming named;
                named.store = store;
                named.uid = row.uid;
                named.name =
                    dsd_session::c_text(text_of(value_in(row.fields, store == Store::Profiles ? u"label" : u"name")));
                named.key = file.key;
                named.written = path;
                named.place = &place(path, true);
                each(named);
                if (file.key == u"chanCsvPath" || file.key == u"targetsCsvPath") {
                    follow(named, path, file.key == u"chanCsvPath", goes, each);
                }
            }
        }
    }
    return m_all_read;
}

bool
Namings::lists_same() const {
    return std::all_of(m_lists.begin(), m_lists.end(), [](const auto& list) {
        const List& then = list.second;
        const NamedPlace now = place_named(list.first.first, then.expanded);
        return then.look.there == FileLook::There::No
                   ? now.there == NamedPlace::There::No
                   : now.path == then.path && same_look(look_at(now.path), then.look);
    });
}

} // namespace dsd_library
