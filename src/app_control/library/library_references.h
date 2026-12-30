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
#include <functional>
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

/** A field that names a file. */
struct NamedFile {
    /** The field, or for one inside a profile's compiled form that. */
    Text key;
    Text path;
};

/** @brief The CSV files that the record @p fields names. */
std::vector<NamedFile> files_of(Store store, const Fields& fields);

/** @brief The condition (Change::condition) that each file in `imports` or `library` that @p next names and @p before does
 * not is there as @p picked says; none when it names no other file. */
std::function<bool(Saved*)> files_as_picked(Store store, const Fields& before, const Fields& next,
                                            const std::vector<PickedFile>& picked);

/** @brief Whether a record's @p path is the file at @p file, however either is spelled: 1, 0, or -1 when nobody can tell. */
int names_file(const Text& path, const std::string& file);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_REFERENCES_H_ */
