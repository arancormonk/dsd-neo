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

#include <dsd-neo/app_control/stored_record.h>

namespace dsd_qt {

/** @brief The settings of the window that the programs share (AppPrefs::readShared()), as the library stores them, in
 * @p fields. They hold the RadioReference key. False when they cannot be read now: the file cannot, or this run reads a
 * scratch copy of it (settings_recovery.h), which can lack some. More than 16 MB of them count as too little memory. */
bool settings_for_library(dsd_library::Fields* fields);

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_FIRST_LIBRARY_H_ */
