// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief All that name a file: the records in their fields, and the channel maps and target lists among the managed
 * files that those name.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_NAMINGS_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_NAMINGS_H_

#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "library_files.h"
#include "library_references.h"

namespace dsd_library {

struct Loaded;

/** One name of a file. */
struct Naming {
    Store store = Store::Systems;
    Text uid;
    Text key;
    /** The list that has it; empty for the field itself. */
    std::string through;
    /** Unknown also for a list that is there and cannot be understood: it may name anything. */
    NamedPlace place;
};

/** Reads the lists, so it is made before the lock is asked for, and lists_same() is asked with it. */
class Namings {
  public:
    using Goes = std::function<bool(const NamedPlace& list)>;

    /** @param goes Whether a list is one of those that go: what it names is nothing to anybody then. */
    Namings(const Loaded& now, const Goes& goes);

    /** @brief Adds what the import @p path has in it, a channel map or a target list, whether a record names that or
     * not; without a record and a field. */
    void add_list(const std::string& path, bool channel_map);

    /** In the order of the stores, their records and the fields; then add_list(). */
    const std::vector<Naming>&
    all() const {
        return m_all;
    }

    /** @brief Whether the lists are still the files that were read. */
    bool lists_same() const;

  private:
    struct List {
        FileLook look;
        bool understood = false;
        /** What it names, and whether that is a channel map, which names files too. */
        std::set<std::pair<std::string, bool>> names;
    };

    const NamedPlace& place(const std::string& path, bool expanded);
    const List& list(const std::string& path, bool channel_map);
    void follow(const Naming& by, bool channel_map, const Goes& goes);

    std::vector<Naming> m_all;
    std::map<std::pair<std::string, bool>, NamedPlace> m_places;
    std::map<std::pair<std::string, bool>, List> m_lists;
};

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_NAMINGS_H_ */
