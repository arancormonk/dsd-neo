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

#include "library_files.h"
#include "library_references.h"

namespace dsd_library {

struct Loaded;

/** One name of a file. */
struct Naming {
    Store store = Store::Systems;
    Text uid;
    std::string name; /**< FileUser::name */
    Text key;
    /** The list that has it; empty for the field itself. */
    std::string through;
    /** The path as it is written there; empty when a list cannot be understood. */
    std::string written;
    /** One for each path, as long as the Namings are there. Unknown also for a list that is there and cannot be
        understood: it may name anything. */
    const NamedPlace* place = nullptr;
};

/** Reads the lists, so that is done before the lock is asked for, and lists_same() is asked with it. */
class Namings {
  public:
    /** Whether a list is one of those that go: what it names is nothing to anybody then. */
    using Goes = std::function<bool(const NamedPlace& list)>;
    using Each = std::function<void(const Naming& naming)>;

    /** @brief Hands every name to @p each, in the order of the stores, their records and the fields.
     * @param own Whether lists of the user's own, kept elsewhere, are read as well.
     * @return Whether each list that is named could be read, or is not there. */
    bool read(const Loaded& now, const Goes& goes, const Each& each, bool own = false);

    /** @brief Whether the paths of the lists still lead to the files that were read, and to none where none was there. */
    bool lists_same() const;

  private:
    struct List {
        /** Where it is, by the path that was asked for, expanded or not, and what was there. */
        std::string path;
        bool expanded = false;
        FileLook look;
        bool understood = false;
        /** What it names, and whether that is a channel map, which names files too. */
        std::set<std::pair<std::string, bool>> names;
    };

    const NamedPlace& place(const std::string& path, bool expanded);
    const List& list(const std::string& path, bool expanded, const NamedPlace& where, bool channel_map);
    void follow(const Naming& by, const std::string& path, bool channel_map, const Goes& goes, const Each& each);

    bool m_own = false;
    bool m_all_read = true;
    std::map<std::pair<std::string, bool>, NamedPlace> m_places;
    std::map<std::pair<std::string, bool>, List> m_lists;
};

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_NAMINGS_H_ */
