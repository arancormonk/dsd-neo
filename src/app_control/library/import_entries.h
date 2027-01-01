// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The list of all imports as the library's changes read it, and whether one is still what it was.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_IMPORT_ENTRIES_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_IMPORT_ENTRIES_H_

#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/platform/file_compat.h>
#include <string>

namespace dsd_library {

/** All imports, freed at the end. */
class ImportList {
  public:
    ImportList() = default;

    ~ImportList() { dsd_app_import_list_free(&m_list); }

    ImportList(const ImportList&) = delete;
    ImportList& operator=(const ImportList&) = delete;

    Status
    read() {
        dsd_app_import_list_free(&m_list);
        const dsd_app_imports_answer answer = dsd_app_import_list_read(&m_list);
        return answer == DSD_APP_IMPORTS_READ   ? Status::Ok
               : answer == DSD_APP_IMPORTS_BUSY ? Status::Busy
                                                : Status::CannotRead;
    }

    /** @brief dsd_app_import_list_read_in(): of a config folder that nobody else changes now, without a lock. */
    Status
    read_in(const std::string& config_dir) {
        dsd_app_import_list_free(&m_list);
        return dsd_app_import_list_read_in(config_dir.c_str(), &m_list) == DSD_APP_IMPORTS_READ ? Status::Ok
                                                                                                : Status::CannotRead;
    }

    const dsd_app_import_list&
    list() const {
        return m_list;
    }

    const dsd_app_import_entry*
    begin() const {
        return m_list.entries;
    }

    /** The first of those whose file is gone. */
    const dsd_app_import_entry*
    gone() const {
        return m_list.entries + m_list.count;
    }

    const dsd_app_import_entry*
    end() const {
        return gone() + m_list.gone;
    }

  private:
    dsd_app_import_list m_list = {};
};

inline bool
same_mark(const dsd_file_mark_t& a, const dsd_file_mark_t& b) {
    return a.object.kind == 0 ? b.object.kind == 0 : dsd_file_mark_same(&a, &b) == 1;
}

/** @brief Whether @p a and @p b saw the same import, or both nothing. */
inline bool
same_seen(const dsd_app_import_seen& a, const dsd_app_import_seen& b) {
    const bool bundle = a.bundle.kind == 0 ? b.bundle.kind == 0 : dsd_file_object_same(&a.bundle, &b.bundle) == 1;
    return bundle && same_mark(a.file, b.file) && same_mark(a.record, b.record);
}

/** @brief Why nothing of the imports is changed on this thread, or by this program; Ok when it can be. */
Status may_change_imports();

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_IMPORT_ENTRIES_H_ */
