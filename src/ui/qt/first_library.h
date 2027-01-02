// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the window gives to the first library that the programs share. Module-private.
 */

#ifndef DSD_NEO_SRC_UI_QT_FIRST_LIBRARY_H_
#define DSD_NEO_SRC_UI_QT_FIRST_LIBRARY_H_

#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/stored_record.h>
#include <string>

namespace dsd_library {
struct WindowBrought;
} // namespace dsd_library

namespace dsd_qt {

namespace backup {
enum class ApplyOutcome;
} // namespace backup

/** @brief The settings of the window that the programs share (AppPrefs::readShared()), as the library stores them, in
 * @p fields. They hold the RadioReference key. False when they cannot be read now: the file cannot, or this run reads a
 * scratch copy of it (settings_recovery.h), which can lack some. More than 16 MB of them count as too little memory.
 * Limit: Qt does not tell when it could read only the beginning of the file. */
bool settings_for_library(dsd_library::Fields* fields);

/**
 * @brief What the window gives to dsd_library::start(). For the thread that has Qt's settings, before the first model.
 *
 * It may make the first library when @p makes_first says so and @p restore, what became of a waiting restore at this
 * start, has settled. Everything else is for the maker to see.
 * @param config_dir The folder of config.ini.
 * @param brings_own As dsd_library::WindowSource::have_to_come.
 * @param mended Whether the settings were damaged at this start and mended (settings_recovery.h).
 * @param brought Outlives the start, and is set when it made the first library.
 */
dsd_library::StartRequest first_library_request(const std::string& config_dir, bool makes_first,
                                                backup::ApplyOutcome restore, bool brings_own, bool mended,
                                                dsd_library::WindowBrought* brought);

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_FIRST_LIBRARY_H_ */
