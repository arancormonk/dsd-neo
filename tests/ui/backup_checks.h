// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief What the parts of APP_CONTROL_BACKUP share: the records and imported files of one side, written down shortly.
 */
#ifndef DSD_NEO_TESTS_UI_BACKUP_CHECKS_H
#define DSD_NEO_TESTS_UI_BACKUP_CHECKS_H

#include <dsd-neo/app_control/stored_record.h>
#include <string>
#include <utility>
#include <vector>

#include "backup_content.h"
#include "stored_record_checks.h"

namespace backup_checks {

using dsd_library::Holding;
using dsd_library::ImportCopy;
using dsd_library::Row;
using dsd_library::Store;
using dsd_library::Text;

/** @brief A new file with @p text in the test's folder, called @p name if that is given. @return Its path. */
std::string new_file(const std::string& text, const std::string& name = std::string());

/** One side of a comparison. */
struct Side {
    Holding holding;

    /** @brief Adds an imported file of the kind @p kind, called @p name, that records name as @p path. */
    ImportCopy& import(const std::string& path, const std::string& kind, const std::string& name,
                       const std::string& text);
    /** @brief Has @p path lead out of the programs' folders. */
    void elsewhere(const std::string& path);
    /** @brief Gives the import added last the file @p name of a bundle, which records name as @p path. */
    void companion(const std::string& path, const std::string& name, const std::string& text);
    /** @brief Adds the record @p json, as quoted() makes one of it. */
    void add(Store store, const std::string& json);
};

/** @brief @p json with single quotes for double ones, and with "#1" for a UUID that ends in it, as systems have. */
std::string quoted(std::string json);
Text wide(const std::string& ascii);

int content();
int plans();

} // namespace backup_checks

#endif /* DSD_NEO_TESTS_UI_BACKUP_CHECKS_H */
