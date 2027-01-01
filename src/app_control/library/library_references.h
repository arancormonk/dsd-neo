// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What one record says of others and of files: whether a record goes together with its decryption profile, who
 * uses a profile, and which files a record names.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_REFERENCES_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_REFERENCES_H_

#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace dsd_library {

struct Loaded;

/** Whether a change may stand, and if not why. */
struct Verdict {
    Status status = Status::Ok;
    dsd_session::Message message;
};

/**
 * @brief Whether @p next can be saved in the place of @p before, as far as decryption profiles go; @p before is empty for
 * a new record.
 *
 * Looks at what the change touches: a system whose key or mode is another one; the entries of a list that are new or
 * others and switched on; the systems and entries that name a profile whose protocol or kind is another one or which can no
 * longer be used. A profile that is named for the first time has to be one that can be used. What would have to be told
 * from a store that is not whole is CannotRead.
 */
Verdict judge(const Loaded& now, Store store, const Text& uid, const Fields& before, const Fields& next);

/** @brief Whether the profile @p uid may go: InUse while a system names it, or a scan entry that takes keys. */
Status judge_removal(const Loaded& now, const Text& uid);

/** @brief Those of @p lists, rows of Store::ScanLists, that need the saved system @p uid (ListUser). */
std::vector<ListUser> lists_with(const std::vector<Row>& lists, const Text& uid);

/** A field that names a file. */
struct NamedFile {
    /** The field, or for one inside a profile's compiled form that. */
    Text key;
    Text path;
};

/** @brief The CSV files that the record @p fields names. */
std::vector<NamedFile> files_of(Store store, const Fields& fields);

/** The files that were picked for one change, for all of its records: each is looked at once with the lock. */
struct Picks {
    explicit Picks(const std::vector<PickedFile>& files) : picked(files) {}

    std::vector<PickedFile> picked;

    struct Look {
        /** The path leads out of the managed folders. */
        bool elsewhere = false;
        PickedFile now;
    };

    std::map<Text, Look> looked;
};

/** @brief Gives each file that files_of() finds in the record @p fields the path that @p renamed has for it. All else is as
 * it was, also in a profile's compiled form. */
void rename_files(Store store, const std::function<Text(const NamedFile& file)>& renamed, Fields* fields);

/** @brief Ends the site of the system @p system, as when its file goes. A place that is no site's stays with it
 * otherwise. */
void end_site(Fields* system);

/** @brief Takes the names in the fields @p keys, none of a file any more, out of the record @p fields; with @p ends_site
 * its site too. A scan list without its targets is a draft. Without keys the record stays as it is. */
void clear_files(Store store, const std::vector<Text>& keys, bool ends_site, Fields* fields);

/** @brief The condition (Change::condition) that each file in `imports` or `library` that @p next names and @p before
 * does not is there as @p picks says, and each that was picked for the field of @p next that names it
 * (PickedFile::key); none when there is no such file. The @p picks are of one try. */
std::function<bool(Saved*)> files_as_picked(Store store, const Fields& before, const Fields& next,
                                            const std::shared_ptr<Picks>& picks);

/** Where a path leads. Two are one file when their objects are, however either is spelled. */
struct NamedPlace {
    enum class There {
        No,
        Yes,
        /** Nobody can tell where it leads. */
        Unknown
    };

    There there = There::Unknown;
    /** As it is opened, with the links in it resolved, as far as the system does that, when something is there. */
    std::string path;
    dsd_file_object_t object = {};
    /** Of an import that is not there, its name below the config folder (dsd_managed_import_name()), and whether that
     * could be told: not behind a link to a folder that is gone. */
    std::string name;
    bool name_told = true;
};

/** @brief Where @p path leads: with @p expanded as a function that opens a file for the user takes it, as a record's
 * paths are, else as it stands. */
NamedPlace place_named(const std::string& path, bool expanded);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_REFERENCES_H_ */
