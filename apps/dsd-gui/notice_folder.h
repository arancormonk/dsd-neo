// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Where a package that carries Qt keeps its licence and notice files.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_NOTICE_FOLDER_H_
#define DSD_NEO_APPS_DSD_GUI_NOTICE_FOLDER_H_

#include <QString>

namespace dsd_gui {

/**
 * @brief The notice folder of the package whose window program is in @p programFolder; empty when it has none.
 *
 * Only a folder with the index the packaging writes (tools/write_notice_index.py) counts. An installation from source
 * keeps its licences in the same place without one: it runs on the computer's Qt, and the Licenses screen says so.
 */
QString notice_folder(const QString& programFolder);

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_NOTICE_FOLDER_H_ */
